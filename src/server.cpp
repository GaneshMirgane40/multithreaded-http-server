#include "server.h"

#include "config.h"
#include "http_request.h"
#include "mime_types.h"
#include "signal_utils.h"

#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <utility>

namespace
{
class ClientSocketGuard
{
private:
    int fd;

public:
    explicit ClientSocketGuard(int fd)
        : fd(fd)
    {
    }

    ~ClientSocketGuard()
    {
        if(fd >= 0)
        {
            ::close(fd);
        }
    }

    ClientSocketGuard(const ClientSocketGuard&) = delete;
    ClientSocketGuard& operator=(const ClientSocketGuard&) = delete;

    int get() const
    {
        return fd;
    }

    int release()
    {
        int current = fd;
        fd = -1;
        return current;
    }
};
}

BasicServer::BasicServer(
    int port,
    int numThreads,
    std::string publicDir,
    std::string logFilePath
)
    : server_socket(-1),
      port(port),
      numThreads(numThreads),
      running(false),
      stats(),
      router(std::move(publicDir)),
      fileHandler(),
      logger(std::move(logFilePath), port),
      threadPool(
          Config::isValidThreads(numThreads)
              ? static_cast<size_t>(numThreads)
              : throw std::invalid_argument("Worker thread count must be positive")
      )
{
    if(!Config::isValidPort(port))
    {
        throw std::invalid_argument(
            "Port must be between "
            + std::to_string(Config::MIN_PORT)
            + " and "
            + std::to_string(Config::MAX_PORT)
        );
    }
}

BasicServer::~BasicServer()
{
    stop();
    threadPool.shutdown();
    closeServerSocket();
}

void BasicServer::closeServerSocket()
{
    int fd = server_socket.exchange(-1, std::memory_order_acq_rel);
    if(fd >= 0)
    {
        ::close(fd);
    }
}

bool BasicServer::sendAll(
    int client_socket,
    const std::string& data
)
{
    const char* ptr = data.data();
    size_t remaining = data.size();

    while(remaining > 0)
    {
        ssize_t sent = ::send(
            client_socket,
            ptr,
            remaining,
            MSG_NOSIGNAL
        );

        if(sent < 0)
        {
            if(errno == EINTR)
            {
                continue;
            }
            return false;
        }

        if(sent == 0)
        {
            return false;
        }

        ptr += sent;
        remaining -= static_cast<size_t>(sent);
    }

    return true;
}

std::string BasicServer::buildResponse(
    const std::string& statusLine,
    const std::string& contentType,
    const std::string& body,
    const std::string& extraHeaders,
    bool includeBody
)
{
    std::string response =
        statusLine
        + "Content-Type: " + contentType + "\r\n"
        + "Content-Length: " + std::to_string(body.size()) + "\r\n"
        + extraHeaders
        + "Connection: close\r\n"
        + "\r\n";

    if(includeBody)
    {
        response += body;
    }

    return response;
}

bool BasicServer::start()
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);

    if(fd < 0)
    {
        Logger::logError(
            std::string("Socket creation failed: ") + std::strerror(errno)
        );
        return false;
    }

    server_socket.store(fd, std::memory_order_release);

    int opt = 1;
    if(::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0)
    {
        Logger::logError(
            std::string("setsockopt(SO_REUSEADDR) failed: ") + std::strerror(errno)
        );
        closeServerSocket();
        return false;
    }

    Logger::logConsole("Socket created successfully");

    sockaddr_in server_addr{};
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(static_cast<uint16_t>(port));

    if(::bind(fd, reinterpret_cast<sockaddr*>(&server_addr), sizeof(server_addr)) < 0)
    {
        Logger::logError(
            std::string("Bind failed on port ")
            + std::to_string(port)
            + ": "
            + std::strerror(errno)
        );
        closeServerSocket();
        return false;
    }

    Logger::logConsole(
        "Socket bound to port " + std::to_string(port)
    );

    if(::listen(fd, 128) < 0)
    {
        Logger::logError(
            std::string("Listen failed on port ")
            + std::to_string(port)
            + ": "
            + std::strerror(errno)
        );
        closeServerSocket();
        return false;
    }

    running.store(true, std::memory_order_release);

    Logger::logConsole(
        "Listening on port "
        + std::to_string(port)
        + " with "
        + std::to_string(numThreads)
        + " worker threads"
    );

    return true;
}

void BasicServer::stop()
{
    running.store(false, std::memory_order_relaxed);

    int fd = server_socket.load(std::memory_order_relaxed);
    if(fd >= 0)
    {
        ::shutdown(fd, SHUT_RDWR);
    }
}

void BasicServer::run(int wakeFd)
{
    Logger::logConsole(
        "Waiting for clients on port " + std::to_string(port) + "..."
    );

    while(running.load(std::memory_order_acquire))
    {
        if(SignalController::isShutdownRequested())
        {
            Logger::logConsole(
                "Server on port " + std::to_string(port)
                + " received shutdown signal ("
                + SignalController::signalName(SignalController::lastSignal())
                + ")."
            );
            running.store(false, std::memory_order_release);
            break;
        }

        int listenFd = server_socket.load(std::memory_order_acquire);
        if(listenFd < 0)
        {
            break;
        }

        pollfd pfds[2]{};
        nfds_t nfds = 1;
        pfds[0].fd = listenFd;
        pfds[0].events = POLLIN;
        if(wakeFd >= 0)
        {
            pfds[1].fd = wakeFd;
            pfds[1].events = POLLIN;
            nfds = 2;
        }

        int pollRc = ::poll(pfds, nfds, -1);
        if(pollRc < 0)
        {
            if(errno == EINTR)
            {
                continue;
            }
            Logger::logError(
                std::string("Poll failed: ") + std::strerror(errno)
            );
            continue;
        }

        if((nfds == 2 && (pfds[1].revents & POLLIN))
           || SignalController::isShutdownRequested())
        {
            Logger::logConsole(
                "Server on port " + std::to_string(port)
                + " received shutdown signal ("
                + SignalController::signalName(SignalController::lastSignal())
                + ")."
            );
            running.store(false, std::memory_order_release);
            break;
        }

        if(!(pfds[0].revents & POLLIN))
        {
            if(pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
            {
                break;
            }
            continue;
        }

        sockaddr_in client_addr{};
        socklen_t client_len = sizeof(client_addr);

        int rawClientFd = ::accept(
            listenFd,
            reinterpret_cast<sockaddr*>(&client_addr),
            &client_len
        );

        if(rawClientFd < 0)
        {
            if(!running.load(std::memory_order_acquire)
               || SignalController::isShutdownRequested())
            {
                break;
            }

            if(errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            {
                continue;
            }

            Logger::logError(
                std::string("Accept failed: ") + std::strerror(errno)
            );
            continue;
        }

        ClientSocketGuard clientGuard(rawClientFd);

        // Apply a receive timeout so stalled clients cannot tie up workers indefinitely
        timeval recvTimeout{};
        recvTimeout.tv_sec = 5;
        recvTimeout.tv_usec = 0;
        ::setsockopt(
            clientGuard.get(),
            SOL_SOCKET,
            SO_RCVTIMEO,
            &recvTimeout,
            sizeof(recvTimeout)
        );

        int fdForWorker = clientGuard.release();

        bool enqueued = false;
        try
        {
            enqueued = threadPool.enqueue(
                [this, fdForWorker]()
                {
                    handleClient(fdForWorker);
                }
            );
        }
        catch(...)
        {
            ::close(fdForWorker);
            throw;
        }

        if(!enqueued)
        {
            ::close(fdForWorker);
            break;
        }
    }

    closeServerSocket();
    threadPool.shutdown();
    Logger::logConsole(
        "Server on port " + std::to_string(port) + " stopped cleanly."
    );
}

void BasicServer::handleClient(
    int client_socket
)
{
    ClientSocketGuard clientGuard(client_socket);

    char buffer[4096];
    ssize_t bytes_received = -1;

    while(true)
    {
        bytes_received = ::recv(
            clientGuard.get(),
            buffer,
            sizeof(buffer) - 1,
            0
        );

        if(bytes_received < 0 && errno == EINTR)
        {
            continue;
        }

        break;
    }

    if(bytes_received <= 0)
    {
        if(bytes_received < 0)
        {
            Logger::logError(
                std::string("recv failed: ") + std::strerror(errno)
            );
        }
        return;
    }

    buffer[bytes_received] = '\0';
    std::string rawRequest(buffer, static_cast<size_t>(bytes_received));

    HttpRequest request;
    stats.incrementTotal();

    if(!request.parse(rawRequest))
    {
        std::string body = "400 Bad Request\n";
        std::string response = buildResponse(
            "HTTP/1.1 400 Bad Request\r\n",
            "text/plain",
            body
        );
        sendAll(clientGuard.get(), response);
        return;
    }

    // Fast path for health checks: avoid disk I/O (both static files and log writes)
    if(router.isHealthCheck(request.path))
    {
        if(request.method != "GET" && request.method != "HEAD")
        {
            std::string body = "405 Method Not Allowed\n";
            std::string response = buildResponse(
                "HTTP/1.1 405 Method Not Allowed\r\n",
                "text/plain",
                body,
                "Allow: GET, HEAD\r\n"
            );
            sendAll(clientGuard.get(), response);
            return;
        }

        bool healthy = running.load(std::memory_order_acquire);
        std::string body = generateHealthJson(healthy);
        std::string statusLine = healthy
            ? "HTTP/1.1 200 OK\r\n"
            : "HTTP/1.1 503 Service Unavailable\r\n";

        if(healthy)
        {
            stats.incrementSuccess();
        }

        std::string response = buildResponse(
            statusLine,
            "application/json",
            body,
            "",
            request.method == "GET"
        );
        sendAll(clientGuard.get(), response);
        return;
    }

    // Fast path for node identification used by load-balancer testing
    if(router.isNodeInfo(request.path))
    {
        if(request.method != "GET" && request.method != "HEAD")
        {
            std::string body = "405 Method Not Allowed\n";
            std::string response = buildResponse(
                "HTTP/1.1 405 Method Not Allowed\r\n",
                "text/plain",
                body,
                "Allow: GET, HEAD\r\n"
            );
            sendAll(clientGuard.get(), response);
            return;
        }

        stats.incrementSuccess();
        std::string body = generateNodeInfoJson();
        std::string response = buildResponse(
            "HTTP/1.1 200 OK\r\n",
            "application/json",
            body,
            "",
            request.method == "GET"
        );
        sendAll(clientGuard.get(), response);
        return;
    }

    logger.logRequest(request.method, request.path);

    Logger::logConsole(
        "[" + std::to_string(port) + "] "
        + request.method + " "
        + request.path + " "
        + request.version
    );

    std::string statusLine = "HTTP/1.1 200 OK\r\n";
    std::string contentType = "text/html";
    std::string body;

    if(request.path == "/stats")
    {
        body = generateStatsPage();
        stats.incrementSuccess();
    }
    else if(request.path == "/api/stats")
    {
        body = generateStatsJson();
        contentType = "application/json";
        stats.incrementSuccess();
    }
    else
    {
        std::string filepath = router.route(request.path);
        bool is404 = router.isNotFoundPath(filepath);
        bool loaded = fileHandler.readFile(filepath, body);

        if(!loaded)
        {
            if(!is404)
            {
                is404 = true;
                filepath = router.getNotFoundPath();
                loaded = fileHandler.readFile(filepath, body);
            }

            if(!loaded)
            {
                body = "404 Not Found\n";
                contentType = "text/plain";
                statusLine = "HTTP/1.1 404 Not Found\r\n";
                stats.incrementNotFound();
            }
            else
            {
                contentType = MimeTypes::getMimeType(filepath);
                statusLine = "HTTP/1.1 404 Not Found\r\n";
                stats.incrementNotFound();
            }
        }
        else
        {
            contentType = MimeTypes::getMimeType(filepath);

            if(is404)
            {
                statusLine = "HTTP/1.1 404 Not Found\r\n";
                stats.incrementNotFound();
            }
            else
            {
                stats.incrementSuccess();
            }
        }
    }

    std::string response = buildResponse(
        statusLine,
        contentType,
        body
    );

    sendAll(clientGuard.get(), response);
}

int BasicServer::getPort() const
{
    return port;
}

int BasicServer::getThreadCount() const
{
    return numThreads;
}

std::string BasicServer::generateStatsPage() const
{
    ServerStats::Snapshot snapshot = stats.getSnapshot();

    return
        "<html>"
        "<head><title>Server Stats</title></head>"
        "<body>"
        "<h1>Server Statistics</h1>"
        "<p>Port: "
        + std::to_string(port)
        + "</p>"
        "<p>Total Requests: "
        + std::to_string(snapshot.total)
        + "</p>"
        "<p>Successful Requests: "
        + std::to_string(snapshot.success)
        + "</p>"
        "<p>404 Requests: "
        + std::to_string(snapshot.notFound)
        + "</p>"
        "</body>"
        "</html>";
}

std::string BasicServer::generateStatsJson() const
{
    ServerStats::Snapshot snapshot = stats.getSnapshot();

    return
        "{\n"
        "    \"port\": "
        + std::to_string(port)
        + ",\n"
        "    \"totalRequests\": "
        + std::to_string(snapshot.total)
        + ",\n"
        "    \"successfulRequests\": "
        + std::to_string(snapshot.success)
        + ",\n"
        "    \"notFoundRequests\": "
        + std::to_string(snapshot.notFound)
        + "\n"
        "}";
}

std::string BasicServer::generateHealthJson(bool healthy) const
{
    return
        std::string("{\"status\":\"")
        + (healthy ? "ok" : "shutting_down")
        + "\",\"port\":"
        + std::to_string(port)
        + "}";
}

std::string BasicServer::generateNodeInfoJson() const
{
    return
        "{\"node\":\"backend-"
        + std::to_string(port)
        + "\",\"port\":"
        + std::to_string(port)
        + ",\"threads\":"
        + std::to_string(numThreads)
        + "}";
}