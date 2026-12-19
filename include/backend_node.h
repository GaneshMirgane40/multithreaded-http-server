#ifndef BACKEND_NODE_H
#define BACKEND_NODE_H

#include "config.h"

#include <arpa/inet.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

// Represents a single upstream backend HTTP server.
// Designed with atomic health state and counters so background health
// monitoring can be integrated in Phase 3 without changing this layout.
struct BackendNode
{
    const size_t id;
    const std::string host;
    const int port;

    // Reserved for Phase 3 health monitoring (defaults to healthy in Phase 2).
    std::atomic<bool> healthy;

    // Thread-safe per-backend observability counters.
    std::atomic<uint64_t> totalRequests;
    std::atomic<uint64_t> failedRequests;

    BackendNode(size_t id, std::string host, int port)
        : id(id),
          host(std::move(host)),
          port(port),
          healthy(true),
          totalRequests(0),
          failedRequests(0)
    {
    }

    BackendNode(const BackendNode&) = delete;
    BackendNode& operator=(const BackendNode&) = delete;

    std::string address() const
    {
        return host + ":" + std::to_string(port);
    }

    bool isHealthy() const
    {
        return healthy.load(std::memory_order_acquire);
    }

    void setHealthy(bool status)
    {
        healthy.store(status, std::memory_order_release);
    }

    uint64_t recordRequest()
    {
        return totalRequests.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    void recordFailure()
    {
        failedRequests.fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t getTotalRequests() const
    {
        return totalRequests.load(std::memory_order_relaxed);
    }

    uint64_t getFailedRequests() const
    {
        return failedRequests.load(std::memory_order_relaxed);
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
