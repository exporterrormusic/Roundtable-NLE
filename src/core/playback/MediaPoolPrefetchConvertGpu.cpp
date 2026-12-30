/*
 * MediaPoolPrefetchConvertGpu.cpp — GPU-resident prefetch conversion.
 *
 * Implements MediaPool::convertDecodedToCacheGpu: the GPU-resident
 * sibling of convertDecodedToCache.  Converts decoded YUV pictures to
 * BGRA through Nv12Converter into a per-frame pooled VkImage so the
 * compositor can sample without a CPU bounce.
 *
 * Lives in its own TU so the rest of core/media stays Vulkan-free.
 * Also defines WorkerGpuState's destructor (the only spot that needs
 * vkDestroySemaphore).
 *
 * Gated by GpuResidentDecode::enabled() at the call
 * site (MediaPoolPrefetchDecode.cpp); this file does not check the
 * flag itself — callers that reach in are committing to the GPU path.
 */

#include "MediaPool.h"
#include "PathUtils.h"
#include "MediaPoolPrefetchGpu.h"
#include "cache/PrefetchTexturePool.h"
#include "WorkerBreadcrumb.h"

#include "GpuContext.h"
#include "playback/GpuResidentDecode.h"
#include "GpuScheduler.h"
#include "Nv12Converter.h"
#include "cuda/CudaVulkanInterop.h"
#include "vulkan/Texture.h"
#include "vulkan/Device.h"
#include "vulkan/Allocator.h"

#include <spdlog/spdlog.h>

#include <volk.h>

#include <algorithm>
#include <array>
#include <set>
#include <utility>
#include <vector>

#ifdef ROUNDTABLE_HAS_FFMPEG
extern "C" {
#include <libavutil/pixfmt.h>
#include <libavutil/frame.h>       // AVFrame (CUDA hwframe data ptrs)
#include <libavutil/hwcontext.h>   // AVHWFramesContext::sw_format
}
#endif

namespace rt {

// ─────────────────────────────────────────────────────────────────────────
// WorkerGpuState constructor — defined out-of-line so the complete type
// of Nv12Converter is in scope when the implicit unique_ptr member
// destructor it triggers (during stack unwinding on a hypothetical
// constructor exception) is instantiated.
// ─────────────────────────────────────────────────────────────────────────
WorkerGpuState::WorkerGpuState() = default;

// ─────────────────────────────────────────────────────────────────────────
// WorkerGpuState destructor — needs vkDestroySemaphore, hence Vulkan TU.
// ─────────────────────────────────────────────────────────────────────────
WorkerGpuState::~WorkerGpuState()
{
    // Drain any in-flight submissions. The worker thread has exited by
    // the time this runs (MediaPool::stopPrefetchThread joins workers
    // before MediaPool dtor runs to completion). Normal shutdown waits for
    // each pending fence before freeing submission resources. A lost device
    // cannot resume work and may never signal those fences, so fatal shutdown
    // skips only the waits and continues handle cleanup.
    const bool deviceLost = GpuContext::get().gpuState() != GpuState::Healthy;
    if (device != VK_NULL_HANDLE) {
        for (auto& p : pending) {
            if (p.fence != VK_NULL_HANDLE && !deviceLost)
                vkWaitForFences(device, 1, &p.fence, VK_TRUE, UINT64_MAX);
            release(p);
        }
    }
    pending.clear();

    // Per-worker Nv12Converters — released explicitly, before cmdPool,
    // so their Vulkan objects go while the device is still alive and in
    // a fixed order.
    (void)nv12Converters.clear();

    // cmdPool: RAII via rt::CommandPool destructor.
}

// ─────────────────────────────────────────────────────────────────────────
// WorkerGpuState::waitForPending / pollAndCleanup — drain completed work.
// ─────────────────────────────────────────────────────────────────────────
void WorkerGpuState::waitForPending()
{
    if (device == VK_NULL_HANDLE) return;
    const bool deviceLost = GpuContext::get().gpuState() != GpuState::Healthy;
    for (auto& p : pending) {
        if (p.fence != VK_NULL_HANDLE && !deviceLost)
            vkWaitForFences(device, 1, &p.fence, VK_TRUE, UINT64_MAX);
    }
    pollAndCleanup();
}

bool initWorkerGpuState(WorkerGpuState& wgs, const char* who)
{
    if (wgs.ready()) return true;
    if (!GpuContext::get().isInitialized()) return false;
    auto& dev = GpuContext::get().device();
    const auto& qf = dev.queueFamilies();
    const uint32_t computeFamily = qf.compute.value_or(qf.graphics.value_or(0));
    if (wgs.cmdPool.handle() == VK_NULL_HANDLE) {
        if (!wgs.cmdPool.create(dev.handle(), computeFamily)) {
            spdlog::warn("MediaPool {}: GPU-resident decode CommandPool create failed", who);
            return false;
        }
        wgs.device = dev.handle();
    }
    return wgs.ready();
}

void WorkerGpuState::pollAndCleanup()
{
    if (device == VK_NULL_HANDLE) return;
    while (!pending.empty()) {
        auto& front = pending.front();
        if (front.fence == VK_NULL_HANDLE) {
            // Defensive: malformed entry, drop it.
            pending.pop_front();
            continue;
        }
        const VkResult r = vkGetFenceStatus(device, front.fence);
        if (r != VK_SUCCESS) {
            // VK_NOT_READY: fence still pending — stop here.  Later
            // entries were submitted after this one and on the same
            // queue, so their fences cannot have signalled yet.
            // Any other code (e.g. VK_ERROR_DEVICE_LOST): leave the
            // entry for the destructor to drain; this avoids freeing
            // a cmd buffer the driver thinks is still in use.
            break;
        }
        release(front);
        pending.pop_front();
    }
}

void WorkerGpuState::release(PendingSubmit& submit)
{
    if (submit.fence != VK_NULL_HANDLE)
        vkDestroyFence(device, submit.fence, nullptr);
    if (submit.cmdBuf != VK_NULL_HANDLE)
        cmdPool.freeBuffer(submit.cmdBuf);
    // The shared CUDA buffer goes back to its interop pool.
    if (submit.sharedAlloc && submit.interop)
        submit.interop->free(std::move(submit.sharedAlloc));
    submit = {};
}

// ─────────────────────────────────────────────────────────────────────────
// WorkerGpuState::ensureNv12Converter — lazy-create the per-worker
// converter on first GPU-eligible frame.  The converter owns its own
// input/output textures and descriptor sets, so multiple workers can
// pipeline submissions on the compute queue without contending for one.
// ─────────────────────────────────────────────────────────────────────────
std::shared_ptr<Nv12Converter> WorkerGpuState::ensureNv12Converter(
    uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH)
{
    if (srcW > 0xffffu || srcH > 0xffffu ||
        dstW > 0xffffu || dstH > 0xffffu)
        return nullptr;

    const uint64_t key = (static_cast<uint64_t>(srcW) << 48)
                       | (static_cast<uint64_t>(srcH) << 32)
                       | (static_cast<uint64_t>(dstW) << 16)
                       | static_cast<uint64_t>(dstH);
    if (auto cached = nv12Converters.find(key))
        return cached;

    auto& ctx = GpuContext::get();
    if (!ctx.isInitialized()) return nullptr;
    if (cmdPool.handle() == VK_NULL_HANDLE) return nullptr;

    auto converter = std::shared_ptr<Nv12Converter>(
        new Nv12Converter(), [](Nv12Converter* item) {
            if (!item) return;
            item->shutdown(GpuTeardownMode::SessionScoped);
            delete item;
        });
    converter->init(ctx.device(), ctx.allocator(), cmdPool, ctx.computeQueue());

    auto result = converter;
    const size_t srcBytes = estimatedGpuImageBytes(srcW, srcH, 2, 2);
    const size_t dstBytes = estimatedGpuImageBytes(dstW, dstH, 4, 2);
    auto retired = nv12Converters.insert(
        key, std::move(converter), srcBytes + dstBytes);
    spdlog::debug("WorkerGpuState: converter generation created "
                  "{}x{} -> {}x{} (resident={}, retired={})",
                  srcW, srcH, dstW, dstH, nv12Converters.size(),
                  retired.size());
    return result;
}

// ─────────────────────────────────────────────────────────────────────────
// Phase-boundary breadcrumb used by the crash handler.  Stored per-thread
// (rt::setLastWorkerStep — see WorkerBreadcrumb.h) so the SEH handler,
// which runs on the faulting thread, reads THIS thread's last step —
// not whatever a different thread happened to write most recently.
// Anchors the otherwise frame-pointer-only crash stacks observed at
// roundtable.exe+0x3DE56B / +0x3DD70B / +0x3DC3FB to a human-readable
// step name without needing PDB symbols.  The macro narrows the
// call-site boilerplate.
// ─────────────────────────────────────────────────────────────────────────
#define gWorkerStep ::rt::setLastWorkerStep

#ifdef ROUNDTABLE_HAS_FFMPEG
/// Points the planes of a picture that lies in GpuPictureMemory at the buffer
/// there, so that they need no copying. The result keeps the decoder from
/// reusing that memory. Null: the picture lies elsewhere, copy it.
static std::shared_ptr<void> readInPlace(Nv12Converter::Picture& picture,
                                         const DecodedFrame& decoded,
                                         GpuPictureMemory& memory)
{
    if (!decoded.avFrame) return nullptr;
    std::array<GpuPictureMemory::Location, 4> where{};
    for (size_t i = 0; i < where.size(); ++i) {
        if (!picture.planes[i].data) continue;
        where[i] = memory.find(picture.planes[i].data);
        if (where[i].buffer == VK_NULL_HANDLE) return nullptr;
    }
    AVFrame* const reference = av_frame_clone(decoded.avFrame);
    if (!reference) return nullptr;
    std::shared_ptr<void> hold(reference, [](AVFrame* frame) { av_frame_free(&frame); });
    for (size_t i = 0; i < where.size(); ++i) {
        picture.planes[i].buffer = where[i].buffer;
        picture.planes[i].offset = where[i].offset;
    }
    return hold;
}
#endif

// ─────────────────────────────────────────────────────────────────────────
// MediaPool::convertDecodedToCacheGpu
// ─────────────────────────────────────────────────────────────────────────
std::shared_ptr<CachedFrame> MediaPool::convertDecodedToCacheGpu(
    PrefetchDecoderState& state,
    const PrefetchTask&   task,
    DecodedFrame&         decoded,
    int64_t               frameNumber,
    WorkerGpuState&       wgs)
{
    gWorkerStep("convertDecodedToCacheGpu/entry");

    // ── Eligibility (UPGRADE_PLAN H.2, plus L.1 device-lost check) ──────
    auto& ctx = GpuContext::get();
    if (!ctx.isInitialized() || !ctx.isOperational()) return nullptr;
    if (!wgs.ready())                                  return nullptr;
    if (!m_prefetchTexPool)                            return nullptr;
    if (prefetchTimelineSem() == 0)                    return nullptr;

    // ── Pixel format ────────────────────────────────────────────────────
    // What no shader handles (RGB, mostly) takes the CPU sws_scale path, see
    // ConvertDecodedFrame.cpp.  Both get the matrix and range from
    // resolveColorConversion, so a clip's frames never mix two colourspaces
    // in one cache, which would flicker.
    const ColorConversion color = resolveColorConversion(task.info);
    Nv12Converter::Picture picture;
    if (!decoded.isHardware && !Nv12Converter::describe(decoded, color, picture))
        return nullptr;   // → caller falls back to convertDecodedToCache (CPU)

    // Packed-alpha sources (Wells and other video characters) used to bail
    // here, which forced them onto the CPU bounce path (transferHardwareFrame
    // + sws_scale + per-frame PCIe re-upload).  That's the dominant cost on
    // packed-alpha character clips.  The GPU path produces the same BGRA
    // layout sws_scale would have produced — full 2× height, top RGB,
    // bottom alpha-as-greyscale — and the compositor's existing UV-split
    // shader is keyed on the cudaPacked flag the GpuTexCache stores at
    // putShared time, so the downstream behaviour is identical to the
    // CPU path (see CompositeServiceLayerBuild.cpp around line 1306).
    // Keeping the unpackedAlpha=false default on the new CachedFrame so
    // the GpuTexCache lookup correctly reports isPacked=true to the
    // compositor.


    // ── Backpressure: cap in-flight submissions per worker ─────────────
    //
    // Without this, the deferred-cleanup design lets the worker submit
    // as fast as it can record (~150 fps of NVDEC + convert+copy work),
    // which saturates the SHARED compute queue and starves the
    // compositor's own submit — causing the compositor's frame
    // callback to take 100ms per frame instead of 33ms, dropping the
    // FrameClock thread from 30fps to ~10fps.  The user sees this as
    // sustained video stutter that appears at the 30-60s mark, right
    // when cache pressure ramps prefetch throughput up to its max.
    //
    // Cap = 1 (2026-05-22 tighten): one frame in flight per worker.
    //
    // Originally 3 to maximize prefetch throughput.  Reduced to 1 after
    // observing 200-285 ms compositor `submit=` stalls in
    // perf_log.txt at 2026-05-22 12:38:58+: even though `ZC=100%` and
    // gpuDisplay=true, every compositor submit queued behind 6 in-flight
    // prefetch convert+copy submissions (2 NVDEC workers × cap 3).
    // Some devices expose distinct logical graphics/compute queues backed by
    // the same execution hardware, so deep prefetch bursts can still delay
    // interactive work. Cap=1 is the measured conservative limit: at most one
    // submission per worker owns staging/CUDA resources while preserving more
    // than enough aggregate cache-fill throughput for playback.
    //
    // Nv12Converter now counts on it: the next conversion reuses its textures
    // and its staging buffer.
    gWorkerStep("convertDecodedToCacheGpu/backpressure-wait");
    while (!wgs.pending.empty()) {
        auto& oldest = wgs.pending.front();
        constexpr uint64_t kBackpressureWaitNs = 1'500'000'000ull;
        const VkResult waitResult = oldest.fence == VK_NULL_HANDLE
            ? VK_SUCCESS
            : vkWaitForFences(ctx.vkDevice(), 1, &oldest.fence, VK_TRUE,
                              kBackpressureWaitNs);
        if (waitResult != VK_SUCCESS) {
            spdlog::warn("GPU prefetch backpressure wait failed/timed out (vk={}); "
                         "using CPU conversion for this frame",
                         static_cast<int>(waitResult));
            if (waitResult == VK_ERROR_DEVICE_LOST)
                ctx.signalDeviceLost();
            return nullptr;
        }
        wgs.release(oldest);
        wgs.pending.pop_front();
    }

    // Everything this frame's submission will hold on to. Until it is
    // submitted, a failure frees it.
    WorkerGpuState::PendingSubmit work;
    const auto giveUp = [&]() -> std::shared_ptr<CachedFrame> {
        wgs.release(work);
        return nullptr;
    };

    // ── UPGRADE_PLAN A: zero-copy preflight ─────────────────────────────
    // If we have an NVDEC hardware frame (data lives in CUDA-owned GPU
    // memory) AND the CUDA↔Vulkan interop is up, GPU-copy the NV12
    // planes into a shared Vulkan buffer instead of CPU-bouncing them
    // via transferHardwareFrame.  copyNv12FromCuda is synchronous on
    // the CUDA side and signals an external timeline semaphore that the
    // compute submit waits on (pNext = VkTimelineSemaphoreSubmitInfo).
    //
    // On any failure the path falls through to transferHardwareFrame and
    // an upload from CPU memory — including the case where CUDA
    // isn't compiled in, where cudaVulkanInterop() returns nullptr.
    CudaVulkanInterop* interop = nullptr;
    const uint32_t hwW = decoded.width;
    const uint32_t hwH = decoded.height;

    // Classify the hardware frame so the zero-copy preflight
    // picks the right copy routine.  NVDEC HEVC 10-bit / AV1 10-bit
    // outputs sw_format=P010LE; HEVC 12-bit can output P016LE.  Both
    // share the NV12 plane layout (Y then interleaved UV at 4:2:0) but
    // every sample is 2 bytes, so the wrong path produces garbage.
    bool hwIsNv12 = decoded.isHardware;
    bool hwIsP010 = false;
#ifdef ROUNDTABLE_HAS_FFMPEG
    if (decoded.isHardware && decoded.avFrame && decoded.avFrame->hw_frames_ctx) {
        auto* hwfc = reinterpret_cast<AVHWFramesContext*>(
            decoded.avFrame->hw_frames_ctx->data);
        if (hwfc) {
            hwIsNv12 = (hwfc->sw_format == AV_PIX_FMT_NV12);
            hwIsP010 = (hwfc->sw_format == AV_PIX_FMT_P010LE)
                    || (hwfc->sw_format == AV_PIX_FMT_P016LE);
        }
    }
#endif

    // One-shot per-(handle, reason) FAILURE diagnostic.  Logs at warn
    // level so it survives the warn+ filter.  Tracks failures only (not
    // successes), so a handle that initially succeeds at ZC and later
    // starts failing will still log the first failure — fixing the
    // "first-success suppresses subsequent failure logging" bug that
    // made the 2026-05-22 13:28 log silent about ZC dropping from
    // 100% to 0%.
    //
    // Key failures on (handle, reason). The previous
    // handle-only key meant the FIRST failure mode for a handle silenced
    // every other reason on the same handle — so a clip whose NVDEC went
    // soft (isHardware=false) early would never log a later
    // copyNv12FromCuda failure on a different handle reusing the same
    // ID.  Distinct reasons now log once each.
    enum class ZcFailReason : uint8_t {
        NotHardware,
        NullAvFrame,
        ZeroDims,
        OddDims,
        NoInterop,
        InteropUnavailable,
        NullPlanes,
        AllocateFailed,
        CopyFailed,
    };
    auto shouldLogZcFail = [task](ZcFailReason reason) -> bool {
        static thread_local std::set<std::pair<MediaHandle, uint8_t>> s_failed;
        return s_failed.insert({task.handle, static_cast<uint8_t>(reason)}).second;
    };

    if (!decoded.isHardware) {
        if (shouldLogZcFail(ZcFailReason::NotHardware))
            spdlog::debug("[ZC-DIAG] handle={} skipped: decoded.isHardware=false "
                         "(software decode, NVDEC not engaged for this file)",
                         task.handle);
    } else if (decoded.avFrame == nullptr) {
        if (shouldLogZcFail(ZcFailReason::NullAvFrame))
            spdlog::debug("[ZC-DIAG] handle={} skipped: decoded.avFrame=null",
                         task.handle);
    } else if (hwW == 0 || hwH == 0) {
        if (shouldLogZcFail(ZcFailReason::ZeroDims))
            spdlog::debug("[ZC-DIAG] handle={} skipped: zero dimensions",
                         task.handle);
    } else if ((hwW & 1) != 0 || (hwH & 1) != 0) {
        if (shouldLogZcFail(ZcFailReason::OddDims))
            spdlog::debug("[ZC-DIAG] handle={} skipped: odd dimensions W={} H={}",
                         task.handle, hwW, hwH);
    }

    gWorkerStep("convertDecodedToCacheGpu/zc-preflight");
    if (decoded.isHardware
        && (hwIsNv12 || hwIsP010)
        && decoded.avFrame != nullptr
        && hwW > 0 && hwH > 0
        && (hwW & 1) == 0 && (hwH & 1) == 0)   // 4:2:0 needs even dims
    {
        interop = ctx.cudaVulkanInterop();
        if (!interop) {
            if (shouldLogZcFail(ZcFailReason::NoInterop))
                spdlog::debug("[ZC-DIAG] handle={} skipped: ctx.cudaVulkanInterop=null",
                             task.handle);
        } else if (!interop->isAvailable()) {
            if (shouldLogZcFail(ZcFailReason::InteropUnavailable))
                spdlog::debug("[ZC-DIAG] handle={} skipped: interop->isAvailable=false",
                             task.handle);
        }
        if (interop && interop->isAvailable()) {
#ifdef ROUNDTABLE_HAS_FFMPEG
            // CUDA hwframes from NVDEC store Y at data[0], UV at data[1]
            // as CUdeviceptr values (raw cast to uint8_t* by ffmpeg).
            const void* yPtr  = static_cast<const void*>(decoded.avFrame->data[0]);
            const void* uvPtr = static_cast<const void*>(decoded.avFrame->data[1]);
            const int yPitch  = decoded.avFrame->linesize[0];
            const int uvPitch = decoded.avFrame->linesize[1];
            if (!yPtr || !uvPtr || yPitch <= 0 || uvPitch <= 0) {
                if (shouldLogZcFail(ZcFailReason::NullPlanes))
                    spdlog::debug("[ZC-DIAG] handle={} skipped: null plane ptrs/pitch "
                                 "(yPtr={} uvPtr={} yPitch={} uvPitch={})",
                                 task.handle, yPtr, uvPtr, yPitch, uvPitch);
            } else {
                auto alloc = interop->allocate(hwW, hwH, /*tenBit=*/hwIsP010);
                if (!alloc) {
                    if (shouldLogZcFail(ZcFailReason::AllocateFailed))
                        spdlog::debug("[ZC-DIAG] handle={} skipped: interop->allocate "
                                     "returned null (vkAllocateMemory exhaustion?)",
                                     task.handle);
                } else {
                    // Pick the matching copy routine based on hwframe bit depth.
                    const bool copyOk = hwIsP010
                        ? interop->copyP010FromCuda(*alloc,
                              yPtr, yPitch, uvPtr, uvPitch, hwW, hwH)
                        : interop->copyNv12FromCuda(*alloc,
                              yPtr, yPitch, uvPtr, uvPitch, hwW, hwH);
                    if (!copyOk) {
                        if (shouldLogZcFail(ZcFailReason::CopyFailed))
                            spdlog::debug("[ZC-DIAG] handle={} skipped: "
                                         "{} copy failed",
                                         task.handle,
                                         hwIsP010 ? "P010" : "NV12");
                        interop->free(std::move(alloc));
                    } else {
                        work.sharedAlloc = std::move(alloc);
                        work.interop     = interop;
                    }
                }
            }
#endif
        }
    }

    const bool zeroCopy = work.sharedAlloc != nullptr;
    if (zeroCopy) {
        // The planes the interop copied into the shared buffer: Y, then the
        // interleaved UV, both tightly packed.
        const auto buffer   = reinterpret_cast<VkBuffer>(work.sharedAlloc->vulkanBuffer);
        const auto rowBytes = static_cast<int>(hwW * (hwIsP010 ? 2 : 1));
        picture.layout = hwIsP010 ? Nv12Converter::Layout::P010 : Nv12Converter::Layout::Nv12;
        picture.width  = hwW;
        picture.height = hwH;
        picture.color  = color;
        picture.planes[0] = {nullptr, rowBytes, buffer, 0};
        picture.planes[1] = {nullptr, rowBytes, buffer,
                             static_cast<VkDeviceSize>(rowBytes) * hwH};
    } else if (decoded.isHardware) {
        // Hardware → CPU transfer (fallback when zero-copy did not fire).
        // Same step the CPU path takes (NVDEC surfaces aren't directly
        // accessible to Nv12Converter without the interop bridge above).
        gWorkerStep("convertDecodedToCacheGpu/hw-transfer");
        DecodedFrame cpuFrame;
        if (!state.decoder->transferHardwareFrame(decoded, cpuFrame))
            return nullptr;
        decoded = std::move(cpuFrame);
        if (!Nv12Converter::describe(decoded, color, picture)) return nullptr;
    } else {
#ifdef ROUNDTABLE_HAS_FFMPEG
        work.pictureHold = readInPlace(picture, decoded, *m_pictureMemory);
#endif
    }

    const int srcW = static_cast<int>(picture.width);
    const int srcH = static_cast<int>(picture.height);

    // Match the CPU conversion path so cached CPU/GPU frames never alternate
    // dimensions. Full is native; reduced tiers divide both source axes.
    const ResolutionTier decodeTier = task.exportFullRes
        ? ResolutionTier::Full : task.tier;
    const auto tierSize = resolutionTierDimensions(srcW, srcH, decodeTier);
    const int dstW = tierSize.width;
    const int dstH = tierSize.height;
    if (dstW > 16384 || dstH > 16384) return giveUp();

    // ── Acquire this worker's OWN Nv12Converter for these sizes.
    //    Per-worker instance — no lock,
    //    no inline wait, no cross-worker serialisation.  Multiple
    //    workers pipeline freely on the compute queue. ──────────────────
    gWorkerStep("convertDecodedToCacheGpu/ensure-converter");
    auto conv = wgs.ensureNv12Converter(
        static_cast<uint32_t>(srcW), static_cast<uint32_t>(srcH),
        static_cast<uint32_t>(dstW), static_cast<uint32_t>(dstH));
    if (!conv) return giveUp();
    work.converterHold = conv;   // its images live until the fence signals

    // ── Acquire a pooled destination texture (BGRA, concurrent sharing
    //    so compute writes + graphics reads need no queue-ownership
    //    transfer barrier).  See PrefetchTexturePool.h. ─────────────────
    const auto& qf = ctx.device().queueFamilies();
    const uint32_t computeFamily  = qf.compute.value_or(qf.graphics.value_or(0));
    const uint32_t graphicsFamily = qf.graphics.value_or(0);
    std::vector<uint32_t> concurrent;
    if (computeFamily != graphicsFamily) {
        concurrent.push_back(computeFamily);
        concurrent.push_back(graphicsFamily);
    }
    constexpr VkImageUsageFlags kDstUsage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
      | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;  // TRANSFER_SRC for lazy readback
    gWorkerStep("convertDecodedToCacheGpu/pooled-dst-texture");
    auto dstTex = makePooledTexture(*m_prefetchTexPool, ctx,
                                    static_cast<uint32_t>(dstW),
                                    static_cast<uint32_t>(dstH),
                                    VK_FORMAT_B8G8R8A8_UNORM,
                                    kDstUsage,
                                    std::move(concurrent));
    if (!dstTex) return giveUp();
    work.dstHold = dstTex;   // not back to the pool before the fence signals

    // ── Open per-worker command buffer.  beginSingleTime allocates + ────
    //    begins with ONE_TIME_SUBMIT flag set.  ─────────────────────────
    VkCommandBuffer cmd = wgs.cmdPool.beginSingleTime();
    if (cmd == VK_NULL_HANDLE) return giveUp();
    work.cmdBuf = cmd;

    gWorkerStep("convertDecodedToCacheGpu/record");
    if (!conv->record(cmd, picture, static_cast<uint32_t>(dstW),
                      static_cast<uint32_t>(dstH), Nv12Converter::Output::Bgra8))
        return giveUp();

    // ── Transition dstTex UNDEFINED → TRANSFER_DST_OPTIMAL.
    //    oldLayout=UNDEFINED discards the previous contents — correct
    //    for both freshly created textures and recycled ones (we're
    //    about to overwrite the entire image via vkCmdCopyImage). ───────
    gWorkerStep("convertDecodedToCacheGpu/image-copy");
    {
        VkImageMemoryBarrier b{};
        b.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask       = 0;
        b.dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image               = dstTex->image();
        b.subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &b);
    }

    // ── vkCmdCopyImage: Nv12Converter output (GENERAL) → dstTex
    //    (TRANSFER_DST_OPTIMAL).  Sizes match because Nv12Converter was
    //    sized for dstW×dstH and the converter renders at that size. ────
    {
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent         = {static_cast<uint32_t>(dstW),
                                 static_cast<uint32_t>(dstH), 1};
        vkCmdCopyImage(cmd,
            conv->outputTexture(Nv12Converter::Output::Bgra8).image(),
            VK_IMAGE_LAYOUT_GENERAL,
            dstTex->image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1, &region);
    }

    // ── Transition dstTex TRANSFER_DST_OPTIMAL → SHADER_READ_ONLY_OPTIMAL.
    //    dstStageMask must be valid on the COMPUTE queue family this cmd
    //    buffer belongs to — FRAGMENT_SHADER_BIT is graphics-only and
    //    fails VUID-vkCmdPipelineBarrier-dstStageMask-06462 on dedicated
    //    compute queues.  BOTTOM_OF_PIPE_BIT + dstAccessMask=0 says
    //    "complete the layout transition by the end of this submission;
    //    later queues handle their own memory visibility on first use."
    //    The sampling queue (compositor) issues its own implicit
    //    visibility when binding the descriptor.
    {
        VkImageMemoryBarrier b{};
        b.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask       = 0;
        b.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image               = dstTex->image();
        b.subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            0, 0, nullptr, 0, nullptr, 1, &b);
    }
    // Note: Texture::m_currentLayout is now out-of-sync with reality
    // (UNDEFINED instead of SHADER_READ_ONLY_OPTIMAL).  Acceptable
    // because the only consumers — compositor sampling via the saved
    // gpuImageView and GpuContext::readbackTexture (which hardcodes
    // SHADER_READ_ONLY_OPTIMAL as oldLayout) — do not use the tracker.

    gWorkerStep("convertDecodedToCacheGpu/end-cmd-buffer");
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) return giveUp();

    gWorkerStep("convertDecodedToCacheGpu/submit");

    // ── Per-call fence for deferred CPU-side cleanup of
    //    `work`. NOT used for compositor ordering: the
    //    compositor submits on the graphics queue and waits on the producer
    //    timeline semaphore instead. See WorkerGpuState::pending in
    //    MediaPoolPrefetchGpu.h.
    gWorkerStep("convertDecodedToCacheGpu/submit/create-fence");
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(ctx.vkDevice(), &fci, nullptr, &work.fence) != VK_SUCCESS) {
        work.fence = VK_NULL_HANDLE;
        return giveUp();
    }

    // ── Build VkTimelineSemaphoreSubmitInfo for both wait (ZC) and signal
    //    (cross-queue producer→compositor sync).  One struct carries
    //    both arrays; we always signal the prefetch timeline sem at the
    //    next monotonic value, and ALSO wait on the interop's timeline
    //    semaphore when this submission consumed CUDA writes (zero-copy
    //    path).  Both signal and wait counts must match the matching
    //    arrays in VkSubmitInfo, hence the parallel sub.signalSemaphores
    //    and sub.waitSemaphores arrays below.
    VkTimelineSemaphoreSubmitInfo tlInfo{};
    tlInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;

    gWorkerStep("convertDecodedToCacheGpu/submit/wait-semaphore");
    VkSemaphore           waitSem   = VK_NULL_HANDLE;
    // The first thing to read what CUDA wrote is a buffer-to-image copy.
    VkPipelineStageFlags  waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    uint64_t              waitValue = 0;
    if (zeroCopy) {
        waitSem   = reinterpret_cast<VkSemaphore>(interop->vkSemaphore());
        waitValue = interop->lastSignalValue();
        tlInfo.waitSemaphoreValueCount = 1;
        tlInfo.pWaitSemaphoreValues    = &waitValue;
    }

    // Signal the shared prefetch timeline semaphore at a monotonically
    // increasing value.
    // The compositor's submit on the graphics queue will wait on this
    // (sem, value) pair before sampling textures whose CachedFrame
    // carries this value — making the cross-queue memory-visibility
    // wait GPU-side, off the prefetch worker thread, replacing the
    // previous synchronous vkWaitForFences that cost ~5 ms / frame.
    gWorkerStep("convertDecodedToCacheGpu/submit/signal-semaphore");
    VkSemaphore  prefetchSignalSem   = VK_NULL_HANDLE;
    uint64_t     prefetchSignalValue = 0;
    // Held from value allocation through queue submit so signal values
    // reach the compute queue in strictly increasing order.
    std::unique_lock timelineSubmitLock(prefetchTimelineSubmitMutex());
    {
        const uint64_t semHandle = prefetchTimelineSem();
        if (semHandle != 0) {
            prefetchSignalSem   = reinterpret_cast<VkSemaphore>(semHandle);
            prefetchSignalValue = nextPrefetchTimelineValue();
            tlInfo.signalSemaphoreValueCount = 1;
            tlInfo.pSignalSemaphoreValues    = &prefetchSignalValue;
        }
    }

    GpuSubmission sub{};
    sub.cmd             = cmd;
    sub.queue           = GpuQueueKind::Compute;
    sub.completionFence = work.fence;
    sub.tag             = zeroCopy ? "prefetch-zerocopy"
                                   : "prefetch-decode-convert";

    // Attach pNext only when at least one timeline operation is present.
    // VkTimelineSemaphoreSubmitInfo with both counts at zero would still
    // be valid but it's cleaner to skip the chain in the trivial case.
    const bool needTimelineInfo =
        waitSem != VK_NULL_HANDLE || prefetchSignalSem != VK_NULL_HANDLE;
    if (needTimelineInfo) {
        sub.pNext = &tlInfo;
    }
    if (waitSem != VK_NULL_HANDLE) {
        sub.waitSemaphores     = &waitSem;
        sub.waitStages         = &waitStage;
        sub.waitSemaphoreCount = 1;
    }
    if (prefetchSignalSem != VK_NULL_HANDLE) {
        sub.signalSemaphores     = &prefetchSignalSem;
        sub.signalSemaphoreCount = 1;
    }

    gWorkerStep("convertDecodedToCacheGpu/submit/queue-submit");
    const VkResult sr = ctx.scheduler().submit(sub);
    timelineSubmitLock.unlock();
    if (sr != VK_SUCCESS) {
        spdlog::warn("convertDecodedToCacheGpu: submit failed vk={} handle={} frame={}",
                     static_cast<int>(sr), task.handle, frameNumber);
        return giveUp();
    }

    // ── Cross-queue visibility (UPGRADE_PLAN Path C optimisation) ───────
    //
    // No inline vkWaitForFences here.  The compositor's submit waits on
    // the prefetch timeline semaphore GPU-side (see CompositeEngine's
    // collectProducerWaits + slot.submit with timeline wait), so the
    // worker can immediately return the CachedFrame; its texture will
    // only be sampled after the GPU semaphore wait is satisfied.
    //
    // The entry gate disables this GPU path if the shared timeline semaphore
    // could not be created, so every returned GPU-resident frame has a valid
    // producer signal for the graphics-queue wait.

    // Deferred cleanup: the next pollAndCleanup after the fence has
    // signalled frees all this.
    gWorkerStep("convertDecodedToCacheGpu/submit/push-pending");
    wgs.pending.push_back(std::move(work));

    // Increment telemetry based on which path won.
    if (zeroCopy) {
        m_perf.zeroCopyDecoded.fetch_add(1, std::memory_order_relaxed);
    } else {
        m_perf.gpuResidentDecoded.fetch_add(1, std::memory_order_relaxed);
    }

    // ── Build the GPU-resident CachedFrame.  ────────────────────────────
    // Same deleter pattern as convertDecodedToCache: recycle the empty
    // (or filled-by-lazy-readback) pixel buffer into the pixel pool.
    auto pool = m_pixelPool;
    auto cached = std::shared_ptr<CachedFrame>(
        new CachedFrame, [pool](CachedFrame* f) {
            pool->recycle(std::move(f->pixels));
            delete f;
        });
    cached->mediaId         = task.handle;
    cached->frameNumber     = frameNumber;
    cached->width           = static_cast<uint32_t>(dstW);
    cached->height          = static_cast<uint32_t>(dstH);
    cached->tier            = task.tier;
    cached->stride          = static_cast<uint32_t>(dstW) * 4;
    cached->isKeyframe      = decoded.isKeyframe;
    cached->timestamp       = decoded.timestamp;
    cached->pinned          = (task.info.frameCount <= 1);
    cached->gpuReady        = true;
    cached->origin          = zeroCopy ? ConverterOrigin::GpuZeroCopy
                                       : ConverterOrigin::GpuShader;
    cached->gpuImageView    = reinterpret_cast<uint64_t>(dstTex->imageView());
    cached->gpuSampler      = reinterpret_cast<uint64_t>(dstTex->sampler());
    cached->gpuTextureOwner = dstTex;   // shared_ptr — co-owned with the cache
    // cached->pixels stays empty; lazyReadback materialises on demand.

    // Producer (sem, value) for the cross-queue visibility wait
    // performed by the compositor's submit.  Both fields are 0 when
    // the timeline semaphore could not be created (degraded mode).
    cached->producerTimelineSem   = reinterpret_cast<uint64_t>(prefetchSignalSem);
    cached->producerTimelineValue = prefetchSignalValue;

    // Lazy CPU readback for disk cache + export.  Captures the texture
    // shared_ptr by value so the readback can outlive the original
    // gpuTextureOwner if needed.  GpuContext::readbackTexture is
    // thread-safe.
    cached->lazyReadback = [texOwner = dstTex](std::vector<uint8_t>& outPixels) {
        return texOwner && GpuContext::get().readbackTexture(
            const_cast<Texture*>(texOwner.get()), outPixels);
    };

    return cached;
}

// ─────────────────────────────────────────────────────────────────────────
// MediaPool::convertDecodedToRgba16f — see header.
// ─────────────────────────────────────────────────────────────────────────
std::shared_ptr<CachedFrame> MediaPool::convertDecodedToRgba16f(
    PrefetchDecoderState& state, const PrefetchTask& task,
    DecodedFrame& decoded, WorkerGpuState* wgs)
{
    if (!wgs || !wgs->ready() || !GpuContext::get().isOperational()) return nullptr;
    if (decoded.isHardware) {
        DecodedFrame cpuFrame;
        if (!state.decoder->transferHardwareFrame(decoded, cpuFrame)) return nullptr;
        decoded = std::move(cpuFrame);
    }
    Nv12Converter::Picture picture;
    if (!Nv12Converter::describe(decoded, resolveColorConversion(task.info), picture))
        return nullptr;
#ifdef ROUNDTABLE_HAS_FFMPEG
    const auto pictureHold = readInPlace(picture, decoded, *m_pictureMemory);
#endif
    const auto converter = wgs->ensureNv12Converter(
        picture.width, picture.height, picture.width, picture.height);
    if (!converter) return nullptr;

    auto pool = m_pixelPool;
    auto frame = std::shared_ptr<CachedFrame>(new CachedFrame, [pool](CachedFrame* f) {
        pool->recycle(std::move(f->rgba16f));
        delete f;
    });
    frame->mediaId       = task.handle;
    frame->frameNumber   = task.frameNumber;
    frame->width         = picture.width;
    frame->height        = picture.height;
    frame->tier          = task.tier;
    frame->isKeyframe    = decoded.isKeyframe;
    frame->timestamp     = decoded.timestamp;
    frame->origin        = ConverterOrigin::GpuShader;
    frame->depth         = 16;
    frame->rgba16fStride = picture.width * 8;
    frame->rgba16f       = pool->acquire(
        static_cast<size_t>(frame->rgba16fStride) * frame->height);
    if (!converter->convertAndReadback(picture, picture.width, picture.height,
                                       Nv12Converter::Output::Rgba16f, frame->rgba16f))
        return nullptr;
    return frame;
}

// ─────────────────────────────────────────────────────────────────────────
// tryConvertDecodedToCacheGpu — see header.
// ─────────────────────────────────────────────────────────────────────────
std::shared_ptr<CachedFrame> tryConvertDecodedToCacheGpu(
    MediaPool&            pool,
    PrefetchDecoderState& state,
    const PrefetchTask&   task,
    DecodedFrame&         decoded,
    int64_t               frameNumber,
    WorkerGpuState*       wgs)
{
    if (!wgs || !wgs->ready())                          return nullptr;
    if (!GpuResidentDecode::enabled())  return nullptr;
    return pool.convertDecodedToCacheGpu(state, task, decoded, frameNumber, *wgs);
}

} // namespace rt
