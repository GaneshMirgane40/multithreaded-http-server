#ifndef REVERSE_PROXY_H
#define REVERSE_PROXY_H

#include "socket_fd.h"

#include <atomic>
#include <cstddef>
#include <string>

class ReverseProxy
{
public:
    static constexpr int DEFAULT_LISTEN_PORT = 8080;
    static constexpr const char* DEFAULT_BACKEND_HOST = "127.0.0.1";
    static constexpr int DEFAULT_BACKEND_PORT = 9001;

    static constexpr size_t MAX_HEADER_SIZE = 64 * 1024;        // 64 KiB
    static constexpr size_t MAX_BODY_SIZE = 10 * 1024 * 1024;   // 10 MiB
    static constexpr size_t RECV_BUFFER_SIZE = 8192;            // 8 KiB
    static constexpr int CONNECT_TIMEOUT_SEC = 3;
    static constexpr int IO_TIMEOUT_SEC = 5;

private:
    std::atomic<int> listenSocket;
    std::atomic<bool> running;

    int listenPort;
    std::string backendHost;
    int backendPort;

    void closeListenSocket();

    SocketFd connectToBackend(int& outError) const;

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
    ReverseProxy(
        int listenPort,
        std::string backendHost,
        int backendPort
    );

    ~ReverseProxy();

    ReverseProxy(const ReverseProxy&) = delete;
    ReverseProxy& operator=(const ReverseProxy&) = delete;
    ReverseProxy(ReverseProxy&&) = delete;
    ReverseProxy& operator=(ReverseProxy&&) = delete;

    static bool isValidIPv4(const std::string& address);

    bool start();

    // Runs the accept loop and handles clients sequentially.
    // Phase 1 keeps request handling isolated in handleClient() so a
    // dedicated worker pool can be attached in a later phase.
    void run();

    // Safe to call from a POSIX signal handler or another thread.
    void stop();

    void handleClient(
        int clientSocket,
        const std::string& clientLabel
    ) const;

    int getListenPort() const;
    const std::string& getBackendHost() const;
    int getBackendPort() const;
};

#endif
