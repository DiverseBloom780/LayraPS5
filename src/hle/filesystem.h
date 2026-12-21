// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>
#include <filesystem>
#include <fstream>
#include <cstdio>

namespace Layra::HLE {

/// Interface for filesystem operations used by the loader.
/// Ported from SharpEmu.Core.IFileSystem.
class IFileSystem {
public:
    virtual ~IFileSystem() = default;
    virtual bool Exists(const std::string& path) const = 0;
    virtual bool TryReadAllBytes(const std::string& path, std::vector<uint8_t>& data) const = 0;
};

/// Physical filesystem implementation using std::filesystem.
/// Ported from SharpEmu.Core.PhysicalFileSystem.
class PhysicalFileSystem : public IFileSystem {
public:
    bool Exists(const std::string& path) const override {
        if (path.empty()) return false;
        return std::filesystem::exists(path);
    }

    bool TryReadAllBytes(const std::string& path, std::vector<uint8_t>& data) const override {
        data.clear();
        if (path.empty()) return false;

        try {
            if (!std::filesystem::exists(path)) return false;

            std::ifstream file(path, std::ios::binary | std::ios::ate);
            if (!file.is_open()) return false;

            auto size = file.tellg();
            if (size <= 0) return false;

            file.seekg(0, std::ios::beg);
            data.resize(static_cast<size_t>(size));
            file.read(reinterpret_cast<char*>(data.data()), size);

            return file.good();
        } catch (...) {
            data.clear();
            return false;
        }
    }
};

} // namespace Layra::HLE
