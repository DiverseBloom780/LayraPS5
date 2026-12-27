// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "execution_recorder.h"

#include "core/memory/virtual_memory.h"

#include <algorithm>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace Layra::Core::Diagnostics {
namespace {

std::string Hex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

std::string HexBytes(const uint8_t* bytes, size_t count) {
    if (!bytes || count == 0) return "unavailable";
    std::ostringstream out;
    out << "0x";
    for (size_t index = 0; index < count; ++index) {
        out << std::hex << std::setw(2) << std::setfill('0')
            << static_cast<unsigned>(bytes[index]);
    }
    return out.str();
}

bool IsSynchronizationCall(const std::string& name) {
    static const char* keys[] = {"wait", "join", "lock", "cond", "sem", "sleep",
                                 "yield", "futex", "event", "barrier"};
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* key : keys) {
        if (lower.find(key) != std::string::npos) return true;
    }
    return false;
}

struct PendingHle {
    const ExecutionRecorder* owner = nullptr;
    uint64_t callerRip = 0;
    uint64_t threadId = 0;
    std::string library;
    std::string name;
    std::string nid;
    std::chrono::steady_clock::time_point started{};
    struct Snapshot {
        size_t watchIndex = 0;
        uint64_t start = 0;
        std::vector<uint8_t> bytes;
    };
    std::vector<Snapshot> snapshots;
};

thread_local PendingHle t_pending;

} // namespace

ExecutionRecorder::ExecutionRecorder(std::shared_ptr<IDiagnosticSink> sink, size_t watchLimit)
    : sink_(std::move(sink))
    , watchLimit_(watchLimit == 0 ? 256 : watchLimit)
{
    recentHle_.reserve(16);
}

void ExecutionRecorder::SetAddressMap(std::shared_ptr<const GuestAddressMap> map) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    map_ = std::move(map);
}

void ExecutionRecorder::SetMemory(Memory::IVirtualMemory* memory) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    memory_ = memory;
}

void ExecutionRecorder::SetWatches(std::vector<WatchSpec> watches) {
    std::lock_guard<std::mutex> lock(mutex_);
    watches_ = std::move(watches);
}

void ExecutionRecorder::ResolveWatches(const GuestAddressMap& map) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& watch : watches_) {
        if (watch.resolved) continue;
        if (watch.module.empty()) {
            watch.resolved = watch.end > watch.start;
            continue;
        }
        const auto address = map.ResolveModuleOffset(watch.module, watch.moduleOffset);
        if (!address) {
            EmitEvent("watch", "setup", "watch module was not found", {
                {"module", watch.module}, {"offset", Hex(watch.moduleOffset)},
                {"label", watch.label},
            });
            continue;
        }
        watch.start = *address;
        watch.end = watch.start + (watch.size != 0 ? watch.size : 8);
        watch.resolved = watch.end > watch.start;
    }
}

void ExecutionRecorder::OnBlock(uint64_t guestAddress, const uint64_t* instructionAddresses,
                                size_t instructionCount, uint64_t threadId) noexcept {
    (void)threadId;
    if (progressOnly_) {
        fastBlocks_.fetch_add(1, std::memory_order_relaxed);
        fastInstructions_.fetch_add(instructionCount, std::memory_order_relaxed);
        fastLastRip_.store(guestAddress, std::memory_order_relaxed);
        return;
    }
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        ++blocks_;
        instructions_ += instructionCount;
        lastBlockRip_ = guestAddress;
        lastBlock_ = std::chrono::steady_clock::now();
        if (uniqueBlocks_.size() < 262144) uniqueBlocks_.insert(guestAddress);
        if (blockCounts_.size() < 65536 || blockCounts_.contains(guestAddress)) {
            ++blockCounts_[guestAddress];
        }
        const uint64_t bucketNumber = instructions_ / kRecentWindowBucketSize;
        if (bucketNumber != recentCurrentBucket_) {
            if (recentCurrentBucket_ == ~uint64_t{0}) {
                for (auto& bucket : recentBlockBuckets_) bucket.clear();
            } else {
                const uint64_t advance = bucketNumber - recentCurrentBucket_;
                const uint64_t clearCount = (std::min)(advance,
                    static_cast<uint64_t>(kRecentWindowBucketCount));
                for (uint64_t step = 1; step <= clearCount; ++step) {
                    recentBlockBuckets_[(recentCurrentBucket_ + step) %
                        kRecentWindowBucketCount].clear();
                }
            }
            recentCurrentBucket_ = bucketNumber;
        }
        auto& recentBucket = recentBlockBuckets_[bucketNumber % kRecentWindowBucketCount];
        if (recentBucket.size() < 65536 || recentBucket.contains(guestAddress)) {
            ++recentBucket[guestAddress];
        }
        if (instructionAddresses) {
            for (size_t index = 0; index < instructionCount; ++index) {
                if (uniqueInstructions_.size() >= 1000000) break;
                uniqueInstructions_.insert(instructionAddresses[index]);
            }
        }
    } catch (...) {
    }
}

void ExecutionRecorder::OnInstruction(uint64_t guestAddress, const uint64_t* gpr,
                                      uint64_t rflags, const std::string& text,
                                      uint64_t threadId) noexcept {
    if (traceRegLimit_ == 0 || guestAddress < traceRegStart_ ||
        guestAddress >= traceRegEnd_) return;
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        if (traceRegCount_ >= traceRegLimit_) return;
        ++traceRegCount_;
        static const char* names[] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
            "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
        std::ostringstream registers;
        for (size_t index = 0; index < 16; ++index) {
            if (index) registers << ' ';
            registers << names[index] << '=' << Hex(gpr ? gpr[index] : 0);
        }
        EmitEvent("trace_reg", "instruction", "post-instruction register snapshot", {
            {"address", Hex(guestAddress)},
            {"location", ModuleOffset(guestAddress)},
            {"text", text},
            {"rflags", Hex(rflags)},
            {"registers", registers.str()},
            {"thread", Hex(threadId)},
            {"hit", std::to_string(traceRegCount_)},
        });
    } catch (...) {
    }
}

void ExecutionRecorder::OnMemoryAccess(const GuestMemoryObservation& observation) noexcept {
    if (progressOnly_) return;
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        if (watches_.empty() || watchEvents_ >= watchLimit_) return;
        const uint64_t bytes = observation.bytes == 0
            ? (observation.bits + 7) / 8 : observation.bytes;
        if (bytes == 0 || observation.address > UINT64_MAX - bytes) return;
        const uint64_t end = observation.address + bytes;
        for (const auto& watch : watches_) {
            if (!watch.resolved || watch.end <= watch.start) continue;
            if (observation.address >= watch.end || end <= watch.start) continue;
            if (observation.write ? !watch.write : !watch.read) continue;
            ++watchEvents_;
            EmitWatch(observation, watch, "guest", {});
            if (watchEvents_ >= watchLimit_) break;
        }
    } catch (...) {
    }
}

void ExecutionRecorder::OnHleCallBegin(uint64_t callerRip, const std::string& library,
                                       const std::string& name, const std::string& nid,
                                       uint64_t threadId) noexcept {
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        t_pending = {};
        t_pending.owner = this;
        t_pending.callerRip = callerRip;
        t_pending.threadId = threadId;
        t_pending.library = library;
        t_pending.name = name;
        t_pending.nid = nid;
        t_pending.started = std::chrono::steady_clock::now();
        if (!memory_) return;
        for (size_t index = 0; index < watches_.size(); ++index) {
            const auto& watch = watches_[index];
            if (!watch.resolved || !watch.write || watch.end <= watch.start) continue;
            const uint64_t length = (std::min)(uint64_t{4096}, watch.end - watch.start);
            PendingHle::Snapshot snapshot;
            snapshot.watchIndex = index;
            snapshot.start = watch.start;
            snapshot.bytes.resize(static_cast<size_t>(length));
            if (memory_->TryRead(watch.start, snapshot.bytes.data(),
                                 snapshot.bytes.size())) {
                t_pending.snapshots.push_back(std::move(snapshot));
            }
        }
    } catch (...) {
    }
}

void ExecutionRecorder::OnHleCallEnd(uint64_t rax, bool threw,
                                     uint64_t durationMicroseconds) noexcept {
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        ++hleCalls_;
        if (durationMicroseconds >= 10000) ++longHleCalls_;
        if (IsSynchronizationCall(t_pending.name)) ++synchronizationCalls_;
        const std::string label = t_pending.library + "!" + t_pending.name +
            " (" + t_pending.nid + ") -> " + Hex(rax) + (threw ? " threw" : "");
        recentHle_.push_back(label);
        if (recentHle_.size() > 16) recentHle_.erase(recentHle_.begin());
        if (hleCounts_.size() < 4096 || hleCounts_.contains(t_pending.library + "!" + t_pending.name)) {
            ++hleCounts_[t_pending.library + "!" + t_pending.name];
        }
        lastHleCallerRip_ = t_pending.callerRip;
        if (memory_ && !t_pending.snapshots.empty()) {
            for (const auto& snapshot : t_pending.snapshots) {
                if (snapshot.watchIndex >= watches_.size()) continue;
                std::vector<uint8_t> current(snapshot.bytes.size());
                if (!memory_->TryRead(snapshot.start, current.data(), current.size())) continue;
                size_t first = 0;
                while (first < current.size() && current[first] == snapshot.bytes[first]) ++first;
                if (first == current.size()) continue;
                size_t last = current.size();
                while (last > first && current[last - 1] == snapshot.bytes[last - 1]) --last;
                if (watchEvents_ >= watchLimit_) break;
                ++watchEvents_;
                const uint64_t changedBytes = last - first;
                GuestMemoryObservation observation;
                observation.rip = t_pending.callerRip;
                observation.address = snapshot.start + first;
                observation.bits = static_cast<uint32_t>((std::min)(
                    changedBytes * 8, uint64_t{64}));
                observation.write = true;
                observation.before = snapshot.bytes.data() + first;
                observation.after = current.data() + first;
                observation.bytes = changedBytes;
                observation.beforeValid = true;
                observation.threadId = t_pending.threadId;
                EmitWatch(observation, watches_[snapshot.watchIndex], "hle",
                          t_pending.library + "!" + t_pending.name + " (" + t_pending.nid + ")");
            }
        }
        t_pending = {};
    } catch (...) {
    }
}

void ExecutionRecorder::OnThreadEvent(const GuestThreadObservation& observation) noexcept {
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        switch (observation.kind) {
        case GuestThreadEventKind::Created: ++threadsCreated_; break;
        case GuestThreadEventKind::Exited:
        case GuestThreadEventKind::Failed: ++threadsExited_; break;
        default: break;
        }
        lastThreadState_ = observation.name + " handle=" + Hex(observation.handle) +
            " state=" + observation.state + " rip=" + Hex(observation.rip);
        EmitEvent("execution", "thread", "guest thread event", {
            {"handle", Hex(observation.handle)},
            {"name", observation.name},
            {"state", observation.state},
            {"rip", Hex(observation.rip)},
            {"kind", std::to_string(static_cast<int>(observation.kind))},
        });
    } catch (...) {
    }
}

void ExecutionRecorder::OnUnresolvedRequiredImport(uint64_t stubAddress, const std::string& nid,
                                                   uint64_t callerRip, uint64_t threadId) noexcept {
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        ++unresolvedRequiredHits_;
        stopHit_ = true;
        EmitEvent("execution", "unresolved_required_import",
            "required unresolved import reached", {
                {"stub", Hex(stubAddress)},
                {"stub_location", ModuleOffset(stubAddress)},
                {"nid", nid},
                {"caller", Hex(callerRip)},
                {"caller_location", ModuleOffset(callerRip)},
                {"thread", Hex(threadId)},
            });
    } catch (...) {
    }
}

std::string ExecutionRecorder::Describe(uint64_t address) const {
    if (!map_) return Hex(address);
    return map_->Format(address);
}

std::string ExecutionRecorder::ModuleOffset(uint64_t address) const {
    if (!map_) return Hex(address);
    const auto description = map_->Describe(address);
    if (!description.mapped || description.module.empty()) return Hex(address);
    std::ostringstream out;
    out << description.module << "+0x" << std::hex << description.moduleOffset;
    return out.str();
}

std::string ExecutionRecorder::Registers(const GuestMemoryObservation& observation) const {
    if (!observation.gpr) return {};
    static const char* names[] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    std::ostringstream out;
    for (size_t index = 0; index < 16; ++index) {
        if (index) out << ' ';
        out << names[index] << '=' << Hex(observation.gpr[index]);
    }
    out << " rsp=" << Hex(observation.rsp) << " rbp=" << Hex(observation.rbp);
    return out.str();
}

std::string ExecutionRecorder::Frames(const GuestMemoryObservation& observation) const {
    if (!memory_ || observation.rbp == 0) return {};
    std::string result;
    uint64_t frame = observation.rbp;
    for (int depth = 0; depth < 16 && frame != 0; ++depth) {
        if (frame > UINT64_MAX - 8) break;
        uint64_t next = 0, returned = 0;
        if (!memory_->TryRead(frame, reinterpret_cast<uint8_t*>(&next), sizeof(next)) ||
            !memory_->TryRead(frame + 8, reinterpret_cast<uint8_t*>(&returned), sizeof(returned)) ||
            returned == 0) {
            break;
        }
        if (!result.empty()) result += " <- ";
        result += Hex(returned);
        const std::string location = ModuleOffset(returned);
        if (location != Hex(returned)) result += " (" + location + ")";
        if (next <= frame || next - frame > 0x100000) break;
        frame = next;
    }
    return result;
}

std::string ExecutionRecorder::RecentHle() const {
    std::string result;
    const size_t start = recentHle_.size() > 8 ? recentHle_.size() - 8 : 0;
    for (size_t index = start; index < recentHle_.size(); ++index) {
        if (!result.empty()) result += " ; ";
        result += recentHle_[index];
    }
    return result;
}

void ExecutionRecorder::EmitWatch(const GuestMemoryObservation& observation,
                                  const WatchSpec& watch, const std::string& source,
                                  const std::string& hle) {
    const uint64_t bytes = observation.bytes == 0
        ? (observation.bits + 7) / 8 : observation.bytes;
    EmitEvent("watch", "access", "watched guest memory access", {
        {"address", Hex(observation.address)},
        {"location", ModuleOffset(observation.address)},
        {"bits", std::to_string(observation.bits)},
        {"bytes", std::to_string(bytes)},
        {"access", observation.write ? "write" : "read"},
        {"value_before", observation.beforeValid
            ? HexBytes(observation.before, static_cast<size_t>(bytes)) : "unavailable"},
        {"value_after", HexBytes(observation.after, static_cast<size_t>(bytes))},
        {"rip", Hex(observation.rip)},
        {"rip_location", ModuleOffset(observation.rip)},
        {"instruction", std::to_string(instructions_ + observation.instructionIndex)},
        {"thread", Hex(observation.threadId)},
        {"registers", Registers(observation)},
        {"frames", Frames(observation)},
        {"recent_hle", RecentHle()},
        {"source", source},
        {"hle", hle},
        {"label", watch.label},
        {"hit", std::to_string(watchEvents_)},
    });
}

void ExecutionRecorder::EmitEvent(const std::string& category, const std::string& stage,
                                  const std::string& message,
                                  std::vector<DiagnosticField> fields) noexcept {
    if (!sink_) return;
    try {
        sink_->Emit({category, stage, message, std::move(fields)});
    } catch (...) {
    }
}

ProgressSnapshot ExecutionRecorder::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ProgressSnapshot snapshot;
    const auto now = std::chrono::steady_clock::now();
    snapshot.hostSeconds = std::chrono::duration<double>(now - started_).count();
    snapshot.instructions = progressOnly_ ? fastInstructions_.load(std::memory_order_relaxed) : instructions_;
    snapshot.blocks = progressOnly_ ? fastBlocks_.load(std::memory_order_relaxed) : blocks_;
    snapshot.uniqueInstructions = uniqueInstructions_.size();
    snapshot.uniqueBlocks = uniqueBlocks_.size();
    snapshot.hleCalls = hleCalls_;
    snapshot.threadsCreated = threadsCreated_;
    snapshot.threadsExited = threadsExited_;
    snapshot.threadsLive = threadsCreated_ > threadsExited_ ? threadsCreated_ - threadsExited_ : 0;
    snapshot.longHleCalls = longHleCalls_;
    snapshot.synchronizationCalls = synchronizationCalls_;
    snapshot.unresolvedRequiredHits = unresolvedRequiredHits_;
    snapshot.watchEvents = watchEvents_;
    snapshot.instructionRate = snapshot.hostSeconds > 0.0
        ? static_cast<double>(snapshot.instructions) / snapshot.hostSeconds : 0.0;
    const uint64_t progressRip = progressOnly_ ? fastLastRip_.load(std::memory_order_relaxed) : lastBlockRip_;
    snapshot.lastRip = Hex(progressRip);
    snapshot.lastLocation = Describe(progressRip);
    if (lastBlock_.time_since_epoch().count() != 0) {
        snapshot.msSinceLastBlock = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - lastBlock_).count());
    }
    snapshot.stalled = snapshot.blocks > 0 &&
        snapshot.msSinceLastBlock > static_cast<uint64_t>(
            (std::max)(int64_t{2000}, progressInterval_.count() * 2));
    for (const auto& [address, count] : blockCounts_) {
        snapshot.hotBlocks.push_back({address, count});
    }
    std::sort(snapshot.hotBlocks.begin(), snapshot.hotBlocks.end(),
        [](const auto& a, const auto& b) { return a.second > b.second; });
    if (snapshot.hotBlocks.size() > 8) snapshot.hotBlocks.resize(8);
    for (const auto& [name, count] : hleCounts_) snapshot.hotHle.push_back({name, count});
    std::sort(snapshot.hotHle.begin(), snapshot.hotHle.end(),
        [](const auto& a, const auto& b) { return a.second > b.second; });
    if (snapshot.hotHle.size() > 10) snapshot.hotHle.resize(10);
    if (!progressOnly_ && recentCurrentBucket_ != ~uint64_t{0}) {
        std::unordered_map<uint64_t, uint64_t> windowCounts;
        size_t entries = 0;
        for (const auto& bucket : recentBlockBuckets_) entries += bucket.size();
        windowCounts.reserve(entries);
        for (const auto& bucket : recentBlockBuckets_) {
            for (const auto& [address, count] : bucket) windowCounts[address] += count;
        }
        for (const auto& [address, count] : windowCounts) {
            if (count > snapshot.hottestLast10mCount) {
                snapshot.hottestLast10mCount = count;
                snapshot.hottestLast10mRip = Hex(address);
                snapshot.hottestLast10mLocation = Describe(address);
            }
        }
    }
    if (!snapshot.hotBlocks.empty() && blocks_ >= 100) {
        const auto& top = snapshot.hotBlocks.front();
        if (top.second * 100 >= snapshot.blocks * 80) {
            std::ostringstream out;
            out << "block " << Hex(top.first) << " (" << Describe(top.first) << ") count="
                << top.second << " share=" << (top.second * 100 / blocks_) << "%";
            if (hleCalls_ == 0) out << " no-hle";
            snapshot.loopCandidate = out.str();
        }
    }
    return snapshot;
}

void ExecutionRecorder::EmitProgress(const ProgressEnvironment& environment, bool final) {
    const auto snapshot = Snapshot();
    std::vector<DiagnosticField> fields = {
        {"host_seconds", std::to_string(snapshot.hostSeconds)},
        {"instructions", std::to_string(snapshot.instructions)},
        {"blocks", std::to_string(snapshot.blocks)},
        {"unique_instructions", std::to_string(snapshot.uniqueInstructions)},
        {"unique_blocks", std::to_string(snapshot.uniqueBlocks)},
        {"instruction_rate", std::to_string(snapshot.instructionRate)},
        {"hle_calls", std::to_string(snapshot.hleCalls)},
        {"threads_created", std::to_string(snapshot.threadsCreated)},
        {"threads_exited", std::to_string(snapshot.threadsExited)},
        {"threads_live", std::to_string(snapshot.threadsLive)},
        {"long_hle_calls", std::to_string(snapshot.longHleCalls)},
        {"synchronization_calls", std::to_string(snapshot.synchronizationCalls)},
        {"unresolved_required_hits", std::to_string(snapshot.unresolvedRequiredHits)},
        {"watch_events", std::to_string(snapshot.watchEvents)},
        {"ms_since_last_block", std::to_string(snapshot.msSinceLastBlock)},
        {"stalled", snapshot.stalled ? "true" : "false"},
        {"last_rip", snapshot.lastRip},
        {"last_location", snapshot.lastLocation},
        {"loop_candidate", snapshot.loopCandidate},
        {"gpu_submissions", std::to_string(environment.gpuSubmissions)},
        {"frames", std::to_string(environment.frames)},
        {"gpu_first_error", environment.gpuFirstError},
        {"last_thread", lastThreadState_},
        {"file_opens", std::to_string(environment.fileOpens)},
        {"file_reads", std::to_string(environment.fileReads)},
        {"file_bytes_read", std::to_string(environment.fileBytesRead)},
        {"last_open_path", environment.lastOpenPath},
        {"last_read_path", environment.lastReadPath},
        {"hottest_last10m_rip", snapshot.hottestLast10mRip},
        {"hottest_last10m_location", snapshot.hottestLast10mLocation},
        {"hottest_last10m_count", std::to_string(snapshot.hottestLast10mCount)},
    };
    for (size_t index = 0; index < snapshot.hotBlocks.size() && index < 4; ++index) {
        fields.push_back({"hot_block_" + std::to_string(index),
            Hex(snapshot.hotBlocks[index].first) + " count=" +
            std::to_string(snapshot.hotBlocks[index].second) + " " +
            Describe(snapshot.hotBlocks[index].first)});
    }
    for (size_t index = 0; index < snapshot.hotHle.size() && index < 10; ++index) {
        fields.push_back({"hot_hle_" + std::to_string(index),
            snapshot.hotHle[index].first + " count=" +
            std::to_string(snapshot.hotHle[index].second)});
    }
    EmitEvent("execution", final ? "summary" : "progress",
        final ? "execution progress summary" : "execution progress", std::move(fields));
}

} // namespace Layra::Core::Diagnostics
