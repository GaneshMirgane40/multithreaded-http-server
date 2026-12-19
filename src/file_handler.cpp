#include "file_handler.h"

#include <fstream>
#include <sstream>

bool FileHandler::readFile(
    const std::string& filepath,
    std::string& outContent
) const
{
    std::ifstream file(filepath, std::ios::binary);

    if(!file.is_open())
    {
        outContent.clear();
        return false;
    }

    std::ostringstream buffer;
    buffer << file.rdbuf();

    if(file.bad())
    {
        outContent.clear();
        return false;
    }

    outContent = buffer.str();
    return true;
}

std::string FileHandler::readFile(
    const std::string& filepath
) const
{
    std::string content;
    readFile(filepath, content);
    return content;
}