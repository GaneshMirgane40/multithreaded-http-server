#ifndef PROXY_THREAD_POOL_H
#define PROXY_THREAD_POOL_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

// Dedicated bounded producer-consumer worker pool for the reverse proxy.
// Separate from the backend HTTP server's unbounded ThreadPool so each
// executable can configure and evolve its concurrency model independently.
class ProxyThreadPool
{
public:
    enum class EnqueueResult
    {
        Enqueued,
        QueueFull,
        ShuttingDown
    };

    enum class ShutdownPolicy
    {
        Drain,   // Finish already queued tasks before joining workers.
        Cancel   // Drop queued tasks (releasing captured RAII resources) and join.
    };

    struct Stats
    {
        size_t workerCount;
        size_t activeWorkers;
        size_t idleWorkers;
        size_t pendingTasks;
        size_t maxQueueSize;
        size_t peakQueueSize;
        uint64_t completedTasks;
        uint64_t failedTasks;
        uint64_t rejectedTasks;
        uint64_t cancelledTasks;
    };

private:
    std::vector<std::thread> workers;
    std::queue<std::function<void()>> tasks;

    mutable std::mutex queueMutex;
    std::condition_variable condition;
    std::condition_variable finishedCv;

    const size_t maxQueueSize;
    ShutdownPolicy shutdownPolicy;
    bool stop;
    bool shutdownRequested;
    size_t finishedWorkers;

    size_t peakQueueSize;
    std::atomic<size_t> activeWorkers;
    std::atomic<uint64_t> completedTasks;
    std::atomic<uint64_t> failedTasks;
    std::atomic<uint64_t> rejectedTasks;
    std::atomic<uint64_t> cancelledTasks;

    void workerLoop(size_t workerId);

public:
    ProxyThreadPool(
        size_t numThreads,
        size_t maxQueueSize,
        ShutdownPolicy shutdownPolicy = ShutdownPolicy::Drain
    );

    ~ProxyThreadPool();

    ProxyThreadPool(const ProxyThreadPool&) = delete;
    ProxyThreadPool& operator=(const ProxyThreadPool&) = delete;
    ProxyThreadPool(ProxyThreadPool&&) = delete;
    ProxyThreadPool& operator=(ProxyThreadPool&&) = delete;

    // Non-blocking bounded enqueue. Never blocks indefinitely waiting for space.
    // Callers should capture RAII handles (e.g. std::shared_ptr<SocketFd>) so
    // sockets are always closed if rejected or cancelled.
    EnqueueResult tryEnqueue(std::function<void()> task);

    // Idempotent graceful shutdown. Stops new submissions, wakes all workers
    // with notify_all(), applies shutdownPolicy to queued tasks, and joins
    // every worker thread before returning.
    void shutdown();

    // Stops accepting new tasks and waits up to gracePeriod for queued and
    // in-flight tasks to finish. If gracePeriod expires, any unstarted queued
    // tasks are cancelled (closing their captured RAII sockets), and all
    // running workers are still joined safely before returning.
    // Returns true if draining completed within gracePeriod.
    bool shutdownWithTimeout(std::chrono::milliseconds gracePeriod);

    Stats getStats() const;
    size_t getWorkerCount() const;
    size_t getMaxQueueSize() const;
    ShutdownPolicy getShutdownPolicy() const;
};

#endif
