/*
 * ShotComposerVideo.cpp - Video decoding, thumbnail extraction, and playback.
 * Split from ShotComposer.cpp.
 */

#include "panels/characters/ShotComposer.h"
#include "PathUtils.h"

#include "panels/characters/ShotComposerInternal.h"
#include "Theme.h"

#ifdef ROUNDTABLE_HAS_SPINE
#include "spine/ModelManager.h"
#include "spine/SpineEngine.h"
#include "spine/AnimationVideoCache.h"
#include "widgets/SpinePreviewWidget.h"
#endif

#ifdef ROUNDTABLE_HAS_FFMPEG
#include "decode/ConvertDecodedFrame.h"
#include "decode/VideoDecoder.h"
#include "cache/FrameCache.h"
#include "decode/PixelOps.h"
extern "C" {
#include <libswscale/swscale.h>
}
#endif

#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QProcess>
#include <QResizeEvent>
#include <QScrollArea>
#include <QShortcut>
#include <QSlider>
#include <QStandardPaths>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QJsonDocument>
#include <QJsonObject>
#include <QToolTip>
#include <QVBoxLayout>

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <set>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include <spdlog/spdlog.h>


namespace rt {

// ═════════════════════════════════════════════════════════════════════════════
// DecodedFrame → QImage conversion helper
// ═════════════════════════════════════════════════════════════════════════════
#ifdef ROUNDTABLE_HAS_FFMPEG
namespace {

/// The scaler of one clip. Clips can't share one: it holds the clip's colour
/// matrix, which isn't part of its key (SwsCacheRef).
struct PreviewScaler {
    PreviewScaler() = default;
    PreviewScaler(const PreviewScaler&) = delete;
    PreviewScaler& operator=(const PreviewScaler&) = delete;
    ~PreviewScaler() { sws_freeContext(static_cast<SwsContext*>(ctx)); }

    void* ctx{nullptr};
    int   srcW{0}, srcH{0}, srcFmt{-1}, dstW{0}, dstH{0};
};

/// The picture in the colours playback and export give it, at most 1920 a side
/// (so that a portrait 1080x1888 clip keeps its size).
QImage decodeFrameToQImage(DecodedFrame& df, VideoDecoder& decoder, PreviewScaler& scaler)
{
    // If hardware frame, transfer to CPU first
    DecodedFrame cpuFrame;
    DecodedFrame* src = &df;
    if (df.isHardware) {
        if (!decoder.transferHardwareFrame(df, cpuFrame))
            return {};
        src = &cpuFrame;
    }
    if (!src->data[0] || src->width == 0 || src->height == 0)
        return {};

    constexpr int kMaxSide = 1920;
    int dstW = static_cast<int>(src->width);
    int dstH = static_cast<int>(src->height);
    if (const int side = std::max(dstW, dstH); side > kMaxSide) {
        const double scale = static_cast<double>(kMaxSide) / side;
        dstW = std::max(1, static_cast<int>(dstW * scale));
        dstH = std::max(2, static_cast<int>(dstH * scale) & ~1);   // even: packed-alpha halves
    }

    CachedFrame converted;
    if (!convertDecodedToBgra(*src, resolveDecodedAvFormat(*src), dstW, dstH,
                              decoder.info(), /*sourceFile=*/{},   // the callers key green screens
                              {scaler.ctx, scaler.srcW, scaler.srcH, scaler.srcFmt,
                               scaler.dstW, scaler.dstH},
                              /*pool=*/nullptr, converted, /*swsThreads=*/4))
        return {};
    return QImage(converted.pixels.data(), dstW, dstH,
                  static_cast<qsizetype>(converted.stride), QImage::Format_ARGB32).copy();
}

} // namespace
#endif

// ═════════════════════════════════════════════════════════════════════════════
// Construction


QImage ShotComposer::extractVideoThumbnail(const std::string& path)
{
    // Check cache
    auto it = m_videoFrameCache.find(path);
    if (it != m_videoFrameCache.end())
        return it->second;

    const QImage frame = readFirstVideoFrame(QString::fromStdString(path));
    if (!frame.isNull())
        m_videoFrameCache[path] = frame;
    return frame;
}

QImage ShotComposer::readFirstVideoFrame(const QString& path)
{
    // Resolve video path to absolute (try .webm first, fall back to .mov)
    QString videoPath = path;
    auto resolveVideoPath = [](const QString& vp) -> QString {
        if (QFileInfo::exists(vp))
            return QFileInfo(vp).absoluteFilePath();
        QString alt = QApplication::applicationDirPath() + "/../../../" + vp;
        if (QFileInfo::exists(alt))
            return QFileInfo(alt).absoluteFilePath();
        return {};
    };

    QString resolved = resolveVideoPath(videoPath);
    // If not found, try .mov extension as fallback
    if (resolved.isEmpty()) {
        int dot = videoPath.lastIndexOf('.');
        if (dot >= 0) {
            QString movAlt = videoPath.left(dot) + ".mov";
            if (movAlt != videoPath)
                resolved = resolveVideoPath(movAlt);
        }
    }
    if (resolved.isEmpty()) {
        spdlog::error("ShotComposer: video file not found: '{}'", path.toStdString());
        return {};
    }
    videoPath = resolved;

    // Decode the first frame in-process (software decoder: one frame does
    // not pay for a GPU decoder). This used to run ffmpeg.exe on the UI
    // thread -- a process spawn plus a temp PNG round trip, waiting up to
    // 5 s to start and 15 s to finish, per thumbnail.
    QImage frame;
#ifdef ROUNDTABLE_HAS_FFMPEG
    {
        VideoDecoder decoder;
        if (decoder.open(utf8ToPath(videoPath.toStdString()), /*forceSoftware=*/true)) {
            DecodedFrame df;
            PreviewScaler scaler;
            if (decoder.decodeNext(df))
                frame = decodeFrameToQImage(df, decoder, scaler);
        } else {
            spdlog::warn("ShotComposer: cannot open '{}' for a thumbnail: {}",
                         videoPath.toStdString(), decoder.lastError());
        }
    }
#endif
    if (!frame.isNull()) {
        frame = frame.convertToFormat(QImage::Format_ARGB32);
        // Chroma-key generated H264_Green cache entries and legacy
        // GREEN-suffixed media so thumbnails never expose the key colour.
        if (isGreenScreenMediaPath(utf8ToPath(path.toStdString())))
            chromaKeyInPlace(frame.bits(),
                             static_cast<size_t>(frame.width()) * frame.height());
        spdlog::info("ShotComposer: extracted video thumbnail {}x{} from '{}'",
            frame.width(), frame.height(), path.toStdString());
    } else {
        spdlog::warn("ShotComposer: no thumbnail frame decoded from '{}'",
                     videoPath.toStdString());
    }
    return frame;
}

// ═════════════════════════════════════════════════════════════════════════════
// Video looping playback — uses VideoDecoder to decode frames in real-time
// ═════════════════════════════════════════════════════════════════════════════

ShotComposer::VideoPlaybackState::~VideoPlaybackState()
{
    // Wakes and joins the worker. If the worker itself dropped the last
    // reference, WorkerThread detaches instead of joining itself.
    workerThread.stop();
}

std::shared_ptr<ShotComposer::VideoPlaybackState>
ShotComposer::getOrCreateVideoPlayer(const std::string& path)
{
#ifdef ROUNDTABLE_HAS_FFMPEG
    auto it = m_videoPlayers.find(path);
    if (it != m_videoPlayers.end() && it->second->decoder && it->second->decoder->isOpen())
        return it->second;
    // Replaced below: its worker holds the state while it waits, so it must
    // be stopped or it waits forever.
    if (it != m_videoPlayers.end() && it->second)
        it->second->workerThread.stop();

    // Resolve the video file path — use as-is (no forced .mov extension).
    QString qpath = QString::fromStdString(path);

    QString fileName = QFileInfo(qpath).fileName();
    QString appDir  = QApplication::applicationDirPath() + "/../../../";

    // Search order: direct path, assets/videos/, app-relative paths
    QStringList searchPaths = {
        qpath,
        QString("assets/videos/%1").arg(fileName),
        appDir + qpath,
        appDir + "assets/videos/" + fileName,
    };
    std::filesystem::path resolvedPath;
    for (const auto& sp : searchPaths) {
        if (QFileInfo::exists(sp)) {
            resolvedPath = sp.toStdString();
            break;
        }
    }
    if (resolvedPath.empty()) {
        spdlog::warn("ShotComposer: video file not found for '{}'", path);
        return nullptr;
    }

    auto state = std::make_shared<VideoPlaybackState>();
    state->decoder = std::make_unique<VideoDecoder>();
    if (!state->decoder->open(resolvedPath)) {
        spdlog::error("ShotComposer: failed to open video '{}': {}",
                      path, state->decoder->lastError());
        return nullptr;
    }

    state->needsChromaKey = isGreenScreenMediaPath(resolvedPath);

    const auto& info = state->decoder->info();
    state->duration = info.duration;
    state->fps = info.fps > 0 ? info.fps : 30.0;
    state->currentTime = 0.0;

    // Decode the first frame
    DecodedFrame df;
    if (state->decoder->decodeNext(df)) {
        PreviewScaler scaler;
        QImage firstFrame = decodeFrameToQImage(df, *state->decoder, scaler);
        if (!firstFrame.isNull()) {
            // Unpack packed-alpha immediately so the initial display is correct
            if (firstFrame.height() > firstFrame.width() &&
                (firstFrame.height() % 2 == 0) &&
                firstFrame.height() >= firstFrame.width() * 1.8) {
                firstFrame = unpackPackedAlpha(firstFrame.bits(),
                    static_cast<uint32_t>(firstFrame.width()),
                    static_cast<uint32_t>(firstFrame.height()));
            }
            // Chroma-key green-screen media
            if (state->needsChromaKey) {
                chromaKeyInPlace(firstFrame.bits(),
                    static_cast<size_t>(firstFrame.width()) * firstFrame.height());
            }
        }
        state->lastFrame = std::move(firstFrame);
    }

    spdlog::info("ShotComposer: opened video player for '{}' — {:.1f}s @ {:.1f}fps",
                 path, state->duration, state->fps);

    // Launch a persistent worker thread for this video player.
    // It sleeps until woken by advanceVideoPlayer(), decodes one frame,
    // then goes back to sleep. No per-frame thread creation overhead.
    std::weak_ptr<VideoPlaybackState> wp = state;
    state->workerThread.start("Shot composer video", [wp](std::stop_token stop) {
        PreviewScaler scaler;
        while (true) {
            auto sp = wp.lock();
            if (!sp) return;

            // Wait until signalled to decode (or stopped)
            {
                std::unique_lock<std::mutex> lk(sp->workerMutex);
                sp->wakeWorker.wait(lk, stop, [&sp]() {
                    return sp->decoding.load(std::memory_order_acquire);
                });
            }

            if (stop.stop_requested())
                return;

            if (!sp->decoder) {
                sp->decoding.store(false, std::memory_order_release);
                continue;
            }

            DecodedFrame df;
            bool ok = sp->decoder->decodeNext(df);
            if (!ok) {
                // EOF — loop
                sp->decoder->seek(0.0, SeekMode::Keyframe);
                ok = sp->decoder->decodeNext(df);
            }
            if (ok) {
                QImage frame = decodeFrameToQImage(df, *sp->decoder, scaler);
                if (!frame.isNull()) {
                    // Unpack packed-alpha on the worker thread (not the UI thread)
                    // to avoid blocking the 16ms paint timer.
                    if (frame.height() > frame.width() && (frame.height() % 2 == 0) &&
                        frame.height() >= frame.width() * 1.8) {
                        frame = unpackPackedAlpha(frame.bits(),
                            static_cast<uint32_t>(frame.width()),
                            static_cast<uint32_t>(frame.height()));
                    }
                    // Chroma-key green-screen media
                    if (sp->needsChromaKey) {
                        chromaKeyInPlace(frame.bits(),
                            static_cast<size_t>(frame.width()) * frame.height());
                    }
                    std::lock_guard<std::mutex> lk(sp->frameMutex);
                    sp->pendingFrame = std::move(frame);
                    sp->frameReady.store(true, std::memory_order_release);
                }
            }
            sp->decoding.store(false, std::memory_order_release);
        }
    });

    m_videoPlayers[path] = state;
    return state;
#else
    (void)path;
    return nullptr;
#endif
}

QImage ShotComposer::advanceVideoPlayer(
    const std::shared_ptr<ShotComposer::VideoPlaybackState>& player, float dt)
{
#ifdef ROUNDTABLE_HAS_FFMPEG
    if (!player || !player->decoder || !player->decoder->isOpen())
        return {};

    player->currentTime += static_cast<double>(dt);

    // Note: looping (seek) is handled by the background decode thread
    // to avoid racing with decodeNext(). Just wrap currentTime here.
    if (player->currentTime >= player->duration)
        player->currentTime = 0.0;

    // Check if a previously-dispatched async frame is ready
    QImage result;
    if (player->frameReady.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(player->frameMutex);
        result = std::move(player->pendingFrame);
        player->frameReady.store(false, std::memory_order_release);
        if (!result.isNull())
            player->lastFrame = result;
    }

    // Rate-limit: only kick off a new decode at the video's native frame rate
    double frameDuration = 1.0 / player->fps;
    player->frameAccum += static_cast<double>(dt);
    if (player->frameAccum < frameDuration * 0.8)
        return result;  // Return any frame we grabbed above, or empty
    player->frameAccum = 0.0;

    // If a decode is already in flight, skip
    if (player->decoding.load(std::memory_order_acquire))
        return result;

    // Signal the persistent worker thread to decode the next frame. Set
    // under the worker's mutex: a notify that lands between its check and
    // its sleep would otherwise be lost, leaving `decoding` stuck true and
    // the preview frozen.
    {
        std::lock_guard<std::mutex> lk(player->workerMutex);
        player->decoding.store(true, std::memory_order_release);
    }
    player->wakeWorker.notify_one();

    return result;
#else
    (void)player; (void)dt;
    return {};
#endif
}

// ═════════════════════════════════════════════════════════════════════════════
// Preview — composite ALL visible character layers into SpinePreviewWidget
// ═════════════════════════════════════════════════════════════════════════════


} // namespace rt
