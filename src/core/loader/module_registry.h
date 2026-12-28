// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <mutex>
#include "self_image.h"

namespace Layra::Core::Loader {

struct LoadedModule {
    int32_t handle = 0;
    std::string name;
    std::string path;
    uint64_t imageBase = 0;
    uint64_t entryPoint = 0;
    uint64_t initEntryPoint = 0;
    std::shared_ptr<SelfImage> image;
    bool isMain = false;
    bool isSystemModule = false;
};

/// Module Registry matching SharpEmu.Libs.Kernel.KernelModuleRegistry.
class ModuleRegistry {
public:
    static ModuleRegistry& Instance();

    void Reset();

    int32_t RegisterModule(
        const std::string& path,
        std::shared_ptr<SelfImage> image,
        bool isMain = false,
        bool isSystemModule = false);

    bool TryGetModule(int32_t handle, LoadedModule& outModule) const;
    bool TryGetModuleByName(const std::string& name, LoadedModule& outModule) const;
    bool TryGetModuleByAddress(uint64_t address, LoadedModule& outModule) const;

    std::vector<LoadedModule> GetAllModules() const;

    bool MarkSysmoduleLoaded(int32_t moduleId);
    bool MarkSysmoduleUnloaded(int32_t moduleId);
    bool IsSysmoduleLoaded(int32_t moduleId) const;

private:
    ModuleRegistry() = default;

    mutable std::mutex mutex_;
    int32_t nextHandle_ = 1;
    std::unordered_map<int32_t, LoadedModule> modulesByHandle_;
    std::unordered_map<std::string, int32_t> handlesByName_;
    std::unordered_set<int32_t> loadedSysmodules_;
};

} // namespace Layra::Core::Loader
