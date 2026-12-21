// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Device-local texture upload cache. Entries are keyed by the complete guest
// T#/S# descriptor plus a content hash of the detiled guest pixels. A guest
// mutation therefore produces a new key instead of reusing stale bytes. The
// cache is deliberately explicit about lifetime: the owner must call Clear()
// only while the Vulkan device is idle or before device teardown.

#pragma once

#include "../texture/texture_descriptor.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Layra::Core::Gpu {

class VulkanContext;

struct CachedTexture {
    uint64_t image = 0;
    uint64_t memory = 0;
    uint64_t view = 0;
    uint64_t sampler = 0;
    uint64_t uploadedBytes = 0;
};

struct TextureCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t uploads = 0;
    uint64_t evictions = 0;
    uint64_t invalidations = 0;
    uint64_t residentBytes = 0;
    uint64_t residentEntries = 0;
};

class TextureUploadCache {
public:
    static std::unique_ptr<TextureUploadCache> Create(
        VulkanContext& context, size_t maxEntries,
        size_t maxBytes, std::string& error);
    ~TextureUploadCache();

    TextureUploadCache(const TextureUploadCache&) = delete;
    TextureUploadCache& operator=(const TextureUploadCache&) = delete;

    /// Returns a borrowed device-local texture. The pointer/handles remain valid
    /// until Trim(), Invalidate() or Clear() evicts the entry. `queueUnsafe` is
    /// set when a failed upload may still own queue work.
    bool Acquire(const AgcTextureDescriptor& descriptor,
                 const AgcSamplerDescriptor& sampler,
                 const std::vector<uint8_t>& pixels,
                 CachedTexture& texture, std::string& error,
                 bool& queueUnsafe,
                 const std::atomic_bool* cancellation = nullptr,
                 uint32_t fenceTimeoutMs = 30000);

    /// Drops every entry whose descriptor base address matches. Used when the
    /// guest unmaps or explicitly invalidates a texture surface.
    void Invalidate(uint64_t baseAddress);

    /// Applies the LRU/budget policy. Call between submissions, never while a
    /// previously returned CachedTexture is still referenced by an in-flight
    /// command buffer.
    void Trim();

    /// Destroys every device-local image, view and sampler. The caller must
    /// ensure the device is idle.
    void Clear();

    TextureCacheStats Stats() const;

private:
    struct Impl;
    explicit TextureUploadCache(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace Layra::Core::Gpu
