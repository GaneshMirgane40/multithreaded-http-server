#ifndef LOGGER_H
#define LOGGER_H

#include <string>
#include <mutex>

class Logger
{
private:
    static std::mutex logMutex;
    static std::mutex consoleMutex;

    std::string logFilePath;
    int serverPort;

public:
    explicit Logger(
        std::string logFilePath = "../logs/server.log",
        int serverPort = -1
    );

    void setLogFilePath(const std::string& path);
    void setServerPort(int port);

    void logRequest(
        const std::string& method,
        const std::string& path
    ) const;

    static void logConsole(const std::string& message);
    static void logError(const std::string& message);
};

#endif