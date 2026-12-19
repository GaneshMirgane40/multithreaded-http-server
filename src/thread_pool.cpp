#include "thread_pool.h"

#include "logger.h"

#include <exception>
#include <stdexcept>
#include <string>

ThreadPool::ThreadPool(
    size_t numThreads
)
    : stop(false)
{
    if(numThreads == 0)
    {
        throw std::invalid_argument(
            "ThreadPool requires at least 1 worker thread"
        );
    }

    workers.reserve(numThreads);

    for(size_t i = 0; i < numThreads; i++)
    {
        workers.emplace_back(
            [this, i]()
            {
                Logger::logConsole(
                    "Worker " + std::to_string(i) + " started"
                );

                while(true)
                {
                    std::function<void()> task;

                    {
                        std::unique_lock<std::mutex>
                            lock(queueMutex);

                        condition.wait(
                            lock,
                            [this]()
                            {
                                return stop
                                    || !tasks.empty();
                            }
                        );

                        if(
                            stop
                            && tasks.empty()
                        )
                        {
                            return;
                        }

                        task =
                            std::move(
                                tasks.front()
                            );

                        tasks.pop();
                    }

                    try
                    {
                        task();
                    }
                    catch(const std::exception& e)
                    {
                        Logger::logError(
                            "Worker " + std::to_string(i)
                            + " caught exception: " + e.what()
                        );
                    }
                    catch(...)
                    {
                        Logger::logError(
                            "Worker " + std::to_string(i)
                            + " caught unknown exception"
                        );
                    }
                }
            }
        );
    }
}

bool ThreadPool::enqueue(
    std::function<void()> task
)
{
    {
        std::lock_guard<std::mutex>
            lock(queueMutex);

        if(stop)
        {
            return false;
        }

        tasks.push(
            std::move(task)
        );
    }

    condition.notify_one();
    return true;
}

void ThreadPool::shutdown()
{
    {
        std::lock_guard<std::mutex>
            lock(queueMutex);

        stop = true;
    }

    condition.notify_all();

    for(auto& worker : workers)
    {
        if(worker.joinable())
        {
            worker.join();
        }
    }
}

ThreadPool::~ThreadPool()
{
    shutdown();
}