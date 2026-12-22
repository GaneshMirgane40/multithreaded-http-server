#ifndef PROXY_STATS_H
#define PROXY_STATS_H

#include <atomic>
#include <cstdint>
#include <mutex>

// Centralized, thread-safe statistics registry for the reverse proxy.
//
// Metric definitions (avoiding retry double-counting):
//   - totalRequests      : logical client HTTP requests routed through the proxy
//                          (excludes proxy-local /stats, /api/stats, /backends,
//                          and /proxy-stats; retries never increment this).
//   - successfulRequests : logical requests that received a valid upstream
//                          HTTP response and finished writing to the client.
//   - failedRequests     : logical requests that ended in error (malformed/4xx
//                          proxy rejection, 502/503/504, or client write error).
//   - activeRequests     : logical requests currently being processed by workers.
//   - acceptedConnections: total TCP connections returned by accept().
//   - rejectedOverload   : connections rejected with 503 when task queue was full.
//   - totalRetries       : individual retry attempts executed after an initial failure.
//   - failoverAttempts   : logical requests that initiated at least one retry.
//   - successfulFailovers: logical requests recovered via an alternate backend.
//   - failedFailovers    : logical requests that initiated failover and still failed.
//   - retryExhausted     : logical requests that reached maxRetries or ran out of backends.
class ProxyStats
{
public:
    struct Snapshot
    {
        uint64_t totalRequests;
        uint64_t successfulRequests;
        uint64_t failedRequests;
        uint64_t activeRequests;
        uint64_t acceptedConnections;
        uint64_t rejectedOverload;

        uint64_t totalRetries;
        uint64_t failoverAttempts;
        uint64_t successfulFailovers;
        uint64_t failedFailovers;
        uint64_t retryExhausted;

        double totalProcessingTimeMs;
        double averageResponseTimeMs;
        double maxResponseTimeMs;
        uint64_t timedRequestCount;
    };

    class ActiveRequestGuard
    {
    private:
        ProxyStats& stats;

    public:
        explicit ActiveRequestGuard(ProxyStats& stats)
            : stats(stats)
        {
            stats.incrementActive();
        }

        ~ActiveRequestGuard()
        {
            stats.decrementActive();
        }

        ActiveRequestGuard(const ActiveRequestGuard&) = delete;
        ActiveRequestGuard& operator=(const ActiveRequestGuard&) = delete;
    };

private:
    std::atomic<uint64_t> totalRequests;
    std::atomic<uint64_t> successfulRequests;
    std::atomic<uint64_t> failedRequests;
    std::atomic<uint64_t> activeRequests;
    std::atomic<uint64_t> acceptedConnections;
    std::atomic<uint64_t> rejectedOverload;

    std::atomic<uint64_t> totalRetries;
    std::atomic<uint64_t> failoverAttempts;
    std::atomic<uint64_t> successfulFailovers;
    std::atomic<uint64_t> failedFailovers;
    std::atomic<uint64_t> retryExhausted;

    // Protects correlated latency statistics so snapshots are consistent.
    // Never held during network I/O.
    mutable std::mutex latencyMutex;
    double totalProcessingTimeMs;
    double maxResponseTimeMs;
    uint64_t timedRequestCount;

public:
    ProxyStats();

    void recordAcceptedConnection();
    uint64_t recordRejectedOverload();

    void recordIncomingRequest();
    void recordRequestSuccess(double durationMs);
    void recordRequestFailure(double durationMs);

    void incrementActive();
    void decrementActive();

    void recordRetry();
    void recordFailoverAttempt();
    void recordSuccessfulFailover();
    void recordFailedFailover();
    void recordRetryExhausted();

    uint64_t getActiveRequests() const;
    Snapshot getSnapshot() const;
};

#endif
