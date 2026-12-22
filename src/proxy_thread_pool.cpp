#include "proxy_thread_pool.h"

#include "logger.h"

#include <exception>
#include <stdexcept>
#include <string>
#include <utility>

namespace
{
class ActiveWorkerGuard
{
private:
    std::atomic<size_t>& counter;

public:
    explicit ActiveWorkerGuard(std::atomic<size_t>& counter)
        : counter(counter)
    {
        counter.fetch_add(1, std::memory_order_relaxed);
    }

    ~ActiveWorkerGuard()
    {
        counter.fetch_sub(1, std::memory_order_relaxed);
    }

    ActiveWorkerGuard(const ActiveWorkerGuard&) = delete;
    ActiveWorkerGuard& operator=(const ActiveWorkerGuard&) = delete;
};
}

ProxyThreadPool::ProxyThreadPool(
    size_t numThreads,
    size_t maxQueueSize,
    ShutdownPolicy shutdownPolicy
)
    : maxQueueSize(maxQueueSize),
      shutdownPolicy(shutdownPolicy),
      stop(false),
      shutdownRequested(false),
      finishedWorkers(0),
      peakQueueSize(0),
      activeWorkers(0),
      completedTasks(0),
      failedTasks(0),
      rejectedTasks(0),
      cancelledTasks(0)
{
    if(numThreads == 0)
    {
        throw std::invalid_argument(
            "ProxyThreadPool requires at least 1 worker thread"
        );
    }

    if(maxQueueSize == 0)
    {
        throw std::invalid_argument(
            "ProxyThreadPool requires maxQueueSize >= 1"
        );
    }

    workers.reserve(numThreads);
    for(size_t i = 0; i < numThreads; ++i)
    {
        workers.emplace_back(&ProxyThreadPool::workerLoop, this, i);
    }

    Logger::logConsole(
        "ProxyThreadPool started (workers="
        + std::to_string(numThreads)
        + ", maxQueueSize=" + std::to_string(maxQueueSize)
        + ", shutdownPolicy="
        + (shutdownPolicy == ShutdownPolicy::Drain ? "drain" : "cancel")
        + ")"
    );
}

ProxyThreadPool::~ProxyThreadPool()
{
    shutdown();
}

void ProxyThreadPool::workerLoop(size_t workerId)
{
    while(true)
    {
        std::function<void()> task;

        {
            std::unique_lock<std::mutex> lock(queueMutex);
            condition.wait(
                lock,
                [this]()
                {
                    return stop || !tasks.empty();
                }
            );

            if(stop && tasks.empty())
            {
                ++finishedWorkers;
                finishedCv.notify_all();
                return;
            }

            task = std::move(tasks.front());
            tasks.pop();
        }

        // Execute task outside queueMutex so producers and other workers never block on I/O.
        ActiveWorkerGuard activeGuard(activeWorkers);
        try
        {
            task();
            completedTasks.fetch_add(1, std::memory_order_relaxed);
        }
        catch(const std::exception& e)
        {
            failedTasks.fetch_add(1, std::memory_order_relaxed);
            Logger::logError(
                "Proxy worker " + std::to_string(workerId)
                + " caught exception: " + e.what()
            );
        }
        catch(...)
        {
            failedTasks.fetch_add(1, std::memory_order_relaxed);
            Logger::logError(
                "Proxy worker " + std::to_string(workerId)
                + " caught unknown exception"
            );
        }
    }
}

ProxyThreadPool::EnqueueResult ProxyThreadPool::tryEnqueue(std::function<void()> task)
{
    {
        std::lock_guard<std::mutex> lock(queueMutex);

        if(stop)
        {
            return EnqueueResult::ShuttingDown;
        }

        if(tasks.size() >= maxQueueSize)
        {
            rejectedTasks.fetch_add(1, std::memory_order_relaxed);
            return EnqueueResult::QueueFull;
        }

        tasks.push(std::move(task));
        if(tasks.size() > peakQueueSize)
        {
            peakQueueSize = tasks.size();
        }
    }

    condition.notify_one();
    return EnqueueResult::Enqueued;
}

void ProxyThreadPool::shutdown()
{
    shutdownWithTimeout(std::chrono::milliseconds(10000));
}

bool ProxyThreadPool::shutdownWithTimeout(std::chrono::milliseconds gracePeriod)
{
    std::vector<std::function<void()>> droppedTasks;
    bool logShutdown = false;

    {
        std::lock_guard<std::mutex> lock(queueMutex);
        if(!shutdownRequested)
        {
            shutdownRequested = true;
            logShutdown = true;
        }
        stop = true;

        if(shutdownPolicy == ShutdownPolicy::Cancel && !tasks.empty())
        {
            droppedTasks.reserve(tasks.size());
            while(!tasks.empty())
            {
                droppedTasks.push_back(std::move(tasks.front()));
                tasks.pop();
            }
            cancelledTasks.fetch_add(
                static_cast<uint64_t>(droppedTasks.size()),
                std::memory_order_relaxed
            );
        }
    }

    condition.notify_all();

    // Destroy any cancelled task closures outside queueMutex so captured RAII
    // SocketFd handles close immediately without holding locks.
    droppedTasks.clear();

    bool drainedInTime = true;

    if(gracePeriod.count() > 0)
    {
        auto deadline = std::chrono::steady_clock::now() + gracePeriod;
        std::unique_lock<std::mutex> lock(queueMutex);
        drainedInTime = finishedCv.wait_until(
            lock,
            deadline,
            [this]()
            {
                return finishedWorkers == workers.size();
            }
        );

        if(!drainedInTime && !tasks.empty())
        {
            droppedTasks.reserve(tasks.size());
            while(!tasks.empty())
            {
                droppedTasks.push_back(std::move(tasks.front()));
                tasks.pop();
            }
            cancelledTasks.fetch_add(
                static_cast<uint64_t>(droppedTasks.size()),
                std::memory_order_relaxed
            );
        }
    }

    // Release any tasks cancelled after grace-period expiration outside lock.
    droppedTasks.clear();

    if(!drainedInTime)
    {
        condition.notify_all();
    }

    // Always join every worker before returning so no thread can ever access
    // destroyed proxy objects or remain running past shutdown.
    for(auto& worker : workers)
    {
        if(worker.joinable())
        {
            worker.join();
        }
    }

    if(logShutdown)
    {
        if(!drainedInTime)
        {
            Logger::logError(
                "ProxyThreadPool grace period ("
                + std::to_string(gracePeriod.count())
                + "ms) expired; remaining queued tasks cancelled and in-flight workers joined."
            );
        }

        Logger::logConsole(
            "ProxyThreadPool stopped (completed="
            + std::to_string(completedTasks.load(std::memory_order_relaxed))
            + ", failed=" + std::to_string(failedTasks.load(std::memory_order_relaxed))
            + ", rejected=" + std::to_string(rejectedTasks.load(std::memory_order_relaxed))
            + ", cancelled=" + std::to_string(cancelledTasks.load(std::memory_order_relaxed))
            + ")."
        );
    }

    return drainedInTime;
}

ProxyThreadPool::Stats ProxyThreadPool::getStats() const
{
    size_t pending = 0;
    size_t peak = 0;
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        pending = tasks.size();
        peak = peakQueueSize;
    }

    size_t active = activeWorkers.load(std::memory_order_relaxed);
    size_t configured = workers.size();
    size_t idle = (configured >= active) ? (configured - active) : 0;

    return Stats{
        configured,
        active,
        idle,
        pending,
        maxQueueSize,
        peak,
        completedTasks.load(std::memory_order_relaxed),
        failedTasks.load(std::memory_order_relaxed),
        rejectedTasks.load(std::memory_order_relaxed),
        cancelledTasks.load(std::memory_order_relaxed)
    };
}

size_t ProxyThreadPool::getWorkerCount() const
{
    return workers.size();
}

size_t ProxyThreadPool::getMaxQueueSize() const
{
    return maxQueueSize;
}

ProxyThreadPool::ShutdownPolicy ProxyThreadPool::getShutdownPolicy() const
{
    return shutdownPolicy;
}
