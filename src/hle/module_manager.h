// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <unordered_map>
#include <shared_mutex>
#include <vector>
#include <functional>
#include <stdexcept>
#include <cstdio>
#include <algorithm>
#include "exported_function.h"
#include "cpu_context.h"

namespace Layra::HLE {

/// Manages HLE export registrations and NID-based dispatch.
/// Thread-safe via shared_mutex for concurrent reads during dispatch.
/// Ported from SharpEmu.HLE.ModuleManager.
class ModuleManager {
public:
    struct RegistrationIssue {
        std::string nid;
        std::string message;
    };
    ModuleManager() = default;

    /// Register a batch of HLE exports. Returns the number successfully registered.
    int RegisterExports(const std::vector<ExportedFunction>& exports) {
        std::unique_lock lock(mutex_);
        if (frozen_) {
            throw std::runtime_error("Module registration is frozen.");
        }

        int registeredCount = 0;
        for (const auto& exp : exports) {
            registeredCount += RegisterExportLocked(exp) ? 1 : 0;
        }
        return registeredCount;
    }

    /// Register a single HLE export.
    bool RegisterExport(const ExportedFunction& exp) {
        std::unique_lock lock(mutex_);
        if (frozen_) {
            throw std::runtime_error("Module registration is frozen.");
        }

        return RegisterExportLocked(exp);
    }

    /// Lock registrations — no more exports can be added after this.
    void Freeze() {
        std::unique_lock lock(mutex_);
        frozen_ = true;
    }

    /// Try to resolve a NID to its handler function.
    bool TryResolve(const std::string& nid, HleHandlerFunc& outHandler) const {
        std::shared_lock lock(mutex_);
        auto it = dispatchTable_.find(nid);
        if (it == dispatchTable_.end()) return false;
        outHandler = it->second;
        return true;
    }

    /// Try to resolve a NID to its full export info.
    bool TryGetExport(const std::string& nid, ExportedFunction& outExport) const {
        std::shared_lock lock(mutex_);
        auto it = exportTable_.find(nid);
        if (it == exportTable_.end()) return false;
        outExport = it->second;
        return true;
    }

    /// Resolve only when the export is available for the requested console generation.
    bool TryGetExport(const std::string& nid, Generation generation, ExportedFunction& outExport) const {
        std::shared_lock lock(mutex_);
        auto it = exportTable_.find(nid);
        if (it == exportTable_.end()) return false;
        if ((static_cast<uint32_t>(it->second.generation) & static_cast<uint32_t>(generation)) == 0) return false;
        outExport = it->second;
        return true;
    }

    std::vector<RegistrationIssue> RegistrationIssues() const {
        std::shared_lock lock(mutex_);
        return registrationIssues_;
    }

    std::vector<ExportedFunction> Exports() const {
        std::shared_lock lock(mutex_);
        std::vector<ExportedFunction> result;
        result.reserve(exportTable_.size());
        for (const auto& [nid, exp] : exportTable_) { (void)nid; result.push_back(exp); }
        std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
            if (a.libraryName != b.libraryName) return a.libraryName < b.libraryName;
            if (a.name != b.name) return a.name < b.name;
            return a.nid < b.nid;
        });
        return result;
    }

    /// Try to resolve by human-readable name.
    bool TryGetExportByName(const std::string& name, ExportedFunction& outExport) const {
        std::shared_lock lock(mutex_);
        auto it = exportNameTable_.find(name);
        if (it == exportNameTable_.end()) return false;
        outExport = it->second;
        return true;
    }

    /// Get the total number of registered exports.
    size_t Count() const {
        std::shared_lock lock(mutex_);
        return dispatchTable_.size();
    }

    /// Check if registrations are frozen.
    bool IsFrozen() const {
        std::shared_lock lock(mutex_);
        return frozen_;
    }

private:
    bool RegisterExportLocked(const ExportedFunction& exp) {
        if (exp.nid.empty() || exp.name.empty() || exp.libraryName.empty() || !exp.handler ||
            exp.generation == Generation::None) {
            registrationIssues_.push_back({exp.nid, "Rejected export with missing identity, generation, or handler."});
            return false;
        }
        auto existing = exportTable_.find(exp.nid);
        if (existing != exportTable_.end()) {
            const auto& prior = existing->second;
            const bool exactDuplicate = prior.name == exp.name && prior.libraryName == exp.libraryName &&
                prior.generation == exp.generation;
            registrationIssues_.push_back({exp.nid, exactDuplicate
                ? "Duplicate export registration for " + exp.libraryName + "!" + exp.name
                : "NID collision between " + prior.libraryName + "!" + prior.name + " and " +
                    exp.libraryName + "!" + exp.name + "; first registration retained."});
            return false;
        }
        dispatchTable_.emplace(exp.nid, exp.handler);
        exportTable_.emplace(exp.nid, exp);
        // Ambiguous names are not overwritten; NID remains the stable lookup key.
        auto [nameIt, nameInserted] = exportNameTable_.try_emplace(exp.name, exp);
        if (!nameInserted && nameIt->second.nid != exp.nid) {
            registrationIssues_.push_back({exp.nid,
                "Name collision for '" + exp.name + "' between " + nameIt->second.libraryName +
                " and " + exp.libraryName + "; name lookup retains the first registration."});
        }
        return true;
    }

    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, HleHandlerFunc> dispatchTable_;
    std::unordered_map<std::string, ExportedFunction> exportTable_;
    std::unordered_map<std::string, ExportedFunction> exportNameTable_;
    std::vector<RegistrationIssue> registrationIssues_;
    bool frozen_ = false;
};

} // namespace Layra::HLE
