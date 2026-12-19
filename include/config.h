#ifndef CONFIG_H
#define CONFIG_H

#include <string>

class Config
{
private:
    int port;
    int threads;

public:
    static constexpr int DEFAULT_PORT = 8080;
    static constexpr int DEFAULT_THREADS = 4;
    static constexpr int MIN_PORT = 1;
    static constexpr int MAX_PORT = 65535;

    Config();

    bool load(
        const std::string& filepath
    );

    bool setPort(int value);
    bool setThreads(int value);

    int getPort() const;

    int getThreads() const;

    bool isValid() const;

    static bool isValidPort(int value);
    static bool isValidThreads(int value);
    static bool parsePositiveInt(
        const std::string& text,
        int& outValue
    );
};

#endif