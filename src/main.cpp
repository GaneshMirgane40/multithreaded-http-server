#include "config.h"
#include "server.h"

#include <csignal>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>

namespace
{
BasicServer* g_serverPtr = nullptr;

void signalHandler(int)
{
    if(g_serverPtr != nullptr)
    {
        g_serverPtr->stop();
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

std::string resolvePath(
    const char* argv0,
    const std::string& relativeName
)
{
    namespace fs = std::filesystem;

    std::error_code ec;

    fs::path cwdCandidate = fs::path(relativeName);
    if(fs::exists(cwdCandidate, ec))
    {
        return cwdCandidate.string();
    }

    fs::path parentCandidate = fs::path("..") / relativeName;
    if(fs::exists(parentCandidate, ec))
    {
        return parentCandidate.string();
    }

    if(argv0 != nullptr && argv0[0] != '\0')
    {
        fs::path exePath = fs::weakly_canonical(fs::path(argv0), ec);
        if(!ec)
        {
            fs::path exeRelative = exePath.parent_path() / ".." / relativeName;
            if(fs::exists(exeRelative, ec))
            {
                return exeRelative.lexically_normal().string();
            }
        }
    }

    return parentCandidate.string();
}

void printUsage(const char* programName)
{
    std::cerr
        << "Usage: " << programName << " [port] [threads]\n"
        << "  port    : listening TCP port ("
        << Config::MIN_PORT << "-" << Config::MAX_PORT
        << ", default from config or " << Config::DEFAULT_PORT << ")\n"
        << "  threads : number of worker threads (>= 1"
        << ", default from config or " << Config::DEFAULT_THREADS << ")\n";
}
}

int main(int argc, char* argv[])
{
    if(argc == 2 && (std::string(argv[1]) == "-h" || std::string(argv[1]) == "--help"))
    {
        printUsage(argv[0]);
        return 0;
    }

    if(argc > 3)
    {
        std::cerr << "Error: too many arguments.\n";
        printUsage(argv[0]);
        return 1;
    }

    std::string configPath = resolvePath(argv[0], "config/server.config");
    std::string publicDir = resolvePath(argv[0], "public");
    std::string logsDir = resolvePath(argv[0], "logs");
    std::string logFilePath = (std::filesystem::path(logsDir) / "server.log").string();

    Config config;

    // Load config file when present (used for defaults when CLI args are omitted)
    std::error_code ec;
    if(std::filesystem::exists(configPath, ec))
    {
        if(!config.load(configPath))
        {
            if(argc < 3)
            {
                std::cerr << "Failed to load valid configuration from " << configPath << "\n";
                return 1;
            }
            std::cerr
                << "Warning: ignoring invalid config file "
                << configPath
                << " because port and threads were provided on the command line.\n";
        }
    }
    else if(argc == 1)
    {
        std::cerr
            << "Warning: config file not found at "
            << configPath
            << "; using defaults (port="
            << config.getPort()
            << ", threads="
            << config.getThreads()
            << ").\n";
    }

    if(argc >= 2)
    {
        int cliPort = 0;
        if(!Config::parsePositiveInt(argv[1], cliPort) || !config.setPort(cliPort))
        {
            std::cerr
                << "Error: invalid port '" << argv[1] << "'. "
                << "Expected an integer between "
                << Config::MIN_PORT << " and " << Config::MAX_PORT << ".\n";
            return 1;
        }
    }

    if(argc >= 3)
    {
        int cliThreads = 0;
        if(!Config::parsePositiveInt(argv[2], cliThreads) || !config.setThreads(cliThreads))
        {
            std::cerr
                << "Error: invalid worker thread count '" << argv[2] << "'. "
                << "Expected a positive integer (>= 1).\n";
            return 1;
        }
    }

    if(!config.isValid())
    {
        std::cerr << "Error: invalid server configuration.\n";
        return 1;
    }

    try
    {
        BasicServer server(
            config.getPort(),
            config.getThreads(),
            publicDir,
            logFilePath
        );

        g_serverPtr = &server;
        installSignalHandlers();

        if(!server.start())
        {
            restoreSignalHandlers();
            g_serverPtr = nullptr;
            return 1;
        }

        server.run();

        restoreSignalHandlers();
        g_serverPtr = nullptr;
    }
    catch(const std::exception& e)
    {
        restoreSignalHandlers();
        g_serverPtr = nullptr;
        std::cerr << "Fatal error: " << e.what() << "\n";
        return 1;
    }

    return 0;
}