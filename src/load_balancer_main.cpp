#include "backend_node.h"
#include "config.h"
#include "reverse_proxy.h"
#include "signal_utils.h"

#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace
{
bool readEnvPositiveInt(const char* name, int& outValue, bool& outProvided)
{
    outProvided = false;
    const char* raw = std::getenv(name);
    if(raw == nullptr || raw[0] == '\0')
    {
        return true;
    }

    outProvided = true;
    if(!Config::parsePositiveInt(raw, outValue))
    {
        std::cerr
            << "Error: invalid environment variable " << name
            << "='" << raw << "'. Expected a positive integer (>= 1).\n";
        return false;
    }
    return true;
}

bool parseBackendsEnv(
    const char* raw,
    std::vector<std::shared_ptr<BackendNode>>& outBackends
)
{
    std::string input(raw);
    for(char& ch : input)
    {
        if(ch == ',' || ch == ';')
        {
            ch = ' ';
        }
    }

    std::istringstream iss(input);
    std::string token;
    size_t id = 1;
    while(iss >> token)
    {
        std::string host;
        int port = 0;
        if(!BackendNode::parseEndpoint(token, host, port))
        {
            std::cerr
                << "Error: invalid backend endpoint '" << token
                << "' in LB_BACKENDS. Expected host:port with port between "
                << Config::MIN_PORT << " and " << Config::MAX_PORT << ".\n";
            return false;
        }
        outBackends.push_back(
            std::make_shared<BackendNode>(id++, std::move(host), port)
        );
    }

    if(outBackends.empty())
    {
        std::cerr << "Error: LB_BACKENDS is set but contains no valid endpoints.\n";
        return false;
    }
    return true;
}

void printUsage(const char* programName)
{
    std::cerr
        << "Usage:\n"
        << "  " << programName << " <listen_port> <workers> <max_queue> <host:port> [host:port ...]\n"
        << "  " << programName << " <listen_port> <host:port> [host:port ...]                     (default workers="
        << ReverseProxy::DEFAULT_WORKER_THREADS << ", queue=" << ReverseProxy::DEFAULT_MAX_QUEUE_SIZE << ")\n"
        << "  " << programName << " <listen_port> <backend_host> <backend_port>                 (Phase 1 format)\n"
        << "  " << programName << "                                                               (reads LB_* env vars or defaults)\n"
        << "\n"
        << "  listen_port : frontend TCP port ("
        << Config::MIN_PORT << "-" << Config::MAX_PORT
        << ", default " << ReverseProxy::DEFAULT_LISTEN_PORT << ")\n"
        << "  workers     : proxy worker thread count (>= 1, default "
        << ReverseProxy::DEFAULT_WORKER_THREADS << ")\n"
        << "  max_queue   : maximum pending task queue capacity (>= 1, default "
        << ReverseProxy::DEFAULT_MAX_QUEUE_SIZE << ")\n"
        << "  host:port   : backend IPv4 address or hostname/service name and TCP port\n"
        << "\n"
        << "Environment variables (optional; CLI args take precedence where applicable):\n"
        << "  LB_PORT, LB_WORKERS, LB_MAX_QUEUE, LB_BACKENDS (comma-separated host:port)\n"
        << "  LB_MAX_RETRIES, LB_SHUTDOWN_GRACE_SEC\n"
        << "  LB_HEALTH_INTERVAL_MS, LB_HEALTH_TIMEOUT_MS, LB_FAILURE_THRESHOLD, LB_RECOVERY_THRESHOLD\n";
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
    size_t maxRetries = ReverseProxy::DEFAULT_MAX_RETRIES;
    int shutdownGraceSec = ReverseProxy::DEFAULT_SHUTDOWN_TIMEOUT_SEC;
    HealthMonitor::Options healthOptions{};
    std::vector<std::shared_ptr<BackendNode>> backends;

    // Read optional environment configuration
    bool provided = false;
    int tmpInt = 0;

    if(!readEnvPositiveInt("LB_PORT", tmpInt, provided)) return 1;
    if(provided)
    {
        if(!Config::isValidPort(tmpInt))
        {
            std::cerr << "Error: invalid LB_PORT '" << tmpInt << "'.\n";
            return 1;
        }
        listenPort = tmpInt;
    }

    if(!readEnvPositiveInt("LB_WORKERS", tmpInt, provided)) return 1;
    if(provided) workerThreads = static_cast<size_t>(tmpInt);

    if(!readEnvPositiveInt("LB_MAX_QUEUE", tmpInt, provided)) return 1;
    if(provided) maxQueueSize = static_cast<size_t>(tmpInt);

    if(const char* retriesRaw = std::getenv("LB_MAX_RETRIES"); retriesRaw != nullptr && retriesRaw[0] != '\0')
    {
        if(std::string(retriesRaw) == "0")
        {
            maxRetries = 0;
        }
        else if(Config::parsePositiveInt(retriesRaw, tmpInt))
        {
            maxRetries = static_cast<size_t>(tmpInt);
        }
        else
        {
            std::cerr << "Error: invalid LB_MAX_RETRIES '" << retriesRaw << "'. Expected >= 0.\n";
            return 1;
        }
    }

    if(!readEnvPositiveInt("LB_SHUTDOWN_GRACE_SEC", tmpInt, provided)) return 1;
    if(provided) shutdownGraceSec = tmpInt;

    if(!readEnvPositiveInt("LB_HEALTH_INTERVAL_MS", tmpInt, provided)) return 1;
    if(provided) healthOptions.interval = std::chrono::milliseconds(tmpInt);

    if(!readEnvPositiveInt("LB_HEALTH_TIMEOUT_MS", tmpInt, provided)) return 1;
    if(provided)
    {
        healthOptions.connectTimeoutMs = tmpInt;
        healthOptions.ioTimeoutMs = tmpInt;
    }

    if(!readEnvPositiveInt("LB_FAILURE_THRESHOLD", tmpInt, provided)) return 1;
    if(provided) healthOptions.failureThreshold = tmpInt;

    if(!readEnvPositiveInt("LB_RECOVERY_THRESHOLD", tmpInt, provided)) return 1;
    if(provided) healthOptions.recoveryThreshold = tmpInt;

    if(argc == 1)
    {
        const char* backendsEnv = std::getenv("LB_BACKENDS");
        if(backendsEnv != nullptr && backendsEnv[0] != '\0')
        {
            if(!parseBackendsEnv(backendsEnv, backends))
            {
                return 1;
            }
        }
        else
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

        // Preserve Phase 1 form: <listen_port> <backend_host> <backend_port>
        bool isLegacySingleBackend =
            (argc == 4)
            && (std::string(argv[2]).find(':') == std::string::npos)
            && (std::string(argv[3]).find(':') == std::string::npos);

        // Phase 5 form: <listen_port> <workers> <max_queue> <host:port> [host:port ...]
        bool isExplicitConcurrencyForm =
            (argc >= 5)
            && (std::string(argv[2]).find(':') == std::string::npos)
            && (std::string(argv[3]).find(':') == std::string::npos);

        if(isLegacySingleBackend)
        {
            std::string backendHost = argv[2];
            if(!BackendNode::isValidHost(backendHost))
            {
                std::cerr
                    << "Error: invalid backend host '" << backendHost << "'.\n";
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
                        << "Expected host:port with port between "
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
        if(listenPort == node->port && (node->host == "127.0.0.1" || node->host == "0.0.0.0" || node->host == "localhost"))
        {
            std::cerr
                << "Error: listen port and backend port cannot both be "
                << listenPort << " on " << node->host << " (forwarding loop).\n";
            return 1;
        }
    }

    try
    {
        SignalController signals;
        if(!signals.install())
        {
            std::cerr << "Error: failed to install signal handlers.\n";
            return 1;
        }

        ReverseProxy proxy(
            listenPort,
            std::move(backends),
            workerThreads,
            maxQueueSize,
            healthOptions,
            maxRetries,
            std::chrono::seconds(shutdownGraceSec)
        );

        if(!proxy.start())
        {
            signals.restore();
            return 1;
        }

        proxy.run(signals.wakeFd());
        signals.restore();
    }
    catch(const std::exception& e)
    {
        std::cerr << "Fatal error: " << e.what() << "\n";
        return 1;
    }

    return 0;
}
