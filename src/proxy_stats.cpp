#include "proxy_stats.h"

ProxyStats::ProxyStats()
    : totalRequests(0),
      successfulRequests(0),
      failedRequests(0),
      activeRequests(0),
      acceptedConnections(0),
      rejectedOverload(0),
      totalRetries(0),
      failoverAttempts(0),
      successfulFailovers(0),
      failedFailovers(0),
      retryExhausted(0),
      totalProcessingTimeMs(0.0),
      maxResponseTimeMs(0.0),
      timedRequestCount(0)
{
}

void ProxyStats::recordAcceptedConnection()
{
    acceptedConnections.fetch_add(1, std::memory_order_relaxed);
}

uint64_t ProxyStats::recordRejectedOverload()
{
    return rejectedOverload.fetch_add(1, std::memory_order_relaxed) + 1;
}

void ProxyStats::recordIncomingRequest()
{
    totalRequests.fetch_add(1, std::memory_order_relaxed);
}

void ProxyStats::recordRequestSuccess(double durationMs)
{
    successfulRequests.fetch_add(1, std::memory_order_relaxed);

    if(durationMs < 0.0)
    {
        durationMs = 0.0;
    }

    std::lock_guard<std::mutex> lock(latencyMutex);
    totalProcessingTimeMs += durationMs;
    ++timedRequestCount;
    if(durationMs > maxResponseTimeMs)
    {
        maxResponseTimeMs = durationMs;
    }
}

void ProxyStats::recordRequestFailure(double durationMs)
{
    failedRequests.fetch_add(1, std::memory_order_relaxed);

    if(durationMs < 0.0)
    {
        durationMs = 0.0;
    }

    std::lock_guard<std::mutex> lock(latencyMutex);
    totalProcessingTimeMs += durationMs;
    ++timedRequestCount;
    if(durationMs > maxResponseTimeMs)
    {
        maxResponseTimeMs = durationMs;
    }
}

void ProxyStats::incrementActive()
{
    activeRequests.fetch_add(1, std::memory_order_relaxed);
}

void ProxyStats::decrementActive()
{
    activeRequests.fetch_sub(1, std::memory_order_relaxed);
}

void ProxyStats::recordRetry()
{
    totalRetries.fetch_add(1, std::memory_order_relaxed);
}

void ProxyStats::recordFailoverAttempt()
{
    failoverAttempts.fetch_add(1, std::memory_order_relaxed);
}

void ProxyStats::recordSuccessfulFailover()
{
    successfulFailovers.fetch_add(1, std::memory_order_relaxed);
}

void ProxyStats::recordFailedFailover()
{
    failedFailovers.fetch_add(1, std::memory_order_relaxed);
}

void ProxyStats::recordRetryExhausted()
{
    retryExhausted.fetch_add(1, std::memory_order_relaxed);
}

uint64_t ProxyStats::getActiveRequests() const
{
    return activeRequests.load(std::memory_order_relaxed);
}

ProxyStats::Snapshot ProxyStats::getSnapshot() const
{
    double totalMs = 0.0;
    double maxMs = 0.0;
    uint64_t timedCount = 0;

    {
        std::lock_guard<std::mutex> lock(latencyMutex);
        totalMs = totalProcessingTimeMs;
        maxMs = maxResponseTimeMs;
        timedCount = timedRequestCount;
    }

    double avgMs = (timedCount > 0) ? (totalMs / static_cast<double>(timedCount)) : 0.0;

    return Snapshot{
        totalRequests.load(std::memory_order_relaxed),
        successfulRequests.load(std::memory_order_relaxed),
        failedRequests.load(std::memory_order_relaxed),
        activeRequests.load(std::memory_order_relaxed),
        acceptedConnections.load(std::memory_order_relaxed),
        rejectedOverload.load(std::memory_order_relaxed),
        totalRetries.load(std::memory_order_relaxed),
        failoverAttempts.load(std::memory_order_relaxed),
        successfulFailovers.load(std::memory_order_relaxed),
        failedFailovers.load(std::memory_order_relaxed),
        retryExhausted.load(std::memory_order_relaxed),
        totalMs,
        avgMs,
        maxMs,
        timedCount
    };
}
