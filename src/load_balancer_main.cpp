#include "config.h"
#include "reverse_proxy.h"

#include <csignal>
#include <exception>
#include <iostream>
#include <string>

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
        << "Usage: " << programName << " [listen_port backend_ip backend_port]\n"
        << "  listen_port  : frontend TCP port ("
        << Config::MIN_PORT << "-" << Config::MAX_PORT
        << ", default " << ReverseProxy::DEFAULT_LISTEN_PORT << ")\n"
        << "  backend_ip   : backend IPv4 address (default "
        << ReverseProxy::DEFAULT_BACKEND_HOST << ")\n"
        << "  backend_port : backend TCP port ("
        << Config::MIN_PORT << "-" << Config::MAX_PORT
        << ", default " << ReverseProxy::DEFAULT_BACKEND_PORT << ")\n";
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
    std::string backendHost = ReverseProxy::DEFAULT_BACKEND_HOST;
    int backendPort = ReverseProxy::DEFAULT_BACKEND_PORT;

    if(argc == 1)
    {
        std::cout
            << "Using default proxy configuration: listen="
            << listenPort
            << ", backend="
            << backendHost << ":" << backendPort
            << "\n";
    }
    else if(argc == 4)
    {
        if(!Config::parsePositiveInt(argv[1], listenPort) || !Config::isValidPort(listenPort))
        {
            std::cerr
                << "Error: invalid listen port '" << argv[1] << "'. "
                << "Expected an integer between "
                << Config::MIN_PORT << " and " << Config::MAX_PORT << ".\n";
            return 1;
        }

        backendHost = argv[2];
        if(!ReverseProxy::isValidIPv4(backendHost))
        {
            std::cerr
                << "Error: invalid backend IPv4 address '" << backendHost << "'.\n";
            return 1;
        }

        if(!Config::parsePositiveInt(argv[3], backendPort) || !Config::isValidPort(backendPort))
        {
            std::cerr
                << "Error: invalid backend port '" << argv[3] << "'. "
                << "Expected an integer between "
                << Config::MIN_PORT << " and " << Config::MAX_PORT << ".\n";
            return 1;
        }
    }
    else
    {
        std::cerr << "Error: expected either 0 arguments (defaults) or 3 arguments.\n";
        printUsage(argv[0]);
        return 1;
    }

    if(listenPort == backendPort && (backendHost == "127.0.0.1" || backendHost == "0.0.0.0"))
    {
        std::cerr
            << "Error: listen port and backend port cannot both be "
            << listenPort << " on " << backendHost << " (forwarding loop).\n";
        return 1;
    }

    try
    {
        ReverseProxy proxy(listenPort, backendHost, backendPort);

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
