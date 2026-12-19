#include "health_monitor.h"

#include "logger.h"
#include "socket_fd.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <utility>

namespace
{
bool setShortSocketTimeouts(int fd, int timeoutMs)
{
    timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;

    if(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0)
    {
        return false;
    }

    if(::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0)
    {
        return false;
    }

    return true;
}

SocketFd connectWithTimeoutMs(
    const std::string& host,
    int port,
    int connectTimeoutMs,
    int ioTimeoutMs,
    std::string& outError
)
{
    SocketFd fd(::socket(AF_INET, SOCK_STREAM, 0));
    if(!fd.valid())
    {
        outError = std::string("socket() failed: ") + std::strerror(errno);
        return SocketFd{};
    }

    int flags = ::fcntl(fd.get(), F_GETFL, 0);
    if(flags < 0)
    {
        outError = std::string("fcntl(F_GETFL) failed: ") + std::strerror(errno);
        return SocketFd{};
    }

    if(::fcntl(fd.get(), F_SETFL, flags | O_NONBLOCK) < 0)
    {
        outError = std::string("fcntl(F_SETFL) failed: ") + std::strerror(errno);
        return SocketFd{};
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));

    if(::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1)
    {
        outError = "invalid IPv4 address";
        return SocketFd{};
    }

    int rc = ::connect(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if(rc < 0)
    {
        if(errno != EINPROGRESS)
        {
            outError = std::string("connect() failed: ") + std::strerror(errno);
            return SocketFd{};
        }

        auto deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(connectTimeoutMs);

        while(true)
        {
            auto now = std::chrono::steady_clock::now();
            if(now >= deadline)
            {
                outError = "connect() timed out";
                return SocketFd{};
            }

            int remainingMs = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()
            );
            if(remainingMs <= 0)
            {
                remainingMs = 1;
            }

            pollfd pfd{};
            pfd.fd = fd.get();
            pfd.events = POLLOUT;

            int pollRc = ::poll(&pfd, 1, remainingMs);
            if(pollRc < 0)
            {
                if(errno == EINTR)
                {
                    continue;
                }
                outError = std::string("poll() failed: ") + std::strerror(errno);
                return SocketFd{};
            }

            if(pollRc == 0)
            {
                outError = "connect() timed out";
                return SocketFd{};
            }

            int soError = 0;
            socklen_t soErrorLen = sizeof(soError);
            if(::getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &soError, &soErrorLen) < 0)
            {
                outError = std::string("getsockopt(SO_ERROR) failed: ") + std::strerror(errno);
                return SocketFd{};
            }

            if(soError != 0)
            {
                outError = std::string("connect() failed: ") + std::strerror(soError);
                return SocketFd{};
            }

            break;
        }
    }

    if(::fcntl(fd.get(), F_SETFL, flags) < 0)
    {
        outError = std::string("fcntl(restore blocking) failed: ") + std::strerror(errno);
        return SocketFd{};
    }

    if(!setShortSocketTimeouts(fd.get(), ioTimeoutMs))
    {
        outError = std::string("setsockopt(timeout) failed: ") + std::strerror(errno);
        return SocketFd{};
    }

    return fd;
}
}

HealthMonitor::HealthMonitor(
    std::vector<std::shared_ptr<BackendNode>> backendNodes
)
    : HealthMonitor(std::move(backendNodes), Options{})
{
}

HealthMonitor::HealthMonitor(
    std::vector<std::shared_ptr<BackendNode>> backendNodes,
    Options opts
)
    : backends(std::move(backendNodes)),
      options(opts),
      running(false),
      checksPerformed(0)
{
    if(options.interval.count() <= 0)
    {
        options.interval = std::chrono::milliseconds(500);
    }
    if(options.connectTimeoutMs <= 0)
    {
        options.connectTimeoutMs = 300;
    }
    if(options.ioTimeoutMs <= 0)
    {
        options.ioTimeoutMs = 300;
    }
    if(options.failureThreshold < 1)
    {
        options.failureThreshold = 1;
    }
    if(options.recoveryThreshold < 1)
    {
        options.recoveryThreshold = 1;
    }
}

HealthMonitor::~HealthMonitor()
{
    stop();
}

void HealthMonitor::start()
{
    std::lock_guard<std::mutex> lock(cvMutex);
    if(running)
    {
        return;
    }

    running = true;

    size_t backendCount = 0;
    {
        std::lock_guard<std::mutex> bLock(backendsMutex);
        backendCount = backends.size();
    }

    Logger::logConsole(
        "HealthMonitor started (interval="
        + std::to_string(options.interval.count()) + "ms"
        + ", failureThreshold=" + std::to_string(options.failureThreshold)
        + ", recoveryThreshold=" + std::to_string(options.recoveryThreshold)
        + ", backends=" + std::to_string(backendCount) + ")"
    );

    monitorThread = std::thread(&HealthMonitor::monitorLoop, this);
}

void HealthMonitor::stop()
{
    std::thread threadToJoin;
    bool wasRunning = false;

    {
        std::lock_guard<std::mutex> lock(cvMutex);
        if(running)
        {
            running = false;
            wasRunning = true;
            cv.notify_all();
        }

        if(monitorThread.joinable())
        {
            threadToJoin = std::move(monitorThread);
        }
    }

    if(threadToJoin.joinable())
    {
        threadToJoin.join();
    }

    if(wasRunning)
    {
        Logger::logConsole(
            "HealthMonitor stopped (total checks performed: "
            + std::to_string(checksPerformed.load(std::memory_order_relaxed))
            + ")."
        );
    }
}

bool HealthMonitor::isHttp200Response(const std::string& responseData)
{
    size_t lineEnd = responseData.find("\r\n");
    std::string statusLine = (lineEnd == std::string::npos)
        ? responseData
        : responseData.substr(0, lineEnd);

    // Expect e.g. "HTTP/1.1 200 OK" or "HTTP/1.0 200 OK"
    if(statusLine.size() < 12)
    {
        return false;
    }

    if(statusLine.rfind("HTTP/1.", 0) != 0)
    {
        return false;
    }

    size_t firstSpace = statusLine.find(' ');
    if(firstSpace == std::string::npos || firstSpace + 4 > statusLine.size())
    {
        return false;
    }

    if(statusLine.compare(firstSpace + 1, 3, "200") != 0)
    {
        return false;
    }

    if(statusLine.size() > firstSpace + 4)
    {
        char afterCode = statusLine[firstSpace + 4];
        if(afterCode != ' ' && afterCode != '\r' && afterCode != '\t')
        {
            return false;
        }
    }

    return true;
}

bool HealthMonitor::checkBackend(
    const BackendNode& backend,
    std::string& outError
) const
{
    SocketFd fd = connectWithTimeoutMs(
        backend.host,
        backend.port,
        options.connectTimeoutMs,
        options.ioTimeoutMs,
        outError
    );

    if(!fd.valid())
    {
        return false;
    }

    std::string request =
        "GET /healthz HTTP/1.1\r\n"
        "Host: " + backend.address() + "\r\n"
        "Connection: close\r\n"
        "\r\n";

    if(!SocketUtils::sendAll(fd.get(), request.data(), request.size()))
    {
        outError = std::string("send() failed: ") + std::strerror(errno);
        fd.shutdownBoth();
        return false;
    }

    std::string response;
    char buffer[1024];
    constexpr size_t maxProbeResponse = 4096;

    while(response.size() < maxProbeResponse)
    {
        ssize_t n = ::recv(fd.get(), buffer, sizeof(buffer), 0);
        if(n < 0)
        {
            if(errno == EINTR)
            {
                continue;
            }
            outError = std::string("recv() failed: ") + std::strerror(errno);
            fd.shutdownBoth();
            return false;
        }

        if(n == 0)
        {
            break;
        }

        response.append(buffer, static_cast<size_t>(n));

        // Once the status line has arrived we can evaluate health immediately.
        if(response.find("\r\n") != std::string::npos)
        {
            break;
        }
    }

    fd.shutdownBoth();

    if(response.empty())
    {
        outError = "empty response from /healthz";
        return false;
    }

    if(!isHttp200Response(response))
    {
        size_t lineEnd = response.find("\r\n");
        std::string statusLine = (lineEnd == std::string::npos)
            ? response.substr(0, 64)
            : response.substr(0, lineEnd);
        outError = "non-200 health response: " + statusLine;
        return false;
    }

    return true;
}

void HealthMonitor::monitorLoop()
{
    bool firstCycle = true;

    while(true)
    {
        {
            std::unique_lock<std::mutex> lock(cvMutex);
            if(!running)
            {
                break;
            }
        }

        // Take a safe snapshot before performing any network I/O so no registry
        // mutex is ever held while connecting or waiting on sockets.
        std::vector<std::shared_ptr<BackendNode>> snapshot;
        {
            std::lock_guard<std::mutex> lock(backendsMutex);
            snapshot = backends;
        }

        size_t cycleChecks = 0;
        size_t healthyCount = 0;

        for(const auto& node : snapshot)
        {
            {
                std::lock_guard<std::mutex> lock(cvMutex);
                if(!running)
                {
                    return;
                }
            }

            if(!node)
            {
                continue;
            }

            std::string errorDetail;
            bool ok = checkBackend(*node, errorDetail);
            checksPerformed.fetch_add(1, std::memory_order_relaxed);
            ++cycleChecks;

            if(ok)
            {
                auto transition = node->recordHealthCheckSuccess(options.recoveryThreshold);
                if(transition.currentStatus == HealthStatus::HEALTHY)
                {
                    ++healthyCount;
                }

                if(transition.changed)
                {
                    Logger::logConsole(
                        "HealthMonitor: backend #" + std::to_string(node->id)
                        + " (" + node->address() + ") RECOVERED -> HEALTHY"
                        + " (consecutiveSuccesses="
                        + std::to_string(transition.consecutiveSuccesses) + ")"
                    );
                }
            }
            else
            {
                auto transition = node->recordHealthCheckFailure(options.failureThreshold);

                if(transition.changed)
                {
                    Logger::logError(
                        "HealthMonitor: backend #" + std::to_string(node->id)
                        + " (" + node->address() + ") marked UNHEALTHY"
                        + " (consecutiveFailures="
                        + std::to_string(transition.consecutiveFailures)
                        + ", reason=" + errorDetail + ")"
                    );
                }
                else if(transition.currentStatus == HealthStatus::HEALTHY
                        && transition.consecutiveFailures == 1)
                {
                    Logger::logError(
                        "HealthMonitor: backend #" + std::to_string(node->id)
                        + " (" + node->address() + ") health check failed"
                        + " (1/" + std::to_string(options.failureThreshold)
                        + ", reason=" + errorDetail + ")"
                    );
                }
            }
        }

        if(firstCycle)
        {
            Logger::logConsole(
                "HealthMonitor: initial check cycle complete ("
                + std::to_string(healthyCount) + "/"
                + std::to_string(cycleChecks) + " passed /healthz)"
            );
            firstCycle = false;
        }

        std::unique_lock<std::mutex> lock(cvMutex);
        cv.wait_for(
            lock,
            options.interval,
            [this]()
            {
                return !running;
            }
        );

        if(!running)
        {
            break;
        }
    }
}

uint64_t HealthMonitor::getChecksPerformed() const
{
    return checksPerformed.load(std::memory_order_relaxed);
}
