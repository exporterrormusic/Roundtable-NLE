#include "PictureThread.h"

#include <QMetaObject>

#include <spdlog/spdlog.h>

#include <exception>
#include <utility>

namespace rt {

void PictureThread::request(Job job)
{
    {
        std::lock_guard lock(m_mutex);
        m_waiting = Request{std::move(job), ++m_newest};
    }
    if (m_thread.running())
        m_wake.notify_one();
    else
        m_thread.start(m_name, [this](const std::stop_token& stop) { loop(stop); });
}

void PictureThread::forget()
{
    m_forgotten = m_answered = m_newest;
    std::lock_guard lock(m_mutex);
    m_waiting.reset();
}

void PictureThread::stop()
{
    forget();
    m_thread.stop();
}

void PictureThread::loop(const std::stop_token& stop)
{
    for (;;) {
        Request request;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, stop, [this] { return m_waiting.has_value(); });
            if (stop.stop_requested()) return;
            request = *std::exchange(m_waiting, std::nullopt);
        }
        Show show;
        try {
            show = request.job();
        } catch (const std::exception& ex) {
            spdlog::warn("[{}] {}", m_name, ex.what());
        }
        QMetaObject::invokeMethod(this, [this, id = request.id, show = std::move(show)] {
            if (id <= m_forgotten) return;
            m_answered = id;
            if (show) show();
        }, Qt::QueuedConnection);
    }
}

} // namespace rt
