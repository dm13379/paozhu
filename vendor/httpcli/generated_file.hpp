#pragma once

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>

// The view scanner compares mtimes. A byte-identical result may still need to
// catch up with its source, but forcing regeneration must never backdate it.
inline bool write_file_if_changed(const std::string &path, std::string_view content,
                                  const std::string &source = {})
{
    namespace fs = std::filesystem;
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input && fs::exists(path))
    {
        throw std::runtime_error("cannot open generated file: " + path);
    }
    if (input && input.tellg() == static_cast<std::streamoff>(content.size()))
    {
        input.seekg(0);
        std::string old(content.size(), '\0');
        if (!input.read(old.data(), static_cast<std::streamsize>(old.size())))
        {
            throw std::runtime_error("cannot read generated file: " + path);
        }
        if (old == content)
        {
            if (!source.empty())
            {
                const auto modified = fs::last_write_time(source);
                if (fs::last_write_time(path) < modified)
                {
                    fs::last_write_time(path, modified);
                }
            }
            return false;
        }
    }

    input.close();
    std::ofstream output(path, std::ios::binary);
    output << content;
    output.close();
    if (!output)
    {
        throw std::runtime_error("cannot write generated file: " + path);
    }
    return true;
}
