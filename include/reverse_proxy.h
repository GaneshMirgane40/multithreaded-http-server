#ifndef REVERSE_PROXY_H
#define REVERSE_PROXY_H

#include "backend_node.h"
#include "health_monitor.h"
#include "socket_fd.h"
#include "thread_pool.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class ReverseProxy
{
public:
    static constexpr int DEFAULT_LISTEN_PORT = 8080;
    static constexpr const char* DEFAULT_BACKEND_HOST = "127.0.0.1";
    static constexpr int DEFAULT_BACKEND_PORT = 9001;
    static constexpr size_t DEFAULT_WORKER_THREADS = 4;

    static constexpr size_t MAX_HEADER_SIZE = 64 * 1024;        // 64 KiB
    static constexpr size_t MAX_BODY_SIZE = 10 * 1024 * 1024;   // 10 MiB
    static constexpr size_t RECV_BUFFER_SIZE = 8192;            // 8 KiB
    static constexpr int CONNECT_TIMEOUT_SEC = 3;
    static constexpr int IO_TIMEOUT_SEC = 5;

private:
    std::atomic<int> listenSocket;
    std::atomic<bool> running;

    int listenPort;
    size_t workerThreadCount;

    // Declare backend pool and round-robin state BEFORE threadPool and
    // healthMonitor so both background components are stopped and joined
    // before these members are destroyed.
    std::vector<std::shared_ptr<BackendNode>> backends;
    mutable std::mutex selectionMutex;
    mutable size_t nextBackendIndex;

    ThreadPool threadPool;
    HealthMonitor healthMonitor;

    void closeListenSocket();

    SocketFd connectToBackend(
        const BackendNode& backend,
        int& outError
    ) const;

    bool readClientRequest(
        int clientFd,
        std::string& outRawRequest,
        std::string& outMethod,
        std::string& outPath,
        int& outErrorStatus,
        std::string& outErrorMessage
    ) const;

    bool forwardResponse(
        int backendFd,
        int clientFd,
        size_t& outBytesForwarded,
        bool& outSentAnyBytes,
        bool& outTimedOut,
        int& outError
    ) const;

    static void sendErrorResponse(
        int clientFd,
        int statusCode,
        const std::string& reasonPhrase,
        const std::string& message
    );

public:
    // Multi-backend constructors for round-robin load balancing.
    ReverseProxy(
        int listenPort,
        std::vector<std::shared_ptr<BackendNode>> backends,
        size_t workerThreads = DEFAULT_WORKER_THREADS
    );

    ReverseProxy(
        int listenPort,
        std::vector<std::shared_ptr<BackendNode>> backends,
        size_t workerThreads,
        HealthMonitor::Options healthOptions
    );

    // Convenience single-backend constructor (preserves Phase 1 compatibility).
    ReverseProxy(
        int listenPort,
        std::string backendHost,
        int backendPort,
        size_t workerThreads = DEFAULT_WORKER_THREADS
    );

    ~ReverseProxy();

    ReverseProxy(const ReverseProxy&) = delete;
    ReverseProxy& operator=(const ReverseProxy&) = delete;
    ReverseProxy(ReverseProxy&&) = delete;
    ReverseProxy& operator=(ReverseProxy&&) = delete;

    static bool isValidIPv4(const std::string& address);

    // Thread-safe round-robin backend selector.
    // Releases selectionMutex before returning so callers never hold it during I/O.
    std::shared_ptr<BackendNode> selectNextBackend() const;

    bool start();

    void run();

    // Safe to call from a POSIX signal handler or another thread.
    void stop();

    void handleClient(
        int clientSocket,
        const std::string& clientLabel
    ) const;

    std::string generateBackendsJson() const;
    std::string generateBackendStatsSummary() const;
    void printBackendStats() const;

    int getListenPort() const;
    size_t getBackendCount() const;
    size_t getWorkerThreadCount() const;
};

#endif
