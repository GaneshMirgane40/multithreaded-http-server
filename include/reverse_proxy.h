#ifndef REVERSE_PROXY_H
#define REVERSE_PROXY_H

#include "backend_node.h"
#include "health_monitor.h"
#include "proxy_stats.h"
#include "proxy_thread_pool.h"
#include "socket_fd.h"

#include <atomic>
#include <chrono>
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
    static constexpr size_t DEFAULT_WORKER_THREADS = 8;
    static constexpr size_t DEFAULT_MAX_QUEUE_SIZE = 256;
    static constexpr size_t DEFAULT_MAX_RETRIES = 2;
    static constexpr int DEFAULT_SHUTDOWN_TIMEOUT_SEC = 10;

    static constexpr size_t MAX_HEADER_SIZE = 64 * 1024;                    // 64 KiB
    static constexpr size_t MAX_BODY_SIZE = 10 * 1024 * 1024;               // 10 MiB
    static constexpr size_t MAX_BUFFERED_RESPONSE_SIZE = 10 * 1024 * 1024;  // 10 MiB
    static constexpr size_t RECV_BUFFER_SIZE = 8192;                        // 8 KiB
    static constexpr int CONNECT_TIMEOUT_SEC = 3;
    static constexpr int IO_TIMEOUT_SEC = 5;

private:
    std::atomic<int> listenSocket;
    std::atomic<bool> running;

    int listenPort;
    size_t workerThreadCount;
    size_t maxQueueSize;
    size_t maxRetries;
    std::chrono::milliseconds shutdownGracePeriod;

    // Declare backend pool, round-robin state, and centralized ProxyStats
    // BEFORE threadPool and healthMonitor so both background components are
    // stopped and joined before these members are destroyed.
    std::vector<std::shared_ptr<BackendNode>> backends;
    mutable std::mutex selectionMutex;
    mutable size_t nextBackendIndex;

    mutable ProxyStats stats;

    ProxyThreadPool threadPool;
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

    // Receives the backend response and forwards it to the client.
    // When bufferBeforeCommit is true (used for retryable GET/HEAD requests),
    // the response is buffered and validated up to MAX_BUFFERED_RESPONSE_SIZE
    // before writing any bytes to clientFd so incomplete responses can safely
    // fail over without appending a second HTTP response.
    bool forwardResponse(
        int backendFd,
        int clientFd,
        const std::string& method,
        bool bufferBeforeCommit,
        size_t& outBytesForwarded,
        bool& outCommittedToClient,
        bool& outClientWriteFailed,
        bool& outTimedOut,
        int& outError,
        std::string& outFailureDetail
    ) const;

    static void reportBackendFailure(
        BackendNode& backend,
        bool isConnectFailure,
        const std::string& reason
    );

    static void sendErrorResponse(
        int clientFd,
        int statusCode,
        const std::string& reasonPhrase,
        const std::string& message
    );

    static void sendOverloadResponse(int clientFd);

public:
    // Multi-backend constructors for round-robin load balancing.
    ReverseProxy(
        int listenPort,
        std::vector<std::shared_ptr<BackendNode>> backends,
        size_t workerThreads = DEFAULT_WORKER_THREADS,
        size_t maxQueueSize = DEFAULT_MAX_QUEUE_SIZE
    );

    ReverseProxy(
        int listenPort,
        std::vector<std::shared_ptr<BackendNode>> backends,
        size_t workerThreads,
        size_t maxQueueSize,
        HealthMonitor::Options healthOptions,
        size_t maxRetries = DEFAULT_MAX_RETRIES,
        std::chrono::milliseconds shutdownGracePeriod = std::chrono::seconds(DEFAULT_SHUTDOWN_TIMEOUT_SEC)
    );

    // Convenience single-backend constructor (preserves Phase 1 compatibility).
    ReverseProxy(
        int listenPort,
        std::string backendHost,
        int backendPort,
        size_t workerThreads = DEFAULT_WORKER_THREADS,
        size_t maxQueueSize = DEFAULT_MAX_QUEUE_SIZE
    );

    ~ReverseProxy();

    ReverseProxy(const ReverseProxy&) = delete;
    ReverseProxy& operator=(const ReverseProxy&) = delete;
    ReverseProxy(ReverseProxy&&) = delete;
    ReverseProxy& operator=(ReverseProxy&&) = delete;

    static bool isValidIPv4(const std::string& address);

    // Only safe/idempotent HTTP methods (GET, HEAD) may be retried automatically.
    // Non-idempotent methods (POST, PUT, PATCH, DELETE, etc.) are never replayed.
    static bool isRetryableMethod(const std::string& method);

    // Thread-safe round-robin backend selector.
    // Releases selectionMutex before returning so callers never hold it during I/O.
    std::shared_ptr<BackendNode> selectNextBackend() const;
    std::shared_ptr<BackendNode> selectNextBackend(
        const std::vector<size_t>& excludedIds
    ) const;

    bool start();

    // Runs the accept loop until stop() or the optional self-pipe wakeFd fires.
    void run(int wakeFd = -1);

    // Safe to call from normal control flow or another thread.
    void stop();

    void handleClient(
        int clientSocket,
        const std::string& clientLabel
    ) const;

    std::string generateStatsHtml() const;
    std::string generateStatsJson() const;
    std::string generateBackendsJson() const;
    std::string generateProxyStatsJson() const;
    std::string generateBackendStatsSummary() const;
    void printBackendStats() const;

    int getListenPort() const;
    size_t getBackendCount() const;
    size_t getWorkerThreadCount() const;
    size_t getMaxQueueSize() const;
    size_t getMaxRetries() const;
    std::chrono::milliseconds getShutdownGracePeriod() const;
};

#endif
