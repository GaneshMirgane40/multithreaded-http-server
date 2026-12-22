#include "config.h"
#include "server.h"
#include "signal_utils.h"

#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>

namespace
{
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
    if(const char* cfgEnv = std::getenv("CONFIG_PATH"); cfgEnv != nullptr && cfgEnv[0] != '\0')
    {
        configPath = cfgEnv;
    }
    std::string publicDir = resolvePath(argv[0], "public");
    std::string logsDir = resolvePath(argv[0], "logs");
    std::string logFilePath = (std::filesystem::path(logsDir) / "server.log").string();
    if(const char* logEnv = std::getenv("LOG_FILE"); logEnv != nullptr && logEnv[0] != '\0')
    {
        logFilePath = logEnv;
    }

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

    // Optional environment variable overrides (CLI args take highest precedence)
    if(const char* portEnv = std::getenv("PORT"); portEnv != nullptr && portEnv[0] != '\0')
    {
        int envPort = 0;
        if(!Config::parsePositiveInt(portEnv, envPort) || !config.setPort(envPort))
        {
            std::cerr
                << "Error: invalid PORT environment variable '" << portEnv << "'. "
                << "Expected an integer between "
                << Config::MIN_PORT << " and " << Config::MAX_PORT << ".\n";
            return 1;
        }
    }

    if(const char* threadsEnv = std::getenv("THREADS"); threadsEnv != nullptr && threadsEnv[0] != '\0')
    {
        int envThreads = 0;
        if(!Config::parsePositiveInt(threadsEnv, envThreads) || !config.setThreads(envThreads))
        {
            std::cerr
                << "Error: invalid THREADS environment variable '" << threadsEnv << "'. "
                << "Expected a positive integer (>= 1).\n";
            return 1;
        }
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
        SignalController signals;
        if(!signals.install())
        {
            std::cerr << "Error: failed to install signal handlers.\n";
            return 1;
        }

        BasicServer server(
            config.getPort(),
            config.getThreads(),
            publicDir,
            logFilePath
        );

        if(!server.start())
        {
            signals.restore();
            return 1;
        }

        server.run(signals.wakeFd());
        signals.restore();
    }
    catch(const std::exception& e)
    {
        std::cerr << "Fatal error: " << e.what() << "\n";
        return 1;
    }

    return 0;
}