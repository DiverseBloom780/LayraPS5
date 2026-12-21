// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "self_image.h"

namespace Layra::Core::Loader {

enum class GuestModuleState {
    Discovered,
    Mapped,
    Relocated,
    Initialized,
    Failed,
};

struct GuestModule {
    uint64_t id = 0;
    std::string name;
    std::filesystem::path sourcePath;
    uint64_t loadBias = 0;
    std::shared_ptr<SelfImage> image;
    std::vector<std::string> dependencies;
    std::vector<ImportedSymbolRelocation> imports;
    std::vector<GuestExport> exports;
    GuestModuleState state = GuestModuleState::Discovered;
    uint64_t tlsImageAddress = 0;
    uint32_t tlsModuleId = 0;
    uint64_t tlsFileSize = 0;
    uint64_t tlsMemorySize = 0;
    uint64_t tlsAlignment = 0;
};

/// Process-scoped guest module ownership. HLE exports remain in HLE::ModuleManager.
/// Dependency ordering is stable and rejects missing nodes and cycles.
class GuestModuleRegistry {
public:
    uint64_t Add(GuestModule module);
    void Clear();
    size_t Size() const;
    std::vector<GuestModule> Modules() const;
    std::vector<uint64_t> DependencyOrder() const;
    bool SetState(const std::string& name, GuestModuleState state);
    /// Registers an alternate dependency name (for example "libfmod" for the
    /// module file "libfmod.prx") against an already registered module.
    bool AddAlias(const std::string& alias, const std::string& moduleName);
    bool TryResolve(const std::string& symbol, uint64_t& address) const;
    std::unordered_map<std::string, uint64_t> ResolutionMap() const;
    std::unordered_map<std::string, uint64_t> ResolutionMap(
        const std::vector<std::string>& dependencyScope) const;
    std::unordered_map<std::string, std::string> ResolutionProviderMap() const;
    std::unordered_map<std::string, std::string> ResolutionProviderMap(
        const std::vector<std::string>& dependencyScope) const;
    std::unordered_map<std::string, GuestTlsSymbol> TlsResolutionMap(
        const std::vector<std::string>& dependencyScope) const;
    /// Combined HLE import stub map for every loaded module. Stub addresses are
    /// process-unique, so binding all modules lets a callback in one module
    /// dispatch an HLE import while another module's initializer is running.
    std::unordered_map<uint64_t, std::string> ImportStubs() const;

private:
    mutable std::shared_mutex mutex_;
    uint64_t nextId_ = 1;
    std::unordered_map<std::string, uint64_t> idsByName_;
    std::unordered_map<uint64_t, GuestModule> modules_;
};

} // namespace Layra::Core::Loader
