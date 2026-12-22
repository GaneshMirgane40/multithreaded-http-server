#ifndef SERVER_H
#define SERVER_H

#include "file_handler.h"
#include "logger.h"
#include "router.h"
#include "server_stats.h"
#include "thread_pool.h"

#include <atomic>
#include <string>

class BasicServer
{
private:
    std::atomic<int> server_socket;
    int port;
    int numThreads;
    std::atomic<bool> running;

    // Declare shared dependencies BEFORE threadPool so worker threads
    // are always joined and destroyed before these members go out of scope.
    ServerStats stats;
    Router router;
    FileHandler fileHandler;
    Logger logger;

    ThreadPool threadPool;

    void closeServerSocket();

    static bool sendAll(
        int client_socket,
        const std::string& data
    );

    static std::string buildResponse(
        const std::string& statusLine,
        const std::string& contentType,
        const std::string& body,
        const std::string& extraHeaders = "",
        bool includeBody = true
    );

public:
    BasicServer(
        int port,
        int numThreads,
        std::string publicDir = "../public",
        std::string logFilePath = "../logs/server.log"
    );

    ~BasicServer();

    BasicServer(const BasicServer&) = delete;
    BasicServer& operator=(const BasicServer&) = delete;
    BasicServer(BasicServer&&) = delete;
    BasicServer& operator=(BasicServer&&) = delete;

    bool start();

    // Runs the accept loop until stop() or the optional self-pipe wakeFd fires.
    void run(int wakeFd = -1);

    // Safe to call from normal control flow or another thread.
    void stop();

    void handleClient(
        int client_socket
    );

    int getPort() const;
    int getThreadCount() const;

    std::string generateStatsPage() const;
    std::string generateStatsJson() const;
    std::string generateHealthJson(bool healthy) const;
    std::string generateNodeInfoJson() const;
};

#endif