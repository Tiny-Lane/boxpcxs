#pragma once

#include "dxbc_scarlett_container.h"

#include <filesystem>

namespace scarlett {

std::vector<uint8_t> ReadBlob(const std::filesystem::path& path);
void NewFile(const std::filesystem::path& path, Bytes bytes);
void NewFile(const std::filesystem::path& path, std::string_view text);
std::filesystem::path FindDxc();
std::vector<uint8_t> CompileDxil(const std::filesystem::path& dxc, const std::filesystem::path& hlsl,
    const std::filesystem::path& dxil, Stage stage = Stage::Compute);
class Scratch {
public:
    Scratch();
    ~Scratch();
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    std::filesystem::path path;
};
void SelfTest();

}
