// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "code_cache.h"

#include <algorithm>
#include <utility>

namespace Layra::Core::Cpu::Recompiler {

size_t CodeCache::KeyHash::operator()(const Key& key) const noexcept {
    const auto a = std::hash<uint64_t>{}(key.address);
    const auto g = std::hash<uint32_t>{}(key.generation);
    return a ^ (g + 0x9e3779b9U + (a << 6) + (a >> 2));
}

CodeCache::CodeCache() : runtime_(std::make_shared<RuntimeHolder>()) {}

CodeCache::~CodeCache() { Clear(); }

void CodeCache::Erase(BlockMapIterator it) {
    // The block may still be leased by an executing backend. Its custom
    // deleter releases the JIT entry once the last lease is dropped, while the
    // cache's own generated-byte accounting is reduced immediately.
    if (stats_.generatedCodeBytes >= it->second->host.size) {
        stats_.generatedCodeBytes -= it->second->host.size;
    } else {
        stats_.generatedCodeBytes = 0;
    }
    blocks_.erase(it);
    ++stats_.invalidations;
}

void CodeCache::Clear() {
    std::lock_guard lock(mutex_);
    blocks_.clear();
    stats_.generatedCodeBytes = 0;
    lookups_.store(0, std::memory_order_relaxed);
    hits_.store(0, std::memory_order_relaxed);
    executions_.store(0, std::memory_order_relaxed);
    verifiedBytes_.store(0, std::memory_order_relaxed);
}

CodeCache::BlockPtr CodeCache::Find(uint64_t guestAddress, uint32_t generation) {
    RecordLookup();
    std::lock_guard lock(mutex_);
    const auto it = blocks_.find(Key{guestAddress, generation});
    if (it == blocks_.end()) return nullptr;
    return it->second;
}

CodeCache::BlockPtr CodeCache::Compile(BasicBlock block, uint32_t generation,
                                       std::string& error) {
    std::lock_guard lock(mutex_);
    const Key key{block.guestAddress, generation};
    if (auto it = blocks_.find(key); it != blocks_.end()) Erase(it);

    auto runtime = runtime_;
    auto compiled = std::shared_ptr<CompiledBlock>(
        new CompiledBlock(), [runtime](CompiledBlock* value) {
            if (value && value->host.entry) runtime->runtime.release(value->host.entry);
            delete value;
        });
    compiled->guest = std::move(block);
    CodeEmitter emitter(runtime->runtime);
    if (!emitter.Emit(compiled->guest, compiled->host, error)) return nullptr;
    stats_.generatedCodeBytes += compiled->host.size;
    ++stats_.compiledBlocks;
    lastHostDisassembly_ = compiled->host.hostDisassembly;
    blocks_.emplace(key, compiled);
    return compiled;
}

void CodeCache::Invalidate(uint64_t guestAddress, uint32_t generation) {
    std::lock_guard lock(mutex_);
    auto it = blocks_.find(Key{guestAddress, generation});
    if (it != blocks_.end()) Erase(it);
}

std::string CodeCache::LastHostDisassembly() const {
    std::lock_guard lock(mutex_);
    return lastHostDisassembly_;
}

RecompilerCacheStats CodeCache::Stats() const {
    RecompilerCacheStats result;
    {
        std::lock_guard lock(mutex_);
        result = stats_;
    }
    result.cacheLookups = lookups_.load(std::memory_order_relaxed);
    result.cacheHits = hits_.load(std::memory_order_relaxed);
    result.executions = executions_.load(std::memory_order_relaxed);
    result.verifiedBytes = verifiedBytes_.load(std::memory_order_relaxed);
    return result;
}

} // namespace Layra::Core::Cpu::Recompiler
