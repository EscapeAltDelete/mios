#pragma once
#include "transport.h"
#include <array>
#include <filesystem>
#include <utility>

std::pair<const void *, DWORD> resource(unsigned id);
const std::filesystem::path &applicationDirectory();

class RuntimeLibraries {
    std::vector<Handle> directories;
    std::array<Handle, 2> files;
    HMODULE modules[2]{};
public:
    RuntimeLibraries() = default;
    RuntimeLibraries(const RuntimeLibraries &) = delete;
    RuntimeLibraries &operator=(const RuntimeLibraries &) = delete;
    ~RuntimeLibraries();
    void load();
    void install(const std::filesystem::path &source, const std::string &utilHash, const std::string &codecHash);
    void reset();
};
