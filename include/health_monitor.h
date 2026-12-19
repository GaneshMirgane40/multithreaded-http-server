#ifndef HEALTH_MONITOR_H
#define HEALTH_MONITOR_H

#include "backend_node.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class HealthMonitor
{
public:
    struct Options
    {
        std::chrono::milliseconds interval{500};
        int connectTimeoutMs{300};
        int ioTimeoutMs{300};
        int failureThreshold{2};
        int recoveryThreshold{2};

        Options() = default;
    };

private:
    mutable std::mutex backendsMutex;
    std::vector<std::shared_ptr<BackendNode>> backends;

    Options options;

    std::mutex cvMutex;
    std::condition_variable cv;
    bool running;
    std::thread monitorThread;

    std::atomic<uint64_t> checksPerformed;

    void monitorLoop();

    bool checkBackend(
        const BackendNode& backend,
        std::string& outError
    ) const;

    static bool isHttp200Response(const std::string& responseData);

public:
    explicit HealthMonitor(
        std::vector<std::shared_ptr<BackendNode>> backends
    );

    HealthMonitor(
        std::vector<std::shared_ptr<BackendNode>> backends,
        Options options
    );

    ~HealthMonitor();

    HealthMonitor(const HealthMonitor&) = delete;
    HealthMonitor& operator=(const HealthMonitor&) = delete;
    HealthMonitor(HealthMonitor&&) = delete;
    HealthMonitor& operator=(HealthMonitor&&) = delete;

    void start();
    void stop();

    uint64_t getChecksPerformed() const;
};

#endif
