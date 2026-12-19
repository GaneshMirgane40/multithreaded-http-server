#include "logger.h"

#include <cerrno>
#include <chrono>
#include <ctime>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <unistd.h>
#include <utility>

std::mutex Logger::logMutex;
std::mutex Logger::consoleMutex;

namespace
{
class ScopedFd
{
private:
    int fd;

public:
    explicit ScopedFd(int fd)
        : fd(fd)
    {
    }

    ~ScopedFd()
    {
        if(fd >= 0)
        {
            ::close(fd);
        }
    }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    int get() const
    {
        return fd;
    }
};
}

Logger::Logger(
    std::string logFilePath,
    int serverPort
)
    : logFilePath(std::move(logFilePath)),
      serverPort(serverPort)
{
}

void Logger::setLogFilePath(const std::string& path)
{
    std::lock_guard<std::mutex> lock(logMutex);
    logFilePath = path;
}

void Logger::setServerPort(int port)
{
    std::lock_guard<std::mutex> lock(logMutex);
    serverPort = port;
}

void Logger::logRequest(
    const std::string& method,
    const std::string& path
) const
{
    auto now = std::chrono::system_clock::now();
    std::time_t currentTime = std::chrono::system_clock::to_time_t(now);

    std::tm timeInfo{};
    localtime_r(&currentTime, &timeInfo);

    std::lock_guard<std::mutex> lock(logMutex);

    if(logFilePath.empty())
    {
        return;
    }

    std::ostringstream line;
    line << std::put_time(&timeInfo, "%Y-%m-%d %H:%M:%S");

    if(serverPort > 0)
    {
        line << " [" << serverPort << "]";
    }

    line << " " << method << " " << path << "\n";

    std::string formatted = line.str();

    ScopedFd fd(
        ::open(
            logFilePath.c_str(),
            O_WRONLY | O_CREAT | O_APPEND,
            0644
        )
    );

    if(fd.get() < 0)
    {
        return;
    }

    const char* data = formatted.data();
    size_t remaining = formatted.size();

    while(remaining > 0)
    {
        ssize_t written = ::write(fd.get(), data, remaining);
        if(written < 0)
        {
            if(errno == EINTR)
            {
                continue;
            }
            break;
        }
        data += written;
        remaining -= static_cast<size_t>(written);
    }
}

void Logger::logConsole(const std::string& message)
{
    std::lock_guard<std::mutex> lock(consoleMutex);
    std::cout << message << std::endl;
}

void Logger::logError(const std::string& message)
{
    std::lock_guard<std::mutex> lock(consoleMutex);
    std::cerr << message << std::endl;
}