/*
 * StillRenderer — draws one picture beside the Program Monitor: the thumbnail
 * of a project that was just saved.
 *
 * The compositor draws for one thread at a time, and playback keeps it busy.
 * A save that waited for it on the UI thread froze the window (once for half
 * a minute). So request() returns at once and the picture is drawn on a
 * thread of its own, after playback has stopped: a still would make it skip.
 * A newer request replaces one that is still waiting.
 *
 * The compositor's sequence, media and settings are changed without a lock
 * while nothing draws. finish() makes that true: it draws what is waiting and
 * returns once nothing is being drawn.
 */

#pragma once

#include "threading/WorkerThread.h"

#include <QObject>

#include <functional>
#include <memory>

namespace rt {

struct CachedFrame;
struct RenderRequest;

class StillRenderer : public QObject {
public:
    /// Gets the picture on the thread that drew it, null if it couldn't be drawn.
    using Use = std::function<void(const std::shared_ptr<CachedFrame>&)>;

    struct Config {
        std::function<std::shared_ptr<CachedFrame>(const RenderRequest&)> render;   ///< any thread
        std::function<bool()> playing;
    };

    explicit StillRenderer(Config cfg);
    ~StillRenderer() override;

    // UI thread only.
    void request(const RenderRequest& request, Use use);
    void playbackStopped();
    void finish();

    /// Leaves the monitor time to show where playback stopped first.
    static constexpr int kAfterPlaybackMs = 300;

private:
    struct Job;
    void drawNext();
    void draw(const Job& job) const;

    Config m_cfg;
    std::shared_ptr<Job> m_waiting;
    bool m_drawing{false};     // until the UI thread has heard that it is done
    WorkerThread m_thread;     // last: joined before the rest goes
};

} // namespace rt
