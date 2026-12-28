// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "module_registry.h"
#include <filesystem>
#include <algorithm>

namespace Layra::Core::Loader {

ModuleRegistry& ModuleRegistry::Instance() {
    static ModuleRegistry instance;
    return instance;
}

void ModuleRegistry::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    nextHandle_ = 1;
    modulesByHandle_.clear();
    handlesByName_.clear();
    loadedSysmodules_.clear();
}

int32_t ModuleRegistry::RegisterModule(
    const std::string& path,
    std::shared_ptr<SelfImage> image,
    bool isMain,
    bool isSystemModule)
{
    std::lock_guard<std::mutex> lock(mutex_);
    int32_t handle = nextHandle_++;

    std::string filename = std::filesystem::path(path).filename().string();
    if (filename.empty()) filename = path;

    LoadedModule mod;
    mod.handle = handle;
    mod.name = filename;
    mod.path = path;
    mod.imageBase = image ? image->ImageBase() : 0;
    mod.entryPoint = image ? (image->EntryPoint() + image->ImageBase()) : 0;
    mod.initEntryPoint = image ? image->InitFunctionEntryPoint() : 0;
    mod.image = image;
    mod.isMain = isMain;
    mod.isSystemModule = isSystemModule;

    modulesByHandle_[handle] = mod;
    handlesByName_[filename] = handle;

    return handle;
}

bool ModuleRegistry::TryGetModule(int32_t handle, LoadedModule& outModule) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = modulesByHandle_.find(handle);
    if (it == modulesByHandle_.end()) return false;
    outModule = it->second;
    return true;
}

bool ModuleRegistry::TryGetModuleByName(const std::string& name, LoadedModule& outModule) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = handlesByName_.find(name);
    if (it == handlesByName_.end()) return false;
    outModule = modulesByHandle_.at(it->second);
    return true;
}

bool ModuleRegistry::TryGetModuleByAddress(uint64_t address, LoadedModule& outModule) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [handle, mod] : modulesByHandle_) {
        if (!mod.image) continue;
        for (const auto& reg : mod.image->MappedRegions()) {
            if (address >= reg.virtualAddress && address < (reg.virtualAddress + reg.memorySize)) {
                outModule = mod;
                return true;
            }
        }
    }
    return false;
}

std::vector<LoadedModule> ModuleRegistry::GetAllModules() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<LoadedModule> result;
    result.reserve(modulesByHandle_.size());
    for (const auto& [handle, mod] : modulesByHandle_) {
        result.push_back(mod);
    }
    return result;
}

bool ModuleRegistry::MarkSysmoduleLoaded(int32_t moduleId) {
    std::lock_guard<std::mutex> lock(mutex_);
    return loadedSysmodules_.insert(moduleId).second;
}

bool ModuleRegistry::MarkSysmoduleUnloaded(int32_t moduleId) {
    std::lock_guard<std::mutex> lock(mutex_);
    return loadedSysmodules_.erase(moduleId) != 0;
}

bool ModuleRegistry::IsSysmoduleLoaded(int32_t moduleId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return loadedSysmodules_.find(moduleId) != loadedSysmodules_.end();
}

} // namespace Layra::Core::Loader
