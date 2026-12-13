#include "MediaTaskQueue.h"

#include "threading/WorkerThread.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <unordered_set>
#include <exception>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace rt {

namespace {

size_t defaultWorkerCount()
{
    const unsigned hardware = std::thread::hardware_concurrency();
    if (hardware <= 2) return 1;
    return std::min<size_t>(4, std::max<size_t>(2, hardware / 2));
}

} // namespace

struct MediaTaskQueue::State
{
    struct Subscriber {
        OwnerId owner{0};
        ErasedCompletion completion;
        std::atomic<bool> canceled{false};
    };

    struct Task {
        std::string key;
        Priority priority{Priority::Background};
        uint64_t sequence{0};
        ErasedWork work;
        std::vector<std::shared_ptr<Subscriber>> subscribers;
        std::stop_source stopSource;
        bool running{false};
    };

    mutable std::mutex mutex;
    std::condition_variable ready;
    using Order = std::pair<int, uint64_t>;
    using TaskPtr = std::shared_ptr<Task>;
    std::map<Order, TaskPtr> pending;
    std::unordered_map<OwnerId, std::unordered_set<TaskPtr>> byOwner;

    static Order order(const TaskPtr& task)
    {
        return {-static_cast<int>(task->priority), task->sequence};
    }

    void promote(const TaskPtr& task, Priority priority)
    {
        if (task->running || priority <= task->priority) return;
        auto entry = pending.extract(order(task));
        if (entry.empty()) return;
        task->priority = priority;
        entry.key() = order(task);
        pending.insert(std::move(entry));
    }

    std::unordered_map<std::string, std::shared_ptr<Task>> byKey;
    std::vector<WorkerThread> workers;
    std::atomic<OwnerId> nextOwner{1};
    uint64_t nextSequence{1};
    bool stopping{false};
    Statistics stats;
};

MediaTaskQueue::MediaTaskQueue(size_t workerCount)
    : m_state(std::make_unique<State>())
{
    if (workerCount == 0) workerCount = defaultWorkerCount();
    workerCount = std::max<size_t>(1, workerCount);
    m_state->stats.workers = workerCount;
    m_state->workers.reserve(workerCount);
    for (size_t i = 0; i < workerCount; ++i) {
        WorkerThread worker;
        worker.start("Media task " + std::to_string(i + 1),
                     [this](std::stop_token stop) { workerLoop(stop); });
        m_state->workers.push_back(std::move(worker));
    }
}

MediaTaskQueue::~MediaTaskQueue()
{
    shutdown();
}

MediaTaskQueue& MediaTaskQueue::instance()
{
    static MediaTaskQueue queue;
    return queue;
}

MediaTaskQueue::OwnerId MediaTaskQueue::createOwner()
{
    return m_state->nextOwner.fetch_add(1, std::memory_order_relaxed);
}

bool MediaTaskQueue::submitErased(OwnerId owner,
                                  std::string key,
                                  Priority priority,
                                  ErasedWork work,
                                  ErasedCompletion completion)
{
    if (owner == 0 || key.empty() || !work || !completion) return false;

    auto subscriber = std::make_shared<State::Subscriber>();
    subscriber->owner = owner;
    subscriber->completion = std::move(completion);

    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->stopping) return false;

        auto found = m_state->byKey.find(key);
        if (found != m_state->byKey.end()) {
            const auto& task = found->second;
            const bool usable = task && !task->stopSource.stop_requested();
            if (usable) {
                const auto duplicateOwner = std::find_if(
                    task->subscribers.begin(), task->subscribers.end(),
                    [owner](const auto& current) {
                        return current->owner == owner &&
                               !current->canceled.load(std::memory_order_acquire);
                    });
                if (duplicateOwner == task->subscribers.end()) {
                    task->subscribers.push_back(std::move(subscriber));
                    m_state->byOwner[owner].insert(task);
                }
                m_state->promote(task, priority);
                ++m_state->stats.deduplicated;
                return true;
            }
        }

        auto task = std::make_shared<State::Task>();
        task->key = std::move(key);
        task->priority = priority;
        task->sequence = m_state->nextSequence++;
        task->work = std::move(work);
        task->subscribers.push_back(std::move(subscriber));
        m_state->byKey[task->key] = task;
        m_state->pending.emplace(State::order(task), task);
        m_state->byOwner[owner].insert(task);
        ++m_state->stats.submitted;
        m_state->stats.queued = m_state->pending.size();
    }
    m_state->ready.notify_one();
    return true;
}

void MediaTaskQueue::promote(const std::string& key, Priority priority)
{
    std::lock_guard lock(m_state->mutex);
    const auto found = m_state->byKey.find(key);
    if (found != m_state->byKey.end()) m_state->promote(found->second, priority);
}

void MediaTaskQueue::cancelOwner(OwnerId owner)
{
    if (!owner) return;
    std::vector<std::shared_ptr<State::Task>> canceled;
    {
        std::lock_guard lock(m_state->mutex);
        auto owned = m_state->byOwner.extract(owner);
        if (owned.empty()) return;
        for (const auto& task : owned.mapped()) {
            bool active = false;
            for (const auto& sub : task->subscribers) {
                if (sub->owner == owner && !sub->canceled.exchange(true))
                    ++m_state->stats.canceled;
                if (!sub->canceled.load()) active = true;
            }
            if (active) continue;
            if (!task->running) m_state->pending.erase(State::order(task));
            m_state->byKey.erase(task->key);
            canceled.push_back(task);
        }
        m_state->stats.queued = m_state->pending.size();
    }
    // A stop callback can reenter this queue. Its key is already available
    // for an immediate retry, even if the old worker has not returned yet.
    for (auto& task : canceled) task->stopSource.request_stop();
}

void MediaTaskQueue::shutdown()
{
    if (!m_state) return;
    std::vector<WorkerThread> workers;
    decltype(m_state->byKey) tasks;
    {
        std::lock_guard lock(m_state->mutex);
        if (m_state->stopping) return;
        m_state->stopping = true;
        workers.swap(m_state->workers);
        tasks.swap(m_state->byKey);
        for (const auto& [key, task] : tasks)
            for (const auto& sub : task->subscribers) sub->canceled.store(true);
        m_state->byOwner.clear();
        m_state->pending.clear();
        m_state->stats.queued = 0;
    }
    for (auto& worker : workers) worker.requestStop();
    m_state->ready.notify_all();
    for (auto& [key, task] : tasks) task->stopSource.request_stop();
    workers.clear(); // Join before the state can be destroyed.
}

MediaTaskQueue::Statistics MediaTaskQueue::statistics() const
{
    std::lock_guard lock(m_state->mutex);
    Statistics result = m_state->stats;
    result.queued = m_state->pending.size();
    result.workers = m_state->workers.size();
    return result;
}

void MediaTaskQueue::workerLoop(std::stop_token workerStop)
{
    while (!workerStop.stop_requested()) {
        std::shared_ptr<State::Task> task;
        {
            std::unique_lock lock(m_state->mutex);
            m_state->ready.wait(lock, [this, &workerStop] {
                return m_state->stopping || workerStop.stop_requested() ||
                       !m_state->pending.empty();
            });
            if (m_state->stopping || workerStop.stop_requested()) return;

            auto best = m_state->pending.begin();
            task = std::move(best->second);
            m_state->pending.erase(best);
            task->running = true;
            m_state->stats.queued = m_state->pending.size();
            ++m_state->stats.running;
        }

        ErasedResult result;
        if (!task->stopSource.stop_requested()) {
            try {
                result = task->work(task->stopSource.get_token());
            } catch (const std::exception& error) {
                result.error = error.what();
            } catch (...) {
                result.error = "unknown exception";
            }
        }

        std::vector<std::shared_ptr<State::Subscriber>> subscribers;
        {
            std::lock_guard lock(m_state->mutex);
            task->running = false;
            for (const auto& sub : task->subscribers) {
                auto owned = m_state->byOwner.find(sub->owner);
                if (owned == m_state->byOwner.end()) continue;
                owned->second.erase(task);
                if (owned->second.empty()) m_state->byOwner.erase(owned);
            }
            if (m_state->stats.running > 0) --m_state->stats.running;

            const auto found = m_state->byKey.find(task->key);
            if (found != m_state->byKey.end() && found->second == task)
                m_state->byKey.erase(found);

            if (!m_state->stopping && !task->stopSource.stop_requested()) {
                subscribers = task->subscribers;
                if (result.error.empty() && result.value)
                    ++m_state->stats.completed;
                else
                    ++m_state->stats.failed;
            }
        }

        if (!result.error.empty() && !task->stopSource.stop_requested())
            spdlog::warn("Media task '{}' failed: {}", task->key, result.error);

        for (const auto& subscriber : subscribers) {
            if (subscriber->canceled.load(std::memory_order_acquire)) continue;
            try {
                subscriber->completion(result);
            } catch (const std::exception& error) {
                spdlog::error("Media task '{}' completion failed: {}",
                              task->key, error.what());
            } catch (...) {
                spdlog::error("Media task '{}' completion failed with an unknown exception",
                              task->key);
            }
        }
    }
}

} // namespace rt
