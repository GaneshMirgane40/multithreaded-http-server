#include "config.h"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>

namespace
{
std::string trim(const std::string& value)
{
    size_t start = 0;
    while(start < value.size() && std::isspace(static_cast<unsigned char>(value[start])))
    {
        ++start;
    }

    size_t end = value.size();
    while(end > start && std::isspace(static_cast<unsigned char>(value[end - 1])))
    {
        --end;
    }

    return value.substr(start, end - start);
}
}

Config::Config()
    : port(DEFAULT_PORT),
      threads(DEFAULT_THREADS)
{
}

bool Config::isValidPort(int value)
{
    return value >= MIN_PORT && value <= MAX_PORT;
}

bool Config::isValidThreads(int value)
{
    return value >= 1;
}

bool Config::parsePositiveInt(
    const std::string& text,
    int& outValue
)
{
    std::string trimmed = trim(text);
    if(trimmed.empty())
    {
        return false;
    }

    // Reject leading '+'/'-' so only plain base-10 digits are accepted
    for(char ch : trimmed)
    {
        if(!std::isdigit(static_cast<unsigned char>(ch)))
        {
            return false;
        }
    }

    errno = 0;
    char* endPtr = nullptr;
    long parsed = std::strtol(trimmed.c_str(), &endPtr, 10);

    if(errno == ERANGE
       || endPtr != trimmed.c_str() + trimmed.size()
       || parsed <= 0
       || parsed > std::numeric_limits<int>::max())
    {
        return false;
    }

    outValue = static_cast<int>(parsed);
    return true;
}

bool Config::setPort(int value)
{
    if(!isValidPort(value))
    {
        return false;
    }

    port = value;
    return true;
}

bool Config::setThreads(int value)
{
    if(!isValidThreads(value))
    {
        return false;
    }

    threads = value;
    return true;
}

bool Config::isValid() const
{
    return isValidPort(port) && isValidThreads(threads);
}

bool Config::load(
    const std::string& filepath
)
{
    std::ifstream file(filepath);

    if(!file.is_open())
    {
        return false;
    }

    int loadedPort = port;
    int loadedThreads = threads;

    std::string line;
    int lineNumber = 0;

    while(std::getline(file, line))
    {
        ++lineNumber;
        std::string trimmed = trim(line);

        if(trimmed.empty() || trimmed[0] == '#')
        {
            continue;
        }

        if(trimmed.find("PORT=") == 0)
        {
            int parsedPort = 0;
            if(!parsePositiveInt(trimmed.substr(5), parsedPort) || !isValidPort(parsedPort))
            {
                std::cerr
                    << "Invalid PORT in config file "
                    << filepath
                    << " at line "
                    << lineNumber
                    << ": "
                    << trimmed
                    << "\n";
                return false;
            }
            loadedPort = parsedPort;
        }
        else if(trimmed.find("THREADS=") == 0)
        {
            int parsedThreads = 0;
            if(!parsePositiveInt(trimmed.substr(8), parsedThreads) || !isValidThreads(parsedThreads))
            {
                std::cerr
                    << "Invalid THREADS in config file "
                    << filepath
                    << " at line "
                    << lineNumber
                    << ": "
                    << trimmed
                    << "\n";
                return false;
            }
            loadedThreads = parsedThreads;
        }
    }

    port = loadedPort;
    threads = loadedThreads;
    return isValid();
}

int Config::getPort() const
{
    return port;
}

int Config::getThreads() const
{
    return threads;
}