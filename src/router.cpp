#include "router.h"

#include <utility>

Router::Router(std::string publicDir)
    : publicDir(std::move(publicDir))
{
    while(this->publicDir.size() > 1 && this->publicDir.back() == '/')
    {
        this->publicDir.pop_back();
    }

    notFoundPath = joinPath("404.html");
}

std::string Router::joinPath(const std::string& filename) const
{
    if(publicDir.empty())
    {
        return filename;
    }

    if(publicDir.back() == '/')
    {
        return publicDir + filename;
    }

    return publicDir + "/" + filename;
}

std::string Router::route(const std::string& path) const
{
    if(path == "/")
    {
        return joinPath("index.html");
    }

    if(path == "/about")
    {
        return joinPath("about.html");
    }

    if(path == "/contact")
    {
        return joinPath("contact.html");
    }

    if(path == "/style.css")
    {
        return joinPath("style.css");
    }

    if(path == "/script.js")
    {
        return joinPath("script.js");
    }

    return notFoundPath;
}

const std::string& Router::getNotFoundPath() const
{
    return notFoundPath;
}

bool Router::isNotFoundPath(const std::string& filepath) const
{
    return filepath == notFoundPath;
}

bool Router::isHealthCheck(const std::string& path) const
{
    return path == "/healthz";
}

bool Router::isNodeInfo(const std::string& path) const
{
    return path == "/node-info";
}