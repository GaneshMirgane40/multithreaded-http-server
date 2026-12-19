#ifndef FILE_HANDLER_H
#define FILE_HANDLER_H

#include <string>

class FileHandler
{
public:
    std::string readFile(const std::string& filepath) const;

    bool readFile(
        const std::string& filepath,
        std::string& outContent
    ) const;
};

#endif