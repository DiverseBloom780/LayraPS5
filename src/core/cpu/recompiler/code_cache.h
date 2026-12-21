// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "code_emitter.h"
#include "recompiler_types.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace Layra::Core::Cpu::Recompiler {

struct CompiledBlock {
    BasicBlock guest;
    EmittedCode host;
};

class CodeCache {
public:
    using BlockPtr = std::shared_ptr<CompiledBlock>;

    CodeCache();
    ~CodeCache();
    CodeCache(const CodeCache&) = delete;
    CodeCache& operator=(const CodeCache&) = delete;

    /// Returns a lease on the cached block. The returned block and its host
    /// code remain alive until the lease is dropped, even if another thread
    /// invalidates or replaces the cache entry meanwhile.
    BlockPtr Find(uint64_t guestAddress, uint32_t generation);
    BlockPtr Compile(BasicBlock block, uint32_t generation, std::string& error);
    void Invalidate(uint64_t guestAddress, uint32_t generation);
    void RecordLookup() { lookups_.fetch_add(1, std::memory_order_relaxed); }
    void RecordHit() { hits_.fetch_add(1, std::memory_order_relaxed); }
    void RecordExecution() { executions_.fetch_add(1, std::memory_order_relaxed); }
    void RecordVerifiedBytes(uint64_t bytes) {
        verifiedBytes_.fetch_add(bytes, std::memory_order_relaxed);
    }
    RecompilerCacheStats Stats() const;
    std::string LastHostDisassembly() const;
    void Clear();

private:
    struct Key {
        uint64_t address = 0;
        uint32_t generation = 0;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        size_t operator()(const Key& key) const noexcept;
    };
    struct RuntimeHolder {
        asmjit::JitRuntime runtime;
    };
    using BlockMap = std::unordered_map<Key, BlockPtr, KeyHash>;
    using BlockMapIterator = BlockMap::iterator;

    void Erase(BlockMapIterator it);

    std::shared_ptr<RuntimeHolder> runtime_;
    BlockMap blocks_;
    mutable std::mutex mutex_;
    RecompilerCacheStats stats_{};
    std::atomic<uint64_t> lookups_{0};
    std::atomic<uint64_t> hits_{0};
    std::atomic<uint64_t> executions_{0};
    std::atomic<uint64_t> verifiedBytes_{0};
    std::string lastHostDisassembly_;
};

} // namespace Layra::Core::Cpu::Recompiler
