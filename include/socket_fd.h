#ifndef SOCKET_FD_H
#define SOCKET_FD_H

#include <cerrno>
#include <cstddef>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

// Move-only RAII wrapper for a POSIX socket file descriptor.
class SocketFd
{
private:
    int fd;

public:
    explicit SocketFd(int fd = -1)
        : fd(fd)
    {
    }

    ~SocketFd()
    {
        reset();
    }

    SocketFd(const SocketFd&) = delete;
    SocketFd& operator=(const SocketFd&) = delete;

    SocketFd(SocketFd&& other) noexcept
        : fd(other.fd)
    {
        other.fd = -1;
    }

    SocketFd& operator=(SocketFd&& other) noexcept
    {
        if(this != &other)
        {
            reset();
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }

    int get() const
    {
        return fd;
    }

    bool valid() const
    {
        return fd >= 0;
    }

    int release()
    {
        int current = fd;
        fd = -1;
        return current;
    }

    void reset(int newFd = -1)
    {
        if(fd >= 0)
        {
            ::close(fd);
        }
        fd = newFd;
    }

    void shutdownBoth() const
    {
        if(fd >= 0)
        {
            ::shutdown(fd, SHUT_RDWR);
        }
    }
};

namespace SocketUtils
{
inline bool sendAllWithProgress(
    int fd,
    const char* data,
    size_t size,
    size_t& outBytesSent,
    int& outError
)
{
    outBytesSent = 0;
    outError = 0;

    const char* ptr = data;
    size_t remaining = size;

    while(remaining > 0)
    {
        ssize_t sent = ::send(
            fd,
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
            outError = errno;
            return false;
        }

        if(sent == 0)
        {
            outError = EPIPE;
            return false;
        }

        ptr += sent;
        outBytesSent += static_cast<size_t>(sent);
        remaining -= static_cast<size_t>(sent);
    }

    return true;
}

inline bool sendAll(
    int fd,
    const char* data,
    size_t size
)
{
    size_t bytesSent = 0;
    int error = 0;
    return sendAllWithProgress(fd, data, size, bytesSent, error);
}

inline bool setSocketTimeouts(
    int fd,
    int receiveTimeoutSec,
    int sendTimeoutSec
)
{
    timeval rcvTimeout{};
    rcvTimeout.tv_sec = receiveTimeoutSec;
    rcvTimeout.tv_usec = 0;

    if(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcvTimeout, sizeof(rcvTimeout)) < 0)
    {
        return false;
    }

    timeval sndTimeout{};
    sndTimeout.tv_sec = sendTimeoutSec;
    sndTimeout.tv_usec = 0;

    if(::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sndTimeout, sizeof(sndTimeout)) < 0)
    {
        return false;
    }

    return true;
}
}

#endif
