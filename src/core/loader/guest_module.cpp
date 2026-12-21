// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "guest_module.h"

#include <algorithm>
#include <functional>
#include <stdexcept>
#include <unordered_set>

namespace Layra::Core::Loader {

uint64_t GuestModuleRegistry::Add(GuestModule module) {
    if (module.name.empty()) throw std::invalid_argument("Guest module name cannot be empty.");
    std::unique_lock lock(mutex_);
    if (idsByName_.contains(module.name)) {
        throw std::invalid_argument("Duplicate guest module name: " + module.name);
    }
    module.id = nextId_++;
    idsByName_.emplace(module.name, module.id);
    modules_.emplace(module.id, std::move(module));
    return nextId_ - 1;
}

void GuestModuleRegistry::Clear() {
    std::unique_lock lock(mutex_);
    modules_.clear();
    idsByName_.clear();
    nextId_ = 1;
}

size_t GuestModuleRegistry::Size() const {
    std::shared_lock lock(mutex_);
    return modules_.size();
}

std::vector<GuestModule> GuestModuleRegistry::Modules() const {
    std::shared_lock lock(mutex_);
    std::vector<GuestModule> result;
    result.reserve(modules_.size());
    for (const auto& [id, module] : modules_) {
        (void)id;
        result.push_back(module);
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        return a.id < b.id;
    });
    return result;
}

std::vector<uint64_t> GuestModuleRegistry::DependencyOrder() const {
    std::shared_lock lock(mutex_);
    enum class Mark { Visiting, Visited };
    std::unordered_map<uint64_t, Mark> marks;
    std::vector<uint64_t> order;
    std::function<void(uint64_t)> visit = [&](uint64_t id) {
        const auto marked = marks.find(id);
        if (marked != marks.end()) {
            if (marked->second == Mark::Visiting) {
                throw std::runtime_error("Guest module dependency cycle includes '" + modules_.at(id).name + "'.");
            }
            return;
        }
        const auto& module = modules_.at(id);
        marks.emplace(id, Mark::Visiting);
        auto dependencies = module.dependencies;
        std::sort(dependencies.begin(), dependencies.end());
        for (const auto& dependency : dependencies) {
            const auto depId = idsByName_.find(dependency);
            if (depId == idsByName_.end()) {
                throw std::runtime_error("Guest module '" + module.name + "' requires missing dependency '" + dependency + "'.");
            }
            visit(depId->second);
        }
        marks[id] = Mark::Visited;
        order.push_back(id);
    };

    std::vector<uint64_t> ids;
    ids.reserve(modules_.size());
    for (const auto& [id, module] : modules_) {
        (void)module;
        ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    for (const uint64_t id : ids) visit(id);
    return order;
}

bool GuestModuleRegistry::AddAlias(const std::string& alias, const std::string& moduleName) {
    if (alias.empty() || moduleName.empty()) return false;
    std::unique_lock lock(mutex_);
    const auto id = idsByName_.find(moduleName);
    if (id == idsByName_.end()) return false;
    const auto [inserted, added] = idsByName_.emplace(alias, id->second);
    (void)added;
    return inserted->second == id->second;
}

bool GuestModuleRegistry::SetState(const std::string& name, GuestModuleState state) {
    std::unique_lock lock(mutex_);
    const auto id = idsByName_.find(name);
    if (id == idsByName_.end()) return false;
    modules_.at(id->second).state = state;
    return true;
}

bool GuestModuleRegistry::TryResolve(const std::string& symbol, uint64_t& address) const {
    std::shared_lock lock(mutex_);
    const GuestExport* selectedStrong = nullptr;
    const GuestExport* selectedWeak = nullptr;
    std::string strongOwner;
    std::vector<uint64_t> ids;
    ids.reserve(modules_.size());
    for (const auto& [id, module] : modules_) { (void)module; ids.push_back(id); }
    std::sort(ids.begin(), ids.end());
    for (const auto id : ids) {
        const auto& module = modules_.at(id);
        for (const auto& candidate : module.exports) {
            if (candidate.name != symbol || candidate.type == 6) continue;
            if (candidate.binding == 1) {
                // ELF symbol lookup uses the first definition in the load
                // scope. Shared FMOD libraries intentionally re-export the
                // same NIDs, so a later duplicate is shadowed, not an error.
                if (!selectedStrong) {
                    selectedStrong = &candidate;
                    strongOwner = module.name;
                }
            } else if (candidate.binding == 2 && !selectedWeak) {
                selectedWeak = &candidate;
            }
        }
    }
    const GuestExport* selected = selectedStrong ? selectedStrong : selectedWeak;
    if (!selected) return false;
    address = selected->address;
    return true;
}

std::unordered_map<std::string, uint64_t> GuestModuleRegistry::ResolutionMap(
    const std::vector<std::string>& dependencyScope) const {
    std::shared_lock lock(mutex_);
    std::unordered_map<std::string, uint64_t> result;
    std::unordered_map<std::string, std::string> strongOwners;
    std::vector<uint64_t> ids;
    if (!dependencyScope.empty()) {
        std::unordered_set<uint64_t> seen;
        std::function<void(const std::string&)> include = [&](const std::string& name) {
            const auto id = idsByName_.find(name);
            if (id == idsByName_.end()) {
                throw std::runtime_error("Guest dependency scope references missing module '" + name + "'.");
            }
            if (!seen.insert(id->second).second) return;
            ids.push_back(id->second);
            for (const auto& dependency : modules_.at(id->second).dependencies) include(dependency);
        };
        for (const auto& name : dependencyScope) include(name);
    }
    for (const auto id : ids) {
        const auto& module = modules_.at(id);
        for (const auto& candidate : module.exports) {
            if (candidate.name.empty() || candidate.binding == 0 || candidate.type == 6) continue;
            auto existing = result.find(candidate.name);
            if (candidate.binding == 1) {
                // First strong definition in dependency-scope order wins; see
                // TryResolve for why duplicate FMOD exports are expected.
                if (strongOwners.contains(candidate.name)) continue;
                result[candidate.name] = candidate.address;
                strongOwners[candidate.name] = module.name;
            } else if (candidate.binding == 2 && existing == result.end()) {
                result.emplace(candidate.name, candidate.address);
            }
        }
    }
    return result;
}

std::unordered_map<std::string, uint64_t> GuestModuleRegistry::ResolutionMap() const {
    std::vector<std::string> allNames;
    for (const auto& module : Modules()) allNames.push_back(module.name);
    return ResolutionMap(allNames);
}

std::unordered_map<std::string, std::string> GuestModuleRegistry::ResolutionProviderMap(
    const std::vector<std::string>& dependencyScope) const {
    std::shared_lock lock(mutex_);
    std::vector<uint64_t> ids;
    if (!dependencyScope.empty()) {
        std::unordered_set<uint64_t> seen;
        std::function<void(const std::string&)> include = [&](const std::string& name) {
            const auto id = idsByName_.find(name);
            if (id == idsByName_.end()) throw std::runtime_error("Guest dependency scope references missing module '" + name + "'.");
            if (!seen.insert(id->second).second) return;
            ids.push_back(id->second);
            for (const auto& dependency : modules_.at(id->second).dependencies) include(dependency);
        };
        for (const auto& name : dependencyScope) include(name);
    }
    struct SelectedProvider { uint64_t address; std::string moduleName; bool strong; };
    std::unordered_map<std::string, SelectedProvider> selected;
    for (const auto id : ids) {
        const auto& module = modules_.at(id);
        for (const auto& symbol : module.exports) {
            if (symbol.name.empty() || symbol.type == 6 || (symbol.binding != 1 && symbol.binding != 2)) continue;
            auto existing = selected.find(symbol.name);
            if (symbol.binding == 1) {
                if (existing != selected.end() && existing->second.strong) continue;
                selected[symbol.name] = {symbol.address, module.name, true};
            } else if (existing == selected.end()) {
                selected.emplace(symbol.name, SelectedProvider{symbol.address, module.name, false});
            }
        }
    }
    std::unordered_map<std::string, std::string> providers;
    for (auto& [name, value] : selected) providers.emplace(std::move(name), std::move(value.moduleName));
    return providers;
}

std::unordered_map<std::string, std::string> GuestModuleRegistry::ResolutionProviderMap() const {
    std::vector<std::string> allNames;
    for (const auto& module : Modules()) allNames.push_back(module.name);
    return ResolutionProviderMap(allNames);
}

std::unordered_map<std::string, GuestTlsSymbol> GuestModuleRegistry::TlsResolutionMap(
    const std::vector<std::string>& dependencyScope) const {
    std::shared_lock lock(mutex_);
    std::vector<uint64_t> ids;
    if (!dependencyScope.empty()) {
        std::unordered_set<uint64_t> seen;
        std::function<void(const std::string&)> include = [&](const std::string& name) {
            const auto id = idsByName_.find(name);
            if (id == idsByName_.end())
                throw std::runtime_error("Guest dependency scope references missing module '" + name + "'.");
            if (!seen.insert(id->second).second) return;
            ids.push_back(id->second);
            for (const auto& dependency : modules_.at(id->second).dependencies) include(dependency);
        };
        for (const auto& name : dependencyScope) include(name);
    }
    std::unordered_map<std::string, GuestTlsSymbol> selected;
    std::unordered_map<std::string, bool> selectedStrong;
    for (const auto id : ids) {
        const auto& module = modules_.at(id);
        for (const auto& symbol : module.exports) {
            if (symbol.type != 6 || symbol.tlsModuleId == 0 || symbol.name.empty() ||
                (symbol.binding != 1 && symbol.binding != 2)) continue;
            const auto existing = selected.find(symbol.name);
            const bool isStrong = symbol.binding == 1;
            if (existing != selected.end() && selectedStrong.at(symbol.name) && isStrong) {
                continue;
            }
            if (existing != selected.end() && selectedStrong.at(symbol.name)) continue;
            if (!isStrong && existing != selected.end()) continue;
            selected[symbol.name] = GuestTlsSymbol{symbol.tlsModuleId, symbol.tlsOffset,
                symbol.tlsMemorySize, symbol.tlsStaticOffset, symbol.binding, module.name};
            selectedStrong[symbol.name] = isStrong;
        }
    }
    return selected;
}

std::unordered_map<uint64_t, std::string> GuestModuleRegistry::ImportStubs() const {
    std::shared_lock lock(mutex_);
    std::unordered_map<uint64_t, std::string> result;
    std::vector<uint64_t> ids;
    ids.reserve(modules_.size());
    for (const auto& [id, module] : modules_) {
        (void)module;
        ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    for (const auto id : ids) {
        const auto& module = modules_.at(id);
        if (!module.image) continue;
        for (const auto& [address, nid] : module.image->ImportStubs()) {
            const auto [existing, inserted] = result.emplace(address, nid);
            if (!inserted && existing->second != nid) {
                throw std::runtime_error(
                    "Guest import stub address conflict between loaded modules.");
            }
        }
    }
    return result;
}

} // namespace Layra::Core::Loader
