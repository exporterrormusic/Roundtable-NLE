/*
 * PictureThread — draws the pictures of one preview beside the window.
 *
 * Heavy footage takes longer to decode and draw than the window may stall.
 * request() returns at once; a request that has not started yet makes way
 * for a newer one. The job runs on the thread and returns what is left to do
 * on the UI thread: showing the picture. That never happens after forget()
 * or stop(), which a preview calls when it turns to something else.
 *
 * Used by the export page's preview and the Source Monitor. The Program
 * Monitor has its own pipeline (PlaybackScheduler).
 */

#pragma once

#include "threading/WorkerThread.h"

#include <QObject>

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace rt {

class PictureThread : public QObject
{
public:
    using Show = std::function<void()>;   ///< UI thread; may be empty
    using Job = std::function<Show()>;    ///< the picture thread

    explicit PictureThread(std::string name) : m_name(std::move(name)) {}
    ~PictureThread() override { stop(); }

    // UI thread only.
    void request(Job job);
    /// Show nothing that was asked for so far.
    void forget();
    /// forget(), and return once nothing is being drawn. A later request
    /// starts the thread again.
    void stop();
    /// The newest request has not been shown yet.
    [[nodiscard]] bool busy() const noexcept { return m_answered != m_newest; }

private:
    struct Request {
        Job job;
        uint64_t id{0};
    };
    void loop(const std::stop_token& stop);

    std::string m_name;
    uint64_t m_newest{0};       ///< UI thread, as the two below
    uint64_t m_answered{0};
    uint64_t m_forgotten{0};

    std::mutex m_mutex;         ///< guards m_waiting
    std::condition_variable_any m_wake;
    std::optional<Request> m_waiting;
    WorkerThread m_thread;      ///< last: its loop uses the members above
};

} // namespace rt
