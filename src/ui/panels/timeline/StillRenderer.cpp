#include "panels/timeline/StillRenderer.h"

#include "playback/EngineContracts.h"

#include <QMetaObject>
#include <QTimer>

#include <spdlog/spdlog.h>

#include <exception>
#include <utility>

namespace rt {

struct StillRenderer::Job {
    RenderRequest request;
    Use use;
};

StillRenderer::StillRenderer(Config cfg) : m_cfg(std::move(cfg)) {}

StillRenderer::~StillRenderer() = default;

void StillRenderer::request(const RenderRequest& request, Use use)
{
    m_waiting = std::make_shared<Job>(Job{request, std::move(use)});
    drawNext();
}

void StillRenderer::playbackStopped()
{
    if (m_waiting) QTimer::singleShot(kAfterPlaybackMs, this, [this] { drawNext(); });
}

void StillRenderer::drawNext()
{
    // playbackStopped() or the end of the current picture comes back here.
    if (!m_waiting || m_drawing || m_cfg.playing()) return;
    m_drawing = true;
    m_thread.start("Still picture", [this, job = std::exchange(m_waiting, nullptr)](std::stop_token) {
        draw(*job);
        QMetaObject::invokeMethod(this, [this] {
            m_drawing = false;
            drawNext();
        }, Qt::QueuedConnection);
    });
}

void StillRenderer::finish()
{
    m_thread.join();
    if (const auto job = std::exchange(m_waiting, nullptr)) draw(*job);
}

void StillRenderer::draw(const Job& job) const
{
    try {
        job.use(m_cfg.render(job.request));
    } catch (const std::exception& ex) {
        spdlog::warn("[STILL] {}: {}", job.request.caller, ex.what());
    }
}

} // namespace rt
