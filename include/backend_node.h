#ifndef BACKEND_NODE_H
#define BACKEND_NODE_H

#include "config.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

enum class HealthStatus
{
    HEALTHY,
    UNHEALTHY
};

// Represents a single upstream backend HTTP server with thread-safe health
// tracking and request counters shared between ReverseProxy and HealthMonitor.
struct BackendNode
{
    struct HealthSnapshot
    {
        HealthStatus status;
        int consecutiveFailures;
        int consecutiveSuccesses;
        bool lastCheckSucceeded;
        bool hasLastSuccess;
        std::chrono::system_clock::time_point lastSuccessTime;
    };

    struct HealthTransition
    {
        bool changed;
        HealthStatus previousStatus;
        HealthStatus currentStatus;
        int consecutiveFailures;
        int consecutiveSuccesses;
    };

    const size_t id;
    const std::string host;
    const int port;

    // Protects correlated health-state fields below.
    // Never held during network I/O.
    mutable std::mutex healthMutex;
    HealthStatus status;
    int consecutiveFailures;
    int consecutiveSuccesses;
    bool lastCheckSucceeded;
    bool hasLastSuccess;
    std::chrono::system_clock::time_point lastSuccessTime;

    // Thread-safe per-backend observability counters.
    std::atomic<uint64_t> totalRequests;
    std::atomic<uint64_t> successfulResponses;
    std::atomic<uint64_t> failedRequests;
    std::atomic<uint64_t> failedConnections;

    BackendNode(size_t id, std::string host, int port)
        : id(id),
          host(std::move(host)),
          port(port),
          status(HealthStatus::HEALTHY),
          consecutiveFailures(0),
          consecutiveSuccesses(0),
          lastCheckSucceeded(false),
          hasLastSuccess(false),
          lastSuccessTime(),
          totalRequests(0),
          successfulResponses(0),
          failedRequests(0),
          failedConnections(0)
    {
    }

    BackendNode(const BackendNode&) = delete;
    BackendNode& operator=(const BackendNode&) = delete;

    std::string address() const
    {
        return host + ":" + std::to_string(port);
    }

    std::string nodeName() const
    {
        return "backend-" + std::to_string(port);
    }

    static const char* statusToString(HealthStatus value)
    {
        return (value == HealthStatus::HEALTHY) ? "HEALTHY" : "UNHEALTHY";
    }

    bool isHealthy() const
    {
        std::lock_guard<std::mutex> lock(healthMutex);
        return status == HealthStatus::HEALTHY;
    }

    void setHealthy(bool value)
    {
        std::lock_guard<std::mutex> lock(healthMutex);
        status = value ? HealthStatus::HEALTHY : HealthStatus::UNHEALTHY;
    }

    HealthTransition recordHealthCheckSuccess(int recoveryThreshold)
    {
        if(recoveryThreshold < 1)
        {
            recoveryThreshold = 1;
        }

        std::lock_guard<std::mutex> lock(healthMutex);
        HealthStatus previous = status;

        ++consecutiveSuccesses;
        consecutiveFailures = 0;
        lastCheckSucceeded = true;
        hasLastSuccess = true;
        lastSuccessTime = std::chrono::system_clock::now();

        bool changed = false;
        if(status == HealthStatus::UNHEALTHY && consecutiveSuccesses >= recoveryThreshold)
        {
            status = HealthStatus::HEALTHY;
            changed = true;
        }

        return HealthTransition{
            changed,
            previous,
            status,
            consecutiveFailures,
            consecutiveSuccesses
        };
    }

    HealthTransition recordHealthCheckFailure(int failureThreshold)
    {
        if(failureThreshold < 1)
        {
            failureThreshold = 1;
        }

        std::lock_guard<std::mutex> lock(healthMutex);
        HealthStatus previous = status;

        ++consecutiveFailures;
        consecutiveSuccesses = 0;
        lastCheckSucceeded = false;

        bool changed = false;
        if(status == HealthStatus::HEALTHY && consecutiveFailures >= failureThreshold)
        {
            status = HealthStatus::UNHEALTHY;
            changed = true;
        }

        return HealthTransition{
            changed,
            previous,
            status,
            consecutiveFailures,
            consecutiveSuccesses
        };
    }

    HealthSnapshot getHealthSnapshot() const
    {
        std::lock_guard<std::mutex> lock(healthMutex);
        return HealthSnapshot{
            status,
            consecutiveFailures,
            consecutiveSuccesses,
            lastCheckSucceeded,
            hasLastSuccess,
            lastSuccessTime
        };
    }

    // Immediately marks the backend UNHEALTHY after a real request failure so
    // subsequent incoming requests skip it right away. Recovery remains governed
    // by HealthMonitor's configured recoveryThreshold.
    // Returns true if the status transitioned HEALTHY -> UNHEALTHY.
    bool markUnhealthyFromRequestFailure()
    {
        std::lock_guard<std::mutex> lock(healthMutex);
        ++consecutiveFailures;
        consecutiveSuccesses = 0;
        lastCheckSucceeded = false;

        if(status == HealthStatus::HEALTHY)
        {
            status = HealthStatus::UNHEALTHY;
            return true;
        }
        return false;
    }

    uint64_t recordRequest()
    {
        return totalRequests.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    void recordSuccess()
    {
        successfulResponses.fetch_add(1, std::memory_order_relaxed);
    }

    void recordFailure()
    {
        failedRequests.fetch_add(1, std::memory_order_relaxed);
    }

    void recordConnectionFailure()
    {
        failedConnections.fetch_add(1, std::memory_order_relaxed);
        failedRequests.fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t getTotalRequests() const
    {
        return totalRequests.load(std::memory_order_relaxed);
    }

    uint64_t getSuccessfulResponses() const
    {
        return successfulResponses.load(std::memory_order_relaxed);
    }

    uint64_t getFailedRequests() const
    {
        return failedRequests.load(std::memory_order_relaxed);
    }

    uint64_t getFailedConnections() const
    {
        return failedConnections.load(std::memory_order_relaxed);
    }

    static bool isValidIPv4(const std::string& address)
    {
        in_addr addr{};
        return ::inet_pton(AF_INET, address.c_str(), &addr) == 1;
    }

    // Parses a strict "ipv4:port" endpoint string (e.g., "127.0.0.1:9001").
    static bool parseEndpoint(
        const std::string& spec,
        std::string& outHost,
        int& outPort
    )
    {
        size_t colonPos = spec.find(':');
        if(colonPos == std::string::npos)
        {
            return false;
        }

        // Reject multiple colons (no IPv6 literal ambiguity in this phase).
        if(spec.find(':', colonPos + 1) != std::string::npos)
        {
            return false;
        }

        std::string host = spec.substr(0, colonPos);
        std::string portStr = spec.substr(colonPos + 1);

        if(host.empty() || !isValidIPv4(host))
        {
            return false;
        }

        int port = 0;
        if(!Config::parsePositiveInt(portStr, port) || !Config::isValidPort(port))
        {
            return false;
        }

        outHost = std::move(host);
        outPort = port;
        return true;
    }
};

#endif
