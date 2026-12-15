/*
 * test_compositor.cpp — Tests for Step 10: GPU Compositor & Transitions
 *
 * Tests the Compositor and TransitionRenderer:
 *   1. Structural tests (no GPU): verify data structures, blend modes,
 *      transform helpers, push constants, and configuration.
 *   2. GPU tests (require Vulkan): full init → compose → readback → validate.
 *
 * All GPU tests use offscreen compute — no window/swapchain needed.
 */

#include <gtest/gtest.h>

#include <volk.h>
#include "Compositor.h"
#include "CompositeEngine.h"
#include "CompositeServiceLayerBuild.h"
#include "EffectProcessor.h"
#include "effects/LUT.h"
#include "GpuContext.h"
#include "GpuGenerationCache.h"
#include "SpineRendererCacheKey.h"
#include "GpuWorkSubmission.h"
#include "TemporalInterpolator.h"
#include "TransitionRenderer.h"
#include "vulkan/Instance.h"
#include "vulkan/Device.h"
#include "vulkan/Allocator.h"
#include "vulkan/CommandPool.h"
#include "timeline/AdjustmentClip.h"
#include "effects/Blur.h"
#include "effects/ColorCorrect.h"
#include "effects/ChromaKey.h"
#include "effects/ColorGrading.h"
#include "effects/Effect.h"
#include "effects/EffectStack.h"
#include "effects/EffectRegistry.h"
#include "Constants.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/epsilon.hpp>

#include <cstring>
#include <mutex>
#include <vector>
#include <cmath>
#include <algorithm>
#include <numeric>
#include <fstream>
#include <filesystem>
#include <cstdlib>
#include <cstdio>
#include <chrono>
#include <iterator>
#include <string>

// ─── Vulkan context for GPU tests ───────────────────────────────────────────

struct TestVulkanContext
{
    rt::Instance    instance;
    rt::Device      device;
    rt::Allocator   allocator;
    rt::CommandPool cmdPool;
    std::mutex      graphicsQueueMutex;
    std::mutex      computeQueueMutex;
    std::mutex      transferQueueMutex;
    bool            valid{false};

    bool init()
    {
        if (volkInitialize() != VK_SUCCESS)
            return false;

        rt::InstanceConfig cfg;
        cfg.appName = "test_compositor";
        cfg.enableValidation = false;
        if (!instance.create(cfg))
            return false;

        volkLoadInstance(instance.handle());

        if (!device.create(instance))
            return false;

        volkLoadDevice(device.handle());

        if (!allocator.create(instance, device))
            return false;

        if (!cmdPool.create(device.handle(),
                            device.queueFamilies().graphics.value()))
            return false;

        // CommandPool::endSingleTime routes submissions through the global
        // scheduler. Bind this fixture's device/queues so synchronous GPU
        // tests do not hang at their first submit.
        if (!rt::GpuContext::get().scheduler().init(
                device.handle(),
                device.graphicsQueue(), &graphicsQueueMutex,
                device.computeQueue(), &computeQueueMutex,
                device.transferQueue(), &transferQueueMutex))
            return false;

        valid = true;
        return true;
    }

    void shutdown()
    {
        if (!valid) return;
        cmdPool.destroy();
        rt::GpuContext::get().scheduler().shutdown();
        allocator.destroy();
        device.destroy();
        instance.destroy();
        valid = false;
    }
};

static TestVulkanContext* g_vk = nullptr;

TEST(CompositeEnginePolicyTest, SequentialModeIsExplicit)
{
    CompositeEngine engine;
    EXPECT_FALSE(engine.sequentialRenderMode());
    engine.setSequentialRenderMode(true);
    EXPECT_TRUE(engine.sequentialRenderMode());
}

TEST(GpuGenerationCacheTest, BoundsResidentSetAndDefersLeasedDestruction)
{
    rt::GpuGenerationCache<int> cache({2, 100});
    auto first = std::make_shared<int>(1);
    std::weak_ptr<int> firstWeak = first;

    EXPECT_TRUE(cache.insert(1, first, 40).empty());
    EXPECT_TRUE(cache.insert(2, std::make_shared<int>(2), 40).empty());
    auto retired = cache.insert(3, std::make_shared<int>(3), 40);

    ASSERT_EQ(retired.size(), 1u);
    EXPECT_EQ(cache.size(), 2u);
    EXPECT_EQ(cache.estimatedBytes(), 80u);
    EXPECT_EQ(*retired.front(), 1);
    retired.clear();
    EXPECT_FALSE(firstWeak.expired());
    first.reset();
    EXPECT_TRUE(firstWeak.expired());
}

TEST(GpuGenerationCacheTest, ByteBudgetEvictsBeforeEntryLimit)
{
    rt::GpuGenerationCache<int> cache({8, 100});
    EXPECT_TRUE(cache.insert(1, std::make_shared<int>(1), 60).empty());
    auto retired = cache.insert(2, std::make_shared<int>(2), 60);
    ASSERT_EQ(retired.size(), 1u);
    EXPECT_EQ(cache.size(), 1u);
    EXPECT_EQ(cache.estimatedBytes(), 60u);

    retired = cache.insert(3, std::make_shared<int>(3), 140);
    EXPECT_EQ(cache.size(), 1u);
    EXPECT_EQ(cache.estimatedBytes(), 140u);
}

TEST(GpuGenerationCacheTest, CacheHitRefreshesLruOrder)
{
    rt::GpuGenerationCache<int> cache({2, 1000});
    EXPECT_TRUE(cache.insert(1, std::make_shared<int>(1), 10).empty());
    EXPECT_TRUE(cache.insert(2, std::make_shared<int>(2), 10).empty());
    ASSERT_NE(cache.find(1), nullptr); // key 2 is now least-recently used

    auto retired = cache.insert(3, std::make_shared<int>(3), 10);
    ASSERT_EQ(retired.size(), 1u);
    EXPECT_EQ(*retired.front(), 2);
    EXPECT_NE(cache.find(1), nullptr);
    EXPECT_NE(cache.find(3), nullptr);
}

TEST(GpuGenerationCacheTest, CompositeSpineIdentityUsesFullKeyEquality)
{
    using Cache = rt::GpuGenerationCache<
        int, rt::SpineRendererCacheKey, rt::SpineRendererCacheKeyHash>;
    Cache cache({6, 1000});
    const rt::SpineRendererCacheKey alice1080{1920, 1080, "Alice|Default|0"};
    const rt::SpineRendererCacheKey bob1080{1920, 1080, "Bob|Default|0"};
    const rt::SpineRendererCacheKey alice720{1280, 720, "Alice|Default|0"};

    EXPECT_TRUE(cache.insert(alice1080, std::make_shared<int>(1), 10).empty());
    EXPECT_TRUE(cache.insert(bob1080, std::make_shared<int>(2), 10).empty());
    EXPECT_TRUE(cache.insert(alice720, std::make_shared<int>(3), 10).empty());

    ASSERT_NE(cache.find(alice1080), nullptr);
    ASSERT_NE(cache.find(bob1080), nullptr);
    ASSERT_NE(cache.find(alice720), nullptr);
    EXPECT_EQ(*cache.find(alice1080), 1);
    EXPECT_EQ(*cache.find(bob1080), 2);
    EXPECT_EQ(*cache.find(alice720), 3);
}

// ═════════════════════════════════════════════════════════════════════════════
//  TEST FIXTURE
// ═════════════════════════════════════════════════════════════════════════════

class CompositorTest : public ::testing::Test {
protected:
    static void SetUpTestSuite()
    {
        static TestVulkanContext ctx;
        if (ctx.init()) {
            g_vk = &ctx;
        }
    }

    static void TearDownTestSuite()
    {
        if (g_vk) {
            g_vk->shutdown();
            g_vk = nullptr;
        }
    }

    bool hasGPU() const { return g_vk != nullptr && g_vk->valid; }
};

TEST(CompositeEnginePolicyTest, ProducerWaitsKeepEveryTimelineAndHighestEndpoint)
{
    rt::GpuWorkSubmission::TimelineWaits waits;
    const auto a = reinterpret_cast<VkSemaphore>(uintptr_t{1});
    const auto b = reinterpret_cast<VkSemaphore>(uintptr_t{2});
    waits.add(VK_NULL_HANDLE, 7);
    waits.add(a, 0);
    EXPECT_EQ(waits.size(), 0u);
    waits.add(a, 4);
    waits.add(b, 19);
    waits.add(a, 21);
    waits.add(b, 3);
    ASSERT_EQ(waits.size(), 2u);
    EXPECT_EQ(waits.value(0), 21u);
    EXPECT_EQ(waits.value(1), 19u);
}

TEST(CompositeEnginePolicyTest, TemporalArenaAccountsForPaddingAndStorageLimits)
{
    using T = rt::TemporalInterpolator;
    constexpr uint64_t bytes = (29ull * 1920 * 1088 + 64) * 4;
    EXPECT_EQ(T::checkedArenaBytes(1920, 1080, bytes, bytes), bytes);
    EXPECT_EQ(T::checkedArenaBytes(1920, 1080, 128ull << 20, bytes), 0u);
    EXPECT_EQ(T::checkedArenaBytes(1920, 1080, bytes, bytes - 1), 0u);
    EXPECT_EQ(T::checkedArenaBytes(1, 1, bytes, bytes), (29ull * 64 * 64 + 64) * 4);
    EXPECT_EQ(T::checkedArenaBytes(0, 8, bytes, bytes), 0u);
    EXPECT_EQ(T::checkedArenaBytes(UINT32_MAX, UINT32_MAX, UINT64_MAX, UINT64_MAX), 0u);
}

TEST_F(CompositorTest, GPU_SubmissionSlotRetainsLeaseThroughFenceBoundary)
{
    if (!hasGPU()) GTEST_SKIP() << "Vulkan not available";

    std::weak_ptr<int> leaseWeak;
    {
        rt::GpuWorkSubmission submission;
        ASSERT_TRUE(submission.init(g_vk->device.handle(),
                                    g_vk->cmdPool.handle()));
        ASSERT_TRUE(submission.beginRecording());
        auto lease = std::make_shared<int>(42);
        leaseWeak = lease;
        submission.retainForCurrentSlot(lease);
        lease.reset();
        EXPECT_FALSE(leaseWeak.expired());
        ASSERT_TRUE(submission.endRecording());
        ASSERT_TRUE(submission.submit(g_vk->device.graphicsQueue()));
        ASSERT_TRUE(submission.waitForAll(5'000'000'000ull));
        EXPECT_FALSE(leaseWeak.expired());
    }
    EXPECT_TRUE(leaseWeak.expired());
}

// ═════════════════════════════════════════════════════════════════════════════
//  STRUCTURAL TESTS (no GPU required)
// ═════════════════════════════════════════════════════════════════════════════

// ── BlendMode enum ──────────────────────────────────────────────────────────

TEST_F(CompositorTest, BlendModeValues)
{
    // Must match composite.comp shader constants
    EXPECT_EQ(static_cast<int>(rt::BlendMode::Normal),   0);
    EXPECT_EQ(static_cast<int>(rt::BlendMode::Multiply), 1);
    EXPECT_EQ(static_cast<int>(rt::BlendMode::Screen),   2);
    EXPECT_EQ(static_cast<int>(rt::BlendMode::Add),      3);
}

// ── TransitionType enum ─────────────────────────────────────────────────────

TEST_F(CompositorTest, TransitionTypeValues)
{
    EXPECT_EQ(static_cast<int>(rt::GpuTransitionType::Dissolve),  0);
    EXPECT_EQ(static_cast<int>(rt::GpuTransitionType::FadeBlack), 1);
    EXPECT_EQ(static_cast<int>(rt::GpuTransitionType::WipeLeft),  2);
    EXPECT_EQ(static_cast<int>(rt::GpuTransitionType::WipeRight), 3);
    EXPECT_EQ(static_cast<int>(rt::GpuTransitionType::WipeUp),    4);
    EXPECT_EQ(static_cast<int>(rt::GpuTransitionType::WipeDown),  5);
}

// ── Constants ───────────────────────────────────────────────────────────────

TEST_F(CompositorTest, MaxLayersConstant)
{
    EXPECT_EQ(rt::kMaxCompositorLayers, 32u);
}

TEST_F(CompositorTest, WorkgroupSizeConstant)
{
    EXPECT_EQ(rt::kCompositeWorkgroupSize, 16u);
}

// ── LayerParamsGPU layout ───────────────────────────────────────────────────

TEST_F(CompositorTest, LayerParamsGPU_Alignment)
{
    // Must be 16-byte aligned for std430
    EXPECT_EQ(alignof(rt::LayerParamsGPU), 16u);
}

TEST_F(CompositorTest, LayerParamsGPU_DefaultValues)
{
    rt::LayerParamsGPU params{};
    EXPECT_EQ(params.layerCount, 0);

    for (uint32_t i = 0; i < rt::kMaxCompositorLayers; ++i)
    {
        EXPECT_FLOAT_EQ(params.opacity[i], 0.0f);
        EXPECT_EQ(params.motionSampleCount[i], 0);
        EXPECT_EQ(params.blendMode[i], 0);
        EXPECT_EQ(params.enabled[i], 0);
    }
}

// ── CompositorLayer defaults ────────────────────────────────────────────────

TEST_F(CompositorTest, CompositorLayer_Defaults)
{
    rt::CompositorLayer layer;
    EXPECT_FLOAT_EQ(layer.opacity, 1.0f);
    EXPECT_EQ(layer.blendMode, rt::BlendMode::Normal);
    EXPECT_TRUE(layer.enabled);
    EXPECT_EQ(layer.transform, glm::mat4(1.0f));
    EXPECT_EQ(layer.motionTransformStart, glm::mat4(1.0f));
    EXPECT_EQ(layer.motionTransformEnd, glm::mat4(1.0f));
    EXPECT_EQ(layer.motionSampleCount, 1);
}

// ── CompositorConfig defaults ───────────────────────────────────────────────

TEST_F(CompositorTest, CompositorConfig_Defaults)
{
    rt::CompositorConfig cfg;
    EXPECT_EQ(cfg.outputWidth, 1920u);
    EXPECT_EQ(cfg.outputHeight, 1080u);
    EXPECT_EQ(cfg.outputFormat, VK_FORMAT_R8G8B8A8_UNORM);
}

// ── TransitionConfig defaults ───────────────────────────────────────────────

TEST_F(CompositorTest, TransitionConfig_Defaults)
{
    rt::TransitionConfig cfg;
    EXPECT_EQ(cfg.outputWidth, 1920u);
    EXPECT_EQ(cfg.outputHeight, 1080u);
    EXPECT_EQ(cfg.outputFormat, VK_FORMAT_R8G8B8A8_UNORM);
    EXPECT_FLOAT_EQ(cfg.wipeSoftness, 0.02f);
}

// ── Push constants size ─────────────────────────────────────────────────────

TEST_F(CompositorTest, TransitionPushConstants_Size)
{
    // Must be 32 bytes (matching shader layout)
    EXPECT_EQ(sizeof(rt::TransitionPushConstants), 32u);
}

TEST_F(CompositorTest, CompositePushConstants_Size)
{
    // Includes the internal-RGBA/final-BGRA output switch and shader padding.
    EXPECT_EQ(sizeof(rt::CompositePushConstants), 32u);
}

TEST_F(CompositorTest, IntermediateOutputEncodingCanBeSelected)
{
    rt::Compositor compositor;
    EXPECT_TRUE(compositor.outputSwizzleRB());
    EXPECT_FALSE(compositor.preserveAlpha());

    compositor.setOutputSwizzleRB(false);
    compositor.setPreserveAlpha(true);
    EXPECT_FALSE(compositor.outputSwizzleRB());
    EXPECT_TRUE(compositor.preserveAlpha());
}

TEST_F(CompositorTest, AdjustmentStackIsScheduledOnceAtBoundary)
{
    std::vector<rt::LayerInfo> layers(2); // two ordinary layers below it
    layers[0].clipId = 10;
    layers[1].clipId = 20;

    rt::AdjustmentClip adjustment;
    adjustment.effects().addEffect(std::make_unique<rt::ColorCorrect>());
    adjustment.effects().addEffect(std::make_unique<rt::Blur>());

    rt::appendAdjustmentLayerBoundary(layers, adjustment, 0);

    ASSERT_EQ(layers.size(), 3u);
    EXPECT_TRUE(layers[2].isAdjustmentLayer);
    EXPECT_EQ(layers[2].effects.size(), 2u);
    EXPECT_FLOAT_EQ(layers[2].opacity, 1.0f);
    EXPECT_TRUE(layers[0].effects.empty());
    EXPECT_TRUE(layers[1].effects.empty());
}

TEST_F(CompositorTest, AdjustmentCrossDissolveEvaluatesEffectStrength)
{
    rt::AdjustmentClip adjustment;
    adjustment.opacity().setDefaultValue(0.8f);

    rt::Transition fadeIn;
    fadeIn.type = rt::TransitionType::CrossDissolve;
    fadeIn.duration = 100;
    fadeIn.editPointTick = 1000;
    fadeIn.leftClipId = 0;
    fadeIn.rightClipId = adjustment.id();

    const std::vector<rt::Transition> incoming{fadeIn};
    EXPECT_FLOAT_EQ(rt::adjustmentLayerStrengthAtTick(
                        adjustment, 0, 1000, incoming),
                    0.0f);
    EXPECT_NEAR(rt::adjustmentLayerStrengthAtTick(
                    adjustment, 50, 1050, incoming),
                0.4f, 0.0001f);
    EXPECT_NEAR(rt::adjustmentLayerStrengthAtTick(
                    adjustment, 100, 1100, incoming),
                0.8f, 0.0001f);

    rt::Transition fadeOut;
    fadeOut.type = rt::TransitionType::CrossDissolve;
    fadeOut.duration = 100;
    fadeOut.editPointTick = 2000;
    fadeOut.leftClipId = adjustment.id();
    fadeOut.rightClipId = 0;

    const std::vector<rt::Transition> outgoing{fadeOut};
    EXPECT_NEAR(rt::adjustmentLayerStrengthAtTick(
                    adjustment, 900, 1900, outgoing),
                0.8f, 0.0001f);
    EXPECT_NEAR(rt::adjustmentLayerStrengthAtTick(
                    adjustment, 950, 1950, outgoing),
                0.4f, 0.0001f);
    EXPECT_FLOAT_EQ(rt::adjustmentLayerStrengthAtTick(
                        adjustment, 1000, 2000, outgoing),
                    0.0f);
}

// ── CompositorStats defaults ────────────────────────────────────────────────

TEST_F(CompositorTest, CompositorStats_Defaults)
{
    rt::CompositorStats stats;
    EXPECT_EQ(stats.layerCount, 0u);
    EXPECT_EQ(stats.enabledLayers, 0u);
    EXPECT_FLOAT_EQ(stats.gpuTimeMs, 0.0f);
    EXPECT_EQ(stats.outputWidth, 0u);
    EXPECT_EQ(stats.outputHeight, 0u);
}

// ── TransitionStats defaults ────────────────────────────────────────────────

TEST_F(CompositorTest, TransitionStats_Defaults)
{
    rt::TransitionStats stats;
    EXPECT_EQ(stats.type, rt::GpuTransitionType::Dissolve);
    EXPECT_FLOAT_EQ(stats.progress, 0.0f);
    EXPECT_FLOAT_EQ(stats.gpuTimeMs, 0.0f);
}

// ── Default construction ────────────────────────────────────────────────────

TEST_F(CompositorTest, Compositor_DefaultConstruction)
{
    rt::Compositor compositor;
    EXPECT_FALSE(compositor.isInitialized());
    EXPECT_EQ(compositor.layerCount(), 0u);
}

TEST_F(CompositorTest, TransitionRenderer_DefaultConstruction)
{
    rt::TransitionRenderer transition;
    EXPECT_FALSE(transition.isInitialized());
}

// ── Transform helpers ───────────────────────────────────────────────────────

TEST_F(CompositorTest, IdentityTransform)
{
    auto m = rt::Compositor::identityTransform();
    EXPECT_EQ(m, glm::mat4(1.0f));
}

TEST_F(CompositorTest, BuildLayerTransform_Identity)
{
    // Full-screen layer at origin with scale 1
    auto m = rt::Compositor::buildLayerTransform(0.0f, 0.0f, 1.0f, 1.0f);

    // Apply to origin UV — should map to (0,0)
    glm::vec4 origin = m * glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    EXPECT_NEAR(origin.x / origin.w, 0.0f, 1e-5f);
    EXPECT_NEAR(origin.y / origin.w, 0.0f, 1e-5f);

    // Apply to (1,1) — should map to (1,1)
    glm::vec4 corner = m * glm::vec4(1.0f, 1.0f, 0.0f, 1.0f);
    EXPECT_NEAR(corner.x / corner.w, 1.0f, 1e-5f);
    EXPECT_NEAR(corner.y / corner.w, 1.0f, 1e-5f);
}

TEST_F(CompositorTest, BuildLayerTransform_HalfSize)
{
    // Layer covers half the screen at origin
    auto m = rt::Compositor::buildLayerTransform(0.0f, 0.0f, 0.5f, 0.5f);

    // The transform maps output UV to layer UV.
    // A 0.5-scale layer at (0,0) means: output UV (0,0) → layer UV (0,0)
    // And output UV (0.5, 0.5) → layer UV (1,1) (edge of layer)
    glm::vec4 edge = m * glm::vec4(0.5f, 0.5f, 0.0f, 1.0f);
    EXPECT_NEAR(edge.x / edge.w, 1.0f, 1e-5f);
    EXPECT_NEAR(edge.y / edge.w, 1.0f, 1e-5f);
}

TEST_F(CompositorTest, BuildLayerTransform_Offset)
{
    // Layer at (0.25, 0.25) with scale 0.5
    auto m = rt::Compositor::buildLayerTransform(0.25f, 0.25f, 0.5f, 0.5f);

    // Output UV (0.25, 0.25) should map to layer UV (0, 0)
    glm::vec4 start = m * glm::vec4(0.25f, 0.25f, 0.0f, 1.0f);
    EXPECT_NEAR(start.x / start.w, 0.0f, 1e-5f);
    EXPECT_NEAR(start.y / start.w, 0.0f, 1e-5f);

    // Output UV (0.75, 0.75) should map to layer UV (1, 1)
    glm::vec4 end = m * glm::vec4(0.75f, 0.75f, 0.0f, 1.0f);
    EXPECT_NEAR(end.x / end.w, 1.0f, 1e-5f);
    EXPECT_NEAR(end.y / end.w, 1.0f, 1e-5f);
}

// ═════════════════════════════════════════════════════════════════════════════
//  GPU TESTS (require Vulkan device)
// ═════════════════════════════════════════════════════════════════════════════

// ── Helper: create a solid-color texture ────────────────────────────────────

static rt::Texture createSolidTexture(uint32_t width, uint32_t height,
                                       uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    rt::Texture tex;
    std::vector<uint8_t> pixels(width * height * 4);
    for (size_t i = 0; i < width * height; ++i)
    {
        pixels[i * 4 + 0] = r;
        pixels[i * 4 + 1] = g;
        pixels[i * 4 + 2] = b;
        pixels[i * 4 + 3] = a;
    }

    rt::TextureConfig cfg;
    cfg.width  = width;
    cfg.height = height;
    cfg.format = VK_FORMAT_R8G8B8A8_UNORM;
    cfg.usage  = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    tex.createFromData(g_vk->allocator.handle(), g_vk->device.handle(),
                       cfg, pixels.data(), pixels.size(),
                       g_vk->cmdPool, g_vk->device.graphicsQueue());
    return tex;
}

static rt::Texture createLeftHalfMaskTexture(uint32_t width, uint32_t height)
{
    rt::Texture tex;
    std::vector<uint8_t> pixels(width * height * 4);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t value = x < width / 2 ? 255 : 0;
            const size_t i = (static_cast<size_t>(y) * width + x) * 4;
            pixels[i + 0] = value;
            pixels[i + 1] = value;
            pixels[i + 2] = value;
            pixels[i + 3] = value;
        }
    }

    rt::TextureConfig cfg;
    cfg.width = width;
    cfg.height = height;
    cfg.format = VK_FORMAT_R8G8B8A8_UNORM;
    cfg.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    tex.createFromData(g_vk->allocator.handle(), g_vk->device.handle(),
                       cfg, pixels.data(), pixels.size(),
                       g_vk->cmdPool, g_vk->device.graphicsQueue());
    return tex;
}

static rt::Texture createRgbaTexture(uint32_t width, uint32_t height,
                                     const std::vector<uint8_t>& pixels)
{
    rt::Texture tex;
    if (pixels.size() != static_cast<size_t>(width) * height * 4)
        return tex;

    rt::TextureConfig cfg;
    cfg.width = width;
    cfg.height = height;
    cfg.format = VK_FORMAT_R8G8B8A8_UNORM;
    cfg.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    tex.createFromData(g_vk->allocator.handle(), g_vk->device.handle(),
                       cfg, pixels.data(), pixels.size(),
                       g_vk->cmdPool, g_vk->device.graphicsQueue());
    return tex;
}

static std::vector<uint8_t> legacyCircularGaussianBlur(
    const std::vector<uint8_t>& source, uint32_t width, uint32_t height,
    float radius)
{
    std::vector<uint8_t> output(source.size(), 0);
    const int iRadius = static_cast<int>(std::min(radius, 50.0f));
    const float sigma = std::max(radius / 3.0f, 0.5f);
    const float sigmaSquared2 = 2.0f * sigma * sigma;

    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            float sums[4]{};
            float weightSum = 0.0f;
            for (int dy = -iRadius; dy <= iRadius; ++dy) {
                for (int dx = -iRadius; dx <= iRadius; ++dx) {
                    const float dist2 = static_cast<float>(dx * dx + dy * dy);
                    if (dist2 > radius * radius) continue;
                    const float weight = std::exp(-dist2 / sigmaSquared2);
                    const uint32_t sx = static_cast<uint32_t>(std::clamp(
                        static_cast<int>(x) + dx, 0,
                        static_cast<int>(width) - 1));
                    const uint32_t sy = static_cast<uint32_t>(std::clamp(
                        static_cast<int>(y) + dy, 0,
                        static_cast<int>(height) - 1));
                    const size_t sourceIndex =
                        (static_cast<size_t>(sy) * width + sx) * 4;
                    for (int channel = 0; channel < 4; ++channel)
                        sums[channel] += source[sourceIndex + channel] * weight;
                    weightSum += weight;
                }
            }
            const size_t outputIndex =
                (static_cast<size_t>(y) * width + x) * 4;
            for (int channel = 0; channel < 4; ++channel) {
                output[outputIndex + channel] = static_cast<uint8_t>(
                    std::clamp(std::lround(sums[channel] / weightSum),
                               0l, 255l));
            }
        }
    }
    return output;
}

static bool renderTemporalPixels(rt::TemporalInterpolator& interpolator,
                                 rt::Compositor& compositor,
                                 const rt::Texture& sourceA,
                                 const rt::Texture& sourceB,
                                 uint32_t width, uint32_t height,
                                 float phase, int32_t mode,
                                 uint32_t layerIndex,
                                 std::vector<uint8_t>& pixels,
                                 uint64_t maxNetworkPixels =
                                     rt::TemporalInterpolator::kMaxNetworkPixels)
{
    rt::Texture output;
    rt::TextureConfig outputCfg;
    outputCfg.width = width;
    outputCfg.height = height;
    outputCfg.format = VK_FORMAT_R8G8B8A8_UNORM;
    outputCfg.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!output.create(g_vk->allocator.handle(), g_vk->device.handle(),
                       outputCfg)) {
        return false;
    }

    VkCommandBuffer cmd = g_vk->cmdPool.beginSingleTime();
    if (cmd == VK_NULL_HANDLE) return false;
    output.transitionLayout(cmd, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_GENERAL);
    const bool recorded = interpolator.render(
        cmd, output.imageView(), sourceA.descriptorInfo(),
        sourceB.descriptorInfo(), width, height, phase, mode,
        false, false, 0, layerIndex, maxNetworkPixels);
    output.transitionLayout(cmd, VK_IMAGE_LAYOUT_GENERAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g_vk->cmdPool.endSingleTime(cmd, g_vk->device.graphicsQueue());
    if (!recorded) return false;

    std::vector<rt::CompositorLayer> layers(1);
    layers[0].textureInfo = output.descriptorInfo();
    layers[0].transform = rt::Compositor::identityTransform();
    compositor.setLayers(layers);
    const bool composited = compositor.compositeSync();
    const bool readBack = composited && compositor.readbackOutput(pixels);
    output.destroy();
    return readBack;
}

// ── Compositor init/shutdown ────────────────────────────────────────────────

TEST_F(CompositorTest, GPU_Compositor_InitShutdown)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 64;
    cfg.outputHeight = 64;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));
    EXPECT_TRUE(compositor.isInitialized());
    EXPECT_EQ(compositor.outputWidth(), 64u);
    EXPECT_EQ(compositor.outputHeight(), 64u);

    compositor.shutdown();
    EXPECT_FALSE(compositor.isInitialized());
}

TEST_F(CompositorTest, GPU_Compositor_DoubleInit)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 32;
    cfg.outputHeight = 32;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    // Second init should succeed (returns true, already initialized)
    EXPECT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    compositor.shutdown();
}

// ── Compositor: empty composite ─────────────────────────────────────────────

TEST_F(CompositorTest, GPU_Compositor_EmptyComposite)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));
    // This test validates native compositing semantics, not the production
    // display contract (BGRA with alpha flattened over black).
    compositor.setOutputSwizzleRB(false);
    compositor.setPreserveAlpha(true);

    // Composite with no layers
    ASSERT_TRUE(compositor.compositeSync());

    // Read back — should be transparent black
    std::vector<uint8_t> pixels;
    ASSERT_TRUE(compositor.readbackOutput(pixels));
    EXPECT_EQ(pixels.size(), 16u * 16u * 4u);

    // All pixels should be (0,0,0,0)
    bool allBlack = true;
    for (size_t i = 0; i < pixels.size(); ++i)
    {
        if (pixels[i] != 0) { allBlack = false; break; }
    }
    EXPECT_TRUE(allBlack) << "Empty composite should produce transparent black";

    compositor.shutdown();
}

TEST_F(CompositorTest, GPU_Compositor_RepeatedReadback)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto tex = createSolidTexture(16, 16, 255, 0, 0, 255);

    std::vector<rt::CompositorLayer> layers(1);
    layers[0].textureInfo = tex.descriptorInfo();
    layers[0].transform   = rt::Compositor::identityTransform();
    layers[0].opacity     = 1.0f;
    layers[0].blendMode   = rt::BlendMode::Normal;
    layers[0].enabled     = true;

    compositor.setLayers(layers);
    ASSERT_TRUE(compositor.compositeSync());

    std::vector<uint8_t> firstReadback;
    std::vector<uint8_t> secondReadback;
    ASSERT_TRUE(compositor.readbackOutput(firstReadback));
    const auto slot = compositor.outputSlot();
    const auto previous = compositor.readbackGeneration(slot);
    ASSERT_TRUE(compositor.readbackOutput(secondReadback));
    std::vector<uint8_t> stale;
    EXPECT_FALSE(compositor.mapAndCopyReadbackSlot(slot, stale, previous));
    EXPECT_TRUE(stale.empty());

    EXPECT_EQ(firstReadback.size(), 16u * 16u * 4u);
    EXPECT_EQ(secondReadback.size(), firstReadback.size());
    EXPECT_EQ(secondReadback, firstReadback);

    tex.destroy();
    compositor.shutdown();
}

// ── Compositor: single solid layer ──────────────────────────────────────────

TEST_F(CompositorTest, GPU_Compositor_SingleSolidLayer)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));
    compositor.setOutputSwizzleRB(false);
    compositor.setPreserveAlpha(true);

    // Create a solid red texture
    auto redTex = createSolidTexture(16, 16, 255, 0, 0, 255);

    // Set one layer
    std::vector<rt::CompositorLayer> layers(1);
    layers[0].textureInfo = redTex.descriptorInfo();
    layers[0].transform   = rt::Compositor::identityTransform();
    layers[0].opacity     = 1.0f;
    layers[0].blendMode   = rt::BlendMode::Normal;
    layers[0].enabled     = true;

    compositor.setLayers(layers);
    EXPECT_EQ(compositor.layerCount(), 1u);

    ASSERT_TRUE(compositor.compositeSync());

    // Read back
    std::vector<uint8_t> pixels;
    ASSERT_TRUE(compositor.readbackOutput(pixels));

    // Check center pixel is red
    size_t centerIdx = (8 * 16 + 8) * 4;
    EXPECT_GE(pixels[centerIdx + 0], 250u);  // R
    EXPECT_LE(pixels[centerIdx + 1], 5u);    // G
    EXPECT_LE(pixels[centerIdx + 2], 5u);    // B
    EXPECT_GE(pixels[centerIdx + 3], 250u);  // A

    redTex.destroy();
    compositor.shutdown();
}

// ── Compositor: clip-local mask follows transform ──────────────────────────

TEST_F(CompositorTest, GPU_Compositor_TransformMotionBlurCreatesTemporalTrail)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    constexpr uint32_t kWidth = 32;
    constexpr uint32_t kHeight = 16;
    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth = kWidth;
    cfg.outputHeight = kHeight;
    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    // Four-pixel opaque white stripe on transparent black.
    std::vector<uint8_t> source(kWidth * kHeight * 4, 0);
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 14; x <= 17; ++x) {
            const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
            source[i + 0] = 255;
            source[i + 1] = 255;
            source[i + 2] = 255;
            source[i + 3] = 255;
        }
    }
    auto stripe = createRgbaTexture(kWidth, kHeight, source);

    std::vector<rt::CompositorLayer> layers(1);
    layers[0].textureInfo = stripe.descriptorInfo();
    layers[0].transform = rt::Compositor::identityTransform();

    compositor.setLayers(layers);
    ASSERT_TRUE(compositor.compositeSync());
    std::vector<uint8_t> sharp;
    ASSERT_TRUE(compositor.readbackOutput(sharp));

    layers[0].motionTransformStart = rt::Compositor::buildLayerTransform(
        -0.25f, 0.0f, 1.0f, 1.0f);
    layers[0].motionTransformEnd = rt::Compositor::buildLayerTransform(
         0.25f, 0.0f, 1.0f, 1.0f);
    layers[0].motionSampleCount = 8;
    compositor.setLayers(layers);
    ASSERT_TRUE(compositor.compositeSync());
    std::vector<uint8_t> blurred;
    ASSERT_TRUE(compositor.readbackOutput(blurred));

    const auto valueAt = [](const std::vector<uint8_t>& pixels, uint32_t x) {
        const size_t i = (static_cast<size_t>(8) * kWidth + x) * 4;
        return std::max({pixels[i], pixels[i + 1], pixels[i + 2]});
    };
    EXPECT_LE(valueAt(sharp, 9), 5u);
    EXPECT_GE(valueAt(sharp, 15), 250u);
    EXPECT_GT(valueAt(blurred, 9), 20u);
    EXPECT_LT(valueAt(blurred, 9), 120u);
    EXPECT_GT(valueAt(blurred, 23), 20u);
    EXPECT_LT(valueAt(blurred, 23), 120u);
    EXPECT_LT(valueAt(blurred, 15), 150u);

    int litColumns = 0;
    for (uint32_t x = 0; x < kWidth; ++x)
        if (valueAt(blurred, x) > 10u) ++litColumns;
    EXPECT_GE(litColumns, 14);

    stripe.destroy();
    compositor.shutdown();
}

TEST_F(CompositorTest, GPU_UltraKeyFlatGreenKeepsSubjectOpaqueAndSuppressesEdgeSpill)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";
    constexpr uint32_t width = 128, height = 32;
    std::vector<uint8_t> pixels(width * height * 4);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const float green = x < 48 ? 1.0f : x >= 80 ? 0.0f : (80.0f - x) / 32.0f;
            const size_t i = (y * width + x) * 4;
            pixels[i] = static_cast<uint8_t>(40 * (1 - green));
            pixels[i + 1] = static_cast<uint8_t>(32 * (1 - green) + 255 * green);
            pixels[i + 2] = static_cast<uint8_t>(58 * (1 - green));
            pixels[i + 3] = 255;
        }
    }
    auto source = createRgbaTexture(width, height, pixels);
    rt::EffectProcessor processor;
    rt::EffectProcessorConfig cfg;
    cfg.width = width;
    cfg.height = height;
    ASSERT_TRUE(processor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                               g_vk->device.graphicsQueue(), cfg));
    auto render = [&](bool improved, std::vector<uint8_t>& output) {
        rt::EffectStack stack;
        auto key = std::make_unique<rt::ChromaKey>();
        if (improved) key->applyFlatGreenPreset();
        else key->param(rt::ChromaKey::Transparency).track.setDefaultValue(45.0f);
        stack.addEffect(std::move(key));
        return processor.processSync(source.descriptorInfo(), stack.evaluate(0)) && processor.readbackOutput(output);
    };
    std::vector<uint8_t> old, improved;
    ASSERT_TRUE(render(false, old));
    ASSERT_TRUE(render(true, improved));
    ASSERT_EQ(improved.size(), pixels.size());
    const size_t opaque = (16 * width + 110) * 4;
    EXPECT_NEAR(old[opaque + 3], 140, 1); // reproduces the old 55% foreground opacity
    EXPECT_EQ(improved[opaque + 3], 255);
    for (int c = 0; c < 3; ++c) EXPECT_NEAR(improved[opaque + c], pixels[opaque + c], 1);
    EXPECT_EQ(improved[(16 * width + 10) * 4 + 3], 0);
    auto visibleGreen = [&](const std::vector<uint8_t>& frame) {
        double total = 0;
        for (uint32_t x = 48; x < 80; ++x) {
            const size_t i = (16 * width + x) * 4;
            total += std::max(0, int(frame[i + 1]) - std::max(int(frame[i]), int(frame[i + 2]))) * frame[i + 3] / 255.0;
        }
        return total;
    };
    EXPECT_GT(visibleGreen(old), 5.0);
    EXPECT_LT(visibleGreen(improved), visibleGreen(old) * 0.15);
    source.destroy();
    processor.shutdown();
}

TEST_F(CompositorTest, GPU_ColorGradingKeepsNeutralGradientsAndTinyChromaNoiseNeutral)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";
    constexpr uint32_t width = 256, height = 4;
    std::vector<uint8_t> pixels(width * height * 4);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const size_t i = (y * width + x) * 4;
            for (uint32_t c = 0; c < 3; ++c)
                pixels[i+c] = y == 0 ? uint8_t(x) : uint8_t(128 + (c == y-1 ? 1 : 0));
            pixels[i+3] = 255;
        }
    }
    auto source = createRgbaTexture(width, height, pixels);
    rt::EffectProcessor processor;
    rt::EffectProcessorConfig cfg;
    cfg.width = width;
    cfg.height = height;
    ASSERT_TRUE(processor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                               g_vk->device.graphicsQueue(), cfg));
    for (float exposure : {-2.0f, 0.0f, 2.0f}) {
        for (float highlights : {-100.0f, -50.0f, 0.0f}) {
            SCOPED_TRACE("exposure=" + std::to_string(exposure) + " highlights=" + std::to_string(highlights));
            rt::EffectStack stack;
            auto grade = std::make_unique<rt::ColorGrading>();
            grade->param(rt::ColorGrading::Exposure).track.setDefaultValue(exposure);
            grade->param(rt::ColorGrading::Highlights).track.setDefaultValue(highlights);
            grade->param(rt::ColorGrading::Vibrance).track.setDefaultValue(40);
            grade->param(rt::ColorGrading::CreativeSat).track.setDefaultValue(115);
            stack.addEffect(std::move(grade));
            ASSERT_TRUE(processor.processSync(source.descriptorInfo(), stack.evaluate(0)));
            std::vector<uint8_t> output;
            ASSERT_TRUE(processor.readbackOutput(output));
            ASSERT_EQ(output.size(), pixels.size());
            int maxNeutralChroma = 0, maxNoiseChroma = 0;
            for (uint32_t y = 0; y < height; ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    const size_t i = (y * width + x) * 4;
                    const int chroma = std::max({output[i], output[i+1], output[i+2]})
                                     - std::min({output[i], output[i+1], output[i+2]});
                    if (y == 0) maxNeutralChroma = std::max(maxNeutralChroma, chroma);
                    else maxNoiseChroma = std::max(maxNoiseChroma, chroma);
                    EXPECT_EQ(output[i+3], 255);
                }
            }
            EXPECT_LE(maxNeutralChroma, 1);
            EXPECT_LE(maxNoiseChroma, 8);
        }
    }
    source.destroy();
    processor.shutdown();
}

TEST_F(CompositorTest, GPU_OptionalAlphaComparisonKeyControl)
{
    const char* directory = std::getenv("ROUNDTABLE_ALPHA_COMPARISON_DIR");
    if (!directory) GTEST_SKIP() << "Set ROUNDTABLE_ALPHA_COMPARISON_DIR for the real-clip comparison";
    ASSERT_TRUE(hasGPU());
    const auto root = std::filesystem::path(directory);
    std::ifstream input(root / "green-control.rgba", std::ios::binary);
    ASSERT_TRUE(input.is_open());
    std::ofstream output(root / "keyed-control.rgba", std::ios::binary);
    ASSERT_TRUE(output.is_open());
    constexpr uint32_t width = 1280, height = 704;
    std::vector<uint8_t> pixels(width * height * 4), keyed;
    rt::EffectProcessor processor;
    rt::EffectProcessorConfig cfg;
    cfg.width = width;
    cfg.height = height;
    ASSERT_TRUE(processor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                               g_vk->device.graphicsQueue(), cfg));
    rt::EffectStack stack;
    auto key = std::make_unique<rt::ChromaKey>();
    key->applyFlatGreenPreset();
    stack.addEffect(std::move(key));
    size_t frames = 0;
    while (input.read(reinterpret_cast<char*>(pixels.data()), pixels.size())) {
        auto source = createRgbaTexture(width, height, pixels);
        ASSERT_TRUE(processor.processSync(source.descriptorInfo(), stack.evaluate(0)));
        ASSERT_TRUE(processor.readbackOutput(keyed));
        ASSERT_EQ(keyed.size(), pixels.size());
        output.write(reinterpret_cast<const char*>(keyed.data()), keyed.size());
        source.destroy();
        ++frames;
    }
    EXPECT_EQ(frames, 73u);
    processor.shutdown();
}

TEST_F(CompositorTest, GPU_EffectProcessor_ResizeThenTwoEffects)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    constexpr uint32_t kWidth = 37;
    constexpr uint32_t kHeight = 19;
    rt::EffectProcessor processor;
    rt::EffectProcessorConfig cfg;
    cfg.width = 64;
    cfg.height = 64;
    ASSERT_TRUE(processor.init(
        g_vk->device, g_vk->allocator, g_vk->cmdPool,
        g_vk->device.graphicsQueue(), cfg));

    // Adjustment processors start at a default size and then resize to the
    // preview/export frame. That used to leave effect #2's sampled binding
    // pointing at the destroyed pre-resize image view.
    ASSERT_TRUE(processor.resize(kWidth, kHeight));

    std::vector<uint8_t> sourcePixels(kWidth * kHeight * 4);
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 0; x < kWidth; ++x) {
            const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
            sourcePixels[i + 0] = static_cast<uint8_t>((x * 7 + y * 3) & 0xff);
            sourcePixels[i + 1] = static_cast<uint8_t>((x * 2 + y * 11) & 0xff);
            sourcePixels[i + 2] = static_cast<uint8_t>((x * 13 + y * 5) & 0xff);
            sourcePixels[i + 3] = 255;
        }
    }
    auto source = createRgbaTexture(kWidth, kHeight, sourcePixels);

    const std::vector<float> neutralColorCorrect = {
        0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f};
    std::vector<rt::EffectStack::EffectSnapshot> effects(2);
    effects[0].type = rt::EffectType::ColorCorrect;
    effects[0].params = neutralColorCorrect;
    effects[1].type = rt::EffectType::ColorCorrect;
    effects[1].params = neutralColorCorrect;

    VkCommandBuffer cmd = g_vk->cmdPool.beginSingleTime();
    ASSERT_NE(cmd, VK_NULL_HANDLE);
    ASSERT_TRUE(processor.process(cmd, source.descriptorInfo(), effects));
    g_vk->cmdPool.endSingleTime(cmd, g_vk->device.graphicsQueue());

    std::vector<uint8_t> outputPixels;
    ASSERT_TRUE(processor.readbackOutput(outputPixels));
    EXPECT_EQ(outputPixels, sourcePixels);

    source.destroy();
    processor.shutdown();
}

// The 3D LUT used to be destroyed, converted and re-uploaded (blocking) on
// every frame for every LUT layer, from the live effect on the render thread.
// Now each cube is uploaded once and reused; a different cube gets its own.
TEST_F(CompositorTest, GPU_EffectProcessor_LutTextureIsCachedPerCube)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    constexpr uint32_t kWidth = 8;
    constexpr uint32_t kHeight = 4;
    rt::EffectProcessor processor;
    rt::EffectProcessorConfig cfg;
    cfg.width = kWidth;
    cfg.height = kHeight;
    ASSERT_TRUE(processor.init(
        g_vk->device, g_vk->allocator, g_vk->cmdPool,
        g_vk->device.graphicsQueue(), cfg));

    auto makeCube = [](uint64_t id, bool invert) {
        auto cube = std::make_shared<rt::LutCube>();
        cube->size = 2;
        cube->id = id;
        for (int b = 0; b < 2; ++b)
            for (int g = 0; g < 2; ++g)
                for (int r = 0; r < 2; ++r)
                    for (int v : {r, g, b})
                        cube->data.push_back(invert ? 1.0f - v : static_cast<float>(v));
        return std::shared_ptr<const rt::LutCube>(cube);
    };
    const auto invert = makeCube(0xC0BE0001, true);
    const auto identity = makeCube(0xC0BE0002, false);

    std::vector<uint8_t> sourcePixels(kWidth * kHeight * 4);
    for (size_t i = 0; i < kWidth * kHeight; ++i) {
        sourcePixels[i * 4 + 0] = static_cast<uint8_t>(i * 8);
        sourcePixels[i * 4 + 1] = static_cast<uint8_t>(255 - i * 8);
        sourcePixels[i * 4 + 2] = static_cast<uint8_t>(i * 4 + 64);
        sourcePixels[i * 4 + 3] = 255;
    }
    auto source = createRgbaTexture(kWidth, kHeight, sourcePixels);

    auto run = [&](const std::shared_ptr<const rt::LutCube>& cube,
                   std::vector<uint8_t>& out) {
        std::vector<rt::EffectStack::EffectSnapshot> effects(1);
        effects[0].type = rt::EffectType::LUT;
        effects[0].params = {1.0f};   // full intensity
        effects[0].lut = cube;
        VkCommandBuffer cmd = g_vk->cmdPool.beginSingleTime();
        ASSERT_NE(cmd, VK_NULL_HANDLE);
        ASSERT_TRUE(processor.process(cmd, source.descriptorInfo(), effects));
        g_vk->cmdPool.endSingleTime(cmd, g_vk->device.graphicsQueue());
        ASSERT_TRUE(processor.readbackOutput(out));
    };

    std::vector<uint8_t> out;
    run(invert, out);
    const auto invertTexture = processor.activeLUT3D();
    ASSERT_NE(invertTexture, nullptr);
    ASSERT_EQ(out.size(), sourcePixels.size());
    for (size_t i = 0; i < sourcePixels.size(); i += 4)
        for (size_t c = 0; c < 3; ++c)
            EXPECT_NEAR(out[i + c], 255 - sourcePixels[i + c], 3) << "byte " << i + c;

    // Same cube again: the cached texture, not a new upload.
    run(invert, out);
    EXPECT_EQ(processor.activeLUT3D(), invertTexture);

    // Another cube: its own texture, and it is the one applied.
    run(identity, out);
    ASSERT_NE(processor.activeLUT3D(), nullptr);
    EXPECT_NE(processor.activeLUT3D(), invertTexture);
    for (size_t i = 0; i < sourcePixels.size(); i += 4)
        for (size_t c = 0; c < 3; ++c)
            EXPECT_NEAR(out[i + c], sourcePixels[i + c], 3) << "byte " << i + c;

    // No cube loaded: the image passes through (identity), not the last cube.
    run(nullptr, out);
    ASSERT_NE(processor.activeLUT3D(), nullptr);
    EXPECT_NE(processor.activeLUT3D(), invertTexture);
    for (size_t i = 0; i < sourcePixels.size(); i += 4)
        for (size_t c = 0; c < 3; ++c)
            EXPECT_NEAR(out[i + c], sourcePixels[i + c], 3) << "byte " << i + c;

    source.destroy();
    processor.shutdown();
}

TEST_F(CompositorTest, GPU_EffectProcessor_SeparableBlurMatchesLegacyAppearance)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    constexpr uint32_t kWidth = 33;
    constexpr uint32_t kHeight = 33;
    constexpr float kRadius = 5.0f;

    // An opaque impulse exposes every kernel weight and makes the comparison
    // more sensitive than a naturally smooth photographic background.
    std::vector<uint8_t> sourcePixels(kWidth * kHeight * 4, 0);
    for (size_t i = 0; i < static_cast<size_t>(kWidth) * kHeight; ++i)
        sourcePixels[i * 4 + 3] = 255;
    const size_t center =
        (static_cast<size_t>(kHeight / 2) * kWidth + kWidth / 2) * 4;
    sourcePixels[center + 0] = 255;
    sourcePixels[center + 1] = 255;
    sourcePixels[center + 2] = 255;

    auto source = createRgbaTexture(kWidth, kHeight, sourcePixels);
    rt::EffectProcessor processor;
    rt::EffectProcessorConfig cfg;
    cfg.width = kWidth;
    cfg.height = kHeight;
    ASSERT_TRUE(processor.init(
        g_vk->device, g_vk->allocator, g_vk->cmdPool,
        g_vk->device.graphicsQueue(), cfg));

    std::vector<rt::EffectStack::EffectSnapshot> effects(1);
    effects[0].type = rt::EffectType::Blur;
    effects[0].params = {kRadius};
    ASSERT_TRUE(processor.processSync(source.descriptorInfo(), effects));

    std::vector<uint8_t> actual;
    ASSERT_TRUE(processor.readbackOutput(actual));
    const auto legacy = legacyCircularGaussianBlur(
        sourcePixels, kWidth, kHeight, kRadius);
    ASSERT_EQ(actual.size(), legacy.size());

    int maxRgbDelta = 0;
    double meanRgbDelta = 0.0;
    size_t rgbSamples = 0;
    for (size_t i = 0; i < actual.size(); i += 4) {
        for (size_t channel = 0; channel < 3; ++channel) {
            const int delta = std::abs(
                static_cast<int>(actual[i + channel]) -
                static_cast<int>(legacy[i + channel]));
            maxRgbDelta = std::max(maxRgbDelta, delta);
            meanRgbDelta += delta;
            ++rgbSamples;
        }
        EXPECT_EQ(actual[i + 3], 255u);
    }
    meanRgbDelta /= static_cast<double>(rgbSamples);
    EXPECT_LE(maxRgbDelta, 2);
    EXPECT_LT(meanRgbDelta, 0.05);

    source.destroy();
    processor.shutdown();
}

TEST_F(CompositorTest, GPU_EffectProcessor_BlurCanRepeatOrFadeEdges)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    constexpr uint32_t kSize = 24;
    constexpr float kRadius = 5.0f;
    std::vector<uint8_t> sourcePixels(kSize * kSize * 4, 255);
    auto source = createRgbaTexture(kSize, kSize, sourcePixels);

    rt::EffectProcessor processor;
    rt::EffectProcessorConfig cfg;
    cfg.width = kSize;
    cfg.height = kSize;
    ASSERT_TRUE(processor.init(
        g_vk->device, g_vk->allocator, g_vk->cmdPool,
        g_vk->device.graphicsQueue(), cfg));

    std::vector<rt::EffectStack::EffectSnapshot> effects(1);
    effects[0].type = rt::EffectType::Blur;
    effects[0].params = {kRadius, 1.0f};
    ASSERT_TRUE(processor.processSync(source.descriptorInfo(), effects));
    std::vector<uint8_t> repeated;
    ASSERT_TRUE(processor.readbackOutput(repeated));

    effects[0].params[rt::Blur::RepeatEdgePixels] = 0.0f;
    ASSERT_TRUE(processor.processSync(source.descriptorInfo(), effects));
    std::vector<uint8_t> faded;
    ASSERT_TRUE(processor.readbackOutput(faded));

    const auto channel = [](const std::vector<uint8_t>& pixels,
                            uint32_t x, uint32_t y, uint32_t c) {
        return pixels[(static_cast<size_t>(y) * kSize + x) * 4 + c];
    };
    for (uint32_t c = 0; c < 4; ++c) {
        EXPECT_GE(channel(repeated, 0, 0, c), 253u);
        EXPECT_LT(channel(faded, 0, 0, c), 160u);
        EXPECT_GE(channel(faded, kSize / 2, kSize / 2, c), 253u);
    }

    source.destroy();
    processor.shutdown();
}

TEST_F(CompositorTest, GPU_EffectProcessor_MaskedBlurAfterEffectPreservesInput)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    constexpr uint32_t kWidth = 32;
    constexpr uint32_t kHeight = 16;
    std::vector<uint8_t> sourcePixels(kWidth * kHeight * 4, 255);
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 0; x < kWidth; ++x) {
            const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
            sourcePixels[i + 0] = x < kWidth / 2 ? 255 : 0;
            sourcePixels[i + 1] = 0;
            sourcePixels[i + 2] = x < kWidth / 2 ? 0 : 255;
        }
    }

    auto source = createRgbaTexture(kWidth, kHeight, sourcePixels);
    auto mask = createLeftHalfMaskTexture(kWidth, kHeight);
    rt::EffectProcessor processor;
    rt::EffectProcessorConfig cfg;
    cfg.width = kWidth;
    cfg.height = kHeight;
    ASSERT_TRUE(processor.init(
        g_vk->device, g_vk->allocator, g_vk->cmdPool,
        g_vk->device.graphicsQueue(), cfg));

    const std::vector<float> neutralColorCorrect = {
        0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f};
    std::vector<rt::EffectStack::EffectSnapshot> effects(2);
    effects[0].type = rt::EffectType::ColorCorrect;
    effects[0].params = neutralColorCorrect;
    effects[1].type = rt::EffectType::Blur;
    effects[1].params = {5.0f};
    std::vector<VkDescriptorImageInfo> masks(2);
    masks[1] = mask.descriptorInfo();

    VkCommandBuffer cmd = g_vk->cmdPool.beginSingleTime();
    ASSERT_NE(cmd, VK_NULL_HANDLE);
    ASSERT_TRUE(processor.process(cmd, source.descriptorInfo(), effects, &masks));
    g_vk->cmdPool.endSingleTime(cmd, g_vk->device.graphicsQueue());

    std::vector<uint8_t> actual;
    ASSERT_TRUE(processor.readbackOutput(actual));
    const auto pixel = [&](uint32_t x, uint32_t channel) {
        return actual[(static_cast<size_t>(kHeight / 2) * kWidth + x) * 4 +
                      channel];
    };
    EXPECT_EQ(pixel(24, 0), 0u);
    EXPECT_EQ(pixel(24, 2), 255u); // masked-out half remains the prior effect output
    EXPECT_LT(pixel(15, 0), 255u);
    EXPECT_GT(pixel(15, 2), 0u);   // blur crosses the boundary on enabled half

    source.destroy();
    mask.destroy();
    processor.shutdown();
}

TEST_F(CompositorTest, GPU_Compositor_ClipLocalMaskFollowsLayerTransform)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth = 32;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto redTex = createSolidTexture(16, 16, 255, 0, 0, 255);
    auto maskTex = createLeftHalfMaskTexture(16, 16);

    std::vector<rt::CompositorLayer> layers(1);
    layers[0].textureInfo = redTex.descriptorInfo();
    // Put the source in the output's right half. Its local mask should move
    // and scale with it, revealing x=[16,24) and hiding x=[24,32).
    layers[0].transform = rt::Compositor::buildLayerTransform(
        0.5f, 0.0f, 0.5f, 1.0f);
    layers[0].hasMask = true;
    layers[0].maskTextureInfo = maskTex.descriptorInfo();

    compositor.setLayers(layers);
    ASSERT_TRUE(compositor.compositeSync());

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(compositor.readbackOutput(pixels));
    const auto colorAt = [&pixels](uint32_t x, uint32_t y) {
        const size_t i = (static_cast<size_t>(y) * 32 + x) * 4;
        return std::max({pixels[i], pixels[i + 1], pixels[i + 2]});
    };

    EXPECT_LE(colorAt(8, 8), 5u);     // outside the translated layer
    EXPECT_GE(colorAt(20, 8), 250u);  // revealed by local left-half mask
    EXPECT_LE(colorAt(28, 8), 5u);    // hidden by local right-half mask

    // Move the same layer into the output's left half (without rebuilding or
    // repositioning its mask texture). The revealed half must travel with the
    // source to x=[0,8). buildLayerTransform position is the layer's output-UV
    // origin, so the left half starts at 0 rather than -0.5.
    layers[0].transform = rt::Compositor::buildLayerTransform(
        0.0f, 0.0f, 0.5f, 1.0f);
    compositor.setLayers(layers);
    ASSERT_TRUE(compositor.compositeSync());
    ASSERT_TRUE(compositor.readbackOutput(pixels));
    EXPECT_GE(colorAt(4, 8), 250u);
    EXPECT_LE(colorAt(12, 8), 5u);
    EXPECT_LE(colorAt(20, 8), 5u);

    maskTex.destroy();
    redTex.destroy();
    compositor.shutdown();
}

TEST_F(CompositorTest, GPU_Compositor_PremultipliedMaskAttenuatesRgb)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    // An opaque white texture is valid in both straight-alpha and PMA form.
    // A 50% mask must turn it into 50% premultiplied white before blending;
    // otherwise flattening the result over black leaves a bright white halo.
    auto whiteTex = createSolidTexture(16, 16, 255, 255, 255, 255);
    auto halfMask = createSolidTexture(16, 16, 128, 128, 128, 128);

    std::vector<rt::CompositorLayer> layers(1);
    layers[0].textureInfo = whiteTex.descriptorInfo();
    layers[0].transform = rt::Compositor::identityTransform();
    layers[0].isPMA = true;
    layers[0].hasMask = true;
    layers[0].maskTextureInfo = halfMask.descriptorInfo();

    compositor.setLayers(layers);
    ASSERT_TRUE(compositor.compositeSync());

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(compositor.readbackOutput(pixels));
    const size_t center = (8 * 16 + 8) * 4;
    EXPECT_NEAR(pixels[center + 0], 128, 3);
    EXPECT_NEAR(pixels[center + 1], 128, 3);
    EXPECT_NEAR(pixels[center + 2], 128, 3);
    EXPECT_GE(pixels[center + 3], 252);

    halfMask.destroy();
    whiteTex.destroy();
    compositor.shutdown();
}

TEST_F(CompositorTest, GPU_TemporalInterpolator_InitShutdown)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan GPU available";

    rt::TemporalInterpolator interpolator;
    EXPECT_TRUE(interpolator.init(g_vk->device, g_vk->allocator.handle()));
    EXPECT_TRUE(interpolator.isInitialized());
    interpolator.shutdown();
    EXPECT_FALSE(interpolator.isInitialized());
}

TEST_F(CompositorTest, GPU_TemporalInterpolator_FrameBlendingIsDirectMix)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan GPU available";

    constexpr uint32_t kSize = 8;
    rt::TemporalInterpolator interpolator;
    ASSERT_TRUE(interpolator.init(g_vk->device, g_vk->allocator.handle()));

    auto blackTex = createSolidTexture(kSize, kSize, 0, 0, 0, 255);
    auto whiteTex = createSolidTexture(kSize, kSize, 255, 255, 255, 255);

    rt::Compositor compositor;
    rt::CompositorConfig compositorCfg;
    compositorCfg.outputWidth = kSize;
    compositorCfg.outputHeight = kSize;
    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), compositorCfg));

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(renderTemporalPixels(interpolator, compositor,
                                     blackTex, whiteTex,
                                     kSize, kSize, 0.25f, 1, 0, pixels));
    const size_t center =
        (static_cast<size_t>(kSize / 2) * kSize + kSize / 2) * 4;
    EXPECT_NEAR(pixels[center + 0], 64, 3);
    EXPECT_NEAR(pixels[center + 1], 64, 3);
    EXPECT_NEAR(pixels[center + 2], 64, 3);
    EXPECT_GE(pixels[center + 3], 252);

    compositor.shutdown();
    whiteTex.destroy();
    blackTex.destroy();
    interpolator.shutdown();
}

TEST_F(CompositorTest, GPU_TemporalInterpolator_OpticalFlowRejectsSceneCut)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan GPU available";

    constexpr uint32_t kSize = 8;
    rt::TemporalInterpolator interpolator;
    ASSERT_TRUE(interpolator.init(g_vk->device, g_vk->allocator.handle()));
    auto blackTex = createSolidTexture(kSize, kSize, 0, 0, 0, 255);
    auto whiteTex = createSolidTexture(kSize, kSize, 255, 255, 255, 255);

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth = kSize;
    cfg.outputHeight = kSize;
    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    for (const auto [phase, expectFirstFrame] :
         {std::pair{0.25f, true}, std::pair{0.75f, false}}) {
        std::vector<uint8_t> pixels;
        ASSERT_TRUE(renderTemporalPixels(interpolator, compositor,
                                         blackTex, whiteTex, kSize, kSize,
                                         phase, 2, 1, pixels));
        const size_t center =
            (static_cast<size_t>(kSize / 2) * kSize + kSize / 2) * 4;
        const int expected = expectFirstFrame ? 0 : 255;
        EXPECT_NEAR(pixels[center + 0], expected, 5);
        EXPECT_NEAR(pixels[center + 1], expected, 5);
        EXPECT_NEAR(pixels[center + 2], expected, 5);
        EXPECT_GE(pixels[center + 3], 252);
    }

    compositor.shutdown();
    whiteTex.destroy();
    blackTex.destroy();
    interpolator.shutdown();
}

TEST_F(CompositorTest, GPU_TemporalInterpolator_TracksTwelvePixelMotion)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan GPU available";

    constexpr uint32_t kWidth = 64;
    constexpr uint32_t kHeight = 64;
    constexpr int kObjectWidth = 20;
    constexpr int kObjectHeight = 24;
    constexpr int kStartY = 20;
    constexpr int kStartA = 8;
    constexpr int kStartB = 20; // Deliberately beyond the old +/-10px reach.
    constexpr int kStartMid = (kStartA + kStartB) / 2;

    const auto makeFrame = [](int objectX) {
        std::vector<uint8_t> pixels(kWidth * kHeight * 4);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
                pixels[i + 0] = 8;
                pixels[i + 1] = 10;
                pixels[i + 2] = 12;
                pixels[i + 3] = 255;
                if (static_cast<int>(x) >= objectX &&
                    static_cast<int>(x) < objectX + kObjectWidth &&
                    static_cast<int>(y) >= kStartY &&
                    static_cast<int>(y) < kStartY + kObjectHeight) {
                    const int rx = static_cast<int>(x) - objectX;
                    const int ry = static_cast<int>(y) - kStartY;
                    const uint32_t hash = static_cast<uint32_t>(
                        rx * 73 + ry * 151 + rx * ry * 17);
                    const uint8_t value =
                        static_cast<uint8_t>(64 + hash % 192);
                    pixels[i + 0] = value;
                    pixels[i + 1] = value;
                    pixels[i + 2] = value;
                }
            }
        }
        return pixels;
    };

    const auto frameA = makeFrame(kStartA);
    const auto frameB = makeFrame(kStartB);
    const auto expected = makeFrame(kStartMid);
    auto texA = createRgbaTexture(kWidth, kHeight, frameA);
    auto texB = createRgbaTexture(kWidth, kHeight, frameB);

    rt::TemporalInterpolator interpolator;
    ASSERT_TRUE(interpolator.init(g_vk->device, g_vk->allocator.handle()));
    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth = kWidth;
    cfg.outputHeight = kHeight;
    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    std::vector<uint8_t> blended;
    std::vector<uint8_t> optical;
    ASSERT_TRUE(renderTemporalPixels(interpolator, compositor, texA, texB,
                                     kWidth, kHeight, 0.5f, 1, 2, blended));
    ASSERT_TRUE(renderTemporalPixels(interpolator, compositor, texA, texB,
                                     kWidth, kHeight, 0.5f, 2, 3, optical));

    const auto regionMae = [&expected](const std::vector<uint8_t>& actual) {
        uint64_t error = 0;
        uint64_t samples = 0;
        for (int y = kStartY - 4; y < kStartY + kObjectHeight + 4; ++y) {
            for (int x = kStartA - 4; x < kStartB + kObjectWidth + 4; ++x) {
                const size_t i = (static_cast<size_t>(y) * kWidth + x) * 4;
                for (int channel = 0; channel < 3; ++channel) {
                    error += static_cast<uint64_t>(std::abs(
                        static_cast<int>(actual[i + channel]) -
                        static_cast<int>(expected[i + channel])));
                    ++samples;
                }
            }
        }
        return static_cast<double>(error) / static_cast<double>(samples);
    };

    const double blendError = regionMae(blended);
    const double opticalError = regionMae(optical);
    const double nearestAError = regionMae(frameA);
    const double nearestBError = regionMae(frameB);
    const double nearestError = std::min(nearestAError, nearestBError);
    EXPECT_LT(opticalError, blendError * 0.65)
        << "optical MAE=" << opticalError << ", blend MAE=" << blendError;
    EXPECT_LT(opticalError, nearestError * 0.80)
        << "optical MAE=" << opticalError
        << ", nearest-A MAE=" << nearestAError
        << ", nearest-B MAE=" << nearestBError;

    compositor.shutdown();
    texB.destroy();
    texA.destroy();
    interpolator.shutdown();
}

// The Vulkan RIFE port against PyTorch: tests/data/rife/fixture_200x120.bin
// holds two 200x120 frames and the reference model's output (Practical-RIFE
// rife49.pth, fp32, CPU) at two phases.  200x120 pads to 256x128, so the
// padding path is covered too.  Activations are stored as fp16 on the GPU,
// so a few 8-bit levels of drift are expected; a layout or indexing bug
// shows up as tens of levels.
TEST_F(CompositorTest, GPU_TemporalInterpolator_RifeMatchesPyTorchReference)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan GPU available";

    std::ifstream in(std::filesystem::path(ROUNDTABLE_TEST_DATA_DIR) /
                         "rife" / "fixture_200x120.bin",
                     std::ios::binary);
    ASSERT_TRUE(in) << "fixture missing";
    char magic[8]{};
    uint32_t header[3]{};
    in.read(magic, 8);
    in.read(reinterpret_cast<char*>(header), sizeof(header));
    ASSERT_EQ(std::string(magic, 8), "RIFEFIX1");
    const uint32_t width = header[0];
    const uint32_t height = header[1];
    const uint32_t phaseCount = header[2];
    const size_t rgbaBytes = static_cast<size_t>(width) * height * 4;
    std::vector<uint8_t> frameA(rgbaBytes), frameB(rgbaBytes);
    in.read(reinterpret_cast<char*>(frameA.data()), rgbaBytes);
    in.read(reinterpret_cast<char*>(frameB.data()), rgbaBytes);

    rt::TemporalInterpolator interpolator;
    ASSERT_TRUE(interpolator.init(g_vk->device, g_vk->allocator.handle()));
    ASSERT_TRUE(interpolator.hasNeuralFlow())
        << "assets/models/rife/rife49.bin missing or invalid";
    auto texA = createRgbaTexture(width, height, frameA);
    auto texB = createRgbaTexture(width, height, frameB);
    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth = width;
    cfg.outputHeight = height;
    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));
    compositor.setOutputSwizzleRB(false);
    compositor.setPreserveAlpha(true);

    for (uint32_t pi = 0; pi < phaseCount; ++pi) {
        float phase = 0.0f;
        in.read(reinterpret_cast<char*>(&phase), sizeof(phase));
        std::vector<uint8_t> reference(static_cast<size_t>(width) * height * 3);
        in.read(reinterpret_cast<char*>(reference.data()), reference.size());
        ASSERT_TRUE(in);

        std::vector<uint8_t> pixels;
        ASSERT_TRUE(renderTemporalPixels(interpolator, compositor, texA, texB,
                                         width, height, phase, 2, pi, pixels));
        ASSERT_EQ(pixels.size(), rgbaBytes);
        uint64_t sum = 0, blendSum = 0;
        int maxDiff = 0;
        size_t over4 = 0;
        for (size_t p = 0; p < static_cast<size_t>(width) * height; ++p) {
            for (int c = 0; c < 3; ++c) {
                const int ref = reference[p * 3 + c];
                const int d = std::abs(static_cast<int>(pixels[p * 4 + c]) - ref);
                sum += d;
                maxDiff = std::max(maxDiff, d);
                if (d > 4) ++over4;
                const float blend = frameA[p * 4 + c] * (1.0f - phase) +
                                    frameB[p * 4 + c] * phase;
                blendSum += static_cast<uint64_t>(std::abs(blend - ref));
            }
            EXPECT_GE(pixels[p * 4 + 3], 254) << "alpha at pixel " << p;
        }
        const double samples = static_cast<double>(width) * height * 3;
        const double mae = sum / samples;
        const double over4Fraction = over4 / samples;
        std::printf("RIFE phase %.2f: MAE %.3f, max %d, >4 levels %.3f%% "
                    "(frame blend vs reference MAE %.2f)\n",
                    phase, mae, maxDiff, over4Fraction * 100.0,
                    blendSum / samples);
        EXPECT_LT(mae, 0.6) << "phase " << phase;
        EXPECT_LT(over4Fraction, 0.005) << "phase " << phase;
    }

    compositor.shutdown();
    texB.destroy();
    texA.destroy();
    interpolator.shutdown();
}

// Above ~1080p the network analyses a reduced copy and the flow is scaled
// back up for a full-resolution warp.  A textured block moving 36 px across a
// 2560x1440 frame must land where it belongs at phase 0.5.
TEST_F(CompositorTest, GPU_TemporalInterpolator_RifeLargeSourceTracksMotion)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan GPU available";
    constexpr uint32_t kW = 2560;
    constexpr uint32_t kH = 1440;
    constexpr int kBlockW = 160, kBlockH = 120, kTop = 600;
    constexpr int kStartA = 900, kStartB = 936, kMid = 918;
    const auto makeFrame = [](int left) {
        std::vector<uint8_t> px(static_cast<size_t>(kW) * kH * 4);
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                const size_t i = (static_cast<size_t>(y) * kW + x) * 4;
                uint8_t v = static_cast<uint8_t>(40 + (x / 8 + y / 8) % 2 * 20);
                const int rx = static_cast<int>(x) - left;
                const int ry = static_cast<int>(y) - kTop;
                if (rx >= 0 && rx < kBlockW && ry >= 0 && ry < kBlockH) {
                    const uint32_t h = static_cast<uint32_t>(
                        (rx / 6) * 73 + (ry / 6) * 151 + (rx / 6) * (ry / 6) * 17);
                    v = static_cast<uint8_t>(110 + h % 140);
                }
                px[i] = px[i + 1] = px[i + 2] = v;
                px[i + 3] = 255;
            }
        }
        return px;
    };
    const auto frameA = makeFrame(kStartA);
    const auto frameB = makeFrame(kStartB);
    const auto expected = makeFrame(kMid);
    auto texA = createRgbaTexture(kW, kH, frameA);
    auto texB = createRgbaTexture(kW, kH, frameB);
    rt::TemporalInterpolator interpolator;
    ASSERT_TRUE(interpolator.init(g_vk->device, g_vk->allocator.handle()));
    ASSERT_TRUE(interpolator.hasNeuralFlow());
    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth = kW;
    cfg.outputHeight = kH;
    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));
    std::vector<uint8_t> blended, optical, draft;
    ASSERT_TRUE(renderTemporalPixels(interpolator, compositor, texA, texB,
                                     kW, kH, 0.5f, 1, 0, blended));
    ASSERT_TRUE(renderTemporalPixels(interpolator, compositor, texA, texB,
                                     kW, kH, 0.5f, 2, 1, optical));
    // Playback and scrubbing analyse at the smaller draft size.
    ASSERT_TRUE(renderTemporalPixels(
        interpolator, compositor, texA, texB, kW, kH, 0.5f, 2, 2, draft,
        rt::TemporalInterpolator::kDraftNetworkPixels));
    const auto regionMae = [&expected](const std::vector<uint8_t>& actual) {
        uint64_t error = 0, samples = 0;
        for (int y = kTop - 8; y < kTop + kBlockH + 8; ++y) {
            for (int x = kStartA - 8; x < kStartB + kBlockW + 8; ++x) {
                const size_t i = (static_cast<size_t>(y) * kW + x) * 4;
                error += static_cast<uint64_t>(std::abs(
                    static_cast<int>(actual[i]) - static_cast<int>(expected[i])));
                ++samples;
            }
        }
        return static_cast<double>(error) / static_cast<double>(samples);
    };
    const double blendError = regionMae(blended);
    const double opticalError = regionMae(optical);
    const double draftError = regionMae(draft);
    std::printf("RIFE 2560x1440 (reduced network): optical MAE %.2f, "
                "draft MAE %.2f, blend MAE %.2f\n",
                opticalError, draftError, blendError);
    EXPECT_LT(opticalError, blendError * 0.5);
    EXPECT_LT(draftError, blendError * 0.5);

    compositor.shutdown();
    texB.destroy();
    texA.destroy();
    interpolator.shutdown();
}

// Frame time and scratch size of the neural path at 1920x1080 (the largest
// size the network runs at; bigger sources are analysed at this size).
TEST_F(CompositorTest, GPU_TemporalInterpolator_RifeFullHdTiming)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan GPU available";
    constexpr uint32_t kW = 1920;
    constexpr uint32_t kH = 1080;
    std::vector<uint8_t> a(static_cast<size_t>(kW) * kH * 4);
    std::vector<uint8_t> b(a.size());
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t i = (static_cast<size_t>(y) * kW + x) * 4;
            for (int c = 0; c < 3; ++c) {
                a[i + c] = static_cast<uint8_t>((x * 7 + y * 3 + c * 50) & 255);
                b[i + c] = static_cast<uint8_t>(((x + 9) * 7 + y * 3 + c * 50) & 255);
            }
            a[i + 3] = b[i + 3] = 255;
        }
    }
    auto texA = createRgbaTexture(kW, kH, a);
    auto texB = createRgbaTexture(kW, kH, b);
    rt::TemporalInterpolator interpolator;
    ASSERT_TRUE(interpolator.init(g_vk->device, g_vk->allocator.handle()));
    ASSERT_TRUE(interpolator.hasNeuralFlow());

    rt::Texture output;
    rt::TextureConfig outputCfg;
    outputCfg.width = kW;
    outputCfg.height = kH;
    outputCfg.format = VK_FORMAT_R8G8B8A8_UNORM;
    outputCfg.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ASSERT_TRUE(output.create(g_vk->allocator.handle(), g_vk->device.handle(),
                              outputCfg));
    auto runOnce = [&](bool transition) {
        VkCommandBuffer cmd = g_vk->cmdPool.beginSingleTime();
        if (transition)
            output.transitionLayout(cmd, VK_IMAGE_LAYOUT_UNDEFINED,
                                    VK_IMAGE_LAYOUT_GENERAL);
        const bool ok = interpolator.render(
            cmd, output.imageView(), texA.descriptorInfo(),
            texB.descriptorInfo(), kW, kH, 0.5f, 2, false, false, 0, 0);
        g_vk->cmdPool.endSingleTime(cmd, g_vk->device.graphicsQueue());
        return ok;
    };
    ASSERT_TRUE(runOnce(true));   // weight upload + scratch allocation
    constexpr int kRuns = 10;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kRuns; ++i) ASSERT_TRUE(runOnce(false));
    const double ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count() / kRuns;
    std::printf("RIFE 1920x1080: %.2f ms per frame (incl. submit + wait)\n", ms);
    EXPECT_LT(ms, 250.0);

    output.destroy();
    texB.destroy();
    texA.destroy();
    interpolator.shutdown();
}

// ── Compositor: half-opacity layer ──────────────────────────────────────────

TEST_F(CompositorTest, GPU_Compositor_HalfOpacity)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));
    compositor.setOutputSwizzleRB(false);
    compositor.setPreserveAlpha(true);

    auto whiteTex = createSolidTexture(16, 16, 255, 255, 255, 255);

    std::vector<rt::CompositorLayer> layers(1);
    layers[0].textureInfo = whiteTex.descriptorInfo();
    layers[0].transform   = rt::Compositor::identityTransform();
    layers[0].opacity     = 0.5f;
    layers[0].blendMode   = rt::BlendMode::Normal;
    layers[0].enabled     = true;

    compositor.setLayers(layers);
    ASSERT_TRUE(compositor.compositeSync());

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(compositor.readbackOutput(pixels));

    // With 50% opacity over transparent black, alpha compositing gives:
    // result.a = 0.5, result.rgb = white
    size_t ci = (8 * 16 + 8) * 4;
    EXPECT_NEAR(pixels[ci + 3], 128u, 10u);  // A ≈ 128 (50% of 255)

    whiteTex.destroy();
    compositor.shutdown();
}

// ── Compositor: two layers ──────────────────────────────────────────────────

TEST_F(CompositorTest, GPU_Compositor_TwoLayers)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto blueTex  = createSolidTexture(16, 16, 0, 0, 255, 255);
    auto greenTex = createSolidTexture(16, 16, 0, 255, 0, 255);

    // Blue on bottom, green on top (both fully opaque)
    std::vector<rt::CompositorLayer> layers(2);
    layers[0].textureInfo = blueTex.descriptorInfo();
    layers[0].transform   = rt::Compositor::identityTransform();
    layers[0].opacity     = 1.0f;
    layers[0].enabled     = true;

    layers[1].textureInfo = greenTex.descriptorInfo();
    layers[1].transform   = rt::Compositor::identityTransform();
    layers[1].opacity     = 1.0f;
    layers[1].enabled     = true;

    compositor.setLayers(layers);
    EXPECT_EQ(compositor.layerCount(), 2u);

    ASSERT_TRUE(compositor.compositeSync());

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(compositor.readbackOutput(pixels));

    // Top layer (green) should dominate
    size_t ci = (8 * 16 + 8) * 4;
    EXPECT_LE(pixels[ci + 0], 5u);    // R ≈ 0
    EXPECT_GE(pixels[ci + 1], 250u);  // G ≈ 255
    EXPECT_LE(pixels[ci + 2], 5u);    // B ≈ 0 (green covers blue)
    EXPECT_GE(pixels[ci + 3], 250u);  // A ≈ 255

    blueTex.destroy();
    greenTex.destroy();
    compositor.shutdown();
}

// ── Compositor: disabled layer ──────────────────────────────────────────────

TEST_F(CompositorTest, GPU_Compositor_DisabledLayer)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));
    compositor.setOutputSwizzleRB(false);
    compositor.setPreserveAlpha(true);

    auto redTex = createSolidTexture(16, 16, 255, 0, 0, 255);

    std::vector<rt::CompositorLayer> layers(1);
    layers[0].textureInfo = redTex.descriptorInfo();
    layers[0].transform   = rt::Compositor::identityTransform();
    layers[0].opacity     = 1.0f;
    layers[0].enabled     = false; // DISABLED

    compositor.setLayers(layers);
    ASSERT_TRUE(compositor.compositeSync());

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(compositor.readbackOutput(pixels));

    // Disabled layer should produce transparent black
    size_t ci = (8 * 16 + 8) * 4;
    EXPECT_LE(pixels[ci + 0], 5u);
    EXPECT_LE(pixels[ci + 1], 5u);
    EXPECT_LE(pixels[ci + 2], 5u);
    EXPECT_LE(pixels[ci + 3], 5u);

    redTex.destroy();
    compositor.shutdown();
}

// ── Compositor: additive blend ──────────────────────────────────────────────

TEST_F(CompositorTest, GPU_Compositor_AddBlend)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto redTex  = createSolidTexture(16, 16, 128, 0, 0, 255);
    auto blueTex = createSolidTexture(16, 16, 0, 0, 128, 255);

    std::vector<rt::CompositorLayer> layers(2);
    layers[0].textureInfo = redTex.descriptorInfo();
    layers[0].transform   = rt::Compositor::identityTransform();
    layers[0].opacity     = 1.0f;
    layers[0].blendMode   = rt::BlendMode::Normal;
    layers[0].enabled     = true;

    layers[1].textureInfo = blueTex.descriptorInfo();
    layers[1].transform   = rt::Compositor::identityTransform();
    layers[1].opacity     = 1.0f;
    layers[1].blendMode   = rt::BlendMode::Add;
    layers[1].enabled     = true;

    compositor.setLayers(layers);
    ASSERT_TRUE(compositor.compositeSync());

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(compositor.readbackOutput(pixels));

    // Additive blend: R=128+0, G=0, B=0+128 → should have both red and blue
    size_t ci = (8 * 16 + 8) * 4;
    EXPECT_GE(pixels[ci + 0], 100u);  // R significant
    EXPECT_GE(pixels[ci + 2], 100u);  // B significant

    redTex.destroy();
    blueTex.destroy();
    compositor.shutdown();
}

// ── Compositor: clearLayers ─────────────────────────────────────────────────

TEST_F(CompositorTest, GPU_Compositor_ClearLayers)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto tex = createSolidTexture(16, 16, 255, 255, 255, 255);

    std::vector<rt::CompositorLayer> layers(1);
    layers[0].textureInfo = tex.descriptorInfo();
    layers[0].transform   = rt::Compositor::identityTransform();
    layers[0].opacity     = 1.0f;
    layers[0].enabled     = true;

    compositor.setLayers(layers);
    EXPECT_EQ(compositor.layerCount(), 1u);

    compositor.clearLayers();
    EXPECT_EQ(compositor.layerCount(), 0u);

    tex.destroy();
    compositor.shutdown();
}

// ── Compositor: resize ──────────────────────────────────────────────────────

TEST_F(CompositorTest, GPU_Compositor_Resize)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 32;
    cfg.outputHeight = 32;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    EXPECT_EQ(compositor.outputWidth(), 32u);
    EXPECT_EQ(compositor.outputHeight(), 32u);

    ASSERT_TRUE(compositor.resize(64, 48));
    EXPECT_EQ(compositor.outputWidth(), 64u);
    EXPECT_EQ(compositor.outputHeight(), 48u);

    // Same size should be a no-op
    ASSERT_TRUE(compositor.resize(64, 48));

    compositor.shutdown();
}

// ── Compositor: stats ───────────────────────────────────────────────────────

TEST_F(CompositorTest, GPU_Compositor_Stats)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto tex = createSolidTexture(16, 16, 255, 0, 0, 255);

    std::vector<rt::CompositorLayer> layers(2);
    layers[0].textureInfo = tex.descriptorInfo();
    layers[0].transform   = rt::Compositor::identityTransform();
    layers[0].opacity     = 1.0f;
    layers[0].enabled     = true;

    layers[1].textureInfo = tex.descriptorInfo();
    layers[1].enabled     = false; // disabled

    compositor.setLayers(layers);
    ASSERT_TRUE(compositor.compositeSync());

    auto stats = compositor.stats();
    EXPECT_EQ(stats.layerCount, 2u);
    EXPECT_EQ(stats.enabledLayers, 1u);
    EXPECT_EQ(stats.outputWidth, 16u);
    EXPECT_EQ(stats.outputHeight, 16u);
    EXPECT_GE(stats.gpuTimeMs, 0.0f);  // Should have some timing

    tex.destroy();
    compositor.shutdown();
}

// ── Compositor: output descriptor info ──────────────────────────────────────

TEST_F(CompositorTest, GPU_Compositor_OutputDescriptor)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto info = compositor.outputDescriptorInfo();
    EXPECT_NE(info.imageView, VK_NULL_HANDLE);
    EXPECT_NE(info.sampler, VK_NULL_HANDLE);
    EXPECT_EQ(info.imageLayout, VK_IMAGE_LAYOUT_GENERAL);

    compositor.shutdown();
}

// ═════════════════════════════════════════════════════════════════════════════
//  TRANSITION RENDERER GPU TESTS
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(CompositorTest, GPU_Transition_InitShutdown)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 32;
    cfg.outputHeight = 32;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));
    EXPECT_TRUE(transition.isInitialized());

    transition.shutdown();
    EXPECT_FALSE(transition.isInitialized());
}

TEST_F(CompositorTest, GPU_Transition_Dissolve_Start)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto redTex  = createSolidTexture(16, 16, 255, 0, 0, 255);
    auto blueTex = createSolidTexture(16, 16, 0, 0, 255, 255);

    // Progress = 0: should show 100% A (red)
    ASSERT_TRUE(transition.renderSync(
        rt::TransitionSourceInfo{redTex.descriptorInfo()}, rt::TransitionSourceInfo{blueTex.descriptorInfo()},
        rt::GpuTransitionType::Dissolve, 0.0f));

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(transition.readbackOutput(pixels));

    size_t ci = (8 * 16 + 8) * 4;
    EXPECT_GE(pixels[ci + 0], 250u);  // Red
    EXPECT_LE(pixels[ci + 2], 5u);    // No blue

    redTex.destroy();
    blueTex.destroy();
    transition.shutdown();
}

TEST_F(CompositorTest, GPU_Transition_Dissolve_End)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto redTex  = createSolidTexture(16, 16, 255, 0, 0, 255);
    auto blueTex = createSolidTexture(16, 16, 0, 0, 255, 255);

    // Progress = 1: should show 100% B (blue)
    ASSERT_TRUE(transition.renderSync(
        rt::TransitionSourceInfo{redTex.descriptorInfo()}, rt::TransitionSourceInfo{blueTex.descriptorInfo()},
        rt::GpuTransitionType::Dissolve, 1.0f));

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(transition.readbackOutput(pixels));

    size_t ci = (8 * 16 + 8) * 4;
    EXPECT_LE(pixels[ci + 0], 5u);    // No red
    EXPECT_GE(pixels[ci + 2], 250u);  // Blue

    redTex.destroy();
    blueTex.destroy();
    transition.shutdown();
}

TEST_F(CompositorTest, GPU_Transition_Dissolve_Mid)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto redTex  = createSolidTexture(16, 16, 255, 0, 0, 255);
    auto blueTex = createSolidTexture(16, 16, 0, 0, 255, 255);

    // Progress = 0.5: should be a mix
    ASSERT_TRUE(transition.renderSync(
        rt::TransitionSourceInfo{redTex.descriptorInfo()}, rt::TransitionSourceInfo{blueTex.descriptorInfo()},
        rt::GpuTransitionType::Dissolve, 0.5f));

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(transition.readbackOutput(pixels));

    size_t ci = (8 * 16 + 8) * 4;
    // Both R and B should be approximately half
    EXPECT_NEAR(pixels[ci + 0], 128u, 20u);  // R ≈ 50%
    EXPECT_NEAR(pixels[ci + 2], 128u, 20u);  // B ≈ 50%

    redTex.destroy();
    blueTex.destroy();
    transition.shutdown();
}

// Every transition has to blend the clips as the compositor would draw them
// outside it, so a clip's opacity mask must hold from the first frame to the
// last. It used to be dropped, and the masked clip popped in at the end.
TEST_F(CompositorTest, GPU_Transition_EveryTypeKeepsClipMasks)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;
    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto redTex   = createSolidTexture(16, 16, 255, 0, 0, 255);
    auto blueTex  = createSolidTexture(16, 16, 0, 0, 255, 255);
    auto halfMask = createSolidTexture(16, 16, 128, 128, 128, 255);
    auto hideMask = createSolidTexture(16, 16, 0, 0, 0, 255);

    rt::TransitionSourceInfo red{redTex.descriptorInfo()};
    rt::TransitionSourceInfo blue{blueTex.descriptorInfo()};
    auto masked = [](rt::TransitionSourceInfo src, const rt::Texture& mask) {
        src.hasMask  = true;
        src.maskInfo = mask.descriptorInfo();
        return src;
    };
    const size_t ci = (8 * 16 + 8) * 4;
    std::vector<uint8_t> px;

    for (int type = 0;
         type <= static_cast<int>(rt::GpuTransitionType::GradientWipe); ++type) {
        SCOPED_TRACE("transition type " + std::to_string(type));
        const auto gt = static_cast<rt::GpuTransitionType>(type);
        // The last frame is clip B through its mask.
        ASSERT_TRUE(transition.renderSync(red, masked(blue, halfMask), gt, 1.0f));
        ASSERT_TRUE(transition.readbackOutput(px));
        EXPECT_NEAR(px[ci + 3], 128, 2);
        EXPECT_GE(px[ci + 2], 250u);
        // The first frame is clip A through its mask.
        ASSERT_TRUE(transition.renderSync(masked(red, halfMask), blue, gt, 0.0f));
        ASSERT_TRUE(transition.readbackOutput(px));
        EXPECT_NEAR(px[ci + 3], 128, 2);
        EXPECT_GE(px[ci + 0], 250u);
    }

    // Where B is masked out, A fades away without picking up B's colour.
    for (const auto gt : {rt::GpuTransitionType::Dissolve,
                          rt::GpuTransitionType::FilmDissolve,
                          rt::GpuTransitionType::AdditiveDissolve}) {
        SCOPED_TRACE("dissolve type " + std::to_string(static_cast<int>(gt)));
        ASSERT_TRUE(transition.renderSync(red, masked(blue, hideMask), gt, 0.5f));
        ASSERT_TRUE(transition.readbackOutput(px));
        EXPECT_NEAR(px[ci + 3], 128, 2);
        EXPECT_GE(px[ci + 0], 250u);
        EXPECT_LE(px[ci + 2], 2u);
    }

    redTex.destroy();
    blueTex.destroy();
    halfMask.destroy();
    hideMask.destroy();
    transition.shutdown();
}

// The other per-clip state a transition has to apply itself.
TEST_F(CompositorTest, GPU_Transition_KeepsOpacityAlphaFormatAndChannelOrder)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;
    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));
    auto redTex  = createSolidTexture(16, 16, 255, 0, 0, 255);
    // Half-transparent bright red with premultiplied alpha.
    auto pmaTex  = createSolidTexture(16, 16, 128, 0, 0, 128);
    auto blueTex = createSolidTexture(16, 16, 0, 0, 255, 255);

    const size_t ci = (8 * 16 + 8) * 4;
    std::vector<uint8_t> px;
    auto renderA = [&](const rt::TransitionSourceInfo& a) {
        return transition.renderSync(
                   a, rt::TransitionSourceInfo{blueTex.descriptorInfo()},
                   rt::GpuTransitionType::Dissolve, 0.0f) &&
               transition.readbackOutput(px);
    };

    rt::TransitionSourceInfo a{redTex.descriptorInfo()};
    a.opacity = 0.25f;
    ASSERT_TRUE(renderA(a));
    EXPECT_NEAR(px[ci + 3], 64, 2);
    EXPECT_GE(px[ci + 0], 250u);

    a = rt::TransitionSourceInfo{pmaTex.descriptorInfo()};
    a.isPMA = true;
    ASSERT_TRUE(renderA(a));
    EXPECT_NEAR(px[ci + 3], 128, 2);
    EXPECT_GE(px[ci + 0], 250u) << "premultiplied colour was darkened twice";

    a = rt::TransitionSourceInfo{redTex.descriptorInfo()};
    a.needsSwapRB = true;
    ASSERT_TRUE(renderA(a));
    EXPECT_LE(px[ci + 0], 2u);
    EXPECT_GE(px[ci + 2], 250u);

    a = rt::TransitionSourceInfo{redTex.descriptorInfo()};
    a.content = glm::vec4(0.0f, 0.0f, 0.25f, 1.0f);
    ASSERT_TRUE(renderA(a));
    EXPECT_EQ(px[ci + 3], 0u) << "drawn outside the clip's content bounds";

    redTex.destroy();
    pmaTex.destroy();
    blueTex.destroy();
    transition.shutdown();
}

TEST_F(CompositorTest, GPU_Transition_TwoIndependentDissolvesInOneSubmission)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto redTex   = createSolidTexture(16, 16, 255, 0, 0, 255);
    auto blueTex  = createSolidTexture(16, 16, 0, 0, 255, 255);
    auto whiteTex = createSolidTexture(16, 16, 255, 255, 255, 255);
    auto greenTex = createSolidTexture(16, 16, 0, 255, 0, 255);

    // Record both dissolves before submitting, matching two connected clip
    // pairs on different tracks in one composite frame.
    VkCommandBuffer cmd = g_vk->cmdPool.beginSingleTime();
    ASSERT_TRUE(transition.render(
        cmd,
        rt::TransitionSourceInfo{redTex.descriptorInfo()},
        rt::TransitionSourceInfo{blueTex.descriptorInfo()},
        rt::GpuTransitionType::Dissolve, 0.5f,
        -1, 0.0f, -1.0f, 0, 0));
    ASSERT_TRUE(transition.render(
        cmd,
        rt::TransitionSourceInfo{whiteTex.descriptorInfo()},
        rt::TransitionSourceInfo{greenTex.descriptorInfo()},
        rt::GpuTransitionType::Dissolve, 0.25f,
        -1, 0.0f, -1.0f, 0, 1));
    g_vk->cmdPool.endSingleTime(cmd, g_vk->device.graphicsQueue());

    std::vector<uint8_t> first;
    std::vector<uint8_t> second;
    ASSERT_TRUE(transition.readbackOutput(first, 0, 0));
    ASSERT_TRUE(transition.readbackOutput(second, 0, 1));

    const size_t ci = (8 * 16 + 8) * 4;
    EXPECT_NEAR(first[ci + 0], 128u, 20u);
    EXPECT_LE(first[ci + 1], 5u);
    EXPECT_NEAR(first[ci + 2], 128u, 20u);

    EXPECT_NEAR(second[ci + 0], 191u, 20u);
    EXPECT_GE(second[ci + 1], 250u);
    EXPECT_NEAR(second[ci + 2], 191u, 20u);

    redTex.destroy();
    blueTex.destroy();
    whiteTex.destroy();
    greenTex.destroy();
    transition.shutdown();
}

TEST_F(CompositorTest, GPU_Transition_FadeBlack_Start)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto whiteTex = createSolidTexture(16, 16, 255, 255, 255, 255);
    auto greenTex = createSolidTexture(16, 16, 0, 255, 0, 255);

    // Progress = 0: should show 100% A (white)
    ASSERT_TRUE(transition.renderSync(
        rt::TransitionSourceInfo{whiteTex.descriptorInfo()}, rt::TransitionSourceInfo{greenTex.descriptorInfo()},
        rt::GpuTransitionType::FadeBlack, 0.0f));

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(transition.readbackOutput(pixels));

    size_t ci = (8 * 16 + 8) * 4;
    EXPECT_GE(pixels[ci + 0], 250u);  // R ≈ 255
    EXPECT_GE(pixels[ci + 1], 250u);  // G ≈ 255
    EXPECT_GE(pixels[ci + 2], 250u);  // B ≈ 255

    whiteTex.destroy();
    greenTex.destroy();
    transition.shutdown();
}

TEST_F(CompositorTest, GPU_Transition_FadeBlack_Mid)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto whiteTex = createSolidTexture(16, 16, 255, 255, 255, 255);
    auto greenTex = createSolidTexture(16, 16, 0, 255, 0, 255);

    // Progress = 0.5: should be fully black
    ASSERT_TRUE(transition.renderSync(
        rt::TransitionSourceInfo{whiteTex.descriptorInfo()}, rt::TransitionSourceInfo{greenTex.descriptorInfo()},
        rt::GpuTransitionType::FadeBlack, 0.5f));

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(transition.readbackOutput(pixels));

    size_t ci = (8 * 16 + 8) * 4;
    EXPECT_LE(pixels[ci + 0], 5u);  // R ≈ 0
    EXPECT_LE(pixels[ci + 1], 5u);  // G ≈ 0
    EXPECT_LE(pixels[ci + 2], 5u);  // B ≈ 0

    whiteTex.destroy();
    greenTex.destroy();
    transition.shutdown();
}

TEST_F(CompositorTest, GPU_Transition_FadeBlack_End)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto whiteTex = createSolidTexture(16, 16, 255, 255, 255, 255);
    auto greenTex = createSolidTexture(16, 16, 0, 255, 0, 255);

    // Progress = 1: should show 100% B (green)
    ASSERT_TRUE(transition.renderSync(
        rt::TransitionSourceInfo{whiteTex.descriptorInfo()}, rt::TransitionSourceInfo{greenTex.descriptorInfo()},
        rt::GpuTransitionType::FadeBlack, 1.0f));

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(transition.readbackOutput(pixels));

    size_t ci = (8 * 16 + 8) * 4;
    EXPECT_LE(pixels[ci + 0], 5u);    // R ≈ 0
    EXPECT_GE(pixels[ci + 1], 250u);  // G ≈ 255
    EXPECT_LE(pixels[ci + 2], 5u);    // B ≈ 0

    whiteTex.destroy();
    greenTex.destroy();
    transition.shutdown();
}

TEST_F(CompositorTest, GPU_Transition_Wipe)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 64;
    cfg.outputHeight = 64;
    cfg.wipeSoftness = 0.01f; // Very sharp edge for testing

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto redTex  = createSolidTexture(64, 64, 255, 0, 0, 255);
    auto blueTex = createSolidTexture(64, 64, 0, 0, 255, 255);

    // Wipe right at 50%: left half should be B (blue), right half should be A (red)
    ASSERT_TRUE(transition.renderSync(
        rt::TransitionSourceInfo{redTex.descriptorInfo()}, rt::TransitionSourceInfo{blueTex.descriptorInfo()},
        rt::GpuTransitionType::WipeRight, 0.5f));

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(transition.readbackOutput(pixels));

    // Check left quarter (should be mostly blue = source B revealed)
    size_t leftIdx = (32 * 64 + 8) * 4;
    EXPECT_LE(pixels[leftIdx + 0], 30u);    // Low red
    EXPECT_GE(pixels[leftIdx + 2], 220u);   // High blue

    // Check right quarter (should be mostly red = source A still visible)
    size_t rightIdx = (32 * 64 + 56) * 4;
    EXPECT_GE(pixels[rightIdx + 0], 220u);  // High red
    EXPECT_LE(pixels[rightIdx + 2], 30u);   // Low blue

    redTex.destroy();
    blueTex.destroy();
    transition.shutdown();
}

TEST_F(CompositorTest, GPU_Transition_Resize)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 32;
    cfg.outputHeight = 32;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    EXPECT_EQ(transition.outputWidth(), 32u);
    EXPECT_EQ(transition.outputHeight(), 32u);

    ASSERT_TRUE(transition.resize(64, 48));
    EXPECT_EQ(transition.outputWidth(), 64u);
    EXPECT_EQ(transition.outputHeight(), 48u);

    transition.shutdown();
}

TEST_F(CompositorTest, GPU_Transition_Stats)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto texA = createSolidTexture(16, 16, 255, 0, 0, 255);
    auto texB = createSolidTexture(16, 16, 0, 255, 0, 255);

    ASSERT_TRUE(transition.renderSync(
        rt::TransitionSourceInfo{texA.descriptorInfo()}, rt::TransitionSourceInfo{texB.descriptorInfo()},
        rt::GpuTransitionType::Dissolve, 0.3f));

    auto stats = transition.stats();
    EXPECT_EQ(stats.type, rt::GpuTransitionType::Dissolve);
    EXPECT_NEAR(stats.progress, 0.3f, 0.01f);
    EXPECT_GE(stats.gpuTimeMs, 0.0f);

    texA.destroy();
    texB.destroy();
    transition.shutdown();
}

TEST_F(CompositorTest, GPU_Transition_OutputDescriptor)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto info = transition.outputDescriptorInfo();
    EXPECT_NE(info.imageView, VK_NULL_HANDLE);
    EXPECT_NE(info.sampler, VK_NULL_HANDLE);

    transition.shutdown();
}

// ═════════════════════════════════════════════════════════════════════════════
//  COMPOSITOR INTEGRATION TESTS
// ═════════════════════════════════════════════════════════════════════════════

TEST_F(CompositorTest, GPU_Compositor_MultiBlendModes)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto grayTex = createSolidTexture(16, 16, 128, 128, 128, 255);

    // Test each blend mode compiles and runs without error
    rt::BlendMode modes[] = {
        rt::BlendMode::Normal,
        rt::BlendMode::Multiply,
        rt::BlendMode::Screen,
        rt::BlendMode::Add
    };

    for (auto mode : modes)
    {
        std::vector<rt::CompositorLayer> layers(2);
        layers[0].textureInfo = grayTex.descriptorInfo();
        layers[0].transform   = rt::Compositor::identityTransform();
        layers[0].opacity     = 1.0f;
        layers[0].blendMode   = rt::BlendMode::Normal;
        layers[0].enabled     = true;

        layers[1].textureInfo = grayTex.descriptorInfo();
        layers[1].transform   = rt::Compositor::identityTransform();
        layers[1].opacity     = 1.0f;
        layers[1].blendMode   = mode;
        layers[1].enabled     = true;

        compositor.setLayers(layers);
        ASSERT_TRUE(compositor.compositeSync())
            << "Failed for blend mode " << static_cast<int>(mode);

        std::vector<uint8_t> pixels;
        ASSERT_TRUE(compositor.readbackOutput(pixels));
        EXPECT_EQ(pixels.size(), 16u * 16u * 4u);
    }

    grayTex.destroy();
    compositor.shutdown();
}

TEST_F(CompositorTest, GPU_Compositor_MaxLayers)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::Compositor compositor;
    rt::CompositorConfig cfg;
    cfg.outputWidth  = 8;
    cfg.outputHeight = 8;

    ASSERT_TRUE(compositor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto tex = createSolidTexture(8, 8, 10, 10, 10, 255);

    // Fill all 32 layers
    std::vector<rt::CompositorLayer> layers(rt::kMaxCompositorLayers);
    for (auto& layer : layers)
    {
        layer.textureInfo = tex.descriptorInfo();
        layer.transform   = rt::Compositor::identityTransform();
        layer.opacity     = 1.0f;
        layer.blendMode   = rt::BlendMode::Normal;
        layer.enabled     = true;
    }

    compositor.setLayers(layers);
    EXPECT_EQ(compositor.layerCount(), rt::kMaxCompositorLayers);

    ASSERT_TRUE(compositor.compositeSync());

    std::vector<uint8_t> pixels;
    ASSERT_TRUE(compositor.readbackOutput(pixels));
    EXPECT_EQ(pixels.size(), 8u * 8u * 4u);

    tex.destroy();
    compositor.shutdown();
}

TEST_F(CompositorTest, GPU_AllTransitionTypes)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";

    rt::TransitionRenderer transition;
    rt::TransitionConfig cfg;
    cfg.outputWidth  = 16;
    cfg.outputHeight = 16;

    ASSERT_TRUE(transition.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                                g_vk->device.graphicsQueue(), cfg));

    auto texA = createSolidTexture(16, 16, 255, 0, 0, 255);
    auto texB = createSolidTexture(16, 16, 0, 0, 255, 255);

    rt::GpuTransitionType types[] = {
        rt::GpuTransitionType::Dissolve,
        rt::GpuTransitionType::FadeBlack,
        rt::GpuTransitionType::WipeLeft,
        rt::GpuTransitionType::WipeRight,
        rt::GpuTransitionType::WipeUp,
        rt::GpuTransitionType::WipeDown,
    };

    for (auto type : types)
    {
        ASSERT_TRUE(transition.renderSync(
            rt::TransitionSourceInfo{texA.descriptorInfo()}, rt::TransitionSourceInfo{texB.descriptorInfo()},
            type, 0.5f))
            << "Failed for transition type " << static_cast<int>(type);

        std::vector<uint8_t> pixels;
        ASSERT_TRUE(transition.readbackOutput(pixels));
        EXPECT_EQ(pixels.size(), 16u * 16u * 4u);
    }

    texA.destroy();
    texB.destroy();
    transition.shutdown();
}

// ── Premiere-parity effect batch (2026-11): shader behaviour on the GPU ─────

namespace {

struct ParityRig
{
    static constexpr uint32_t W = 64, H = 64;
    std::vector<uint8_t> src;
    rt::Texture tex;
    rt::EffectProcessor processor;
    bool ok{false};

    /// RGB gradient with an opaque centre square on a transparent border
    /// (the border lets Drop Shadow show).
    ParityRig()
    {
        src.resize(static_cast<size_t>(W) * H * 4);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const size_t i = (static_cast<size_t>(y) * W + x) * 4;
                src[i]     = static_cast<uint8_t>(x * 4);
                src[i + 1] = static_cast<uint8_t>(y * 4);
                src[i + 2] = static_cast<uint8_t>(255 - x * 2);
                const bool inside = x >= 16 && x < 48 && y >= 16 && y < 48;
                src[i + 3] = inside ? 255 : 0;
            }
        tex = createRgbaTexture(W, H, src);
        rt::EffectProcessorConfig cfg;
        cfg.width = W;
        cfg.height = H;
        ok = processor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                            g_vk->device.graphicsQueue(), cfg);
    }
    ~ParityRig()
    {
        tex.destroy();
        processor.shutdown();
    }

    /// Run one effect (params overridden by index) at clip-local `tick`.
    bool run(rt::EffectType type, std::initializer_list<std::pair<size_t, float>> overrides,
             std::vector<uint8_t>& out, int64_t tick = 0)
    {
        rt::EffectStack stack;
        auto fx = rt::createEffect(type);
        for (const auto& [index, value] : overrides)
            fx->param(index).track.setDefaultValue(value);
        stack.addEffect(std::move(fx));
        return processor.processSync(tex.descriptorInfo(), stack.evaluate(tick))
            && processor.readbackOutput(out) && out.size() == src.size();
    }

    static size_t at(uint32_t x, uint32_t y) { return (static_cast<size_t>(y) * W + x) * 4; }
};

} // namespace

TEST_F(CompositorTest, GPU_ParityEffectsAllRunAtDefaults)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";
    ParityRig rig;
    ASSERT_TRUE(rig.ok);
    for (int t = static_cast<int>(rt::EffectType::LensChromaticAberration);
         t < static_cast<int>(rt::EffectType::Count); ++t) {
        const auto type = static_cast<rt::EffectType>(t);
        if (rt::effectDef(type).has(rt::EffectFlag::TimeOnly)) continue;   // no GPU pass
        SCOPED_TRACE(rt::effectTypeName(type));
        std::vector<uint8_t> out;
        EXPECT_TRUE(rig.run(type, {}, out));
    }
}

TEST_F(CompositorTest, GPU_ParityColorEffectsMatchTheirFormulas)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";
    ParityRig rig;
    ASSERT_TRUE(rig.ok);
    std::vector<uint8_t> out;

    // Invert RGB: 255 - x, alpha untouched.
    ASSERT_TRUE(rig.run(rt::EffectType::Invert, {}, out));
    for (uint32_t x = 16; x < 48; x += 5) {
        const size_t i = ParityRig::at(x, 30);
        for (int c = 0; c < 3; ++c) EXPECT_NEAR(out[i + c], 255 - rig.src[i + c], 1);
        EXPECT_EQ(out[i + 3], rig.src[i + 3]);
    }

    // Black & White: neutral grey.
    ASSERT_TRUE(rig.run(rt::EffectType::BlackAndWhite, {}, out));
    for (uint32_t x = 16; x < 48; x += 5) {
        const size_t i = ParityRig::at(x, 30);
        EXPECT_NEAR(out[i], out[i + 1], 1);
        EXPECT_NEAR(out[i + 1], out[i + 2], 1);
    }

    // Threshold: only black or white.
    ASSERT_TRUE(rig.run(rt::EffectType::Threshold, {}, out));
    for (size_t i = 0; i < out.size(); i += 4)
        for (int c = 0; c < 3; ++c) EXPECT_TRUE(out[i + c] == 0 || out[i + c] == 255);

    // Leave Color (red, by hue): a strongly blue pixel is decoloured.
    ASSERT_TRUE(rig.run(rt::EffectType::LeaveColor, {}, out));
    {
        const size_t i = ParityRig::at(16, 16);   // r=64 g=64 b=223: blue
        EXPECT_NEAR(out[i], out[i + 2], 2);
    }
}

TEST_F(CompositorTest, GPU_ParityGeometryEffectsMoveThePixelsTheyShould)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";
    ParityRig rig;
    ASSERT_TRUE(rig.ok);
    std::vector<uint8_t> out;
    constexpr uint32_t W = ParityRig::W;

    // Offset by +50 % X: output(x) = input(x - W/2), wrapping.
    ASSERT_TRUE(rig.run(rt::EffectType::Offset, {{1, 50.0f}}, out));
    for (uint32_t x = 0; x < W; x += 7) {
        const size_t o = ParityRig::at(x, 30);
        const size_t s = ParityRig::at((x + W / 2) % W, 30);
        for (int c = 0; c < 4; ++c) EXPECT_NEAR(out[o + c], rig.src[s + c], 1) << x;
    }

    // Mosaic 8x8: every pixel in a block has the same colour.
    ASSERT_TRUE(rig.run(rt::EffectType::Mosaic, {{0, 8.0f}, {1, 8.0f}, {2, 1.0f}}, out));
    for (uint32_t y = 0; y < 8; ++y)
        for (uint32_t x = 0; x < 8; ++x)
            for (int c = 0; c < 4; ++c)
                EXPECT_EQ(out[ParityRig::at(16 + x, 16 + y) + c], out[ParityRig::at(16, 16) + c]);

    // Mirror at the centre, angle 0: the right half reflects the left.
    ASSERT_TRUE(rig.run(rt::EffectType::Mirror, {}, out));
    for (uint32_t x = W / 2 + 2; x < W; x += 5) {
        const size_t o = ParityRig::at(x, 30);
        const size_t s = ParityRig::at(W - 1 - x, 30);
        for (int c = 0; c < 4; ++c) EXPECT_NEAR(out[o + c], rig.src[s + c], 2) << x;
    }

    // Lens Distortion at curvature 0 is the identity.
    ASSERT_TRUE(rig.run(rt::EffectType::LensDistortion, {}, out));
    for (size_t i = 0; i < out.size(); ++i) ASSERT_NEAR(out[i], rig.src[i], 1) << i;

    // Chromatic Aberration leaves the centre alone and splits the edges.
    ASSERT_TRUE(rig.run(rt::EffectType::LensChromaticAberration, {{0, 20.0f}}, out));
    {
        const size_t c = ParityRig::at(32, 32);
        for (int k = 0; k < 3; ++k) EXPECT_NEAR(out[c + k], rig.src[c + k], 2);
        const size_t e = ParityRig::at(46, 32);   // near the square's right edge
        EXPECT_NE(out[e], rig.src[e]);
    }
}

TEST_F(CompositorTest, GPU_HologramTintsFadesAndOutlines)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";
    ParityRig rig;
    ASSERT_TRUE(rig.ok);
    std::vector<uint8_t> out;

    // Glitch off so nothing moves; everything else at defaults.
    ASSERT_TRUE(rig.run(rt::EffectType::Hologram, {{10, 0.0f}}, out));

    // Inside the square: see-through and turned cyan (blue well above red).
    const size_t in = ParityRig::at(32, 32);
    EXPECT_GT(out[in + 3], 80);
    EXPECT_LT(out[in + 3], 210);
    EXPECT_GT(out[in + 2], out[in] + 50);

    // Just outside the square's edge: the glowing outline.
    EXPECT_GT(out[ParityRig::at(50, 32) + 3], 20);

    // Far from the square: still fully transparent.
    EXPECT_EQ(out[ParityRig::at(2, 2) + 3], 0);
}

// Ghost: the body turns pale and see-through, and a soft halo glows just
// outside the silhouette but fades out further away.
TEST_F(CompositorTest, GPU_GhostPalesFadesAndGlows)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";
    ParityRig rig;
    ASSERT_TRUE(rig.ok);
    std::vector<uint8_t> out;

    // Pulse off so the clock does not matter; everything else at defaults.
    ASSERT_TRUE(rig.run(rt::EffectType::Ghost, {{9, 0.0f}}, out));

    // Inside the square: mostly solid but still see-through, and brighter.
    const size_t in = ParityRig::at(20, 32);       // source r=80 g=128 b=215
    EXPECT_GT(out[in + 3], 170);
    EXPECT_LT(out[in + 3], 240);
    EXPECT_GT(out[in], rig.src[in] + 40);
    EXPECT_GT(out[in + 2], 180);

    // Halo: strong right outside the edge, weaker further out, none far away.
    const int closeA = out[ParityRig::at(50, 32) + 3];
    const int farA = out[ParityRig::at(60, 32) + 3];
    EXPECT_GT(closeA, 60);
    EXPECT_LT(farA, closeA);
    EXPECT_EQ(out[ParityRig::at(1, 1) + 3], 0);
    // The halo is light-coloured.
    EXPECT_GT(out[ParityRig::at(50, 32) + 2], 200);

    // Glow 0: nothing outside the silhouette.
    ASSERT_TRUE(rig.run(rt::EffectType::Ghost, {{6, 0.0f}, {9, 0.0f}}, out));
    EXPECT_EQ(out[ParityRig::at(50, 32) + 3], 0);
}

// Message Window: hidden on the clip's first frame, then a window at the
// chosen position whose edge toward the middle of the frame recedes.
TEST_F(CompositorTest, GPU_MessageWindowPlacesTiltsAndOpens)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";
    ParityRig rig;
    ASSERT_TRUE(rig.ok);
    constexpr auto MW = rt::EffectType::MessageWindow;
    std::vector<uint8_t> out;
    auto opaqueInColumn = [&](uint32_t x) {
        int n = 0;
        for (uint32_t y = 0; y < ParityRig::H; ++y) n += out[ParityRig::at(x, y) + 3] > 8;
        return n;
    };
    auto opaqueInRow = [&](uint32_t y) {
        int n = 0;
        for (uint32_t x = 0; x < ParityRig::W; ++x) n += out[ParityRig::at(x, y) + 3] > 8;
        return n;
    };
    // 900 px wide at 1080p = 53 px of the 64 px test frame; no margins.
    const int64_t opened = rt::secondsToTicks(1.0);

    // First frame: the window has not opened yet.
    ASSERT_TRUE(rig.run(MW, {{1, 900.0f}, {3, 0.0f}, {4, 0.0f}}, out, 0));
    for (size_t i = 3; i < out.size(); i += 4) ASSERT_EQ(out[i], 0) << "pixel " << i / 4;

    // Top Left: turned like the game's window, the right edge recedes.
    ASSERT_TRUE(rig.run(MW, {{1, 900.0f}, {3, 0.0f}, {4, 0.0f}}, out, opened));
    EXPECT_GT(out[ParityRig::at(20, 15) + 3], 8);
    EXPECT_EQ(out[ParityRig::at(60, 60) + 3], 0);
    EXPECT_GT(opaqueInColumn(2), opaqueInColumn(36) + 2);

    // Top Right: the mirror image.
    ASSERT_TRUE(rig.run(MW, {{0, 2.0f}, {1, 900.0f}, {3, 0.0f}, {4, 0.0f}}, out, opened));
    EXPECT_EQ(out[ParityRig::at(3, 3) + 3], 0);
    EXPECT_GT(out[ParityRig::at(44, 15) + 3], 8);
    EXPECT_GT(opaqueInColumn(61), opaqueInColumn(27) + 2);

    // Bottom Center: tipped, so its top edge is narrower than its bottom.
    ASSERT_TRUE(rig.run(MW, {{0, 7.0f}, {1, 900.0f}, {3, 0.0f}, {4, 0.0f}}, out, opened));
    EXPECT_EQ(out[ParityRig::at(32, 3) + 3], 0);
    EXPECT_GT(opaqueInRow(62), opaqueInRow(34) + 2);

    // Center: flat and symmetric.
    ASSERT_TRUE(rig.run(MW, {{0, 4.0f}, {1, 900.0f}, {3, 0.0f}, {4, 0.0f}}, out, opened));
    EXPECT_NEAR(opaqueInColumn(10), opaqueInColumn(53), 1);
    EXPECT_GT(out[ParityRig::at(32, 32) + 3], 8);
    EXPECT_GT(opaqueInRow(18), 0);

    // Center + Margin Y: the margin moves it off the middle (+ = down).
    // 900 x 629 game px = 53 x 37 px; +300 px = 18 px lower.
    ASSERT_TRUE(rig.run(MW, {{0, 4.0f}, {1, 900.0f}, {3, 0.0f}, {4, 300.0f}}, out, opened));
    EXPECT_EQ(opaqueInRow(18), 0);
    EXPECT_GT(opaqueInRow(60), 0);

    // Animate None / Only Off: already open on the first frame.
    // Only On: still opens.
    for (const float mode : {3.0f, 2.0f}) {
        ASSERT_TRUE(rig.run(MW, {{1, 900.0f}, {3, 0.0f}, {4, 0.0f}, {21, mode}}, out, 0));
        EXPECT_GT(out[ParityRig::at(20, 15) + 3], 8) << "Animate " << mode;
    }
    ASSERT_TRUE(rig.run(MW, {{1, 900.0f}, {3, 0.0f}, {4, 0.0f}, {21, 1.0f}}, out, 0));
    for (size_t i = 3; i < out.size(); i += 4) ASSERT_EQ(out[i], 0) << "pixel " << i / 4;
}

// Look check, not a gate: renders a raw RGBA image through Message Window
// at 1920x1080 for every position and a few open-animation times.
//   ROUNDTABLE_MW_IN=portrait.rgba ROUNDTABLE_MW_SIZE=1254x1254
//   ROUNDTABLE_MW_OUT=<dir>  → <dir>/mw_<name>.rgba (1920x1080 RGBA)
//     --gtest_filter=CompositorTest.GPU_MessageWindowRenderFromEnvironment
TEST_F(CompositorTest, GPU_MessageWindowRenderFromEnvironment)
{
    const char* inPath = std::getenv("ROUNDTABLE_MW_IN");
    const char* size = std::getenv("ROUNDTABLE_MW_SIZE");
    const char* outDir = std::getenv("ROUNDTABLE_MW_OUT");
    if (!inPath || !size || !outDir)
        GTEST_SKIP() << "set ROUNDTABLE_MW_IN / ROUNDTABLE_MW_SIZE / ROUNDTABLE_MW_OUT";
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";
    uint32_t iw = 0, ih = 0;
    ASSERT_EQ(std::sscanf(size, "%ux%u", &iw, &ih), 2);
    std::ifstream in(inPath, std::ios::binary);
    std::vector<uint8_t> src((std::istreambuf_iterator<char>(in)), {});
    ASSERT_EQ(src.size(), static_cast<size_t>(iw) * ih * 4);
    rt::Texture tex = createRgbaTexture(iw, ih, src);
    rt::EffectProcessor processor;
    rt::EffectProcessorConfig cfg;
    cfg.width = 1920;
    cfg.height = 1080;
    ASSERT_TRUE(processor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                               g_vk->device.graphicsQueue(), cfg));
    auto render = [&](const std::string& name, float position, double seconds) {
        rt::EffectStack stack;
        auto fx = rt::createEffect(rt::EffectType::MessageWindow);
        fx->param(0).track.setDefaultValue(position);
        stack.addEffect(std::move(fx));
        std::vector<uint8_t> out;
        ASSERT_TRUE(processor.processSync(tex.descriptorInfo(),
                        stack.evaluate(rt::secondsToTicks(seconds), rt::secondsToTicks(6.0))));
        ASSERT_TRUE(processor.readbackOutput(out));
        std::ofstream(std::filesystem::path(outDir) / ("mw_" + name + ".rgba"),
                      std::ios::binary).write(reinterpret_cast<const char*>(out.data()),
                                              static_cast<std::streamsize>(out.size()));
    };
    for (int pos = 0; pos < 9; ++pos) render("pos" + std::to_string(pos), float(pos), 3.0);
    for (double s : {0.05, 0.13, 0.2, 0.3, 0.4, 5.85})
        render("t" + std::to_string(int(s * 100)), 0.0f, s);
    tex.destroy();
    processor.shutdown();
}

// Look check, not a gate: renders a 1920x1080 raw RGBA image through Ghost
// at defaults (two pulse phases) and with Fade Bottom.
//   ROUNDTABLE_GHOST_IN=chime.rgba  ROUNDTABLE_GHOST_OUT=<dir>
//     → <dir>/ghost_<name>.rgba (1920x1080 RGBA)
//     --gtest_filter=CompositorTest.GPU_GhostRenderFromEnvironment
TEST_F(CompositorTest, GPU_GhostRenderFromEnvironment)
{
    const char* inPath = std::getenv("ROUNDTABLE_GHOST_IN");
    const char* outDir = std::getenv("ROUNDTABLE_GHOST_OUT");
    if (!inPath || !outDir) GTEST_SKIP() << "set ROUNDTABLE_GHOST_IN / ROUNDTABLE_GHOST_OUT";
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";
    constexpr uint32_t W = 1920, H = 1080;
    std::ifstream in(inPath, std::ios::binary);
    std::vector<uint8_t> src((std::istreambuf_iterator<char>(in)), {});
    ASSERT_EQ(src.size(), static_cast<size_t>(W) * H * 4);
    rt::Texture tex = createRgbaTexture(W, H, src);
    rt::EffectProcessor processor;
    rt::EffectProcessorConfig cfg;
    cfg.width = W;
    cfg.height = H;
    ASSERT_TRUE(processor.init(g_vk->device, g_vk->allocator, g_vk->cmdPool,
                               g_vk->device.graphicsQueue(), cfg));
    auto render = [&](const std::string& name, double seconds,
                      std::initializer_list<std::pair<size_t, float>> overrides) {
        rt::EffectStack stack;
        auto fx = rt::createEffect(rt::EffectType::Ghost);
        for (const auto& [index, value] : overrides)
            fx->param(index).track.setDefaultValue(value);
        stack.addEffect(std::move(fx));
        std::vector<uint8_t> out;
        ASSERT_TRUE(processor.processSync(tex.descriptorInfo(),
                                          stack.evaluate(rt::secondsToTicks(seconds))));
        ASSERT_TRUE(processor.readbackOutput(out));
        std::ofstream(std::filesystem::path(outDir) / ("ghost_" + name + ".rgba"),
                      std::ios::binary).write(reinterpret_cast<const char*>(out.data()),
                                              static_cast<std::streamsize>(out.size()));
    };
    render("default_peak", 0.5, {});      // sin peak at 0.5 Hz
    render("default_low", 1.5, {});       // pulse trough
    render("fade", 0.5, {{12, 70.0f}});
    tex.destroy();
    processor.shutdown();
}

TEST_F(CompositorTest, GPU_ParityDropShadowAndStrobe)
{
    if (!hasGPU()) GTEST_SKIP() << "No Vulkan device";
    ParityRig rig;
    ASSERT_TRUE(rig.ok);
    std::vector<uint8_t> out;

    // Drop Shadow 135° (down-right), 6 px, hard: just outside the square's
    // bottom-right edge gets dark shadow; top-left outside stays clear.
    ASSERT_TRUE(rig.run(rt::EffectType::DropShadow,
                        {{3, 100.0f}, {5, 6.0f}, {6, 0.0f}}, out));
    {
        const size_t sh = ParityRig::at(50, 50);
        EXPECT_GT(out[sh + 3], 200);
        EXPECT_LT(out[sh], 10);
        EXPECT_EQ(out[ParityRig::at(12, 12) + 3], 0);
        const size_t in = ParityRig::at(30, 30);   // the clip itself is unchanged
        for (int c = 0; c < 4; ++c) EXPECT_NEAR(out[in + c], rig.src[in + c], 1);
    }

    // Strobe (white, 0.1 s every 1 s): on at t=0, off at t=0.5 s.
    ASSERT_TRUE(rig.run(rt::EffectType::StrobeLight, {}, out, 0));
    EXPECT_EQ(out[ParityRig::at(30, 30)], 255);
    EXPECT_EQ(out[ParityRig::at(30, 30) + 1], 255);
    ASSERT_TRUE(rig.run(rt::EffectType::StrobeLight, {}, out, rt::kTicksPerSecond / 2));
    for (int c = 0; c < 4; ++c)
        EXPECT_NEAR(out[ParityRig::at(30, 30) + c], rig.src[ParityRig::at(30, 30) + c], 1);
}
