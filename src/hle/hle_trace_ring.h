// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "cpu_context.h"
#include "../logging/log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Layra::HLE {

struct HleTraceEntry {
    uint64_t sequence = 0;
    uint64_t threadId = 0;
    std::string nid;
    std::string name;
    std::string libraryName;
    std::array<uint64_t, 6> args{};
    uint64_t returnValue = 0;
    bool unresolved = false;
};

struct GuestThreadHeartbeatStatus {
    uint64_t threadId = 0;
    std::string name;
    std::string state;
    uint64_t rip = 0;
    std::string reason;
};

inline std::string TraceHex(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}

inline std::array<uint64_t, 6> HleTraceArgs(const CpuContext& context) {
    return {
        context.GetReg(CpuRegister::Rdi),
        context.GetReg(CpuRegister::Rsi),
        context.GetReg(CpuRegister::Rdx),
        context.GetReg(CpuRegister::Rcx),
        context.GetReg(CpuRegister::R8),
        context.GetReg(CpuRegister::R9),
    };
}

inline uint64_t HleTraceThreadId(const CpuContext& context) {
    return context.diagnosticThreadId != 0 ? context.diagnosticThreadId : context.guestThreadId;
}

/// In-memory ring of the last dispatched HLE calls plus live guest-thread state
/// for the runtime heartbeat. Nothing is logged on Record*, so normal runs do
/// not emit one line per call. Dumps are emitted only on faults and close.
class HleTraceRing {
    struct LiveThread {
        uint64_t threadId = 0;
        std::string name;
        std::string state = "running";
        std::atomic<uint64_t> rip{0};
    };

public:
    static constexpr size_t kCapacity = 256;
    static constexpr size_t kDumpCount = 50;

    static HleTraceRing& Instance() {
        static HleTraceRing ring;
        return ring;
    }

    /// Live per-thread scope owned by one dispatch call. SetRip is a relaxed
    /// atomic store through a thread-local pointer and takes no lock.
    class ThreadScope {
    public:
        ThreadScope(uint64_t threadId, std::string name, uint64_t entryRip = 0) {
            live_ = std::make_shared<LiveThread>();
            live_->threadId = threadId;
            live_->name = std::move(name);
            live_->rip.store(entryRip, std::memory_order_relaxed);
            HleTraceRing::Instance().RegisterLiveThread(live_);
            previous_ = t_currentThread_;
            t_currentThread_ = live_.get();
        }

        ~ThreadScope() {
            if (t_currentThread_ == live_.get()) t_currentThread_ = previous_;
            HleTraceRing::Instance().UnregisterLiveThread(live_);
        }

        ThreadScope(const ThreadScope&) = delete;
        ThreadScope& operator=(const ThreadScope&) = delete;

        void SetRip(uint64_t rip) {
            live_->rip.store(rip, std::memory_order_relaxed);
        }

        void SetState(const std::string& state) {
            HleTraceRing::Instance().SetLiveThreadState(live_.get(), state);
        }

    private:
        std::shared_ptr<LiveThread> live_;
        LiveThread* previous_ = nullptr;
    };

    static void SetCurrentThreadRip(uint64_t rip) {
        if (t_currentThread_ != nullptr) {
            t_currentThread_->rip.store(rip, std::memory_order_relaxed);
        }
    }

    static void SetCurrentThreadState(const std::string& state) {
        LiveThread* live = t_currentThread_;
        if (live == nullptr) return;
        HleTraceRing::Instance().SetLiveThreadState(live, state);
    }

    void Reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.clear();
        nextSequence_ = 1;
        totalInstructions_.store(0, std::memory_order_relaxed);
        hleCallCount_.store(0, std::memory_order_relaxed);
        lastHleName_.clear();
        unresolvedDumped_.clear();
        liveThreads_.clear();
        unresolvedSummary_.clear();
        errorReturnSummary_.clear();
        knownNames_.clear();
    }

    void RecordResolved(uint64_t threadId, const std::string& libraryName,
                        const std::string& name, const std::string& nid,
                        const std::array<uint64_t, 6>& args, uint64_t returnValue) {
        std::lock_guard<std::mutex> lock(mutex_);
        AppendLocked(threadId, nid, name, libraryName, args, returnValue, false);
        hleCallCount_.fetch_add(1, std::memory_order_relaxed);
        lastHleName_ = name.empty() ? "-" : name;
        if (!nid.empty() && !name.empty()) knownNames_[nid] = name;
        if (IsErrorReturn(returnValue)) {
            ErrorReturnSummary& summary = errorReturnSummary_[{nid, name}];
            if (summary.name.empty()) summary.name = name;
            if (summary.libraryName.empty()) summary.libraryName = libraryName;
            ++summary.count;
            ++summary.returns[returnValue];
        }
    }

    void RecordUnresolved(uint64_t threadId, const std::string& nid,
                          const std::array<uint64_t, 6>& args, uint64_t returnValue,
                          const std::string& knownName = {}) {
        std::lock_guard<std::mutex> lock(mutex_);
        AppendLocked(threadId, nid, knownName.empty() ? "<unresolved>" : knownName,
            "<unknown-library>", args, returnValue, true);
        hleCallCount_.fetch_add(1, std::memory_order_relaxed);
        lastHleName_ = "<unresolved:" + nid + ">";
        UnresolvedSummary& summary = unresolvedSummary_[nid];
        ++summary.count;
        if (!knownName.empty()) summary.name = knownName;
    }

    void AddInstructions(uint64_t count) {
        totalInstructions_.fetch_add(count, std::memory_order_relaxed);
    }

    uint64_t TotalInstructions() const {
        return totalInstructions_.load(std::memory_order_relaxed);
    }

    uint64_t HleCallCount() const {
        return hleCallCount_.load(std::memory_order_relaxed);
    }

    std::string LastHleName() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return lastHleName_;
    }

    bool MarkUnresolvedDumpOnce(const std::string& nid) {
        std::lock_guard<std::mutex> lock(mutex_);
        return unresolvedDumped_.insert(nid).second;
    }

    std::vector<HleTraceEntry> LastEntries(size_t maxCount) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t count = (std::min)(maxCount, entries_.size());
        return std::vector<HleTraceEntry>(
            entries_.end() - static_cast<std::ptrdiff_t>(count), entries_.end());
    }

    std::vector<GuestThreadHeartbeatStatus> SnapshotLiveThreads() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<GuestThreadHeartbeatStatus> result;
        result.reserve(liveThreads_.size());
        for (const auto& [threadId, live] : liveThreads_) {
            if (!live) continue;
            GuestThreadHeartbeatStatus status;
            status.threadId = threadId;
            status.name = live->name;
            status.state = live->state;
            status.rip = live->rip.load(std::memory_order_relaxed);
            result.push_back(std::move(status));
        }
        return result;
    }

    void DumpLast(const std::string& reason, size_t maxCount = kDumpCount) {
        struct UnresolvedLine {
            std::string nid;
            std::string name;
            uint64_t count = 0;
        };
        struct ErrorLine {
            std::string nid;
            std::string name;
            std::string libraryName;
            uint64_t count = 0;
            std::vector<std::pair<uint64_t, uint64_t>> returns;
        };
        std::vector<HleTraceEntry> entries;
        std::vector<UnresolvedLine> unresolved;
        std::vector<ErrorLine> errorReturns;
        uint64_t unresolvedHits = 0;
        uint64_t errorHits = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const size_t count = (std::min)(maxCount, entries_.size());
            entries.assign(entries_.end() - static_cast<std::ptrdiff_t>(count), entries_.end());
            for (const auto& [nid, summary] : unresolvedSummary_) {
                std::string name = summary.name;
                if (name.empty()) {
                    const auto known = knownNames_.find(nid);
                    if (known != knownNames_.end()) name = known->second;
                }
                unresolved.push_back({nid, name, summary.count});
                unresolvedHits += summary.count;
            }
            for (const auto& [key, summary] : errorReturnSummary_) {
                ErrorLine line;
                line.nid = key.first;
                line.name = summary.name.empty() ? key.second : summary.name;
                line.libraryName = summary.libraryName;
                line.count = summary.count;
                line.returns.assign(summary.returns.begin(), summary.returns.end());
                errorHits += summary.count;
                errorReturns.push_back(std::move(line));
            }
        }
        std::sort(unresolved.begin(), unresolved.end(),
            [](const UnresolvedLine& left, const UnresolvedLine& right) {
                if (left.count != right.count) return left.count > right.count;
                return left.nid < right.nid;
            });
        std::sort(errorReturns.begin(), errorReturns.end(),
            [](const ErrorLine& left, const ErrorLine& right) {
                if (left.count != right.count) return left.count > right.count;
                if (left.nid != right.nid) return left.nid < right.nid;
                return left.name < right.name;
            });
        LOG_INFO("HLE_TRACE", "HLE trace dump (" + reason + ") entries=" +
            std::to_string(entries.size()));
        for (const auto& entry : entries) {
            LOG_INFO("HLE_TRACE", FormatEntry(entry));
        }
        LOG_INFO("HLE_TRACE", "HLE trace summary: unresolved hits=" +
            std::to_string(unresolvedHits) + " unique_nids=" +
            std::to_string(unresolved.size()));
        for (const auto& line : unresolved) {
            LOG_INFO("HLE_TRACE", "HLE trace summary: unresolved nid=" + line.nid +
                " name=" + (line.name.empty() ? "<unknown>" : line.name) +
                " count=" + std::to_string(line.count));
        }
        LOG_INFO("HLE_TRACE", "HLE trace summary: HLE error returns=" +
            std::to_string(errorHits) + " unique_exports=" +
            std::to_string(errorReturns.size()));
        for (const auto& line : errorReturns) {
            std::ostringstream returns;
            for (size_t index = 0; index < line.returns.size(); ++index) {
                if (index != 0) returns << ',';
                returns << TraceHex(line.returns[index].first) << ':' << line.returns[index].second;
            }
            LOG_INFO("HLE_TRACE", "HLE trace summary: HLE error name=" +
                (line.name.empty() ? "-" : line.name) + " nid=" + line.nid +
                " lib=" + (line.libraryName.empty() ? "-" : line.libraryName) +
                " count=" + std::to_string(line.count) + " returns=" + returns.str());
        }
    }

    static std::string FormatEntry(const HleTraceEntry& entry) {
        std::ostringstream out;
        out << "#" << entry.sequence << " thread=" << entry.threadId
            << (entry.unresolved ? " UNRESOLVED" : " RESOLVED")
            << " nid=" << entry.nid
            << " name=" << (entry.name.empty() ? "-" : entry.name)
            << " lib=" << (entry.libraryName.empty() ? "-" : entry.libraryName)
            << " rdi=" << TraceHex(entry.args[0])
            << " rsi=" << TraceHex(entry.args[1])
            << " rdx=" << TraceHex(entry.args[2])
            << " rcx=" << TraceHex(entry.args[3])
            << " r8=" << TraceHex(entry.args[4])
            << " r9=" << TraceHex(entry.args[5])
            << " ret=" << TraceHex(entry.returnValue);
        return out.str();
    }

private:
    struct UnresolvedSummary {
        uint64_t count = 0;
        std::string name;
    };

    struct ErrorReturnSummary {
        std::string name;
        std::string libraryName;
        uint64_t count = 0;
        std::map<uint64_t, uint64_t> returns;
    };

    /// SCE/ORBIS errors are negative int32 values sign-extended into RAX, or
    /// zero-extended 32-bit codes with bit 31 set.
    static bool IsErrorReturn(uint64_t value) {
        if (static_cast<int64_t>(value) < 0) return true;
        return (value >> 32) == 0 && (value & 0x80000000ULL) != 0;
    }

    void AppendLocked(uint64_t threadId, const std::string& nid,
                      const std::string& name, const std::string& libraryName,
                      const std::array<uint64_t, 6>& args, uint64_t returnValue,
                      bool unresolved) {
        HleTraceEntry entry;
        entry.sequence = nextSequence_++;
        entry.threadId = threadId;
        entry.nid = nid;
        entry.name = name;
        entry.libraryName = libraryName;
        entry.args = args;
        entry.returnValue = returnValue;
        entry.unresolved = unresolved;
        entries_.push_back(std::move(entry));
        while (entries_.size() > kCapacity) entries_.pop_front();
    }

    void RegisterLiveThread(const std::shared_ptr<LiveThread>& live) {
        std::lock_guard<std::mutex> lock(mutex_);
        liveThreads_[live->threadId] = live;
    }

    void UnregisterLiveThread(const std::shared_ptr<LiveThread>& live) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = liveThreads_.find(live->threadId);
        if (it != liveThreads_.end() && it->second.get() == live.get()) {
            liveThreads_.erase(it);
        }
    }

    void SetLiveThreadState(LiveThread* live, const std::string& state) {
        std::lock_guard<std::mutex> lock(mutex_);
        live->state = state;
    }

    static inline thread_local LiveThread* t_currentThread_ = nullptr;

    mutable std::mutex mutex_;
    std::deque<HleTraceEntry> entries_;
    uint64_t nextSequence_ = 1;
    std::unordered_set<std::string> unresolvedDumped_;
    std::map<std::string, UnresolvedSummary> unresolvedSummary_;
    std::map<std::pair<std::string, std::string>, ErrorReturnSummary> errorReturnSummary_;
    std::unordered_map<std::string, std::string> knownNames_;
    std::unordered_map<uint64_t, std::shared_ptr<LiveThread>> liveThreads_;
    std::atomic<uint64_t> totalInstructions_{0};
    std::atomic<uint64_t> hleCallCount_{0};
    std::string lastHleName_;
};

inline std::string FormatHeartbeatLine(
    uint64_t totalInstructions, uint64_t hleCalls,
    const std::string& lastHleName,
    const std::vector<GuestThreadHeartbeatStatus>& threads,
    bool frozen = false, uint64_t failedThreads = 0) {
    std::vector<GuestThreadHeartbeatStatus> sorted = threads;
    std::sort(sorted.begin(), sorted.end(),
        [](const GuestThreadHeartbeatStatus& left, const GuestThreadHeartbeatStatus& right) {
            return left.threadId < right.threadId;
        });
    std::ostringstream out;
    out << "instructions=" << totalInstructions
        << " hle_calls=" << hleCalls
        << " last_hle=" << (lastHleName.empty() ? "<none>" : lastHleName);
    if (frozen) out << " frozen=1";
    if (failedThreads != 0) out << " failed_threads=" << failedThreads;
    const size_t shown = (std::min)(sorted.size(), size_t{16});
    out << " threads=" << sorted.size() << " [";
    for (size_t index = 0; index < shown; ++index) {
        if (index != 0) out << "; ";
        std::string name = sorted[index].name.empty() ? "-" : sorted[index].name;
        for (char& character : name) {
            if (character == ' ' || character == ';' || character == ']') character = '_';
        }
        out << "#" << sorted[index].threadId
            << " name=" << name
            << " state=" << (sorted[index].state.empty() ? "unknown" : sorted[index].state)
            << " rip=" << TraceHex(sorted[index].rip);
        if (!sorted[index].reason.empty()) {
            std::string reason = sorted[index].reason;
            for (char& character : reason) {
                if (character == ' ' || character == '\t' || character == '\n' ||
                    character == '\r' || character == ';' || character == ']')
                    character = '_';
            }
            if (reason.size() > 180) {
                reason.resize(180);
                reason += "...";
            }
            out << " reason=" << reason;
        }
    }
    if (sorted.size() > shown) {
        out << "; +" << (sorted.size() - shown) << " more";
    }
    out << "]";
    return out.str();
}

} // namespace Layra::HLE
