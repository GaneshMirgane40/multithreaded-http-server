#ifndef ROUTER_H
#define ROUTER_H

#include <string>

class Router
{
private:
    std::string publicDir;
    std::string notFoundPath;

    std::string joinPath(const std::string& filename) const;

public:
    explicit Router(std::string publicDir = "../public");

    std::string route(const std::string& path) const;

    const std::string& getNotFoundPath() const;

    bool isNotFoundPath(const std::string& filepath) const;

    bool isHealthCheck(const std::string& path) const;

    bool isNodeInfo(const std::string& path) const;
};

#endif