#include "backend_node.h"
#include "config.h"
#include "reverse_proxy.h"

#include <csignal>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace
{
ReverseProxy* g_proxyPtr = nullptr;

void signalHandler(int)
{
    if(g_proxyPtr != nullptr)
    {
        g_proxyPtr->stop();
    }
}

void installSignalHandlers()
{
    std::signal(SIGPIPE, SIG_IGN);

    struct sigaction sa{};
    sa.sa_handler = signalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // Do not set SA_RESTART so accept() unblocks cleanly

    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}

void restoreSignalHandlers()
{
    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
}

void printUsage(const char* programName)
{
    std::cerr
        << "Usage:\n"
        << "  " << programName << " <listen_port> <workers> <max_queue> <ip:port> [ip:port ...]\n"
        << "  " << programName << " <listen_port> <ip:port> [ip:port ...]                      (default workers="
        << ReverseProxy::DEFAULT_WORKER_THREADS << ", queue=" << ReverseProxy::DEFAULT_MAX_QUEUE_SIZE << ")\n"
        << "  " << programName << " <listen_port> <backend_ip> <backend_port>                  (Phase 1 format)\n"
        << "  " << programName << "                                                            (defaults: 8080 8 256 127.0.0.1:9001)\n"
        << "\n"
        << "  listen_port : frontend TCP port ("
        << Config::MIN_PORT << "-" << Config::MAX_PORT
        << ", default " << ReverseProxy::DEFAULT_LISTEN_PORT << ")\n"
        << "  workers     : proxy worker thread count (>= 1, default "
        << ReverseProxy::DEFAULT_WORKER_THREADS << ")\n"
        << "  max_queue   : maximum pending task queue capacity (>= 1, default "
        << ReverseProxy::DEFAULT_MAX_QUEUE_SIZE << ")\n"
        << "  ip:port     : backend IPv4 address and TCP port\n";
}
}

int main(int argc, char* argv[])
{
    if(argc == 2 && (std::string(argv[1]) == "-h" || std::string(argv[1]) == "--help"))
    {
        printUsage(argv[0]);
        return 0;
    }

    int listenPort = ReverseProxy::DEFAULT_LISTEN_PORT;
    size_t workerThreads = ReverseProxy::DEFAULT_WORKER_THREADS;
    size_t maxQueueSize = ReverseProxy::DEFAULT_MAX_QUEUE_SIZE;
    std::vector<std::shared_ptr<BackendNode>> backends;

    if(argc == 1)
    {
        backends.push_back(
            std::make_shared<BackendNode>(
                1,
                ReverseProxy::DEFAULT_BACKEND_HOST,
                ReverseProxy::DEFAULT_BACKEND_PORT
            )
        );
        std::cout
            << "Using default proxy configuration: listen="
            << listenPort
            << ", workers=" << workerThreads
            << ", maxQueue=" << maxQueueSize
            << ", backend=" << backends[0]->address()
            << "\n";
    }
    else if(argc == 2)
    {
        std::cerr << "Error: at least one backend node must be specified.\n";
        printUsage(argv[0]);
        return 1;
    }
    else
    {
        if(!Config::parsePositiveInt(argv[1], listenPort) || !Config::isValidPort(listenPort))
        {
            std::cerr
                << "Error: invalid listen port '" << argv[1] << "'. "
                << "Expected an integer between "
                << Config::MIN_PORT << " and " << Config::MAX_PORT << ".\n";
            return 1;
        }

        // Preserve Phase 1 form: <listen_port> <backend_ip> <backend_port>
        bool isLegacySingleBackend =
            (argc == 4)
            && (std::string(argv[2]).find(':') == std::string::npos)
            && (std::string(argv[3]).find(':') == std::string::npos);

        // Phase 5 form: <listen_port> <workers> <max_queue> <ip:port> [ip:port ...]
        bool isExplicitConcurrencyForm =
            (argc >= 5)
            && (std::string(argv[2]).find(':') == std::string::npos)
            && (std::string(argv[3]).find(':') == std::string::npos);

        if(isLegacySingleBackend)
        {
            std::string backendHost = argv[2];
            if(!BackendNode::isValidIPv4(backendHost))
            {
                std::cerr
                    << "Error: invalid backend IPv4 address '" << backendHost << "'.\n";
                return 1;
            }

            int backendPort = 0;
            if(!Config::parsePositiveInt(argv[3], backendPort) || !Config::isValidPort(backendPort))
            {
                std::cerr
                    << "Error: invalid backend port '" << argv[3] << "'. "
                    << "Expected an integer between "
                    << Config::MIN_PORT << " and " << Config::MAX_PORT << ".\n";
                return 1;
            }

            backends.push_back(
                std::make_shared<BackendNode>(1, std::move(backendHost), backendPort)
            );
        }
        else
        {
            int backendStartIdx = 2;

            if(isExplicitConcurrencyForm)
            {
                int parsedWorkers = 0;
                if(!Config::parsePositiveInt(argv[2], parsedWorkers))
                {
                    std::cerr
                        << "Error: invalid worker thread count '" << argv[2] << "'. "
                        << "Expected a positive integer (>= 1).\n";
                    return 1;
                }

                int parsedQueueSize = 0;
                if(!Config::parsePositiveInt(argv[3], parsedQueueSize))
                {
                    std::cerr
                        << "Error: invalid max queue capacity '" << argv[3] << "'. "
                        << "Expected a positive integer (>= 1).\n";
                    return 1;
                }

                workerThreads = static_cast<size_t>(parsedWorkers);
                maxQueueSize = static_cast<size_t>(parsedQueueSize);
                backendStartIdx = 4;
            }

            for(int i = backendStartIdx; i < argc; ++i)
            {
                std::string host;
                int port = 0;
                if(!BackendNode::parseEndpoint(argv[i], host, port))
                {
                    std::cerr
                        << "Error: invalid backend endpoint '" << argv[i] << "'. "
                        << "Expected ipv4:port with port between "
                        << Config::MIN_PORT << " and " << Config::MAX_PORT << ".\n";
                    return 1;
                }

                backends.push_back(
                    std::make_shared<BackendNode>(
                        static_cast<size_t>(i - backendStartIdx + 1),
                        std::move(host),
                        port
                    )
                );
            }
        }
    }

    for(const auto& node : backends)
    {
        if(listenPort == node->port && (node->host == "127.0.0.1" || node->host == "0.0.0.0"))
        {
            std::cerr
                << "Error: listen port and backend port cannot both be "
                << listenPort << " on " << node->host << " (forwarding loop).\n";
            return 1;
        }
    }

    try
    {
        ReverseProxy proxy(
            listenPort,
            std::move(backends),
            workerThreads,
            maxQueueSize
        );

        g_proxyPtr = &proxy;
        installSignalHandlers();

        if(!proxy.start())
        {
            restoreSignalHandlers();
            g_proxyPtr = nullptr;
            return 1;
        }

        proxy.run();

        restoreSignalHandlers();
        g_proxyPtr = nullptr;
    }
    catch(const std::exception& e)
    {
        restoreSignalHandlers();
        g_proxyPtr = nullptr;
        std::cerr << "Fatal error: " << e.what() << "\n";
        return 1;
    }

    return 0;
}
