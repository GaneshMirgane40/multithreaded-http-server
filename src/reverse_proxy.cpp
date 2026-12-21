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

bool parseResponseHeaderCompleteness(
    const std::string& headerSection,
    const std::string& method,
    bool& outExpectsBody,
    bool& outHasContentLength,
    size_t& outContentLength,
    std::string& outErrorDetail
)
{
    outExpectsBody = true;
    outHasContentLength = false;
    outContentLength = 0;

    size_t firstLineEnd = headerSection.find("\r\n");
    std::string statusLine = (firstLineEnd == std::string::npos)
        ? headerSection
        : headerSection.substr(0, firstLineEnd);

    if(statusLine.rfind("HTTP/", 0) != 0)
    {
        outErrorDetail = "invalid HTTP status line";
        return false;
    }

    size_t firstSpace = statusLine.find(' ');
    if(firstSpace == std::string::npos || firstSpace + 4 > statusLine.size())
    {
        outErrorDetail = "malformed HTTP status code";
        return false;
    }

    std::string codeStr = statusLine.substr(firstSpace + 1, 3);
    int statusCode = 0;
    if(!Config::parsePositiveInt(codeStr, statusCode))
    {
        outErrorDetail = "non-numeric HTTP status code";
        return false;
    }

    outExpectsBody =
        (method != "HEAD")
        && !(statusCode >= 100 && statusCode < 200)
        && statusCode != 204
        && statusCode != 304;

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
        if(colonPos != std::string::npos)
        {
            std::string name = toLowerCopy(trimWhitespace(line.substr(0, colonPos)));
            if(name == "content-length")
            {
                std::string value = trimWhitespace(line.substr(colonPos + 1));
                size_t parsedLength = 0;
                if(!parseContentLength(value, parsedLength))
                {
                    outErrorDetail = "invalid Content-Length in backend response";
                    return false;
                }
                outHasContentLength = true;
                outContentLength = parsedLength;
            }
        }

        if(lineEnd == std::string::npos)
        {
            break;
        }
        pos = lineEnd + 2;
    }

    return true;
}
}

ReverseProxy::ReverseProxy(
    int listenPort,
    std::vector<std::shared_ptr<BackendNode>> backendNodes,
    size_t workerThreads,
    size_t maxQueueSize
)
    : ReverseProxy(
          listenPort,
          std::move(backendNodes),
          workerThreads,
          maxQueueSize,
          HealthMonitor::Options{},
          DEFAULT_MAX_RETRIES
      )
{
}

ReverseProxy::ReverseProxy(
    int listenPort,
    std::vector<std::shared_ptr<BackendNode>> backendNodes,
    size_t workerThreads,
    size_t maxQueueSize,
    HealthMonitor::Options healthOptions,
    size_t maxRetries
)
    : listenSocket(-1),
      running(false),
      listenPort(listenPort),
      workerThreadCount(workerThreads),
      maxQueueSize(maxQueueSize),
      maxRetries(maxRetries),
      backends(std::move(backendNodes)),
      nextBackendIndex(0),
      totalRetries(0),
      failoverAttempts(0),
      successfulFailovers(0),
      failedFailovers(0),
      acceptedConnections(0),
      overloadedConnections(0),
      threadPool(workerThreads, maxQueueSize, ProxyThreadPool::ShutdownPolicy::Drain),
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
    size_t workerThreads,
    size_t maxQueueSize
)
    : ReverseProxy(
          listenPort,
          {std::make_shared<BackendNode>(1, std::move(backendHost), backendPort)},
          workerThreads,
          maxQueueSize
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

bool ReverseProxy::isRetryableMethod(const std::string& method)
{
    return method == "GET" || method == "HEAD";
}

std::shared_ptr<BackendNode> ReverseProxy::selectNextBackend() const
{
    return selectNextBackend({});
}

std::shared_ptr<BackendNode> ReverseProxy::selectNextBackend(
    const std::vector<size_t>& excludedIds
) const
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
        const auto& candidate = backends[index];

        bool excluded = std::find(
            excludedIds.begin(),
            excludedIds.end(),
            candidate->id
        ) != excludedIds.end();

        if(!excluded && candidate->isHealthy())
        {
            nextBackendIndex = (index + 1) % count;
            return candidate;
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
        + ", maxQueueSize=" + std::to_string(maxQueueSize)
        + ", maxRetries=" + std::to_string(maxRetries)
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

        // Transfer ownership to a shared RAII SocketFd so the descriptor is
        // guaranteed to close on every path (accepted, rejected, cancelled, or error).
        auto clientSocketPtr = std::make_shared<SocketFd>(rawClientFd);
        acceptedConnections.fetch_add(1, std::memory_order_relaxed);
        std::string clientLabel = formatClientAddress(clientAddr);

        ProxyThreadPool::EnqueueResult enqueueResult =
            ProxyThreadPool::EnqueueResult::ShuttingDown;

        try
        {
            enqueueResult = threadPool.tryEnqueue(
                [this, clientSocketPtr, clientLabel]()
                {
                    int ownedFd = clientSocketPtr->release();
                    if(ownedFd >= 0)
                    {
                        handleClient(ownedFd, clientLabel);
                    }
                }
            );
        }
        catch(const std::exception& e)
        {
            Logger::logError(
                std::string("Failed to enqueue client connection: ") + e.what()
            );
            sendOverloadResponse(clientSocketPtr->get());
            clientSocketPtr->shutdownBoth();
            continue;
        }

        if(enqueueResult == ProxyThreadPool::EnqueueResult::QueueFull)
        {
            uint64_t rejectedCount =
                overloadedConnections.fetch_add(1, std::memory_order_relaxed) + 1;

            // Log occasionally to avoid flooding under heavy overload while keeping visibility.
            if(rejectedCount == 1 || rejectedCount % 50 == 0)
            {
                Logger::logError(
                    "Proxy task queue full (capacity="
                    + std::to_string(maxQueueSize)
                    + "); rejecting connection with 503 (totalRejected="
                    + std::to_string(rejectedCount) + ")"
                );
            }

            sendOverloadResponse(clientSocketPtr->get());
            clientSocketPtr->shutdownBoth();
            continue;
        }

        if(enqueueResult == ProxyThreadPool::EnqueueResult::ShuttingDown)
        {
            clientSocketPtr->shutdownBoth();
            break;
        }
    }

    // Documented shutdown order:
    //   1. Stop accepting new client connections (closeListenSocket)
    //   2. Stop and join background health-monitoring thread
    //   3. Shut down and join proxy worker pool (draining accepted queued tasks)
    //   4. Print final summary; backend registry & metrics destroy afterwards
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

void ReverseProxy::reportBackendFailure(
    BackendNode& backend,
    bool isConnectFailure,
    const std::string& reason
)
{
    if(isConnectFailure)
    {
        backend.recordConnectionFailure();
    }
    else
    {
        backend.recordFailure();
    }

    if(backend.markUnhealthyFromRequestFailure())
    {
        Logger::logError(
            "Backend #" + std::to_string(backend.id)
            + " (" + backend.address() + ") marked UNHEALTHY after request failure"
            + " (reason=" + reason + ")"
        );
    }
}

bool ReverseProxy::forwardResponse(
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
) const
{
    outBytesForwarded = 0;
    outCommittedToClient = false;
    outClientWriteFailed = false;
    outTimedOut = false;
    outError = 0;
    outFailureDetail.clear();

    char buffer[RECV_BUFFER_SIZE];
    std::string responseBuffer;
    bool streaming = !bufferBeforeCommit;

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
                outFailureDetail = "timed out waiting for backend response";
            }
            else
            {
                outFailureDetail = std::strerror(errno);
            }
            outError = errno;
            return false;
        }

        if(n == 0)
        {
            break;
        }

        if(streaming)
        {
            size_t sentBytes = 0;
            int sendErr = 0;
            outCommittedToClient = true;
            if(!SocketUtils::sendAllWithProgress(clientFd, buffer, static_cast<size_t>(n), sentBytes, sendErr))
            {
                outClientWriteFailed = true;
                outError = sendErr;
                outFailureDetail = std::string("failed writing response to client: ") + std::strerror(sendErr);
                return false;
            }
            outBytesForwarded += sentBytes;
        }
        else
        {
            // Flush and switch to streaming only if the response exceeds the buffer cap.
            if(responseBuffer.size() + static_cast<size_t>(n) > MAX_BUFFERED_RESPONSE_SIZE)
            {
                outCommittedToClient = true;
                size_t sentBytes = 0;
                int sendErr = 0;
                if(!responseBuffer.empty())
                {
                    if(!SocketUtils::sendAllWithProgress(
                           clientFd,
                           responseBuffer.data(),
                           responseBuffer.size(),
                           sentBytes,
                           sendErr))
                    {
                        outClientWriteFailed = true;
                        outError = sendErr;
                        outFailureDetail = std::string("failed writing buffered response to client: ") + std::strerror(sendErr);
                        return false;
                    }
                    outBytesForwarded += sentBytes;
                    responseBuffer.clear();
                }

                if(!SocketUtils::sendAllWithProgress(clientFd, buffer, static_cast<size_t>(n), sentBytes, sendErr))
                {
                    outClientWriteFailed = true;
                    outError = sendErr;
                    outFailureDetail = std::string("failed writing response to client: ") + std::strerror(sendErr);
                    return false;
                }
                outBytesForwarded += sentBytes;
                streaming = true;
            }
            else
            {
                responseBuffer.append(buffer, static_cast<size_t>(n));
            }
        }
    }

    if(streaming)
    {
        if(!outCommittedToClient)
        {
            outFailureDetail = "backend closed connection without sending a response";
            return false;
        }
        return true;
    }

    // Validate the buffered response before committing a single byte to the client.
    if(responseBuffer.empty())
    {
        outFailureDetail = "backend closed connection without sending a response";
        return false;
    }

    size_t headerEnd = responseBuffer.find("\r\n\r\n");
    if(headerEnd == std::string::npos)
    {
        outFailureDetail = "incomplete HTTP response headers from backend";
        return false;
    }

    std::string headerSection = responseBuffer.substr(0, headerEnd);
    bool expectsBody = true;
    bool hasContentLength = false;
    size_t declaredContentLength = 0;
    if(!parseResponseHeaderCompleteness(
           headerSection,
           method,
           expectsBody,
           hasContentLength,
           declaredContentLength,
           outFailureDetail))
    {
        return false;
    }

    size_t bodyReceived = responseBuffer.size() - (headerEnd + 4);
    if(expectsBody && hasContentLength && bodyReceived < declaredContentLength)
    {
        outFailureDetail =
            "incomplete HTTP response body (received "
            + std::to_string(bodyReceived)
            + " of "
            + std::to_string(declaredContentLength)
            + " bytes)";
        return false;
    }

    // Complete and validated: commit the entire response to the client now.
    outCommittedToClient = true;
    size_t sentBytes = 0;
    int sendErr = 0;
    if(!SocketUtils::sendAllWithProgress(
           clientFd,
           responseBuffer.data(),
           responseBuffer.size(),
           sentBytes,
           sendErr))
    {
        outClientWriteFailed = true;
        outError = sendErr;
        outFailureDetail = std::string("failed writing response to client: ") + std::strerror(sendErr);
        return false;
    }

    outBytesForwarded = sentBytes;
    return true;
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

void ReverseProxy::sendOverloadResponse(int clientFd)
{
    if(clientFd < 0)
    {
        return;
    }

    // Non-blocking best-effort 503 response so a slow client cannot stall
    // the accept loop when the task queue is saturated.
    static const char kResponse[] =
        "HTTP/1.1 503 Service Unavailable\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 52\r\n"
        "Retry-After: 1\r\n"
        "Connection: close\r\n"
        "\r\n"
        "503 Service Unavailable: proxy task queue is full\n";

    ::send(clientFd, kResponse, sizeof(kResponse) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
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

    // Proxy-local concurrency & worker-pool observability endpoint (never forwarded).
    if(path == "/proxy-stats")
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

        std::string body = generateProxyStatsJson();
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

    const bool retryable = isRetryableMethod(method);
    const size_t maxAttempts = std::min(backends.size(), size_t{1} + maxRetries);

    std::vector<size_t> attemptedIds;
    attemptedIds.reserve(maxAttempts);

    std::shared_ptr<BackendNode> backend = selectNextBackend(attemptedIds);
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

    bool triggeredFailover = false;
    bool lastFailureWasTimeout = false;
    bool committedToClient = false;
    size_t attempt = 0;

    while(backend && attempt < maxAttempts)
    {
        attemptedIds.push_back(backend->id);
        uint64_t backendReqNumber = backend->recordRequest();
        std::string backendLabel =
            "#" + std::to_string(backend->id) + " (" + backend->address() + ")";

        if(attempt == 0)
        {
            Logger::logConsole(
                "Request " + method + " " + path
                + " from " + clientLabel
                + " -> backend " + backendLabel
                + " [node_req=" + std::to_string(backendReqNumber) + "]"
            );
        }

        std::string failureStage;
        std::string failureDetail;
        bool isConnectFailure = false;
        bool failureTimedOut = false;
        bool clientWriteFailed = false;
        bool attemptSucceeded = false;
        size_t bytesForwarded = 0;

        // Scenario A: Connect to selected backend
        int connectErr = 0;
        SocketFd backendFd = connectToBackend(*backend, connectErr);
        if(!backendFd.valid())
        {
            isConnectFailure = true;
            failureStage = "connection failed";
            failureDetail = std::strerror(connectErr);
        }
        else
        {
            Logger::logConsole("Connected to backend " + backendLabel);

            // Scenario B: Transmit preserved raw HTTP request
            size_t reqBytesSent = 0;
            int sendErr = 0;
            if(!SocketUtils::sendAllWithProgress(
                   backendFd.get(),
                   rawRequest.data(),
                   rawRequest.size(),
                   reqBytesSent,
                   sendErr))
            {
                failureStage = "request send failed";
                failureDetail =
                    std::string(std::strerror(sendErr))
                    + " (sent " + std::to_string(reqBytesSent)
                    + "/" + std::to_string(rawRequest.size()) + " bytes)";
            }
            else
            {
                // Scenario C: Receive response (buffered for GET/HEAD so incomplete
                // responses can safely fail over before sending anything to the client).
                int forwardErr = 0;
                attemptSucceeded = forwardResponse(
                    backendFd.get(),
                    clientFd.get(),
                    method,
                    retryable,
                    bytesForwarded,
                    committedToClient,
                    clientWriteFailed,
                    failureTimedOut,
                    forwardErr,
                    failureDetail
                );

                if(!attemptSucceeded && !clientWriteFailed)
                {
                    failureStage = failureTimedOut ? "response timed out" : "response failed";
                }
            }

            backendFd.shutdownBoth();
        }

        if(attemptSucceeded)
        {
            auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startTime
            ).count();

            if(triggeredFailover)
            {
                successfulFailovers.fetch_add(1, std::memory_order_relaxed);
                Logger::logConsole(
                    "Request successfully recovered through backend "
                    + std::to_string(backend->port) + "."
                );
            }

            Logger::logConsole(
                "Forwarded " + std::to_string(bytesForwarded)
                + " bytes from backend " + backendLabel
                + " for " + method + " " + path
                + " in " + std::to_string(elapsedMs) + " ms"
            );

            clientFd.shutdownBoth();
            return;
        }

        // If writing to the client socket failed, do not blame/mark the backend or retry.
        if(clientWriteFailed)
        {
            Logger::logError(
                "Client write failed for " + method + " " + path
                + " from " + clientLabel + ": " + failureDetail
            );
            clientFd.shutdownBoth();
            return;
        }

        reportBackendFailure(*backend, isConnectFailure, failureDetail);
        lastFailureWasTimeout = failureTimedOut;

        // If response bytes were already committed to the client, never retry or send
        // a second HTTP response.
        if(committedToClient)
        {
            Logger::logError(
                "Response forwarding interrupted from backend " + backendLabel
                + " after " + std::to_string(bytesForwarded)
                + " bytes (" + failureDetail + "); closing connection"
            );
            clientFd.shutdownBoth();
            return;
        }

        if(!retryable)
        {
            Logger::logError(
                "Backend " + std::to_string(backend->port)
                + " " + failureStage + " (" + failureDetail + ") "
                + "for non-idempotent method " + method
                + "; automatic retry skipped."
            );
            break;
        }

        if(attempt + 1 >= maxAttempts)
        {
            Logger::logError(
                "Backend " + std::to_string(backend->port)
                + " " + failureStage + " (" + failureDetail + "). "
                + "Retry limit reached (" + std::to_string(attempt)
                + "/" + std::to_string(maxRetries) + " retries used)."
            );
            break;
        }

        std::shared_ptr<BackendNode> nextBackend = selectNextBackend(attemptedIds);
        if(!nextBackend)
        {
            Logger::logError(
                "Backend " + std::to_string(backend->port)
                + " " + failureStage + " (" + failureDetail + "). "
                + "No alternate healthy backend available."
            );
            break;
        }

        if(!triggeredFailover)
        {
            triggeredFailover = true;
            failoverAttempts.fetch_add(1, std::memory_order_relaxed);
        }
        totalRetries.fetch_add(1, std::memory_order_relaxed);

        Logger::logError(
            "Backend " + std::to_string(backend->port)
            + " " + failureStage + " (" + failureDetail + "). "
            + "Retrying request on backend " + std::to_string(nextBackend->port)
            + " (retry " + std::to_string(attempt + 1)
            + "/" + std::to_string(maxRetries) + ")."
        );

        backend = std::move(nextBackend);
        ++attempt;
    }

    if(triggeredFailover)
    {
        failedFailovers.fetch_add(1, std::memory_order_relaxed);
    }

    if(lastFailureWasTimeout)
    {
        sendErrorResponse(
            clientFd.get(),
            504,
            "Gateway Timeout",
            "504 Gateway Timeout: backend did not respond in time\n"
        );
    }
    else
    {
        sendErrorResponse(
            clientFd.get(),
            502,
            "Bad Gateway",
            "502 Bad Gateway: unable to complete request via backend servers\n"
        );
    }

    clientFd.shutdownBoth();
}

std::string ReverseProxy::generateBackendsJson() const
{
    std::ostringstream out;
    out << "{\n"
        << "  \"failover\": {\n"
        << "    \"maxRetries\": " << maxRetries << ",\n"
        << "    \"failoverAttempts\": " << failoverAttempts.load(std::memory_order_relaxed) << ",\n"
        << "    \"successfulFailovers\": " << successfulFailovers.load(std::memory_order_relaxed) << ",\n"
        << "    \"failedFailovers\": " << failedFailovers.load(std::memory_order_relaxed) << ",\n"
        << "    \"totalRetries\": " << totalRetries.load(std::memory_order_relaxed) << "\n"
        << "  },\n"
        << "  \"backends\": [\n";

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
            << "      \"failedRequests\": " << node->getFailedRequests() << ",\n"
            << "      \"failedConnections\": " << node->getFailedConnections() << "\n"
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

std::string ReverseProxy::generateProxyStatsJson() const
{
    ProxyThreadPool::Stats poolStats = threadPool.getStats();

    std::ostringstream out;
    out << "{\n"
        << "  \"workers\": {\n"
        << "    \"configured\": " << poolStats.workerCount << ",\n"
        << "    \"active\": " << poolStats.activeWorkers << "\n"
        << "  },\n"
        << "  \"queue\": {\n"
        << "    \"pending\": " << poolStats.pendingTasks << ",\n"
        << "    \"capacity\": " << poolStats.maxQueueSize << ",\n"
        << "    \"peak\": " << poolStats.peakQueueSize << "\n"
        << "  },\n"
        << "  \"connections\": {\n"
        << "    \"accepted\": " << acceptedConnections.load(std::memory_order_relaxed) << ",\n"
        << "    \"completed\": " << poolStats.completedTasks << ",\n"
        << "    \"rejectedOverload\": " << overloadedConnections.load(std::memory_order_relaxed) << ",\n"
        << "    \"failedTasks\": " << poolStats.failedTasks << ",\n"
        << "    \"cancelledTasks\": " << poolStats.cancelledTasks << "\n"
        << "  },\n"
        << "  \"failover\": {\n"
        << "    \"maxRetries\": " << maxRetries << ",\n"
        << "    \"failoverAttempts\": " << failoverAttempts.load(std::memory_order_relaxed) << ",\n"
        << "    \"successfulFailovers\": " << successfulFailovers.load(std::memory_order_relaxed) << ",\n"
        << "    \"failedFailovers\": " << failedFailovers.load(std::memory_order_relaxed) << ",\n"
        << "    \"totalRetries\": " << totalRetries.load(std::memory_order_relaxed) << "\n"
        << "  }\n"
        << "}";
    return out.str();
}

std::string ReverseProxy::generateBackendStatsSummary() const
{
    ProxyThreadPool::Stats poolStats = threadPool.getStats();
    std::ostringstream out;
    out << "Backend distribution summary:\n";
    for(const auto& node : backends)
    {
        out << "  Backend #" << node->id
            << " (" << node->address() << ")"
            << " handled " << node->getTotalRequests() << " requests"
            << " (" << node->getFailedRequests() << " failed, "
            << node->getFailedConnections() << " connect failures)\n";
    }
    out << "Failover summary: "
        << "failoverAttempts=" << failoverAttempts.load(std::memory_order_relaxed)
        << ", successfulFailovers=" << successfulFailovers.load(std::memory_order_relaxed)
        << ", failedFailovers=" << failedFailovers.load(std::memory_order_relaxed)
        << ", totalRetries=" << totalRetries.load(std::memory_order_relaxed)
        << "\n";
    out << "Concurrency summary: "
        << "workers=" << poolStats.workerCount
        << ", queueCapacity=" << poolStats.maxQueueSize
        << ", peakQueue=" << poolStats.peakQueueSize
        << ", accepted=" << acceptedConnections.load(std::memory_order_relaxed)
        << ", completed=" << poolStats.completedTasks
        << ", rejectedOverload=" << overloadedConnections.load(std::memory_order_relaxed)
        << ", failedTasks=" << poolStats.failedTasks
        << ", cancelledTasks=" << poolStats.cancelledTasks
        << "\n";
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

size_t ReverseProxy::getMaxQueueSize() const
{
    return maxQueueSize;
}

size_t ReverseProxy::getMaxRetries() const
{
    return maxRetries;
}
