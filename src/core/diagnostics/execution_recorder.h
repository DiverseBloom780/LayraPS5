// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "execution_observer.h"
#include "guest_address_map.h"
#include "session_trace.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Layra::Core::Diagnostics {

struct WatchSpec {
    uint64_t start = 0;
    uint64_t end = 0;
    bool read = false;
    bool write = false;
    bool resolved = false;
    uint64_t size = 0;
    std::string label;
    std::string module;
    uint64_t moduleOffset = 0;
};

struct ProgressEnvironment {
    uint64_t gpuSubmissions = 0;
    uint64_t frames = 0;
    std::string gpuFirstError;
    uint64_t fileOpens = 0;
    uint64_t fileReads = 0;
    uint64_t fileBytesRead = 0;
    std::string lastOpenPath;
    std::string lastReadPath;
};

struct ProgressSnapshot {
    double hostSeconds = 0.0;
    uint64_t instructions = 0;
    uint64_t blocks = 0;
    uint64_t uniqueInstructions = 0;
    uint64_t uniqueBlocks = 0;
    uint64_t hleCalls = 0;
    uint64_t threadsCreated = 0;
    uint64_t threadsExited = 0;
    uint64_t threadsLive = 0;
    uint64_t longHleCalls = 0;
    uint64_t synchronizationCalls = 0;
    uint64_t unresolvedRequiredHits = 0;
    uint64_t watchEvents = 0;
    uint64_t msSinceLastBlock = 0;
    double instructionRate = 0.0;
    bool stalled = false;
    std::string lastRip;
    std::string lastLocation;
    std::string loopCandidate;
    std::string hottestLast10mRip;
    std::string hottestLast10mLocation;
    uint64_t hottestLast10mCount = 0;
    std::vector<std::pair<uint64_t, uint64_t>> hotBlocks;
    std::vector<std::pair<std::string, uint64_t>> hotHle;
};

class ExecutionRecorder final : public IExecutionObserver {
public:
    ExecutionRecorder(std::shared_ptr<IDiagnosticSink> sink, size_t watchLimit);
    ~ExecutionRecorder() override = default;

    void SetAddressMap(std::shared_ptr<const GuestAddressMap> map) noexcept override;
    void SetMemory(Memory::IVirtualMemory* memory) noexcept override;
    void SetWatches(std::vector<WatchSpec> watches);
    void ResolveWatches(const GuestAddressMap& map);
    void SetProgressInterval(std::chrono::milliseconds interval) { progressInterval_ = interval; }
    /// Skip per-memory callbacks and hot-block bookkeeping. Block and
    /// instruction counts stay exact through lock-free counters.
    void SetProgressOnly(bool value) noexcept { progressOnly_ = value; }
    void SetTraceReg(uint64_t start, uint64_t end, uint64_t limit) noexcept {
        traceRegStart_ = start;
        traceRegEnd_ = end;
        traceRegLimit_ = limit;
    }
    bool StopHit() const noexcept { return stopHit_.load(std::memory_order_acquire); }

    void OnBlock(uint64_t guestAddress, const uint64_t* instructionAddresses,
                 size_t instructionCount, uint64_t threadId) noexcept override;
    void OnInstruction(uint64_t guestAddress, const uint64_t* gpr, uint64_t rflags,
                       const std::string& text, uint64_t threadId) noexcept override;
    void OnMemoryAccess(const GuestMemoryObservation& observation) noexcept override;
    void OnHleCallBegin(uint64_t callerRip, const std::string& library,
                        const std::string& name, const std::string& nid,
                        uint64_t threadId) noexcept override;
    void OnHleCallEnd(uint64_t rax, bool threw,
                      uint64_t durationMicroseconds) noexcept override;
    void OnThreadEvent(const GuestThreadObservation& observation) noexcept override;
    void OnUnresolvedRequiredImport(uint64_t stubAddress, const std::string& nid,
                                    uint64_t callerRip, uint64_t threadId) noexcept override;

    ProgressSnapshot Snapshot() const;
    void EmitProgress(const ProgressEnvironment& environment, bool final);

private:
    struct RangeSnapshot {
        size_t watchIndex = 0;
        uint64_t start = 0;
        std::vector<uint8_t> bytes;
    };

    std::string Describe(uint64_t address) const;
    std::string ModuleOffset(uint64_t address) const;
    std::string Registers(const GuestMemoryObservation& observation) const;
    std::string Frames(const GuestMemoryObservation& observation) const;
    std::string RecentHle() const;
    void EmitWatch(const GuestMemoryObservation& observation, const WatchSpec& watch,
                   const std::string& source, const std::string& hle);
    void EmitEvent(const std::string& category, const std::string& stage,
                   const std::string& message,
                   std::vector<DiagnosticField> fields) noexcept;

    std::shared_ptr<IDiagnosticSink> sink_;
    mutable std::mutex mutex_;
    std::shared_ptr<const GuestAddressMap> map_;
    Memory::IVirtualMemory* memory_ = nullptr;
    std::vector<WatchSpec> watches_;
    size_t watchLimit_ = 256;
    size_t watchEvents_ = 0;
    std::chrono::milliseconds progressInterval_{5000};
    std::chrono::steady_clock::time_point started_{std::chrono::steady_clock::now()};
    std::chrono::steady_clock::time_point lastBlock_{};
    uint64_t lastBlockRip_ = 0;
    uint64_t lastHleCallerRip_ = 0;
    uint64_t instructions_ = 0;
    uint64_t blocks_ = 0;
    std::atomic<uint64_t> fastInstructions_{0};
    std::atomic<uint64_t> fastBlocks_{0};
    std::atomic<uint64_t> fastLastRip_{0};
    bool progressOnly_ = false;
    uint64_t hleCalls_ = 0;
    uint64_t longHleCalls_ = 0;
    uint64_t synchronizationCalls_ = 0;
    uint64_t threadsCreated_ = 0;
    uint64_t threadsExited_ = 0;
    uint64_t unresolvedRequiredHits_ = 0;
    std::atomic_bool stopHit_{false};
    static constexpr uint64_t kRecentWindowBucketSize = 1'000'000;
    static constexpr size_t kRecentWindowBucketCount = 10;
    std::unordered_map<uint64_t, uint64_t> blockCounts_;
    std::array<std::unordered_map<uint64_t, uint64_t>, kRecentWindowBucketCount>
        recentBlockBuckets_;
    uint64_t recentCurrentBucket_ = ~uint64_t{0};
    std::unordered_map<std::string, uint64_t> hleCounts_;
    std::unordered_set<uint64_t> uniqueBlocks_;
    std::unordered_set<uint64_t> uniqueInstructions_;
    std::vector<std::string> recentHle_;
    std::string lastThreadState_;
    uint64_t traceRegStart_ = 0;
    uint64_t traceRegEnd_ = 0;
    uint64_t traceRegLimit_ = 0;
    uint64_t traceRegCount_ = 0;
};

} // namespace Layra::Core::Diagnostics
