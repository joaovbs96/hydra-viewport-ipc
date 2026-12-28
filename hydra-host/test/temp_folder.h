// A folder for a test's files, which goes when the test ends. The process id keeps two runs apart.
#pragma once
#include <filesystem>
#include <string>
#include <system_error>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

struct TempFolder {
    std::filesystem::path path;

    explicit TempFolder(std::string const &name)
    {
#ifdef _WIN32
        int const id = _getpid();
#else
        int const id = getpid();
#endif
        path = std::filesystem::temp_directory_path() / (name + "." + std::to_string(id));
        std::filesystem::create_directories(path);
    }
    ~TempFolder()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    TempFolder(TempFolder const &) = delete;
    TempFolder &operator=(TempFolder const &) = delete;
};
