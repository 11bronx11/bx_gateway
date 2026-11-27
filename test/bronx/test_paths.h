#pragma once
#include <filesystem>
#include <string>
#include <unistd.h>

namespace bronx_test {
inline std::string tempPath(const std::string& name) {
    struct Directory {
        pid_t owner = getpid();
        std::filesystem::path path = std::filesystem::temp_directory_path()
            / ("bronx_kernel_files_" + std::to_string(getpid()));
        Directory() { std::filesystem::create_directories(path); }
        ~Directory() { if (getpid() == owner) std::filesystem::remove_all(path); }
    };
    static Directory directory;
    return (directory.path / name).string();
}
}
