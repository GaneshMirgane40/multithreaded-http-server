#include "reverse_proxy.h"

#include "config.h"
#include "http_request.h"
#include "logger.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace
{
std::string toLowerCopy(const std::string& input)
{
    std::string out = input;
    std::transform(
        out.begin(),
        out.end(),
        out.begin(),
        [](unsigned char ch)
        {
            return static_cast<char>(std::tolower(ch));
        }
    );
    return out;
}

std::string trimWhitespace(const std::string& input)
{
    size_t start = 0;
    while(start < input.size() && std::isspace(static_cast<unsigned char>(input[start])))
    {
        ++start;
    }

    size_t end = input.size();
    while(end > start && std::isspace(static_cast<unsigned char>(input[end - 1])))
    {
        --end;
    }

    return input.substr(start, end - start);
}

bool parseContentLength(const std::string& value, size_t& outLength)
{
    std::string trimmed = trimWhitespace(value);
    if(trimmed.empty())
    {
        return false;
    }

    size_t result = 0;
    constexpr size_t maxSize = std::numeric_limits<size_t>::max();

    for(char ch : trimmed)
    {
        if(!std::isdigit(static_cast<unsigned char>(ch)))
        {
            return false;
        }

        size_t digit = static_cast<size_t>(ch - '0');
        if(result > (maxSize - digit) / 10)
        {
            return false;
        }
        result = result * 10 + digit;
    }

    outLength = result;
    return true;
}

bool parseHeaderMetadata(
    const std::string& headerSection,
    std::string& outMethod,
    std::string& outPath,
    size_t& outContentLength,
    bool& outHasContentLength,
    int& outErrorStatus,
    std::string& outErrorMessage
)
{
    outHasContentLength = false;
    outContentLength = 0;

    size_t firstLineEnd = headerSection.find("\r\n");
    std::string requestLine = (firstLineEnd == std::string::npos)
        ? headerSection
        : headerSection.substr(0, firstLineEnd);

    HttpRequest request;
    if(!request.parse(requestLine))
    {
        outErrorStatus = 400;
        outErrorMessage = "Invalid HTTP request line\n";
        return false;
    }

    if(request.version.rfind("HTTP/", 0) != 0)
    {
        outErrorStatus = 400;
        outErrorMessage = "Invalid HTTP version\n";
        return false;
    }

    outMethod = request.method;
    outPath = request.path;

    if(firstLineEnd == std::string::npos)
    {
        return true;
    }

    size_t pos = firstLineEnd + 2;
    while(pos < headerSection.size())
    {
        size_t lineEnd = headerSection.find("\r\n", pos);
        std::string line = (lineEnd == std::string::npos)
            ? headerSection.substr(pos)
            : headerSection.substr(pos, lineEnd - pos);

        if(line.empty())
        {
            break;
        }

        size_t colonPos = line.find(':');
        if(colonPos == std::string::npos)
        {
            outErrorStatus = 400;
            outErrorMessage = "Malformed HTTP header\n";
            return false;
        }

        std::string name = toLowerCopy(trimWhitespace(line.substr(0, colonPos)));
        std::string value = trimWhitespace(line.substr(colonPos + 1));

        if(name == "content-length")
        {
            size_t parsedLength = 0;
            if(!parseContentLength(value, parsedLength))
            {
                outErrorStatus = 400;
                outErrorMessage = "Invalid Content-Length header\n";
                return false;
            }

            if(outHasContentLength && outContentLength != parsedLength)
            {
                outErrorStatus = 400;
                outErrorMessage = "Conflicting Content-Length headers\n";
                return false;
            }

            outHasContentLength = true;
            outContentLength = parsedLength;
        }
        else if(name == "transfer-encoding")
        {
            std::string lowerVal = toLowerCopy(value);
            if(lowerVal != "identity")
            {
                outErrorStatus = 501;
                outErrorMessage = "Transfer-Encoding is not supported by this proxy\n";
                return false;
            }
        }
        else if(name == "upgrade")
        {
            outErrorStatus = 501;
            outErrorMessage = "HTTP protocol upgrades are not supported by this proxy\n";
            return false;
        }
        else if(name == "connection")
        {
            std::string lowerVal = toLowerCopy(value);
            if(lowerVal.find("upgrade") != std::string::npos)
            {
                outErrorStatus = 501;
                outErrorMessage = "HTTP protocol upgrades are not supported by this proxy\n";
                return false;
            }
        }

        if(lineEnd == std::string::npos)
        {
            break;
        }
        pos = lineEnd + 2;
    }

    if(outContentLength > ReverseProxy::MAX_BODY_SIZE)
    {
        outErrorStatus = 413;
        outErrorMessage = "Request body exceeds proxy size limit\n";
        return false;
    }

    return true;
}

std::string formatClientAddress(const sockaddr_in& addr)
{
    char ipBuffer[INET_ADDRSTRLEN] = {0};
    const char* converted = ::inet_ntop(
        AF_INET,
        &addr.sin_addr,
        ipBuffer,
        sizeof(ipBuffer)
    );

    std::string ip = (converted != nullptr) ? ipBuffer : "unknown";
    return ip + ":" + std::to_string(ntohs(addr.sin_port));
}
}

ReverseProxy::ReverseProxy(
    int listenPort,
    std::vector<std::shared_ptr<BackendNode>> backendNodes,
    size_t workerThreads
)
    : ReverseProxy(listenPort, std::move(backendNodes), workerThreads, HealthMonitor::Options{})
{
}

ReverseProxy::ReverseProxy(
    int listenPort,
    std::vector<std::shared_ptr<BackendNode>> backendNodes,
    size_t workerThreads,
    HealthMonitor::Options healthOptions
)
    : listenSocket(-1),
      running(false),
      listenPort(listenPort),
      workerThreadCount(workerThreads),
      backends(std::move(backendNodes)),
      nextBackendIndex(0),
      threadPool(workerThreads),
      healthMonitor(backends, healthOptions)
{
    if(!Config::isValidPort(this->listenPort))
    {
        throw std::invalid_argument("Invalid proxy listen port");
    }

    if(this->backends.empty())
    {
        throw std::invalid_argument("At least one backend node must be configured");
    }

    for(const auto& node : this->backends)
    {
        if(!node)
        {
            throw std::invalid_argument("Backend node entry cannot be null");
        }
        if(!BackendNode::isValidIPv4(node->host))
        {
            throw std::invalid_argument("Invalid backend IPv4 address: " + node->host);
        }
        if(!Config::isValidPort(node->port))
        {
            throw std::invalid_argument("Invalid backend port: " + std::to_string(node->port));
        }
    }
}

ReverseProxy::ReverseProxy(
    int listenPort,
    std::string backendHost,
    int backendPort,
    size_t workerThreads
)
    : ReverseProxy(
          listenPort,
          {std::make_shared<BackendNode>(1, std::move(backendHost), backendPort)},
          workerThreads
      )
{
}

ReverseProxy::~ReverseProxy()
{
    stop();
    healthMonitor.stop();
    threadPool.shutdown();
    closeListenSocket();
}

bool ReverseProxy::isValidIPv4(const std::string& address)
{
    return BackendNode::isValidIPv4(address);
}

std::shared_ptr<BackendNode> ReverseProxy::selectNextBackend() const
{
    std::lock_guard<std::mutex> lock(selectionMutex);

    const size_t count = backends.size();
    if(count == 0)
    {
        return nullptr;
    }

    for(size_t offset = 0; offset < count; ++offset)
    {
        size_t index = (nextBackendIndex + offset) % count;
        if(backends[index]->isHealthy())
        {
            nextBackendIndex = (index + 1) % count;
            return backends[index];
        }
    }

    return nullptr;
}

void ReverseProxy::closeListenSocket()
{
    int fd = listenSocket.exchange(-1, std::memory_order_acq_rel);
    if(fd >= 0)
    {
        ::close(fd);
    }
}

bool ReverseProxy::start()
{
    SocketFd fd(::socket(AF_INET, SOCK_STREAM, 0));
    if(!fd.valid())
    {
        Logger::logError(
            std::string("Proxy socket creation failed: ") + std::strerror(errno)
        );
        return false;
    }

    int opt = 1;
    if(::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0)
    {
        Logger::logError(
            std::string("Proxy setsockopt(SO_REUSEADDR) failed: ") + std::strerror(errno)
        );
        return false;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(static_cast<uint16_t>(listenPort));

    if(::bind(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0)
    {
        Logger::logError(
            "Proxy bind failed on port "
            + std::to_string(listenPort)
            + ": "
            + std::strerror(errno)
        );
        return false;
    }

    if(::listen(fd.get(), 128) < 0)
    {
        Logger::logError(
            "Proxy listen failed on port "
            + std::to_string(listenPort)
            + ": "
            + std::strerror(errno)
        );
        return false;
    }

    listenSocket.store(fd.release(), std::memory_order_release);
    running.store(true, std::memory_order_release);

    std::ostringstream backendList;
    for(size_t i = 0; i < backends.size(); ++i)
    {
        if(i > 0)
        {
            backendList << ", ";
        }
        backendList << "#" << backends[i]->id << "=" << backends[i]->address();
    }

    Logger::logConsole(
        "Reverse proxy listening on port "
        + std::to_string(listenPort)
        + " with " + std::to_string(workerThreadCount) + " worker threads"
        + " -> backends [" + backendList.str() + "]"
    );

    healthMonitor.start();

    return true;
}

void ReverseProxy::stop()
{
    running.store(false, std::memory_order_relaxed);

    int fd = listenSocket.load(std::memory_order_relaxed);
    if(fd >= 0)
    {
        ::shutdown(fd, SHUT_RDWR);
    }
}

void ReverseProxy::run()
{
    Logger::logConsole("Waiting for client connections...");

    while(running.load(std::memory_order_acquire))
    {
        int fd = listenSocket.load(std::memory_order_acquire);
        if(fd < 0)
        {
            break;
        }

        sockaddr_in clientAddr{};
        socklen_t clientLen = sizeof(clientAddr);

        int rawClientFd = ::accept(
            fd,
            reinterpret_cast<sockaddr*>(&clientAddr),
            &clientLen
        );

        if(rawClientFd < 0)
        {
            if(!running.load(std::memory_order_acquire))
            {
                break;
            }

            if(errno == EINTR)
            {
                continue;
            }

            Logger::logError(
                std::string("Proxy accept failed: ") + std::strerror(errno)
            );
            continue;
        }

        SocketFd clientGuard(rawClientFd);
        std::string clientLabel = formatClientAddress(clientAddr);
        int fdForWorker = clientGuard.release();

        bool enqueued = false;
        try
        {
            enqueued = threadPool.enqueue(
                [this, fdForWorker, clientLabel]()
                {
                    handleClient(fdForWorker, clientLabel);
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

    closeListenSocket();
    healthMonitor.stop();
    threadPool.shutdown();
    printBackendStats();
    Logger::logConsole(
        "Reverse proxy on port " + std::to_string(listenPort) + " stopped cleanly."
    );
}

SocketFd ReverseProxy::connectToBackend(
    const BackendNode& backend,
    int& outError
) const
{
    outError = 0;

    SocketFd backendFd(::socket(AF_INET, SOCK_STREAM, 0));
    if(!backendFd.valid())
    {
        outError = errno;
        return SocketFd{};
    }

    int flags = ::fcntl(backendFd.get(), F_GETFL, 0);
    if(flags < 0)
    {
        outError = errno;
        return SocketFd{};
    }

    if(::fcntl(backendFd.get(), F_SETFL, flags | O_NONBLOCK) < 0)
    {
        outError = errno;
        return SocketFd{};
    }

    sockaddr_in backendAddr{};
    backendAddr.sin_family = AF_INET;
    backendAddr.sin_port = htons(static_cast<uint16_t>(backend.port));

    if(::inet_pton(AF_INET, backend.host.c_str(), &backendAddr.sin_addr) != 1)
    {
        outError = EINVAL;
        return SocketFd{};
    }

    int rc = ::connect(
        backendFd.get(),
        reinterpret_cast<sockaddr*>(&backendAddr),
        sizeof(backendAddr)
    );

    if(rc < 0)
    {
        if(errno != EINPROGRESS)
        {
            outError = errno;
            return SocketFd{};
        }

        auto deadline = std::chrono::steady_clock::now()
            + std::chrono::seconds(CONNECT_TIMEOUT_SEC);

        while(true)
        {
            auto now = std::chrono::steady_clock::now();
            if(now >= deadline)
            {
                outError = ETIMEDOUT;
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
            pfd.fd = backendFd.get();
            pfd.events = POLLOUT;

            int pollRc = ::poll(&pfd, 1, remainingMs);
            if(pollRc < 0)
            {
                if(errno == EINTR)
                {
                    continue;
                }
                outError = errno;
                return SocketFd{};
            }

            if(pollRc == 0)
            {
                outError = ETIMEDOUT;
                return SocketFd{};
            }

            int soError = 0;
            socklen_t soErrorLen = sizeof(soError);
            if(::getsockopt(backendFd.get(), SOL_SOCKET, SO_ERROR, &soError, &soErrorLen) < 0)
            {
                outError = errno;
                return SocketFd{};
            }

            if(soError != 0)
            {
                outError = soError;
                return SocketFd{};
            }

            break;
        }
    }

    // Restore blocking mode so recv()/send() honor SO_RCVTIMEO/SO_SNDTIMEO cleanly.
    if(::fcntl(backendFd.get(), F_SETFL, flags) < 0)
    {
        outError = errno;
        return SocketFd{};
    }

    if(!SocketUtils::setSocketTimeouts(backendFd.get(), IO_TIMEOUT_SEC, IO_TIMEOUT_SEC))
    {
        outError = errno;
        return SocketFd{};
    }

    return backendFd;
}

bool ReverseProxy::readClientRequest(
    int clientFd,
    std::string& outRawRequest,
    std::string& outMethod,
    std::string& outPath,
    int& outErrorStatus,
    std::string& outErrorMessage
) const
{
    outRawRequest.clear();
    outMethod.clear();
    outPath.clear();
    outErrorStatus = 0;
    outErrorMessage.clear();

    char buffer[RECV_BUFFER_SIZE];
    size_t headerEnd = std::string::npos;

    // 1. Read until end of HTTP headers ("\r\n\r\n")
    while(headerEnd == std::string::npos)
    {
        ssize_t n = ::recv(clientFd, buffer, sizeof(buffer), 0);
        if(n < 0)
        {
            if(errno == EINTR)
            {
                continue;
            }
            if(errno == EAGAIN || errno == EWOULDBLOCK)
            {
                outErrorStatus = 408;
                outErrorMessage = "Request Timeout\n";
                return false;
            }
            Logger::logError(
                std::string("Failed reading client request headers: ") + std::strerror(errno)
            );
            return false;
        }

        if(n == 0)
        {
            if(!outRawRequest.empty())
            {
                outErrorStatus = 400;
                outErrorMessage = "Incomplete HTTP request headers\n";
            }
            return false;
        }

        if(outRawRequest.size() + static_cast<size_t>(n) > MAX_HEADER_SIZE)
        {
            // Check whether "\r\n\r\n" arrived inside this chunk before rejecting.
            size_t searchStart = (outRawRequest.size() >= 3) ? outRawRequest.size() - 3 : 0;
            outRawRequest.append(buffer, static_cast<size_t>(n));
            headerEnd = outRawRequest.find("\r\n\r\n", searchStart);

            if(headerEnd == std::string::npos || headerEnd > MAX_HEADER_SIZE)
            {
                outErrorStatus = 431;
                outErrorMessage = "Request Header Fields Too Large\n";
                return false;
            }
            break;
        }

        size_t searchStart = (outRawRequest.size() >= 3) ? outRawRequest.size() - 3 : 0;
        outRawRequest.append(buffer, static_cast<size_t>(n));
        headerEnd = outRawRequest.find("\r\n\r\n", searchStart);
    }

    // 2. Parse request line & validate relevant headers (Content-Length, Transfer-Encoding, Upgrade)
    std::string headerSection = outRawRequest.substr(0, headerEnd);
    size_t contentLength = 0;
    bool hasContentLength = false;

    if(!parseHeaderMetadata(
           headerSection,
           outMethod,
           outPath,
           contentLength,
           hasContentLength,
           outErrorStatus,
           outErrorMessage))
    {
        return false;
    }

    // 3. Read remaining body bytes if Content-Length is present
    size_t bodyStart = headerEnd + 4;
    size_t bodyReceived = outRawRequest.size() - bodyStart;

    while(hasContentLength && bodyReceived < contentLength)
    {
        size_t remaining = contentLength - bodyReceived;
        size_t chunkSize = std::min(remaining, sizeof(buffer));

        ssize_t n = ::recv(clientFd, buffer, chunkSize, 0);
        if(n < 0)
        {
            if(errno == EINTR)
            {
                continue;
            }
            if(errno == EAGAIN || errno == EWOULDBLOCK)
            {
                outErrorStatus = 408;
                outErrorMessage = "Request Timeout while reading body\n";
                return false;
            }
            Logger::logError(
                std::string("Failed reading client request body: ") + std::strerror(errno)
            );
            return false;
        }

        if(n == 0)
        {
            outErrorStatus = 400;
            outErrorMessage = "Incomplete HTTP request body\n";
            return false;
        }

        outRawRequest.append(buffer, static_cast<size_t>(n));
        bodyReceived += static_cast<size_t>(n);
    }

    // Trim any unexpected trailing bytes beyond Content-Length so only this request is forwarded.
    size_t expectedTotalSize = bodyStart + (hasContentLength ? contentLength : 0);
    if(outRawRequest.size() > expectedTotalSize)
    {
        outRawRequest.resize(expectedTotalSize);
    }

    return true;
}

bool ReverseProxy::forwardResponse(
    int backendFd,
    int clientFd,
    size_t& outBytesForwarded,
    bool& outSentAnyBytes,
    bool& outTimedOut,
    int& outError
) const
{
    outBytesForwarded = 0;
    outSentAnyBytes = false;
    outTimedOut = false;
    outError = 0;

    char buffer[RECV_BUFFER_SIZE];

    while(true)
    {
        ssize_t n = ::recv(backendFd, buffer, sizeof(buffer), 0);
        if(n < 0)
        {
            if(errno == EINTR)
            {
                continue;
            }
            if(errno == EAGAIN || errno == EWOULDBLOCK)
            {
                outTimedOut = true;
            }
            outError = errno;
            return false;
        }

        if(n == 0)
        {
            // Backend closed connection cleanly (matches Phase 0 Connection: close behavior).
            return outSentAnyBytes;
        }

        if(!SocketUtils::sendAll(clientFd, buffer, static_cast<size_t>(n)))
        {
            outError = errno;
            // Mark that we attempted/started sending so we never emit a second HTTP response.
            outSentAnyBytes = true;
            return false;
        }

        outSentAnyBytes = true;
        outBytesForwarded += static_cast<size_t>(n);
    }
}

void ReverseProxy::sendErrorResponse(
    int clientFd,
    int statusCode,
    const std::string& reasonPhrase,
    const std::string& message
)
{
    std::string response =
        "HTTP/1.1 " + std::to_string(statusCode) + " " + reasonPhrase + "\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: " + std::to_string(message.size()) + "\r\n"
        "Connection: close\r\n"
        "\r\n"
        + message;

    SocketUtils::sendAll(clientFd, response.data(), response.size());
}

void ReverseProxy::handleClient(
    int clientSocket,
    const std::string& clientLabel
) const
{
    auto startTime = std::chrono::steady_clock::now();
    SocketFd clientFd(clientSocket);

    SocketUtils::setSocketTimeouts(clientFd.get(), IO_TIMEOUT_SEC, IO_TIMEOUT_SEC);

    Logger::logConsole("Incoming client connection from " + clientLabel);

    std::string rawRequest;
    std::string method;
    std::string path;
    int errorStatus = 0;
    std::string errorMessage;

    if(!readClientRequest(
           clientFd.get(),
           rawRequest,
           method,
           path,
           errorStatus,
           errorMessage))
    {
        if(errorStatus != 0)
        {
            std::string reason = "Bad Request";
            if(errorStatus == 408) reason = "Request Timeout";
            else if(errorStatus == 413) reason = "Payload Too Large";
            else if(errorStatus == 431) reason = "Request Header Fields Too Large";
            else if(errorStatus == 501) reason = "Not Implemented";

            Logger::logError(
                "Client " + clientLabel + " request rejected ("
                + std::to_string(errorStatus) + " " + reason + ")"
            );
            sendErrorResponse(clientFd.get(), errorStatus, reason, errorMessage);
        }
        clientFd.shutdownBoth();
        return;
    }

    // Proxy-local backend health observability endpoint (never forwarded upstream).
    if(path == "/backends")
    {
        if(method != "GET" && method != "HEAD")
        {
            const std::string body = "405 Method Not Allowed\n";
            std::string response =
                "HTTP/1.1 405 Method Not Allowed\r\n"
                "Content-Type: text/plain\r\n"
                "Content-Length: " + std::to_string(body.size()) + "\r\n"
                "Allow: GET, HEAD\r\n"
                "Connection: close\r\n"
                "\r\n"
                + body;
            SocketUtils::sendAll(clientFd.get(), response.data(), response.size());
            clientFd.shutdownBoth();
            return;
        }

        std::string body = generateBackendsJson();
        std::string response =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/json\r\n"
            "Content-Length: " + std::to_string(body.size()) + "\r\n"
            "Connection: close\r\n"
            "\r\n";
        if(method == "GET")
        {
            response += body;
        }

        SocketUtils::sendAll(clientFd.get(), response.data(), response.size());
        clientFd.shutdownBoth();
        return;
    }

    std::shared_ptr<BackendNode> backend = selectNextBackend();
    if(!backend)
    {
        Logger::logError(
            "No healthy backend nodes available for " + method + " " + path
        );
        sendErrorResponse(
            clientFd.get(),
            503,
            "Service Unavailable",
            "503 Service Unavailable: no healthy backend nodes available\n"
        );
        clientFd.shutdownBoth();
        return;
    }

    uint64_t backendReqNumber = backend->recordRequest();
    std::string backendLabel =
        "#" + std::to_string(backend->id) + " (" + backend->address() + ")";

    Logger::logConsole(
        "Request " + method + " " + path
        + " from " + clientLabel
        + " -> backend " + backendLabel
        + " [node_req=" + std::to_string(backendReqNumber) + "]"
    );

    int connectErr = 0;
    SocketFd backendFd = connectToBackend(*backend, connectErr);
    if(!backendFd.valid())
    {
        backend->recordFailure();
        Logger::logError(
            "Backend connection failed " + backendLabel + ": "
            + std::strerror(connectErr)
        );
        sendErrorResponse(
            clientFd.get(),
            502,
            "Bad Gateway",
            "502 Bad Gateway: unable to connect to backend server\n"
        );
        clientFd.shutdownBoth();
        return;
    }

    Logger::logConsole("Connected to backend " + backendLabel);

    if(!SocketUtils::sendAll(backendFd.get(), rawRequest.data(), rawRequest.size()))
    {
        backend->recordFailure();
        Logger::logError(
            "Failed forwarding request to backend " + backendLabel + ": "
            + std::strerror(errno)
        );
        sendErrorResponse(
            clientFd.get(),
            502,
            "Bad Gateway",
            "502 Bad Gateway: failed forwarding request to backend server\n"
        );
        backendFd.shutdownBoth();
        clientFd.shutdownBoth();
        return;
    }

    size_t bytesForwarded = 0;
    bool sentAnyBytes = false;
    bool timedOut = false;
    int forwardErr = 0;

    bool ok = forwardResponse(
        backendFd.get(),
        clientFd.get(),
        bytesForwarded,
        sentAnyBytes,
        timedOut,
        forwardErr
    );

    backendFd.shutdownBoth();

    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startTime
    ).count();

    if(!ok)
    {
        backend->recordFailure();
        if(!sentAnyBytes)
        {
            if(timedOut)
            {
                Logger::logError(
                    "Backend " + backendLabel + " timed out before sending response"
                );
                sendErrorResponse(
                    clientFd.get(),
                    504,
                    "Gateway Timeout",
                    "504 Gateway Timeout: backend did not respond in time\n"
                );
            }
            else
            {
                std::string detail = (forwardErr != 0)
                    ? std::strerror(forwardErr)
                    : "backend closed connection without sending a response";
                Logger::logError(
                    "Backend " + backendLabel + " response error: " + detail
                );
                sendErrorResponse(
                    clientFd.get(),
                    502,
                    "Bad Gateway",
                    "502 Bad Gateway: invalid response from backend server\n"
                );
            }
        }
        else
        {
            // Never write a second HTTP response once response bytes have started flowing.
            Logger::logError(
                "Response forwarding interrupted from backend " + backendLabel
                + " after " + std::to_string(bytesForwarded)
                + " bytes ("
                + std::strerror(forwardErr)
                + "); closing connection"
            );
        }

        clientFd.shutdownBoth();
        return;
    }

    Logger::logConsole(
        "Forwarded " + std::to_string(bytesForwarded)
        + " bytes from backend " + backendLabel
        + " for " + method + " " + path
        + " in " + std::to_string(elapsedMs) + " ms"
    );

    clientFd.shutdownBoth();
}

std::string ReverseProxy::generateBackendsJson() const
{
    std::ostringstream out;
    out << "{\n  \"backends\": [\n";

    for(size_t i = 0; i < backends.size(); ++i)
    {
        const auto& node = backends[i];
        auto snap = node->getHealthSnapshot();

        out << "    {\n"
            << "      \"id\": \"" << node->nodeName() << "\",\n"
            << "      \"host\": \"" << node->host << "\",\n"
            << "      \"port\": " << node->port << ",\n"
            << "      \"status\": \"" << BackendNode::statusToString(snap.status) << "\",\n"
            << "      \"consecutiveFailures\": " << snap.consecutiveFailures << ",\n"
            << "      \"consecutiveSuccesses\": " << snap.consecutiveSuccesses << ",\n"
            << "      \"lastCheckSucceeded\": " << (snap.lastCheckSucceeded ? "true" : "false") << ",\n"
            << "      \"totalRequests\": " << node->getTotalRequests() << ",\n"
            << "      \"failedRequests\": " << node->getFailedRequests() << "\n"
            << "    }";

        if(i + 1 < backends.size())
        {
            out << ",";
        }
        out << "\n";
    }

    out << "  ]\n}";
    return out.str();
}

std::string ReverseProxy::generateBackendStatsSummary() const
{
    std::ostringstream out;
    out << "Backend distribution summary:\n";
    for(const auto& node : backends)
    {
        out << "  Backend #" << node->id
            << " (" << node->address() << ")"
            << " handled " << node->getTotalRequests() << " requests"
            << " (" << node->getFailedRequests() << " failed)\n";
    }
    return out.str();
}

void ReverseProxy::printBackendStats() const
{
    std::string summary = generateBackendStatsSummary();
    if(!summary.empty() && summary.back() == '\n')
    {
        summary.pop_back();
    }
    Logger::logConsole(summary);
}

int ReverseProxy::getListenPort() const
{
    return listenPort;
}

size_t ReverseProxy::getBackendCount() const
{
    return backends.size();
}

size_t ReverseProxy::getWorkerThreadCount() const
{
    return workerThreadCount;
}
