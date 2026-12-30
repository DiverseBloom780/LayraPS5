// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "kernel_exports.h"
#include "../../hle/guest_thread_execution.h"
#include "../../hle/hle_data_symbols.h"
#include "../../hle/guest_exception_handlers.h"
#include "../../hle/hle_diagnostics.h"
#include "../../core/loader/module_registry.h"
#include "../../logging/log.h"
#include <algorithm>
#include <filesystem>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <x86intrin.h>
#endif

namespace Layra::Libs::Kernel {

static std::mutex coredumpGate;
static uint64_t coredumpHandler = 0;
static uint64_t coredumpHandlerContext = 0;
static std::mutex g_dynamicSymbolMutex;
static KernelExports::DynamicSymbolResolver g_dynamicSymbolResolver;
static std::mutex g_processStateMutex;
static KernelExports::ProcessState g_processState;
static std::unordered_map<uint64_t, int32_t> g_threadPriorities;
static std::unordered_map<uint64_t, uint64_t> g_threadAffinities;

namespace {
constexpr uint64_t kThreadExitRip = 0x7FFDC0000000ULL;
constexpr uint32_t kEventWaitAnd = 0x01;
constexpr uint32_t kEventWaitOr = 0x02;
constexpr uint32_t kEventClearAll = 0x10;
constexpr uint32_t kEventClearPattern = 0x20;

/// Bounded condition wait so a runtime shutdown can unblock every guest wait.
/// Returns false when the guest's cancellation token was raised first.
template <typename Predicate>
bool WaitCancellable(HLE::CpuContext& ctx, std::condition_variable& condition,
                     std::unique_lock<std::mutex>& lock, Predicate predicate) {
    while (!predicate()) {
        if (ctx.IsCancellationRequested()) return false;
        condition.wait_for(lock, std::chrono::milliseconds(2));
    }
    return true;
}

struct HostMutex {
    std::recursive_mutex host;
    std::atomic<uint64_t> owner{0};
    std::atomic<uint32_t> recursion{0};
    int32_t type = 0;
};

struct HostCond {
    std::mutex gate;
    std::condition_variable condition;
    uint64_t sequence = 0;
};

struct HostSema {
    std::mutex gate;
    std::condition_variable condition;
    int64_t count = 0;
    int32_t maximum = 1;
};

struct HostEventFlag {
    std::mutex gate;
    std::condition_variable condition;
    uint64_t bits = 0;
};

constexpr int16_t kEqueueFilterUser = -11;
constexpr int16_t kEqueueFilterHrTimer = -15;
constexpr uint16_t kEqueueFlagOneShot = 0x10;
constexpr uint16_t kEqueueFlagClear = 0x20;

struct EqueueEvent {
    uint64_t ident = 0;
    int16_t filter = 0;
    uint16_t flags = 0;
    uint32_t fflags = 0;
    uint64_t data = 0;
    uint64_t userData = 0;
};

struct EqueueRegistration {
    uint64_t userData = 0;
    uint16_t flags = 0;
};

struct HrTimerRecord {
    uint64_t userData = 0;
    std::chrono::steady_clock::time_point deadline{};
};

struct HostEqueue {
    std::mutex gate;
    std::condition_variable condition;
    std::deque<EqueueEvent> pending;
    std::map<std::pair<uint64_t, int16_t>, EqueueRegistration> registrations;
    std::map<std::pair<uint64_t, int32_t>, HrTimerRecord> timers;
    bool deleted = false;
};

struct HostRwlock {
    std::mutex gate;
    std::condition_variable condition;
    bool hasWriter = false;
    uint64_t writerThread = 0;
    std::unordered_map<uint64_t, uint32_t> readers;
    uint32_t readerCount = 0;
    uint32_t waitingWriters = 0;
    int32_t attrType = 1;
    std::string name;
};

std::mutex g_syncMutex;
std::mutex g_mutexLazyInitGate;
std::mutex g_condLazyInitGate;
std::mutex g_rwlockLazyInitGate;
std::unordered_map<uint64_t, std::shared_ptr<HostMutex>> g_mutexes;
std::unordered_map<uint64_t, std::shared_ptr<HostCond>> g_conditions;
std::unordered_map<uint64_t, std::shared_ptr<HostRwlock>> g_rwlocks;
std::unordered_map<uint64_t, int32_t> g_rwlockAttrs;
std::unordered_map<uint64_t, std::shared_ptr<HostSema>> g_semaphores;
std::unordered_map<uint64_t, std::shared_ptr<HostEventFlag>> g_eventFlags;
std::unordered_map<uint64_t, std::shared_ptr<HostEqueue>> g_equeues;
std::atomic<uint64_t> g_nextSyncHandle{1};
// POSIX sem_t values are keyed by their guest address. They are separate from
// kernel semaphore handles because POSIX sem_* returns 0/-1 plus errno.
std::unordered_map<uint64_t, std::shared_ptr<HostSema>> g_posixSemaphores;
// Guest pointers to the 8-byte condattr struct {int c_pshared; u32 c_clockid}
// allocated from the sync-object arena (shadPS4 pointer layout).
std::unordered_set<uint64_t> g_condAttrs;
// PthreadOnce control-block states from shadPS4 and KytyPS5 (16-byte block:
// state u32 at +0, mutex pointer at +8).
constexpr uint32_t kPthreadOnceNeverDone = 0;
constexpr uint32_t kPthreadOnceDone = 1;
constexpr uint32_t kPthreadOnceInProgress = 2;
constexpr uint32_t kPthreadOnceWait = 3;
// scePthreadOnce control gates keyed by guest control-block address.
struct HostOnceGate {
    std::mutex gate;
    std::condition_variable condition;
    uint32_t state = kPthreadOnceNeverDone;
};
std::mutex g_onceGatesMutex;
std::unordered_map<uint64_t, std::shared_ptr<HostOnceGate>> g_onceGates;

constexpr int kPosixEintr = 4;
constexpr int kPosixEinval = 22;
constexpr size_t kPosixErrnoOffset = 0x40;
// Remaining POSIX errno values the PS5 libc uses for pthread return codes.
// Do not use <cerrno> here: MSVC defines different numbers for these names.
constexpr int kPosixEfault = 14;
constexpr int kPosixEagain = 35;
constexpr int kPosixEtimedout = 60;

// POSIX thread-specific data (pthread_key_create and pthread_*specific).
// A key is a 0-based slot number written to guest memory as a 32-bit int
// (shadPS4, KytyPS5 and SharpEmu all hand out 0 as the first key).
// Each created key carries a sequence number, so values stored under a
// deleted key generation are ignored. Destructor callbacks are recorded but
// not run yet: worker teardown has no guest-code re-entry hook.
constexpr uint32_t kMaxPthreadKeys = 512;
struct PthreadKeySlot {
    uint64_t sequence = 0;  // 0 means the slot is free.
    uint64_t destructor = 0;
};
struct PthreadSpecificValue {
    uint64_t sequence = 0;
    uint64_t value = 0;
};
std::mutex g_pthreadKeyMutex;
std::array<PthreadKeySlot, kMaxPthreadKeys> g_pthreadKeys{};
uint64_t g_pthreadKeySequence = 0;
std::unordered_map<uint64_t, std::unordered_map<uint32_t, PthreadSpecificValue>> g_pthreadSpecific;

constexpr uint64_t kSyncObjectSize = 0x40;
constexpr uint64_t kSyncObjectAlignment = 0x40;
constexpr uint64_t kSyncObjectArenaBase = 0x00006FFE00000000ULL;
constexpr uint64_t kSyncObjectArenaLimit = 64ULL * 1024ULL * 1024ULL;
constexpr uint64_t kSyncObjectArenaChunk = 0x10000ULL;
Core::Memory::IVirtualMemory* g_syncObjectArenaMemory = nullptr;
uint64_t g_syncObjectArenaNextOffset = 0;
uint64_t g_syncObjectArenaMappedBytes = 0;

uint64_t AllocateSyncHandle() {
    uint64_t handle = g_nextSyncHandle.fetch_add(1, std::memory_order_relaxed);
    if (handle == 0) handle = g_nextSyncHandle.fetch_add(1, std::memory_order_relaxed);
    return handle;
}

/// Clears every kernel synchronization table. Caller holds g_syncMutex.
void ClearSyncObjectTablesLocked() {
    for (auto& [handle, equeue] : g_equeues) {
        (void)handle;
        if (!equeue) continue;
        std::lock_guard<std::mutex> lock(equeue->gate);
        equeue->deleted = true;
        equeue->condition.notify_all();
    }
    g_equeues.clear();
    g_mutexes.clear();
    g_conditions.clear();
    g_rwlocks.clear();
    g_rwlockAttrs.clear();
    g_condAttrs.clear();
    g_semaphores.clear();
    g_eventFlags.clear();
    g_posixSemaphores.clear();
}

bool AllocateSyncObject(HLE::CpuContext& ctx, uint64_t& objectAddress) {
    uint64_t offset = 0;
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        Core::Memory::IVirtualMemory& memory = ctx.Memory();
        bool resetArena = g_syncObjectArenaMemory != &memory;
        if (!resetArena && g_syncObjectArenaMappedBytes > 0) {
            // A freed memory object can be replaced at the same host address;
            // verify the arena mapping still exists before reusing its offsets.
            uint64_t probe = 0;
            if (!ctx.TryReadUInt64(kSyncObjectArenaBase, probe)) resetArena = true;
        }
        if (resetArena) {
            g_syncObjectArenaMemory = &memory;
            g_syncObjectArenaNextOffset = 0;
            g_syncObjectArenaMappedBytes = 0;
            ClearSyncObjectTablesLocked();
        }
        offset = (g_syncObjectArenaNextOffset + kSyncObjectAlignment - 1) &
            ~(kSyncObjectAlignment - 1);
        if (offset > kSyncObjectArenaLimit || kSyncObjectSize > kSyncObjectArenaLimit - offset)
            return false;
        const uint64_t required = offset + kSyncObjectSize;
        const uint64_t targetMapped =
            (required + kSyncObjectArenaChunk - 1) & ~(kSyncObjectArenaChunk - 1);
        if (targetMapped > kSyncObjectArenaLimit) return false;
        if (targetMapped > g_syncObjectArenaMappedBytes) {
            try {
                memory.Map(kSyncObjectArenaBase + g_syncObjectArenaMappedBytes,
                    targetMapped - g_syncObjectArenaMappedBytes, 0, nullptr, 0,
                    Core::Loader::ProgramHeaderFlags::Read |
                        Core::Loader::ProgramHeaderFlags::Write);
            } catch (const std::exception&) {
                return false;
            }
            g_syncObjectArenaMappedBytes = targetMapped;
        }
        g_syncObjectArenaNextOffset = required;
        objectAddress = kSyncObjectArenaBase + offset;
    }
    for (uint64_t cursor = 0; cursor < kSyncObjectSize; cursor += sizeof(uint64_t)) {
        if (!ctx.TryWriteUInt64(objectAddress + cursor, 0)) return false;
    }
    return true;
}

uint64_t CurrentGuestThread() {
    const uint64_t handle = HLE::GuestThreadExecution::CurrentGuestThreadHandle();
    return handle;
}

int ReturnError(HLE::CpuContext& ctx, HLE::OrbisGen2Result result) {
    ctx.SetReturn(result);
    return static_cast<int>(result);
}

int ReturnOk(HLE::CpuContext& ctx) {
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return 0;
}

void SetPosixErrno(HLE::CpuContext& ctx, int error) {
    if (ctx.fsBase == 0 ||
        ctx.fsBase > std::numeric_limits<uint64_t>::max() - kPosixErrnoOffset) {
        return;
    }
    const int32_t value = error;
    (void)ctx.Memory().TryWrite(ctx.fsBase + kPosixErrnoOffset,
        reinterpret_cast<const uint8_t*>(&value), sizeof(value));
}

/// POSIX sem_* exports return 0 on success and -1 with errno on failure.
int PosixFailure(HLE::CpuContext& ctx, int error) {
    SetPosixErrno(ctx, error);
    ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(-1));
    return -1;
}

/// Measure the host TSC frequency once so RDTSC and
/// sceKernelGetTscFrequency describe the same clock.
uint64_t HostTscFrequency() {
    static const uint64_t frequency = [] {
        const auto start = std::chrono::steady_clock::now();
        const uint64_t startTicks = __rdtsc();
        uint64_t elapsedNanoseconds = 0;
        uint64_t elapsedTicks = 0;
        do {
            const auto now = std::chrono::steady_clock::now();
            elapsedNanoseconds = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count());
            elapsedTicks = static_cast<uint64_t>(__rdtsc()) - startTicks;
        } while (elapsedNanoseconds < 5000000ull);
        if (elapsedNanoseconds == 0) return uint64_t{0};
        return (elapsedTicks * 1000000000ull) / elapsedNanoseconds;
    }();
    return frequency;
}

bool ReadHandle(HLE::CpuContext& ctx, uint64_t address, uint64_t& handle) {
    if (address == 0 || !ctx.TryReadUInt64(address, handle)) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::InvalidGuestPointer,
            "guest synchronization handle read failed at 0x" +
            [&] { std::ostringstream out; out << std::hex << address; return out.str(); }());
        return false;
    }
    return true;
}

std::shared_ptr<HostMutex> FindMutex(uint64_t handle) {
    std::lock_guard<std::mutex> lock(g_syncMutex);
    auto found = g_mutexes.find(handle);
    return found == g_mutexes.end() ? nullptr : found->second;
}

std::shared_ptr<HostCond> FindCond(uint64_t handle) {
    std::lock_guard<std::mutex> lock(g_syncMutex);
    auto found = g_conditions.find(handle);
    return found == g_conditions.end() ? nullptr : found->second;
}

bool ResolveCondObject(HLE::CpuContext& ctx, uint64_t storageAddress,
                       uint64_t& objectAddress) {
    if (!ReadHandle(ctx, storageAddress, objectAddress)) return false;
    if (objectAddress != 0) return true;
    // Zero-initialized static condition storage (PTHREAD_COND_INITIALIZER)
    // does not go through scePthreadCondInit. Create its host object on first
    // use, matching the mutex createIfZero resolution path.
    std::lock_guard<std::mutex> gate(g_condLazyInitGate);
    if (!ReadHandle(ctx, storageAddress, objectAddress)) return false;
    if (objectAddress != 0) return true;
    uint64_t createdAddress = 0;
    if (!AllocateSyncObject(ctx, createdAddress)) return false;
    auto created = std::make_shared<HostCond>();
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_conditions[createdAddress] = created;
    }
    if (!ctx.TryWriteUInt64(storageAddress, createdAddress)) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_conditions.erase(createdAddress);
        return false;
    }
    objectAddress = createdAddress;
    return true;
}

std::shared_ptr<HostSema> FindSema(uint64_t handle) {
    std::lock_guard<std::mutex> lock(g_syncMutex);
    auto found = g_semaphores.find(handle);
    return found == g_semaphores.end() ? nullptr : found->second;
}

std::shared_ptr<HostEventFlag> FindEventFlag(uint64_t handle) {
    std::lock_guard<std::mutex> lock(g_syncMutex);
    auto found = g_eventFlags.find(handle);
    return found == g_eventFlags.end() ? nullptr : found->second;
}

std::shared_ptr<HostEqueue> FindEqueue(uint64_t handle) {
    std::lock_guard<std::mutex> lock(g_syncMutex);
    auto found = g_equeues.find(handle);
    return found == g_equeues.end() ? nullptr : found->second;
}

std::shared_ptr<HostRwlock> FindRwlock(uint64_t handle) {
    std::lock_guard<std::mutex> lock(g_syncMutex);
    auto found = g_rwlocks.find(handle);
    return found == g_rwlocks.end() ? nullptr : found->second;
}

bool ResolveRwlockObject(HLE::CpuContext& ctx, uint64_t storageAddress, bool createIfZero,
                         uint64_t& objectAddress, std::shared_ptr<HostRwlock>& rwlock,
                         bool& memoryFault) {
    memoryFault = false;
    if (storageAddress == 0) return false;
    if (!ReadHandle(ctx, storageAddress, objectAddress)) {
        memoryFault = true;
        return false;
    }
    if (objectAddress != 0) {
        rwlock = FindRwlock(objectAddress);
        return rwlock != nullptr;
    }
    if (!createIfZero) return false;
    // A zero-initialized static rwlock (PTHREAD_RWLOCK_INITIALIZER) gets a
    // host object on first use, matching SharpEmu's createIfZero path.
    std::lock_guard<std::mutex> gate(g_rwlockLazyInitGate);
    if (!ReadHandle(ctx, storageAddress, objectAddress)) {
        memoryFault = true;
        return false;
    }
    if (objectAddress != 0) {
        rwlock = FindRwlock(objectAddress);
        return rwlock != nullptr;
    }
    uint64_t createdAddress = 0;
    if (!AllocateSyncObject(ctx, createdAddress)) {
        memoryFault = true;
        return false;
    }
    auto created = std::make_shared<HostRwlock>();
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_rwlocks[createdAddress] = created;
    }
    if (!ctx.TryWriteUInt64(storageAddress, createdAddress)) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_rwlocks.erase(createdAddress);
        memoryFault = true;
        return false;
    }
    objectAddress = createdAddress;
    rwlock = created;
    return true;
}

int32_t ReadRwlockAttrType(HLE::CpuContext& ctx, uint64_t attrAddress, bool& memoryFault) {
    memoryFault = false;
    if (attrAddress == 0) return 1;
    uint64_t attrHandle = 0;
    if (!ctx.TryReadUInt64(attrAddress, attrHandle)) {
        memoryFault = true;
        return 1;
    }
    if (attrHandle == 0) return 1;
    std::lock_guard<std::mutex> lock(g_syncMutex);
    auto found = g_rwlockAttrs.find(attrHandle);
    return found == g_rwlockAttrs.end() ? 1 : found->second;
}

int InitRwlockStorage(HLE::CpuContext& ctx, uint64_t nameAddress) {
    const uint64_t storageAddress = ctx[HLE::CpuRegister::Rdi];
    if (storageAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    bool attrFault = false;
    const int32_t attrType = ReadRwlockAttrType(ctx, ctx[HLE::CpuRegister::Rsi], attrFault);
    if (attrFault) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    std::string name;
    if (nameAddress != 0 && !ctx.TryReadNullTerminatedUtf8(nameAddress, 128, name)) {
        name.clear();
    }
    uint64_t previousObject = 0;
    if (ctx.TryReadUInt64(storageAddress, previousObject) && previousObject != 0) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_rwlocks.erase(previousObject);
    }
    uint64_t objectAddress = 0;
    if (!AllocateSyncObject(ctx, objectAddress)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    auto rwlock = std::make_shared<HostRwlock>();
    rwlock->attrType = attrType;
    rwlock->name = name;
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_rwlocks[objectAddress] = rwlock;
    }
    if (!ctx.TryWriteUInt64(storageAddress, objectAddress)) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_rwlocks.erase(objectAddress);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    if (!name.empty()) {
        HLE::HleDiagnostics::WriteInfo(HLE::HleDiagnostic::Synchronization,
            "scePthreadRwlockInitNamed name='" + name + "' handle=" +
            std::to_string(objectAddress));
    }
    return ReturnOk(ctx);
}

// All named sysmodule IDs from shadPS4's sysmodule_table.h plus the three
// Layra baseline IDs that table omits (libSceAcm, libSceShare, libSceNpTrophy2).
// Matching IDs are stub-loaded; unnamed IDs still return NOT_FOUND so real
// gaps surface as unresolved exports instead of load-time failures. Known
// export stubs are registered separately by RegisterSysmoduleExportStubs.
struct SysmoduleIdName {
    uint32_t id;
    const char* name;
};

constexpr SysmoduleIdName kSysmoduleIdNames[] = {
    {0x6, "libSceFiber"}, {0x7, "libSceUlt"}, {0xB, "libSceNgs2"}, {0x17, "libSceXml"},
    {0x19, "libSceNpUtility"}, {0x1A, "libSceVoice"}, {0x1B, "libSceVoiceQos"}, {0x1C, "libSceNpMatching2"},
    {0x1E, "libSceNpScoreRanking"}, {0x21, "libSceRudp"}, {0x2C, "libSceNpTus"}, {0x38, "libSceFace"},
    {0x39, "libSceSmart"}, {0x80, "libSceJson"}, {0x81, "libSceGameLiveStreaming"},
    {0x82, "libSceCompanionUtil"}, {0x83, "libScePlayGo"}, {0x84, "libSceFont"},
    {0x85, "libSceVideoRecording"}, {0x86, "libSceS3DConversion"}, {0x88, "libSceAudiodec"},
    {0x8A, "libSceJpegDec"}, {0x8B, "libSceJpegEnc"}, {0x8C, "libScePngDec"}, {0x8D, "libScePngEnc"},
    {0x8E, "libSceVideodec"}, {0x8F, "libSceMove"}, {0x91, "libScePadTracker"}, {0x92, "libSceDepth"},
    {0x93, "libSceHand"}, {0x95, "libSceIme"}, {0x96, "libSceImeDialog"}, {0x97, "libSceNpParty"},
    {0x98, "libSceFontFt"}, {0x99, "libSceFreeTypeOt"}, {0x9A, "libSceFreeTypeOl"},
    {0x9B, "libSceFreeTypeOptOl"}, {0x9C, "libSceScreenShot"}, {0x9D, "libSceNpAuth"},
    {0x9F, "libSceSulpha"}, {0xA0, "libSceSaveDataDialog"}, {0xA2, "libSceInvitationDialog"},
    {0xA3, "libSceKeyboard"}, {0xA4, "libSceMsgDialog"}, {0xA5, "libSceAvPlayer"},
    {0xA6, "libSceContentExport"}, {0xA7, "libSceAudio3d"}, {0xA8, "libSceNpCommerce"},
    {0xA9, "libSceMouse"}, {0xAA, "libSceCompanionHttpd"}, {0xAB, "libSceWebBrowserDialog"},
    {0xAC, "libSceErrorDialog"}, {0xAD, "libSceNpTrophy"}, {0xAE, "libSceVideoCoreInterface"},
    {0xAF, "libSceVideoCoreServerInterface"}, {0xB0, "libSceNpSnsFacebookDialog"},
    {0xB1, "libSceMoveTracker"}, {0xB2, "libSceNpProfileDialog"}, {0xB3, "libSceNpFriendListDialog"},
    {0xB4, "libSceAppContent"}, {0xB5, "libSceNpSignaling"}, {0xB6, "libSceRemoteplay"},
    {0xB7, "libSceUsbd"}, {0xB8, "libSceGameCustomDataDialog"}, {0xB9, "libSceNpEulaDialog"},
    {0xBA, "libSceRandom"}, {0xBC, "libSceM4aacEnc"}, {0xBD, "libSceAudiodecCpu"},
    {0xBE, "libSceAudiodecCpuDdp"}, {0xC0, "libSceAudiodecCpuM4aac"}, {0xC1, "libSceBemp2sys"},
    {0xC2, "libSceBeisobmf"}, {0xC3, "libScePlayReady"}, {0xC4, "libSceVideoNativeExtEssential"},
    {0xC5, "libSceZlib"}, {0xC6, "libSceDtcpIp"}, {0xC7, "libSceContentSearch"},
    {0xC8, "libSceShareUtility"}, {0xC9, "libSceAudiodecCpuDtsHdLbr"}, {0xCA, "libSceDeci4h"},
    {0xCB, "libSceHeadTracker"}, {0xCC, "libSceGameUpdate"}, {0xCD, "libSceAutoMounterClient"},
    {0xCE, "libSceSystemGesture"}, {0xCF, "libSceVideodec2"}, {0xD0, "libSceVdecwrap"},
    {0xD1, "libSceAt9Enc"}, {0xD2, "libSceConvertKeycode"}, {0xD3, "libSceSharePlay"}, {0xD4, "libSceHmd"},
    {0xD5, "libSceUsbStorage"}, {0xD6, "libSceUsbStorageDialog"}, {0xD7, "libSceDiscMap"},
    {0xD8, "libSceFaceTracker"}, {0xD9, "libSceHandTracker"}, {0xDA, "libSceNpSnsYouTubeDialog"},
    {0xDC, "libSceProfileCacheExternal"}, {0xDD, "libSceMusicPlayerService"},
    {0xDE, "libSceSpSysCallWrapper"}, {0xDF, "libScePs2EmuMenuDialog"},
    {0xE0, "libSceNpSnsDailyMotionDialog"}, {0xE1, "libSceAudiodecCpuHevag"}, {0xE2, "libSceLoginDialog"},
    {0xE3, "libSceLoginService"}, {0xE4, "libSceSigninDialog"}, {0xE5, "libSceVdecsw"},
    {0xE6, "libSceCustomMusicCore"}, {0xE7, "libSceJson2"}, {0xE8, "libSceAudioLatencyEstimation"},
    {0xE9, "libSceWkFontConfig"}, {0xEA, "libSceVorbisDec"}, {0xEB, "libSceHmdSetupDialog"},
    {0xED, "libSceVrTracker"}, {0xEE, "libSceContentDelete"}, {0xEF, "libSceImeBackend"},
    {0xF0, "libSceNetCtlApDialog"}, {0xF1, "libScePlayGoDialog"}, {0xF2, "libSceSocialScreen"},
    {0xF3, "libSceEditMp4"}, {0xF5, "libScePsmKitSystem"}, {0xF6, "libSceTextToSpeech"},
    {0xF7, "libSceNpToolkit"}, {0xF8, "libSceCustomMusicService"}, {0xF9, "libSceClSysCallWrapper"},
    {0xFA, "libSceSystemLogger"}, {0xFB, "libSceBluetoothHid"}, {0xFC, "libSceVideoDecoderArbitration"},
    {0xFD, "libSceVrServiceDialog"}, {0xFE, "libSceJobManager"}, {0xFF, "libSceShareFactoryUtil"},
    {0x100, "libSceSocialScreenDialog"}, {0x101, "libSceNpSnsDialog"}, {0x102, "libSceNpToolkit2"},
    {0x103, "libSceSrcUtl"}, {0x104, "libSceDiscId"}, {0x105, "libSceNpUniversalDataSystem"},
    {0x106, "libSceKeyboard"}, {0x107, "libSceGic"}, {0x108, "libScePlayReady2"},
    {0x109, "libSceHdrScopes"}, {0x10B, "libSceAcm"}, {0x10C, "libSceCesCs"},
    {0x10D, "libScePlayerInvitationDialog"}, {0x10F, "libSceShare"}, {0x110, "libSceNpTrophy2"},
    {0x112, "libSceNpSessionSignaling"}, {0x113, "libSceNpEntitlementAccess"}, {0x115, "libSceNpCppWebApi"},
    {0x116, "libSceHubAppUtil"}, {0x11A, "libSceNpPartner001"}, {0x12F, "libSceFontGs"},
    {0x135, "libSceFontGsm"}, {0x138, "libSceNpPartnerSubscription"},
    {0x139, "libSceNpAuthAuthorizedAppDialog"}, {0x80000001, "libSceAudioOut"},
    {0x80000002, "libSceAudioIn"}, {0x80000003, "libSceAvcap"}, {0x80000004, "libSceSysCore"},
    {0x80000007, "libSceCdlgUtilServer"}, {0x80000009, "libSceNetCtl"}, {0x8000000A, "libSceHttp"},
    {0x8000000B, "libSceSsl2"}, {0x8000000C, "libSceNpCommon"}, {0x8000000D, "libSceNpManager"},
    {0x8000000E, "libSceNpWebApi"}, {0x8000000F, "libSceSaveData"}, {0x80000010, "libSceSystemService"},
    {0x80000011, "libSceUserService"}, {0x80000012, "libSceVisionManager"}, {0x80000013, "libSceAc3Enc"},
    {0x80000014, "libSceAppInstUtil"}, {0x80000015, "libSceVdecCore"}, {0x80000016, "libSceVencCore"},
    {0x80000017, "libSceHidControl"}, {0x80000018, "libSceCommonDialog"}, {0x80000019, "libScePerf"},
    {0x8000001A, "libSceCamera"}, {0x8000001B, "libSceNpSns"}, {0x8000001C, "libSceNet"},
    {0x8000001D, "libSceIpmi"}, {0x8000001E, "libSceMbus"}, {0x8000001F, "libSceRegMgr"},
    {0x80000020, "libSceRtc"}, {0x80000021, "libSceAvSetting"}, {0x80000022, "libSceVideoOut"},
    {0x80000023, "libSceAjm"}, {0x80000024, "libScePad"}, {0x80000025, "libSceDbg"},
    {0x80000026, "libSceSysUtil"}, {0x80000027, "libSceMarlin"}, {0x80000028, "libSceDtsEnc"},
    {0x80000029, "libSceDipsw"}, {0x8000002A, "libSceBgft"}, {0x8000002B, "libSceAudiodecCpuDts"},
    {0x8000002D, "libSceAudiodecCpuDtsHdMa"}, {0x8000002E, "libSceAudiodecCpuLpcm"},
    {0x8000002F, "libSceIduUtil"}, {0x80000030, "libScePsm"}, {0x80000031, "libSceKbEmulate"},
    {0x80000032, "libSceAppChecker"}, {0x80000033, "libSceNpGriefReport"}, {0x80000034, "libSceWeb"},
    {0x80000035, "libSceVdecSavc"}, {0x80000036, "libSceVdecSavc2"}, {0x80000037, "libSceVshctl"},
    {0x80000039, "libSceGpuException"}, {0x8000003A, "libSceAudiodReport"}, {0x8000003B, "libSceSulphaDrv"},
    {0x8000003C, "libSceVdecShevc"}, {0x8000003D, "libSceDbgAssist"}, {0x8000003E, "libSceOttvCapture"},
    {0x8000003F, "libSceBackupRestoreUtil"}, {0x80000041, "libSceTtsCoreEnUs"},
    {0x80000042, "libSceTtsCoreJp"}, {0x80000043, "libSceOpusCeltEnc"}, {0x80000044, "libSceOpusCeltDec"},
    {0x80000045, "libSceLoginMgrServer"}, {0x80000046, "libSceVideoOutSecondary"},
    {0x80000047, "libSceGnmResourceRegistration"}, {0x80000048, "libSceMat"}, {0x80000049, "libSceScm"},
    {0x80000050, "libSceAvPlayerStreaming"}, {0x80000051, "libSceAudiodecCpuAlac"},
    {0x80000052, "libSceGnmDriver"}, {0x80000053, "libSceAudiodecCpuFlac"}, {0x80000055, "libSceS3da"},
    {0x80000056, "libSceDseehx"}, {0x80000057, "libSceDataTransfer"}, {0x80000058, "libSceAbstractStorage"},
    {0x80000059, "libSceImageUtil"}, {0x8000005A, "libSceMetadataReaderWriter"},
    {0x8000005B, "libSceJpegParser"}, {0x8000005C, "libSceGvMp4Parser"}, {0x8000005D, "libScePngParser"},
    {0x8000005E, "libSceGifParser"}, {0x8000005F, "libSceAbstractLocal"},
    {0x80000060, "libSceAbstractFacebook"}, {0x80000061, "libSceAbstractYoutube"},
    {0x80000062, "libSceAbstractTwitter"}, {0x80000063, "libSceAbstractDailymotion"},
    {0x80000064, "libScePrecompiledShaders"}, {0x80000065, "libSceLibreSsl"},
    {0x80000066, "libSceFsInternalForVsh"}, {0x80000067, "libSceDolbyVision"},
    {0x80000068, "libSceOpusSilkEnc"}, {0x80000069, "libSceOpusDec"}, {0x8000006A, "libSceWebKit2"},
    {0x8000006B, "libSceWebKit2Secure"}, {0x8000006C, "libSceJscCompiler"},
    {0x8000006D, "libSceOrbisCompat"}, {0x8000006E, "libSceJitBridge"}, {0x8000006F, "libSceJitBridge"},
    {0x80000070, "libSceJscCompiler"}, {0x80000071, "libSceOrbisCompat"}, {0x80000072, "libSceWeb"},
    {0x80000073, "libSceWebKit2"}, {0x80000074, "libSceWebKit2Secure"}, {0x80000075, "libSceRazorCpu_debug"},
    {0x80000076, "libSceRnpsAppMgr"}, {0x80000077, "libSceAsyncStorageInternal"},
    {0x80000078, "libSceHttpCache"}, {0x80000079, "libSceNKWeb"}, {0x8000007A, "libSceNKWebKit"},
    {0x8000007C, "libSceVnaInternal"}, {0x8000007D, "libSceVnaWebsocket"}, {0x8000008A, "libSceComposite"},
    {0x8000008B, "libSceCompositeExt"}, {0x8000008C, "libSceHttp2"}, {0x8000008D, "libSceNpGameIntent"},
    {0x8000008F, "libSceNpWebApi2"}, {0x80000098, "libScePosixForWebKit"},
    {0x8000009A, "libSceNpRemotePlaySessionSignaling"}, {0x800000AA, "libicu"}, {0x800000AB, "libpng16"},
    {0x800000AC, "libcairo"}, {0x800000B1, "libcurl"}, {0x800000B8, "libSceLibreSsl3"},
    {0x800000C0, "libSceGLSlimClientVSH"}, {0x800000C1, "libSceGLSlimServerVSH"},
};

static_assert(sizeof(kSysmoduleIdNames) / sizeof(kSysmoduleIdNames[0]) == 279,
    "sysmodule reference table entry count changed");

const char* FindSysmoduleName(uint32_t moduleId) {
    size_t low = 0;
    size_t high = sizeof(kSysmoduleIdNames) / sizeof(kSysmoduleIdNames[0]);
    while (low < high) {
        const size_t middle = low + (high - low) / 2;
        if (kSysmoduleIdNames[middle].id < moduleId) low = middle + 1;
        else high = middle;
    }
    const size_t count = sizeof(kSysmoduleIdNames) / sizeof(kSysmoduleIdNames[0]);
    if (low < count && kSysmoduleIdNames[low].id == moduleId)
        return kSysmoduleIdNames[low].name;
    return nullptr;
}

bool IsKnownSysmoduleId(uint64_t moduleId) {
    return FindSysmoduleName(static_cast<uint32_t>(moduleId)) != nullptr;
}

int SysmoduleSuccessStub(HLE::CpuContext& ctx) {
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return 0;
}

struct SysmoduleExportStub {
    const char* nid;
    const char* name;
    const char* library;
};

constexpr SysmoduleExportStub kSysmoduleExportStubs[] = {
    // libScePlayGo (module 0x83)
    {"ts6GlZOKRrE", "scePlayGoInitialize", "libScePlayGo"},
    {"M1Gma1ocrGE", "scePlayGoOpen", "libScePlayGo"},
    {"MPe0EeBGM-E", "scePlayGoTerminate", "libScePlayGo"},
    {"Uco1I0dlDi8", "scePlayGoClose", "libScePlayGo"},
    {"73fF1MFU8hA", "scePlayGoGetChunkId", "libScePlayGo"},
    {"8-e7E989rCU", "scePlayGoGetInstallChunkId", "libScePlayGo"},
    {"g4AZyxpSAlA", "scePlayGoGetOptionalChunk", "libScePlayGo"},
    {"IfiN+-oeVWI", "scePlayGoGetSupportedOptionalChunk", "libScePlayGo"},
    {"HVAa744ecdw", "scePlayGoPrefetchOptionalChunk", "libScePlayGo"},
    {"v6EZ-YWRdMs", "scePlayGoGetEta", "libScePlayGo"},
    {"rvBSfTimejE", "scePlayGoGetInstallSpeed", "libScePlayGo"},
    {"3OMbYZBaa50", "scePlayGoGetLanguageMask", "libScePlayGo"},
    {"uWIYLFkkwqk", "scePlayGoGetLocus", "libScePlayGo"},
    {"-RJWNMK3fC8", "scePlayGoGetProgress", "libScePlayGo"},
    {"Nn7zKwnA5q0", "scePlayGoGetToDoList", "libScePlayGo"},
    {"-Q1-u1a7p0g", "scePlayGoPrefetch", "libScePlayGo"},
    {"4AAcTU9R3XM", "scePlayGoSetInstallSpeed", "libScePlayGo"},
    {"LosLlHOpNqQ", "scePlayGoSetLanguageMask", "libScePlayGo"},
    {"gUPGiOQ1tmQ", "scePlayGoSetToDoList", "libScePlayGo"},
    // libSceNpAuth (module 0x9d)
    {"6bwFkosYRQg", "sceNpAuthCreateRequest", "libSceNpAuth"},
    {"N+mr7GjTvr8", "sceNpAuthCreateAsyncRequest", "libSceNpAuth"},
    {"H8wG9Bk-nPc", "sceNpAuthDeleteRequest", "libSceNpAuth"},
    {"cE7wIsqXdZ8", "sceNpAuthAbortRequest", "libSceNpAuth"},
    {"SK-S7daqJSE", "sceNpAuthWaitAsync", "libSceNpAuth"},
    {"gjSyfzSsDcE", "sceNpAuthPollAsync", "libSceNpAuth"},
    {"KI4dHLlTNl0", "sceNpAuthGetAuthorizationCodeV3", "libSceNpAuth"},
    {"RdsFVsgSpZY", "sceNpAuthGetIdTokenV3", "libSceNpAuth"},
    // libSceSaveDataDialog (module 0xa0)
    {"s9e3+YpRnzw", "sceSaveDataDialogInitialize", "libSceSaveDataDialog"},
    {"4tPhsP6FpDI", "sceSaveDataDialogOpen", "libSceSaveDataDialog"},
    {"ERKzksauAJA", "sceSaveDataDialogGetStatus", "libSceSaveDataDialog"},
    {"KK3Bdg1RWK0", "sceSaveDataDialogUpdateStatus", "libSceSaveDataDialog"},
    {"en7gNVnh878", "sceSaveDataDialogIsReadyToDisplay", "libSceSaveDataDialog"},
    {"yEiJ-qqr6Cg", "sceSaveDataDialogGetResult", "libSceSaveDataDialog"},
    {"fH46Lag88XY", "sceSaveDataDialogClose", "libSceSaveDataDialog"},
    {"YuH2FA7azqQ", "sceSaveDataDialogTerminate", "libSceSaveDataDialog"},
    {"V-uEeFKARJU", "sceSaveDataDialogProgressBarInc", "libSceSaveDataDialog"},
    {"hay1CfTmLyA", "sceSaveDataDialogProgressBarSetValue", "libSceSaveDataDialog"},
    // libSceMsgDialog (module 0xa4)
    {"lDqxaY1UbEo", "sceMsgDialogInitialize", "libSceMsgDialog"},
    {"ePw-kqZmelo", "sceMsgDialogTerminate", "libSceMsgDialog"},
    {"b06Hh0DPEaE", "sceMsgDialogOpen", "libSceMsgDialog"},
    {"CWVW78Qc3fI", "sceMsgDialogGetStatus", "libSceMsgDialog"},
    {"6fIC3XKt2k0", "sceMsgDialogUpdateStatus", "libSceMsgDialog"},
    {"Lr8ovHH9l6A", "sceMsgDialogGetResult", "libSceMsgDialog"},
    {"HTrcDKlFKuM", "sceMsgDialogClose", "libSceMsgDialog"},
    {"wTpfglkmv34", "sceMsgDialogProgressBarSetValue", "libSceMsgDialog"},
    {"Gc5k1qcK4fs", "sceMsgDialogProgressBarInc", "libSceMsgDialog"},
    {"6H-71OdrpXM", "sceMsgDialogProgressBarSetMsg", "libSceMsgDialog"},
    // libSceNpCommerce (module 0xa8)
    {"0aR2aWmQal4", "sceNpCommerceDialogInitialize", "libSceNpCommerce"},
    {"m-I92Ab50W8", "sceNpCommerceDialogTerminate", "libSceNpCommerce"},
    {"DfSCDRA3EjY", "sceNpCommerceDialogOpen", "libSceNpCommerce"},
    {"IXmfUaze9So", "sceNpCommerceDialogOpen2", "libSceNpCommerce"},
    {"LR5cwFMMCVE", "sceNpCommerceDialogUpdateStatus", "libSceNpCommerce"},
    {"r42bWcQbtZY", "sceNpCommerceDialogGetResult", "libSceNpCommerce"},
    // libSceWebBrowserDialog (module 0xab)
    {"jqb7HntFQFc", "sceWebBrowserDialogInitialize", "libSceWebBrowserDialog"},
    {"FraP7debcdg", "sceWebBrowserDialogOpen", "libSceWebBrowserDialog"},
    {"O7dIZQrwVFY", "sceWebBrowserDialogOpenForPredeterminedContent", "libSceWebBrowserDialog"},
    {"CFTG6a8TjOU", "sceWebBrowserDialogGetStatus", "libSceWebBrowserDialog"},
    {"h1dR-t5ISgg", "sceWebBrowserDialogUpdateStatus", "libSceWebBrowserDialog"},
    {"PSK+Eik919Q", "sceWebBrowserDialogClose", "libSceWebBrowserDialog"},
    {"vCaW0fgVQmc", "sceWebBrowserDialogGetResult", "libSceWebBrowserDialog"},
    {"Wit4LjeoeX4", "sceWebBrowserDialogGetEvent", "libSceWebBrowserDialog"},
    {"uYELOMVnmNQ", "sceWebBrowserDialogNavigate", "libSceWebBrowserDialog"},
    {"RLhKBOoNyXY", "sceWebBrowserDialogSetZoom", "libSceWebBrowserDialog"},
    {"ocHtyBwHfys", "sceWebBrowserDialogTerminate", "libSceWebBrowserDialog"},
    // libSceAppContent (module 0xb4)
    {"R9lA82OraNs", "sceAppContentInitialize", "libSceAppContent"},
    {"xnd8BJzAxmk", "sceAppContentGetAddcontInfoList", "libSceAppContent"},
    {"99b82IKXpH4", "sceAppContentAppParamGetInt", "libSceAppContent"},
    {"VANhIWcqYak", "sceAppContentAddcontMount", "libSceAppContent"},
    {"buYbeLOGWmA", "sceAppContentTemporaryDataMount2", "libSceAppContent"},
    {"SaKib2Ug0yI", "sceAppContentTemporaryDataGetAvailableSpaceKb", "libSceAppContent"},
    {"Gl6w5i0JokY", "sceAppContentDownloadDataGetAvailableSpaceKb", "libSceAppContent"},
    // libSceRandom (module 0xba)
    {"PI7jIZj4pcE", "sceRandomGetRandomNumber", "libSceRandom"},
    // libSceNpUniversalDataSystem (module 0x105)
    {"sjaobBgqeB4", "sceNpUniversalDataSystemInitialize", "libSceNpUniversalDataSystem"},
    {"47UAEuQl+iI", "sceNpUniversalDataSystemTerminate", "libSceNpUniversalDataSystem"},
    {"5zBnau1uIEo", "sceNpUniversalDataSystemCreateContext", "libSceNpUniversalDataSystem"},
    {"wB7IWzGp2v0", "sceNpUniversalDataSystemDestroyContext", "libSceNpUniversalDataSystem"},
    {"hT0IAEvN+M0", "sceNpUniversalDataSystemCreateHandle", "libSceNpUniversalDataSystem"},
    {"AUIHb7jUX3I", "sceNpUniversalDataSystemDestroyHandle", "libSceNpUniversalDataSystem"},
    {"jZCqWFgMehE", "sceNpUniversalDataSystemAbortHandle", "libSceNpUniversalDataSystem"},
    {"tpFJ8LIKvPw", "sceNpUniversalDataSystemRegisterContext", "libSceNpUniversalDataSystem"},
    {"s6W4Zl4Slgk", "sceNpUniversalDataSystemCreateEventPropertyObject", "libSceNpUniversalDataSystem"},
    {"kKUH0Viib3c", "sceNpUniversalDataSystemDestroyEventPropertyObject", "libSceNpUniversalDataSystem"},
    {"Hm7qubT3b70", "sceNpUniversalDataSystemCreateEventPropertyArray", "libSceNpUniversalDataSystem"},
    {"W-0xwY0ZMjw", "sceNpUniversalDataSystemDestroyEventPropertyArray", "libSceNpUniversalDataSystem"},
    {"p+GcLqwpL9M", "sceNpUniversalDataSystemCreateEvent", "libSceNpUniversalDataSystem"},
    {"wG+84pnNIuo", "sceNpUniversalDataSystemDestroyEvent", "libSceNpUniversalDataSystem"},
    {"CzkKf7ahIyU", "sceNpUniversalDataSystemPostEvent", "libSceNpUniversalDataSystem"},
    {"su7jW3VDDb4", "sceNpUniversalDataSystemGetMemoryStat", "libSceNpUniversalDataSystem"},
    {"MfDb+4Nln64", "sceNpUniversalDataSystemEventPropertyObjectSetString", "libSceNpUniversalDataSystem"},
    {"YE4dbtbz6OE", "sceNpUniversalDataSystemEventPropertyObjectSetInt32", "libSceNpUniversalDataSystem"},
    {"AzD4irAcKE4", "sceNpUniversalDataSystemEventPropertyObjectSetUInt32", "libSceNpUniversalDataSystem"},
    {"56QLTqx911s", "sceNpUniversalDataSystemEventPropertyObjectSetInt64", "libSceNpUniversalDataSystem"},
    {"xvsP5Yz6FmY", "sceNpUniversalDataSystemEventPropertyObjectSetUInt64", "libSceNpUniversalDataSystem"},
    {"lbPlT4+QVcE", "sceNpUniversalDataSystemEventPropertyObjectSetFloat32", "libSceNpUniversalDataSystem"},
    {"4Fu8tHW+u-k", "sceNpUniversalDataSystemEventPropertyObjectSetFloat64", "libSceNpUniversalDataSystem"},
    {"Fidd8vWgyVE", "sceNpUniversalDataSystemEventPropertyObjectSetBool", "libSceNpUniversalDataSystem"},
    {"74ASEqxSnkM", "sceNpUniversalDataSystemEventPropertyObjectSetObject", "libSceNpUniversalDataSystem"},
    {"Wxbg5x3pTXA", "sceNpUniversalDataSystemEventPropertyObjectSetArray", "libSceNpUniversalDataSystem"},
    {"4llLk7YJRTE", "sceNpUniversalDataSystemEventPropertyArraySetString", "libSceNpUniversalDataSystem"},
    {"JmgwKm96Lq4", "sceNpUniversalDataSystemEventPropertyArraySetFloat32", "libSceNpUniversalDataSystem"},
    {"0+l4QSWCM4E", "sceNpUniversalDataSystemEventPropertyArraySetBool", "libSceNpUniversalDataSystem"},
    {"XY14n3jNIpE", "sceNpUniversalDataSystemEventPropertyArraySetObject", "libSceNpUniversalDataSystem"},
    {"rdi9BAfDLq8", "sceNpUniversalDataSystemEventPropertyArraySetArray", "libSceNpUniversalDataSystem"},
    // libScePlayerInvitationDialog (module 0x10d)
    {"kFhuwHrIUqs", "scePlayerInvitationDialogUpdateStatus", "libScePlayerInvitationDialog"},
    // libSceNpEntitlementAccess (module 0x113)
    {"jO8DM8oyego", "sceNpEntitlementAccessInitialize", "libSceNpEntitlementAccess"},
    {"lPDO62PpJIA", "sceNpEntitlementAccessGetSkuFlag", "libSceNpEntitlementAccess"},
    {"y7JD1gfwyfA", "sceNpEntitlementAccessGetGameTrialsFlag", "libSceNpEntitlementAccess"},
    {"TFyU+KFBv54", "sceNpEntitlementAccessGetAddcontEntitlementInfoList", "libSceNpEntitlementAccess"},
    {"xddD23+8TfQ", "sceNpEntitlementAccessGetAddcontEntitlementInfo", "libSceNpEntitlementAccess"},
    {"5LiMEPuW0DQ", "sceNpEntitlementAccessGetEntitlementKey", "libSceNpEntitlementAccess"},
    {"IQtb-TaIjSM", "sceNpEntitlementAccessGenerateTransactionId", "libSceNpEntitlementAccess"},
    {"uCZf2L27th8", "sceNpEntitlementAccessRequestUnifiedEntitlementInfoList", "libSceNpEntitlementAccess"},
    {"brbRxzr7qyI", "sceNpEntitlementAccessRequestServiceEntitlementInfoList", "libSceNpEntitlementAccess"},
    {"jautSRs4OdQ", "sceNpEntitlementAccessRequestUnifiedEntitlementInfo", "libSceNpEntitlementAccess"},
    {"eOxGbG3sPb0", "sceNpEntitlementAccessRequestConsumeUnifiedEntitlement", "libSceNpEntitlementAccess"},
    {"nAEqawEZG5s", "sceNpEntitlementAccessPollUnifiedEntitlementInfoList", "libSceNpEntitlementAccess"},
    {"aFv8qms6XTM", "sceNpEntitlementAccessPollServiceEntitlementInfoList", "libSceNpEntitlementAccess"},
    {"M4XlLFnzQaQ", "sceNpEntitlementAccessPollUnifiedEntitlementInfo", "libSceNpEntitlementAccess"},
    {"69u+XqsoNd0", "sceNpEntitlementAccessPollConsumeEntitlement", "libSceNpEntitlementAccess"},
    {"HFcQl9TMcFQ", "sceNpEntitlementAccessAbortRequest", "libSceNpEntitlementAccess"},
    {"Z0eQj8m7XA8", "sceNpEntitlementAccessDeleteRequest", "libSceNpEntitlementAccess"},
};
} // namespace

void KernelExports::SetDynamicSymbolResolver(DynamicSymbolResolver resolver) {
    std::lock_guard<std::mutex> lock(g_dynamicSymbolMutex);
    g_dynamicSymbolResolver = std::move(resolver);
}

void KernelExports::SetProcessState(const ProcessState& state) {
    std::lock_guard<std::mutex> lock(g_processStateMutex);
    g_processState = state;
}

KernelExports::ProcessState KernelExports::GetProcessState() {
    std::lock_guard<std::mutex> lock(g_processStateMutex);
    return g_processState;
}

void KernelExports::ResetProcessState() {
    {
        std::lock_guard<std::mutex> lock(g_processStateMutex);
        g_processState = {};
    }
    {
        std::lock_guard<std::mutex> lock(coredumpGate);
        coredumpHandler = 0;
        coredumpHandlerContext = 0;
    }
    {
        std::lock_guard<std::mutex> lock(g_dynamicSymbolMutex);
        g_threadPriorities.clear();
        g_threadAffinities.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        ClearSyncObjectTablesLocked();
        g_nextSyncHandle.store(1, std::memory_order_relaxed);
        g_syncObjectArenaMemory = nullptr;
        g_syncObjectArenaNextOffset = 0;
        g_syncObjectArenaMappedBytes = 0;
    }
    {
        std::lock_guard<std::mutex> lock(g_onceGatesMutex);
        g_onceGates.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_pthreadKeyMutex);
        g_pthreadKeys.fill({});
        g_pthreadKeySequence = 0;
        g_pthreadSpecific.clear();
    }
}

void KernelExports::RegisterExports(HLE::ModuleManager& manager) {
    using namespace HLE;
    manager.RegisterExport({"WB66evu8bsU", "sceKernelGetCompiledSdkVersion", "libKernel", Generation::Gen4 | Generation::Gen5, KernelGetCompiledSdkVersion});
    manager.RegisterExport({"1j3S3n-tTW4", "sceKernelGetTscFrequency", "libKernel", Generation::Gen4 | Generation::Gen5, KernelGetTscFrequency});
    manager.RegisterExport({"rNhWz+lvOMU", "_sceKernelSetThreadDtors", "libKernel", Generation::Gen4 | Generation::Gen5, SetThreadDtors});
    manager.RegisterExport({"pB-yGZ2nQ9o", "_sceKernelSetThreadAtexitCount", "libKernel", Generation::Gen4 | Generation::Gen5, SetThreadAtexitCount});
    manager.RegisterExport({"WhCc1w3EhSI", "_sceKernelSetThreadAtexitReport", "libKernel", Generation::Gen4 | Generation::Gen5, SetThreadAtexitReport});
    manager.RegisterExport({"Tz4RNUCBbGI", "_sceKernelRtldThreadAtexitIncrement", "libKernel", Generation::Gen4 | Generation::Gen5, RtldThreadAtexitIncrement});
    manager.RegisterExport({"959qrazPIrg", "sceKernelGetProcParam", "libKernel", Generation::Gen4 | Generation::Gen5, GetProcParam});
    manager.RegisterExport({"py6L8jiVAN8", "sceKernelGetSanitizerMallocReplaceExternal", "libKernel", Generation::Gen4 | Generation::Gen5, GetSanitizerMallocReplaceExternal});
    manager.RegisterExport({"bnZxYgAFeA0", "sceKernelGetSanitizerNewReplaceExternal", "libKernel", Generation::Gen4 | Generation::Gen5, GetSanitizerNewReplaceExternal});
    manager.RegisterExport({"jh+8XiK4LeE", "sceKernelIsAddressSanitizerEnabled", "libKernel", Generation::Gen4 | Generation::Gen5, KernelIsAddressSanitizerEnabled});
    manager.RegisterExport({"p5EcQeEeJAE", "_sceKernelRtldSetApplicationHeapAPI", "libKernel", Generation::Gen4 | Generation::Gen5, RtldSetApplicationHeapAPI});
    manager.RegisterExport({"8zLSfEfW5AU", "sceCoredumpRegisterCoredumpHandler", "libSceCoredump", Generation::Gen4 | Generation::Gen5, CoredumpRegisterHandler});
    // SharpEmu-derived KernelExceptionCompatExports.cs NIDs. The handler ABI is
    // a Layra synthetic (signum, 0, 0) call, not a retail ucontext layout.
    manager.RegisterExport({"WkwEd3N7w0Y", "sceKernelInstallExceptionHandler", "libKernel", Generation::Gen4 | Generation::Gen5, InstallExceptionHandler});
    manager.RegisterExport({"Qhv5ARAoOEc", "sceKernelRemoveExceptionHandler", "libKernel", Generation::Gen4 | Generation::Gen5, RemoveExceptionHandler});
    manager.RegisterExport({"il03nluKfMk", "sceKernelRaiseException", "libKernel", Generation::Gen4 | Generation::Gen5, RaiseException});
    manager.RegisterExport({"bzQExy189ZI", "_init_env", "libc", Generation::Gen4 | Generation::Gen5, InitEnv});
    manager.RegisterExport({"g8cM39EUZ6o", "sceSysmoduleLoadModule", "libSceSysmodule", Generation::Gen4 | Generation::Gen5, SysmoduleLoadModule});
    manager.RegisterExport({"39iV5E1HoCk", "sceSysmoduleLoadModuleInternal", "libSceSysmodule", Generation::Gen4 | Generation::Gen5, SysmoduleLoadModuleInternal});
    manager.RegisterExport({"eR2bZFAAU0Q", "sceSysmoduleUnloadModule", "libSceSysmodule", Generation::Gen4 | Generation::Gen5, SysmoduleUnloadModule});

    // Verified pthread/synchronization NIDs from the pinned SharpEmu reference.
    manager.RegisterExport({"OxhIB8LB-PQ", "pthread_create", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCreate});
    manager.RegisterExport({"6UgtwV+0zb4", "scePthreadCreate", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCreate});
    manager.RegisterExport({"Jmi+9w9u0E4", "pthread_create_name_np", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCreateNameNp});
    manager.RegisterExport({"W0Hpm2X0uPE", "scePthreadSetprio", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadSetprio});
    manager.RegisterExport({"1tKyG7RlMJo", "scePthreadGetprio", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadGetprio});
    manager.RegisterExport({"bt3CTBKmGyI", "scePthreadSetaffinity", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadSetaffinity});
    manager.RegisterExport({"LwG8g3niqwA", "sceKernelDlsym", "libKernel", Generation::Gen4 | Generation::Gen5, Dlsym});
    manager.RegisterExport({"wzvqT4UqKX8", "sceKernelLoadStartModule", "libKernel", Generation::Gen4 | Generation::Gen5, LoadStartModule});
    manager.RegisterExport({"3kg7rT0NQIs", "scePthreadExit", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadExit});
    manager.RegisterExport({"FJrT5LuUBAU", "pthread_exit", "libScePosix", Generation::Gen4 | Generation::Gen5, PosixPthreadExit});
    manager.RegisterExport({"onNY9Byn-W8", "scePthreadJoin", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadJoin});
    manager.RegisterExport({"h9CcP3J0oVM", "pthread_join", "libKernel", Generation::Gen4 | Generation::Gen5, PosixPthreadJoin});
    manager.RegisterExport({"aI+OeCz8xrQ", "scePthreadSelf", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadSelf});
    manager.RegisterExport({"EotR8a3ASf4", "pthread_self", "libKernel", Generation::Gen4 | Generation::Gen5, PosixPthreadSelf});
    manager.RegisterExport({"3PtV6p3QNX4", "scePthreadEqual", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadEqual});
    manager.RegisterExport({"7Xl257M4VNI", "pthread_equal", "libc", Generation::Gen4 | Generation::Gen5, PosixPthreadEqual});
    manager.RegisterExport({"B5GmVDKwpn0", "pthread_yield", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadYield});
    manager.RegisterExport({"6XG4B33N09g", "sched_yield", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadYield});
    manager.RegisterExport({"T72hz6ffq08", "scePthreadYield", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadYield});
    manager.RegisterExport({"GBUY7ywdULE", "scePthreadRename", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRename});

    manager.RegisterExport({"cmo1RIYva9o", "scePthreadMutexInit", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadMutexInit});
    manager.RegisterExport({"2Of0f+3mhhE", "scePthreadMutexDestroy", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadMutexDestroy});
    manager.RegisterExport({"9UK1vLZQft4", "scePthreadMutexLock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadMutexLock});
    manager.RegisterExport({"upoVrzMHFeE", "scePthreadMutexTrylock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadMutexTrylock});
    manager.RegisterExport({"tn3VlD0hG60", "scePthreadMutexUnlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadMutexUnlock});
    manager.RegisterExport({"ttHNfU+qDBU", "pthread_mutex_init", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadMutexInit});
    manager.RegisterExport({"ltCfaGr2JGE", "pthread_mutex_destroy", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadMutexDestroy});
    manager.RegisterExport({"7H0iTOciTLo", "pthread_mutex_lock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadMutexLock});
    manager.RegisterExport({"K-jXhbt2gn4", "pthread_mutex_trylock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadMutexTrylock});
    manager.RegisterExport({"2Z+PpY6CaJg", "pthread_mutex_unlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadMutexUnlock});

    // Verified rwlock NIDs from KytyPS5 and SharpEmu. Kyty's PthreadRwlockInit
    // forwards to PthreadRwlockInitNamed, but the reference registry has no
    // distinct NID for the named entry; scePthreadRwlockInit reads the optional
    // third-argument name for diagnostics, while pthread_rwlock_init ignores it.
    manager.RegisterExport({"6ULAa0fq4jA", "scePthreadRwlockInit", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockInit});
    manager.RegisterExport({"ytQULN-nhL4", "pthread_rwlock_init", "libKernel", Generation::Gen4 | Generation::Gen5, PosixPthreadRwlockInit});
    manager.RegisterExport({"BB+kb08Tl9A", "scePthreadRwlockDestroy", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockDestroy});
    manager.RegisterExport({"1471ajPzxh0", "pthread_rwlock_destroy", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockDestroy});
    manager.RegisterExport({"Ox9i0c7L5w0", "scePthreadRwlockRdlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockRdlock});
    manager.RegisterExport({"iGjsr1WAtI0", "pthread_rwlock_rdlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockRdlock});
    manager.RegisterExport({"mqdNorrB+gI", "scePthreadRwlockWrlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockWrlock});
    manager.RegisterExport({"sIlRvQqsN2Y", "pthread_rwlock_wrlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockWrlock});
    manager.RegisterExport({"XD3mDeybCnk", "scePthreadRwlockTryrdlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockTryrdlock});
    manager.RegisterExport({"SFxTMOfuCkE", "pthread_rwlock_tryrdlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockTryrdlock});
    manager.RegisterExport({"bIHoZCTomsI", "scePthreadRwlockTrywrlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockTrywrlock});
    manager.RegisterExport({"XhWHn6P5R7U", "pthread_rwlock_trywrlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockTrywrlock});
    manager.RegisterExport({"+L98PIbGttk", "scePthreadRwlockUnlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockUnlock});
    manager.RegisterExport({"EgmLo6EWgso", "pthread_rwlock_unlock", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockUnlock});
    manager.RegisterExport({"yOfGg-I1ZII", "scePthreadRwlockattrInit", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockattrInit});
    manager.RegisterExport({"xFebsA4YsFI", "pthread_rwlockattr_init", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockattrInit});
    manager.RegisterExport({"i2ifZ3fS2fo", "scePthreadRwlockattrDestroy", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockattrDestroy});
    manager.RegisterExport({"qsdmgXjqSgk", "pthread_rwlockattr_destroy", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockattrDestroy});
    manager.RegisterExport({"h-OifiouBd8", "scePthreadRwlockattrSettype", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadRwlockattrSettype});
    // Condattr NIDs: shadPS4 stores a pointer to an 8-byte struct
    // {int c_pshared; u32 c_clockid} (pshared 0, clock Realtime 0).
    manager.RegisterExport({"m5-2bsNfv7s", "scePthreadCondattrInit", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondattrInit});
    manager.RegisterExport({"waPcxYiR3WA", "scePthreadCondattrDestroy", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondattrDestroy});
    // pthread_once NIDs; control states follow shadPS4 and KytyPS5.
    manager.RegisterExport({"14bOACANTBo", "scePthreadOnce", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadOnce});
    manager.RegisterExport({"Z4QosVuAsA0", "pthread_once", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadOnce});

    manager.RegisterExport({"2Tb92quprl0", "scePthreadCondInit", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondInit});
    manager.RegisterExport({"0TyVk4MSLt0", "pthread_cond_init", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondInit});
    manager.RegisterExport({"g+PZd2hiacg", "scePthreadCondDestroy", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondDestroy});
    manager.RegisterExport({"RXXqi4CtF8w", "pthread_cond_destroy", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondDestroy});
    manager.RegisterExport({"WKAXJ4XBPQ4", "scePthreadCondWait", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondWait});
    manager.RegisterExport({"Op8TBGY5KHg", "pthread_cond_wait", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondWait});
    manager.RegisterExport({"kDh-NfxgMtE", "scePthreadCondSignal", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondSignal});
    manager.RegisterExport({"2MOy+rUfuhQ", "pthread_cond_signal", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondSignal});
    manager.RegisterExport({"JGgj7Uvrl+A", "scePthreadCondBroadcast", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondBroadcast});
    manager.RegisterExport({"mkx2fVhNMsg", "pthread_cond_broadcast", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondBroadcast});
    manager.RegisterExport({"BmMjYxmew1w", "scePthreadCondTimedwait", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadSceCondTimedwait});
    manager.RegisterExport({"27bAgiJmOh0", "pthread_cond_timedwait", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadCondTimedwait});
    manager.RegisterExport({"EI-5-jlq2dE", "scePthreadGetthreadid", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadGetthreadid});
    manager.RegisterExport({"3eqs37G74-s", "pthread_getthreadid_np", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadGetthreadid});
    manager.RegisterExport({"a2P9wYGeZvc", "pthread_setprio", "libKernel", Generation::Gen4 | Generation::Gen5, PosixPthreadSetprio});
    manager.RegisterExport({"geDaqgH9lTg", "scePthreadKeyCreate", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadKeyCreate});
    manager.RegisterExport({"mqULNdimTn0", "pthread_key_create", "libKernel", Generation::Gen4 | Generation::Gen5, PosixPthreadKeyCreate});
    manager.RegisterExport({"PrdHuuDekhY", "scePthreadKeyDelete", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadKeyDelete});
    manager.RegisterExport({"6BpEZuDT7YI", "pthread_key_delete", "libKernel", Generation::Gen4 | Generation::Gen5, PosixPthreadKeyDelete});
    manager.RegisterExport({"eoht7mQOCmo", "scePthreadGetspecific", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadGetspecific});
    manager.RegisterExport({"0-KXaS70xy4", "pthread_getspecific", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadGetspecific});
    manager.RegisterExport({"+BzXYkqYeLE", "scePthreadSetspecific", "libKernel", Generation::Gen4 | Generation::Gen5, PthreadSetspecific});
    manager.RegisterExport({"WrOLvHU0yQM", "pthread_setspecific", "libKernel", Generation::Gen4 | Generation::Gen5, PosixPthreadSetspecific});

    manager.RegisterExport({"188x57JYp0g", "sceKernelCreateSema", "libKernel", Generation::Gen4 | Generation::Gen5, KernelCreateSema});
    manager.RegisterExport({"Zxa0VhQVTsk", "sceKernelWaitSema", "libKernel", Generation::Gen4 | Generation::Gen5, KernelWaitSema});
    manager.RegisterExport({"12wOHk8ywb0", "sceKernelPollSema", "libKernel", Generation::Gen4 | Generation::Gen5, KernelPollSema});
    manager.RegisterExport({"4czppHBiriw", "sceKernelSignalSema", "libKernel", Generation::Gen4 | Generation::Gen5, KernelSignalSema});
    manager.RegisterExport({"R1Jvn8bSCW8", "sceKernelDeleteSema", "libKernel", Generation::Gen4 | Generation::Gen5, KernelDeleteSema});
    manager.RegisterExport({"pDuPEf3m4fI", "sem_init", "libKernel", Generation::Gen4 | Generation::Gen5, PosixSemInit});
    manager.RegisterExport({"YCV5dGGBcCo", "sem_wait", "libKernel", Generation::Gen4 | Generation::Gen5, PosixSemWait});
    manager.RegisterExport({"IKP8typ0QUk", "sem_post", "libKernel", Generation::Gen4 | Generation::Gen5, PosixSemPost});
    manager.RegisterExport({"cDW233RAwWo", "sem_destroy", "libKernel", Generation::Gen4 | Generation::Gen5, PosixSemDestroy});
    manager.RegisterExport({"BpFoboUJoZU", "sceKernelCreateEventFlag", "libKernel", Generation::Gen4 | Generation::Gen5, KernelCreateEventFlag});
    manager.RegisterExport({"8mql9OcQnd4", "sceKernelDeleteEventFlag", "libKernel", Generation::Gen4 | Generation::Gen5, KernelDeleteEventFlag});
    manager.RegisterExport({"IOnSvHzqu6A", "sceKernelSetEventFlag", "libKernel", Generation::Gen4 | Generation::Gen5, KernelSetEventFlag});
    manager.RegisterExport({"7uhBFWRAS60", "sceKernelClearEventFlag", "libKernel", Generation::Gen4 | Generation::Gen5, KernelClearEventFlag});
    manager.RegisterExport({"JTvBflhYazQ", "sceKernelWaitEventFlag", "libKernel", Generation::Gen4 | Generation::Gen5, KernelWaitEventFlag});
    manager.RegisterExport({"9lvj5DjHZiA", "sceKernelPollEventFlag", "libKernel", Generation::Gen4 | Generation::Gen5, KernelPollEventFlag});

    // Equeue family (SharpEmu KernelEventQueueCompatExports.cs and shadPS4
    // equeue.cpp; PPSA07837 imports these NIDs).
    manager.RegisterExport({"D0OdFMjp46I", "sceKernelCreateEqueue", "libKernel", Generation::Gen4 | Generation::Gen5, KernelCreateEqueue});
    manager.RegisterExport({"jpFjmgAC5AE", "sceKernelDeleteEqueue", "libKernel", Generation::Gen4 | Generation::Gen5, KernelDeleteEqueue});
    manager.RegisterExport({"fzyMKs9kim0", "sceKernelWaitEqueue", "libKernel", Generation::Gen4 | Generation::Gen5, KernelWaitEqueue});
    manager.RegisterExport({"4R6-OvI2cEA", "sceKernelAddUserEvent", "libKernel", Generation::Gen4 | Generation::Gen5, KernelAddUserEvent});
    manager.RegisterExport({"WDszmSbWuDk", "sceKernelAddUserEventEdge", "libKernel", Generation::Gen4 | Generation::Gen5, KernelAddUserEventEdge});
    manager.RegisterExport({"F6e0kwo4cnk", "sceKernelTriggerUserEvent", "libKernel", Generation::Gen4 | Generation::Gen5, KernelTriggerUserEvent});
    manager.RegisterExport({"LJDwdSNTnDg", "sceKernelDeleteUserEvent", "libKernel", Generation::Gen4 | Generation::Gen5, KernelDeleteUserEvent});
    manager.RegisterExport({"mJ7aghmgvfc", "sceKernelGetEventId", "libKernel", Generation::Gen4 | Generation::Gen5, KernelGetEventId});
    manager.RegisterExport({"23CPPI1tyBY", "sceKernelGetEventFilter", "libKernel", Generation::Gen4 | Generation::Gen5, KernelGetEventFilter});
    manager.RegisterExport({"kwGyyjohI50", "sceKernelGetEventData", "libKernel", Generation::Gen4 | Generation::Gen5, KernelGetEventData});
    manager.RegisterExport({"vz+pg2zdopI", "sceKernelGetEventUserData", "libKernel", Generation::Gen4 | Generation::Gen5, KernelGetEventUserData});
    manager.RegisterExport({"Q0qr9AyqJSk", "sceKernelGetEventFflags", "libKernel", Generation::Gen4 | Generation::Gen5, KernelGetEventFflags});
    manager.RegisterExport({"Uu-iDFC9aUc", "sceKernelGetEventError", "libKernel", Generation::Gen4 | Generation::Gen5, KernelGetEventError});
    manager.RegisterExport({"R74tt43xP6k", "sceKernelAddHRTimerEvent", "libKernel", Generation::Gen4 | Generation::Gen5, KernelAddHRTimerEvent});
    manager.RegisterExport({"J+LF6LwObXU", "sceKernelDeleteHRTimerEvent", "libKernel", Generation::Gen4 | Generation::Gen5, KernelDeleteHRTimerEvent});
    manager.RegisterExport({"QyrxcdBrb0M", "sceKernelGetKqueueFromEqueue", "libKernel", Generation::Gen4 | Generation::Gen5, KernelGetKqueueFromEqueue});
}

void KernelExports::RegisterSysmoduleExportStubs(HLE::ModuleManager& manager) {
    using namespace HLE;
    for (const auto& stub : kSysmoduleExportStubs) {
        ExportedFunction existing;
        if (manager.TryGetExport(stub.nid, Generation::Gen5, existing)) continue;
        manager.RegisterExport({stub.nid, stub.name, stub.library,
            Generation::Gen4 | Generation::Gen5, SysmoduleSuccessStub});
    }
}

int KernelExports::KernelGetCompiledSdkVersion(HLE::CpuContext& ctx) {
    return ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_OK);
}

int KernelExports::KernelGetTscFrequency(HLE::CpuContext& ctx) {
    ctx.SetReg(HLE::CpuRegister::Rax, HostTscFrequency());
    return 0;
}

int KernelExports::SetThreadDtors(HLE::CpuContext& ctx) {
    const uint64_t callback = ctx[HLE::CpuRegister::Rdi];
    {
        std::lock_guard<std::mutex> lock(g_processStateMutex);
        g_processState.threadDtors = callback;
    }
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return 0;
}

int KernelExports::SetThreadAtexitCount(HLE::CpuContext& ctx) {
    const uint64_t callback = ctx[HLE::CpuRegister::Rdi];
    {
        std::lock_guard<std::mutex> lock(g_processStateMutex);
        g_processState.threadAtexitCount = callback;
    }
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return 0;
}

int KernelExports::SetThreadAtexitReport(HLE::CpuContext& ctx) {
    const uint64_t callback = ctx[HLE::CpuRegister::Rdi];
    {
        std::lock_guard<std::mutex> lock(g_processStateMutex);
        g_processState.threadAtexitReport = callback;
    }
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return 0;
}

int KernelExports::RtldThreadAtexitIncrement(HLE::CpuContext& ctx) {
    // The reference increments the module-local thread destructor count after
    // matching the caller's module address and returns 0. Layra keeps the
    // process-wide count in the same state as the thread atexit callbacks.
    {
        std::lock_guard<std::mutex> lock(g_processStateMutex);
        ++g_processState.rtldThreadAtexitCount;
    }
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return 0;
}

int KernelExports::GetProcParam(HLE::CpuContext& ctx) {
    uint64_t address = 0;
    {
        std::lock_guard<std::mutex> lock(g_processStateMutex);
        address = g_processState.procParamAddress;
    }
    if (address == 0) {
        // Absence is a valid answer: guest libc branches on null.
        ctx.SetReg(HLE::CpuRegister::Rax, 0);
        return 0;
    }
    uint64_t size = 0;
    if (!ctx.TryReadUInt64(address, size) || size < kProcParamMinimumSize) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::HandlerFailure,
            "sceKernelGetProcParam rejected proc_param at 0x" +
            [&] { std::ostringstream out; out << std::hex << address; return out.str(); }() +
            " with size " + std::to_string(size) + " (minimum 0x" +
            [&] { std::ostringstream out; out << std::hex << kProcParamMinimumSize; return out.str(); }() + ").",
            true);
        ctx.SetReg(HLE::CpuRegister::Rax, 0);
        return 0;
    }
    // Return the loaded main image block itself; never fabricate a block in
    // emulator memory.
    ctx.SetReg(HLE::CpuRegister::Rax, address);
    return 0;
}

int KernelExports::GetSanitizerMallocReplaceExternal(HLE::CpuContext& ctx) {
    // The table is real HLE data in guest memory: size 0x70 per the Kyty
    // reference, all replacement entries null, and one stable address per run.
    ctx.SetReg(HLE::CpuRegister::Rax,
        HLE::HleDataSymbols::SanitizerMallocReplaceTableAddress());
    return 0;
}

int KernelExports::GetSanitizerNewReplaceExternal(HLE::CpuContext& ctx) {
    // Kyty's NewReplace is 0x68 bytes, but Atlas libc requires at least 0xC0
    // and reads extended pointers through +0xB8. The table is sized to 0xC0
    // with no registered replacements, so all pointers remain null.
    ctx.SetReg(HLE::CpuRegister::Rax,
        HLE::HleDataSymbols::SanitizerNewReplaceTableAddress());
    return 0;
}

int KernelExports::KernelIsAddressSanitizerEnabled(HLE::CpuContext& ctx) {
    (void)ctx;
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return 0;
}

int KernelExports::RtldSetApplicationHeapAPI(HLE::CpuContext& ctx) {
    const uint64_t api = ctx[HLE::CpuRegister::Rdi];
    {
        std::lock_guard<std::mutex> lock(g_processStateMutex);
        g_processState.applicationHeapApi = api;
    }
    // Rtld allocation continues on the default heap; routing rtld allocation
    // through this application heap API is deferred.
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return 0;
}

int KernelExports::CoredumpRegisterHandler(HLE::CpuContext& ctx) {
    std::lock_guard<std::mutex> lock(coredumpGate);
    coredumpHandler = ctx[HLE::CpuRegister::Rdi];
    coredumpHandlerContext = ctx[HLE::CpuRegister::Rsi];
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return static_cast<int>(HLE::OrbisGen2Result::ORBIS_GEN2_OK);
}

int KernelExports::InstallExceptionHandler(HLE::CpuContext& ctx) {
    const int signum = static_cast<int>(ctx[HLE::CpuRegister::Rdi]);
    const uint64_t handler = ctx[HLE::CpuRegister::Rsi];
    HLE::OrbisGen2Result result = HLE::OrbisGen2Result::ORBIS_GEN2_OK;
    if (!HLE::GuestExceptionHandlers::Install(signum, handler, result))
        return HLE::GuestExceptionHandlers::IsAllowedSignal(signum)
            ? ctx.SetReturn(result)
            : ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return 0;
}

int KernelExports::RemoveExceptionHandler(HLE::CpuContext& ctx) {
    const int signum = static_cast<int>(ctx[HLE::CpuRegister::Rdi]);
    HLE::OrbisGen2Result result = HLE::OrbisGen2Result::ORBIS_GEN2_OK;
    if (!HLE::GuestExceptionHandlers::Remove(signum, result)) return ctx.SetReturn(result);
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return 0;
}

int KernelExports::RaiseException(HLE::CpuContext& ctx) {
    const uint64_t targetThread = ctx[HLE::CpuRegister::Rdi];
    const int exceptionType = static_cast<int>(ctx[HLE::CpuRegister::Rsi]);
    if (targetThread == 0 || exceptionType < 0 || exceptionType >= 128)
        return ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);

    uint64_t handler = 0;
    if (!HLE::GuestExceptionHandlers::TryGet(exceptionType, handler)) {
        // Matching the SharpEmu reference: no installed process handler means
        // there is no guest callback to invoke, but the raise is accepted.
        ctx.SetReg(HLE::CpuRegister::Rax, 0);
        return 0;
    }

    auto scheduler = HLE::GuestThreadExecution::GetScheduler();
    if (!scheduler)
        return ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_BUSY);
    std::string error;
    if (!scheduler->TryRaiseGuestException(ctx, targetThread, handler, exceptionType, error)) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::HandlerFailure,
            "sceKernelRaiseException delivery failed: " + error, true);
        return ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_BUSY);
    }
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return 0;
}

int KernelExports::Exit(HLE::CpuContext& ctx) {
    return ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
}

int KernelExports::CatchReturnFromMain(HLE::CpuContext& ctx) {
    return ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
}

int KernelExports::InitEnv(HLE::CpuContext& ctx) {
    ctx.SetReg(HLE::CpuRegister::Rax, 0);
    return static_cast<int>(HLE::OrbisGen2Result::ORBIS_GEN2_OK);
}

int KernelExports::Atexit(HLE::CpuContext& ctx) {
    return ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
}

int KernelExports::KernelGetCurrentCpu(HLE::CpuContext& ctx) {
    return ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
}

int KernelExports::Getpid(HLE::CpuContext& ctx) {
    return ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
}

int KernelExports::SysmoduleLoadModule(HLE::CpuContext& ctx) {
    const uint64_t moduleId = ctx[HLE::CpuRegister::Rdi];
    const uint32_t publicId = static_cast<uint32_t>(moduleId & 0xFFFFu);
    uint64_t caller = 0;
    (void)ctx.TryReadUInt64(ctx[HLE::CpuRegister::Rsp], caller);
    const char* moduleName = FindSysmoduleName(publicId);
    const bool known = moduleName != nullptr;
    // SharpEmu and KytyPS5 accept unknown PS5 sysmodule IDs and register a
    // synthetic module. PS5 titles request modules missing from the PS4-era
    // public table (Wild Hearts PPSA07837 asks for 0x132). Keep PS4 unknown
    // IDs strict to match shadPS4.
    const bool synthetic = !known && ctx.TargetGeneration() == HLE::Generation::Gen5;
    const bool accepted = known || synthetic;
    std::ostringstream message;
    message << "sceSysmoduleLoadModule hit (NID g8cM39EUZ6o): module_id=0x"
            << std::hex << publicId << " name=" << (known ? moduleName : "(unknown)")
            << " args=" << std::hex
            << ctx[HLE::CpuRegister::Rdi] << "," << ctx[HLE::CpuRegister::Rsi] << ","
            << ctx[HLE::CpuRegister::Rdx] << "," << ctx[HLE::CpuRegister::Rcx] << ","
            << ctx[HLE::CpuRegister::R8] << "," << ctx[HLE::CpuRegister::R9]
            << " caller=0x" << caller
            << (known ? " -> OK (stub)" : synthetic ? " -> OK (synthetic stub)" : " -> NOT_FOUND");
    HLE::HleDiagnostics::WriteInfo(HLE::HleDiagnostic::ImportResolution, message.str());
    if (accepted) {
        Core::Loader::ModuleRegistry::Instance().MarkSysmoduleLoaded(
            static_cast<int32_t>(publicId));
        ctx.SetReg(HLE::CpuRegister::Rax, 0);
        return 0;
    }
    ctx.SetReturn(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    return static_cast<int>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
}

int KernelExports::SysmoduleLoadModuleInternal(HLE::CpuContext& ctx) {
    const uint32_t moduleId = static_cast<uint32_t>(ctx[HLE::CpuRegister::Rdi]);
    uint64_t caller = 0;
    (void)ctx.TryReadUInt64(ctx[HLE::CpuRegister::Rsp], caller);
    // AnyPS5 libSceSysmodule/Export.cpp: an internal ID whose index is zero is
    // invalid (SCE_SYSMODULE_ERROR_INVALID_VALUE); otherwise bit 31 selects the
    // internal module table and index 0x1f is libSceRegMgr, which libSceAgc
    // loads during startup. Public IDs share the existing accepted table.
    const char* moduleName = (moduleId & 0x7FFFFFFFu) == 0
        ? nullptr : FindSysmoduleName(moduleId);
    int32_t result = static_cast<int32_t>(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    if ((moduleId & 0x7FFFFFFFu) == 0) {
        result = static_cast<int32_t>(0x805A1000); // SCE_SYSMODULE_ERROR_INVALID_VALUE
    } else if (moduleName != nullptr) {
        result = 0;
    }
    if (result == 0) {
        Core::Loader::ModuleRegistry::Instance().MarkSysmoduleLoaded(
            static_cast<int32_t>(moduleId));
    }
    std::ostringstream message;
    message << "sceSysmoduleLoadModuleInternal hit (NID 39iV5E1HoCk): module_id=0x"
            << std::hex << moduleId << " name=" << (moduleName ? moduleName : "(unknown)")
            << " caller=0x" << caller;
    if (result == 0) {
        message << " -> OK (stub)";
    } else {
        message << " -> error=0x" << std::hex << static_cast<uint32_t>(result);
    }
    HLE::HleDiagnostics::WriteInfo(HLE::HleDiagnostic::ImportResolution, message.str());
    ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(static_cast<int64_t>(result)));
    return result;
}

int KernelExports::SysmoduleUnloadModule(HLE::CpuContext& ctx) {
    const uint32_t moduleId = static_cast<uint32_t>(ctx[HLE::CpuRegister::Rdi]);
    uint64_t caller = 0;
    (void)ctx.TryReadUInt64(ctx[HLE::CpuRegister::Rsp], caller);
    // shadPS4: id 0 and unknown ids return ORBIS_SYSMODULE_ERROR_INVALID_VALUE
    // (0x805A1000); a loaded module is unloaded (the module table entry is
    // cleared) and returns 0. A known module that is not loaded returns
    // ORBIS_SYSMODULE_ERROR_UNLOADED (0x805A1001).
    int32_t result = 0;
    auto& modules = Core::Loader::ModuleRegistry::Instance();
    const char* moduleName = moduleId == 0 ? nullptr : FindSysmoduleName(moduleId);
    if (moduleId == 0) {
        result = static_cast<int32_t>(0x805A1000u);
    } else if (modules.MarkSysmoduleUnloaded(static_cast<int32_t>(moduleId))) {
        result = 0;
    } else if (moduleName != nullptr) {
        result = static_cast<int32_t>(0x805A1001u);
    } else {
        result = static_cast<int32_t>(0x805A1000u);
    }
    std::ostringstream message;
    message << "sceSysmoduleUnloadModule hit (NID eR2bZFAAU0Q): module_id=0x"
            << std::hex << moduleId << " name=" << (moduleName ? moduleName : "(unknown)")
            << " caller=0x" << caller;
    if (result == 0) {
        message << " -> OK";
    } else {
        message << " -> error=0x" << std::hex << static_cast<uint32_t>(result);
    }
    HLE::HleDiagnostics::WriteInfo(HLE::HleDiagnostic::ImportResolution, message.str());
    ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(static_cast<int64_t>(result)));
    return result;
}

int KernelExports::LoadStartModule(HLE::CpuContext& ctx) {
    const uint64_t pathAddress = ctx[HLE::CpuRegister::Rdi];
    const uint64_t flags = ctx[HLE::CpuRegister::Rcx];
    const uint64_t optionAddress = ctx[HLE::CpuRegister::R8];
    const uint64_t resultAddress = ctx[HLE::CpuRegister::R9];
    // pRes is written only when dynamic loading actually runs a module
    // initializer. That path is deferred, so this handler never writes through
    // resultAddress (it does not clear it on errors or for existing modules).
    (void)resultAddress;
    if (pathAddress == 0) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::InvalidGuestPointer,
            "sceKernelLoadStartModule received a null path.", true);
        return ReturnError(ctx, static_cast<HLE::OrbisGen2Result>(0x8002000Eu));
    }
    if (flags != 0 || optionAddress != 0) {
        return ReturnError(ctx, static_cast<HLE::OrbisGen2Result>(0x80020016u));
    }
    std::string path;
    if (!ctx.TryReadNullTerminatedUtf8(pathAddress, 0x400, path)) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::InvalidGuestPointer,
            "sceKernelLoadStartModule received an unreadable path.", true);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    if (path.size() >= 0x400) {
        return ReturnError(ctx, static_cast<HLE::OrbisGen2Result>(0x8002003Fu));
    }
    if (path.empty()) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::InvalidGuestPointer,
            "sceKernelLoadStartModule received an empty path.", true);
        return ReturnError(ctx, static_cast<HLE::OrbisGen2Result>(0x80020016u));
    }
    HLE::HleDiagnostics::WriteInfo(HLE::HleDiagnostic::ImportResolution,
        "sceKernelLoadStartModule hit (NID wzvqT4UqKX8): path=" + path);
    // Dynamic loading is deferred. A module that is already loaded (a dependency
    // or a previously loaded image) returns its existing handle, does not run
    // its initializer again, and does not write pRes.
    Core::Loader::LoadedModule module;
    if (Core::Loader::ModuleRegistry::Instance().TryGetModuleByName(path, module)) {
        ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(module.handle));
        return 0;
    }
    const std::string filename = std::filesystem::path(path).filename().string();
    if (!filename.empty() && filename != path &&
        Core::Loader::ModuleRegistry::Instance().TryGetModuleByName(filename, module)) {
        ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(module.handle));
        return 0;
    }
    LOG_INFO("KERNEL", "sceKernelLoadStartModule: module is not loaded: " + path);
    return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
}

int KernelExports::PthreadCreate(HLE::CpuContext& ctx) {
    return StartPthread(ctx, 0);
}

int KernelExports::PthreadCreateNameNp(HLE::CpuContext& ctx) {
    return StartPthread(ctx, ctx[HLE::CpuRegister::R8]);
}

int KernelExports::PthreadSetprio(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const int32_t priority = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    if (handle == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    // The emulator has no host scheduler policy, but the requested priority is
    // recorded as real per-guest-thread state instead of silently discarded.
    {
        std::lock_guard<std::mutex> lock(g_dynamicSymbolMutex);
        g_threadPriorities[handle] = priority;
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadGetprio(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const uint64_t priorityAddress = ctx[HLE::CpuRegister::Rsi];
    if (handle == 0 || priorityAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    // SharpEmu stores a per-thread priority with a default of 700; Layra
    // records requested values in g_threadPriorities from scePthreadSetprio.
    int32_t priority = 700;
    {
        std::lock_guard<std::mutex> lock(g_dynamicSymbolMutex);
        const auto found = g_threadPriorities.find(handle);
        if (found != g_threadPriorities.end()) priority = found->second;
    }
    if (!ctx.TryWriteUInt32(priorityAddress, static_cast<uint32_t>(priority))) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadSetaffinity(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const uint64_t mask = ctx[HLE::CpuRegister::Rsi];
    if (handle == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    // SharpEmu KernelPthreadExtendedCompatExports.cs: thread handle 0 is
    // INVALID_ARGUMENT; a live handle stores the requested affinity mask.
    {
        std::lock_guard<std::mutex> lock(g_dynamicSymbolMutex);
        g_threadAffinities[handle] = mask;
    }
    return ReturnOk(ctx);
}

int KernelExports::Dlsym(HLE::CpuContext& ctx) {
    const uint64_t moduleHandle = ctx[HLE::CpuRegister::Rdi];
    const uint64_t symbolAddress = ctx[HLE::CpuRegister::Rsi];
    const uint64_t resultAddress = ctx[HLE::CpuRegister::Rdx];
    if (symbolAddress == 0 || resultAddress == 0) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::InvalidGuestPointer,
            "sceKernelDlsym received a null symbol or result pointer.", true);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    std::string nid;
    if (!ctx.TryReadNullTerminatedUtf8(symbolAddress, 64, nid) || nid.empty()) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::InvalidGuestPointer,
            "sceKernelDlsym could not read the NID string.", true);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    uint64_t resolved = 0;
    bool found = false;
    {
        DynamicSymbolResolver resolver;
        {
            std::lock_guard<std::mutex> lock(g_dynamicSymbolMutex);
            resolver = g_dynamicSymbolResolver;
        }
        if (resolver) found = resolver(moduleHandle, nid, resolved);
    }
    if (!found || resolved == 0) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::HandlerFailure,
            "sceKernelDlsym miss: handle=" + std::to_string(moduleHandle) +
            " nid=" + nid);
        // SCE_KERNEL_ERROR_ESRCH: the named export does not exist.
        return ReturnError(ctx, static_cast<HLE::OrbisGen2Result>(0x80020003));
    }
    if (!ctx.TryWriteUInt64(resultAddress, resolved)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    std::ostringstream resolvedText;
    resolvedText << std::hex << resolved;
    LOG_INFO("KERNEL", "sceKernelDlsym: nid=" + nid + " -> 0x" + resolvedText.str());
    return ReturnOk(ctx);
}

int KernelExports::StartPthread(HLE::CpuContext& ctx, uint64_t nameAddress) {
    auto scheduler = HLE::GuestThreadExecution::GetScheduler();
    if (!scheduler) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::Synchronization,
            "pthread_create failed: no guest thread scheduler is installed.", true);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
    }
    const uint64_t outAddress = ctx[HLE::CpuRegister::Rdi];
    const uint64_t attributeAddress = ctx[HLE::CpuRegister::Rsi];
    const uint64_t entryPoint = ctx[HLE::CpuRegister::Rdx];
    const uint64_t argument = ctx[HLE::CpuRegister::Rcx];
    std::string name;
    if (nameAddress != 0) ctx.TryReadNullTerminatedUtf8(nameAddress, 64, name);
    const uint64_t handle = scheduler->AllocateThreadHandle();
    if (outAddress == 0 || !ctx.TryWriteUInt64(outAddress, handle)) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::InvalidGuestPointer,
            "pthread_create output handle write failed.", true);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    HLE::GuestThreadStartRequest request;
    request.threadHandle = handle;
    request.entryPoint = entryPoint;
    request.argument = argument;
    request.attributeAddress = attributeAddress;
    request.name = name;
    std::string error;
    if (!scheduler->TryStartThread(ctx, request, error)) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::ThreadLifecycle,
            "pthread_create failed for handle=" + std::to_string(handle) + ": " + error, true);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_TRY_AGAIN);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadExit(HLE::CpuContext& ctx) {
    const uint64_t value = ctx[HLE::CpuRegister::Rdi];
    ctx.SetReg(HLE::CpuRegister::Rax, value);
    // The recompiler observes this sentinel after the HLE call and completes
    // the thread dispatch without unwinding the guest call stack.
    ctx.rip = kThreadExitRip;
    HLE::HleDiagnostics::Write(HLE::HleDiagnostic::ThreadLifecycle,
        "Guest thread " + std::to_string(CurrentGuestThread()) + " requested pthread_exit.");
    return 0;
}

int KernelExports::PosixPthreadExit(HLE::CpuContext& ctx) {
    return PthreadExit(ctx);
}

int KernelExports::PthreadJoin(HLE::CpuContext& ctx) {
    auto scheduler = HLE::GuestThreadExecution::GetScheduler();
    if (!scheduler) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
    const uint64_t threadHandle = ctx[HLE::CpuRegister::Rdi];
    const uint64_t returnValueAddress = ctx[HLE::CpuRegister::Rsi];
    uint64_t returnValue = 0;
    std::string error;
    if (!scheduler->TryJoinThread(ctx, threadHandle, returnValue, error)) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::Synchronization,
            "pthread_join failed for handle=" + std::to_string(threadHandle) + ": " + error, true);
        const auto result = error == "thread cannot join itself"
            ? HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT
            : HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND;
        return ReturnError(ctx, result);
    }
    if (returnValueAddress != 0 && !ctx.TryWriteUInt64(returnValueAddress, returnValue)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    return ReturnOk(ctx);
}

int KernelExports::PosixPthreadJoin(HLE::CpuContext& ctx) {
    return PthreadJoin(ctx);
}

int KernelExports::PthreadSelf(HLE::CpuContext& ctx) {
    auto scheduler = HLE::GuestThreadExecution::GetScheduler();
    if (!scheduler) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_IMPLEMENTED);
    uint64_t handle = HLE::GuestThreadExecution::CurrentGuestThreadHandle();
    if (handle == 0) {
        handle = scheduler->RegisterMainThread(&ctx);
        HLE::GuestThreadExecution::SetCurrentGuestThreadHandle(handle);
    }
    ctx.SetReg(HLE::CpuRegister::Rax, handle);
    return 0;
}

int KernelExports::PosixPthreadSelf(HLE::CpuContext& ctx) {
    return PthreadSelf(ctx);
}

int KernelExports::PthreadEqual(HLE::CpuContext& ctx) {
    ctx.SetReg(HLE::CpuRegister::Rax,
        ctx[HLE::CpuRegister::Rdi] == ctx[HLE::CpuRegister::Rsi] ? 1 : 0);
    return 0;
}

int KernelExports::PosixPthreadEqual(HLE::CpuContext& ctx) {
    return PthreadEqual(ctx);
}

int KernelExports::PthreadYield(HLE::CpuContext& ctx) {
    (void)ctx;
    std::this_thread::yield();
    return 0;
}

int KernelExports::PthreadRename(HLE::CpuContext& ctx) {
    // Thread names are not stored; accept the rename like the reference.
    return ReturnOk(ctx);
}

int KernelExports::PthreadMutexInit(HLE::CpuContext& ctx) {
    const uint64_t address = ctx[HLE::CpuRegister::Rdi];
    if (address == 0) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    int32_t type = 0;
    const uint64_t attributeAddress = ctx[HLE::CpuRegister::Rsi];
    if (attributeAddress != 0 &&
        !ctx.Memory().TryRead(attributeAddress, reinterpret_cast<uint8_t*>(&type), sizeof(type)))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    uint64_t objectAddress = 0;
    if (!AllocateSyncObject(ctx, objectAddress))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    auto mutex = std::make_shared<HostMutex>();
    mutex->type = type;
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_mutexes[objectAddress] = mutex;
    }
    if (!ctx.TryWriteUInt64(address, objectAddress)) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_mutexes.erase(objectAddress);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadMutexDestroy(HLE::CpuContext& ctx) {
    uint64_t objectAddress = 0;
    if (!ReadHandle(ctx, ctx[HLE::CpuRegister::Rdi], objectAddress))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    std::lock_guard<std::mutex> lock(g_syncMutex);
    // Existing destroy semantics leave the caller's storage bytes unchanged.
    // Invalidating the object mapping makes any later lock return NOT_FOUND.
    if (g_mutexes.erase(objectAddress) == 0)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    return ReturnOk(ctx);
}

int KernelExports::PthreadMutexLock(HLE::CpuContext& ctx) {
    const uint64_t storageAddress = ctx[HLE::CpuRegister::Rdi];
    uint64_t objectAddress = 0;
    if (!ReadHandle(ctx, storageAddress, objectAddress))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    if (objectAddress == 0) {
        // Statically zero-initialized mutex storage (PTHREAD_MUTEX_INITIALIZER)
        // does not go through scePthreadMutexInit. Create its host object on
        // first lock, matching SharpEmu's createIfZero resolution path.
        std::lock_guard<std::mutex> gate(g_mutexLazyInitGate);
        if (!ctx.TryReadUInt64(storageAddress, objectAddress))
            return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
        if (objectAddress == 0) {
            uint64_t createdAddress = 0;
            if (!AllocateSyncObject(ctx, createdAddress))
                return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
            auto created = std::make_shared<HostMutex>();
            {
                std::lock_guard<std::mutex> lock(g_syncMutex);
                g_mutexes[createdAddress] = created;
            }
            if (!ctx.TryWriteUInt64(storageAddress, createdAddress)) {
                std::lock_guard<std::mutex> lock(g_syncMutex);
                g_mutexes.erase(createdAddress);
                return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
            }
            objectAddress = createdAddress;
        }
    }
    auto mutex = FindMutex(objectAddress);
    if (!mutex) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    while (!mutex->host.try_lock()) {
        if (ctx.IsCancellationRequested())
            return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const uint64_t current = CurrentGuestThread();
    if (mutex->owner.load(std::memory_order_acquire) == current) {
        mutex->recursion.fetch_add(1, std::memory_order_relaxed);
    } else {
        mutex->recursion.store(1, std::memory_order_relaxed);
        mutex->owner.store(current, std::memory_order_release);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadMutexTrylock(HLE::CpuContext& ctx) {
    uint64_t objectAddress = 0;
    if (!ReadHandle(ctx, ctx[HLE::CpuRegister::Rdi], objectAddress))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    auto mutex = FindMutex(objectAddress);
    if (!mutex) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    if (!mutex->host.try_lock()) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_BUSY);
    const uint64_t current = CurrentGuestThread();
    if (mutex->owner.load(std::memory_order_acquire) == current) {
        mutex->recursion.fetch_add(1, std::memory_order_relaxed);
    } else {
        mutex->recursion.store(1, std::memory_order_relaxed);
        mutex->owner.store(current, std::memory_order_release);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadMutexUnlock(HLE::CpuContext& ctx) {
    uint64_t objectAddress = 0;
    if (!ReadHandle(ctx, ctx[HLE::CpuRegister::Rdi], objectAddress))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    auto mutex = FindMutex(objectAddress);
    if (!mutex) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    // Kyty NativeMutexUnlock and SharpEmu PthreadMutexUnlockCore both report
    // PERMISSION_DENIED (0x80020001) when a non-owner unlocks the mutex.
    if (mutex->owner.load(std::memory_order_acquire) != CurrentGuestThread())
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_PERMISSION_DENIED);
    // Kyty and SharpEmu keep ownership while the recursive depth is > 1 and
    // only release the mutex on the final unlock.
    const uint32_t depth = mutex->recursion.load(std::memory_order_relaxed);
    if (depth > 1) {
        mutex->recursion.store(depth - 1, std::memory_order_relaxed);
        return ReturnOk(ctx);
    }
    mutex->recursion.store(0, std::memory_order_relaxed);
    mutex->owner.store(0, std::memory_order_release);
    mutex->host.unlock();
    return ReturnOk(ctx);
}

int KernelExports::PthreadRwlockInit(HLE::CpuContext& ctx) {
    // scePthreadRwlockInit carries an optional third-argument name in Kyty's
    // PthreadRwlockInit -> PthreadRwlockInitNamed path.
    return InitRwlockStorage(ctx, ctx[HLE::CpuRegister::Rdx]);
}

int KernelExports::PosixPthreadRwlockInit(HLE::CpuContext& ctx) {
    return InitRwlockStorage(ctx, 0);
}

int KernelExports::PthreadRwlockDestroy(HLE::CpuContext& ctx) {
    const uint64_t storageAddress = ctx[HLE::CpuRegister::Rdi];
    if (storageAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    uint64_t objectAddress = 0;
    if (!ReadHandle(ctx, storageAddress, objectAddress)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    std::shared_ptr<HostRwlock> rwlock;
    {
        std::lock_guard<std::mutex> syncLock(g_syncMutex);
        auto found = g_rwlocks.find(objectAddress);
        if (found == g_rwlocks.end()) {
            return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
        }
        rwlock = found->second;
        std::lock_guard<std::mutex> stateLock(rwlock->gate);
        if (rwlock->hasWriter || rwlock->readerCount != 0 || rwlock->waitingWriters != 0) {
            return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_BUSY);
        }
        g_rwlocks.erase(found);
    }
    if (!ctx.TryWriteUInt64(storageAddress, 0)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    if (!rwlock->name.empty()) {
        HLE::HleDiagnostics::WriteInfo(HLE::HleDiagnostic::Synchronization,
            "scePthreadRwlockDestroy name='" + rwlock->name + "'");
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadRwlockRdlock(HLE::CpuContext& ctx) {
    const uint64_t storageAddress = ctx[HLE::CpuRegister::Rdi];
    if (storageAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    uint64_t objectAddress = 0;
    std::shared_ptr<HostRwlock> rwlock;
    bool memoryFault = false;
    if (!ResolveRwlockObject(ctx, storageAddress, true, objectAddress, rwlock, memoryFault)) {
        return ReturnError(ctx, memoryFault ? HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT
                                           : HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    }
    const uint64_t current = CurrentGuestThread();
    std::unique_lock<std::mutex> lock(rwlock->gate);
    if (rwlock->hasWriter && rwlock->writerThread == current) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_DEADLOCK);
    }
    const auto canAcquire = [&] {
        if (rwlock->hasWriter) return false;
        if (rwlock->waitingWriters == 0) return true;
        // An existing reader may re-enter while a writer waits.
        return rwlock->readers.find(current) != rwlock->readers.end();
    };
    if (!WaitCancellable(ctx, rwlock->condition, lock, canAcquire)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED);
    }
    ++rwlock->readerCount;
    ++rwlock->readers[current];
    return ReturnOk(ctx);
}

int KernelExports::PthreadRwlockTryrdlock(HLE::CpuContext& ctx) {
    const uint64_t storageAddress = ctx[HLE::CpuRegister::Rdi];
    if (storageAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    uint64_t objectAddress = 0;
    std::shared_ptr<HostRwlock> rwlock;
    bool memoryFault = false;
    if (!ResolveRwlockObject(ctx, storageAddress, true, objectAddress, rwlock, memoryFault)) {
        return ReturnError(ctx, memoryFault ? HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT
                                           : HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    }
    const uint64_t current = CurrentGuestThread();
    std::lock_guard<std::mutex> lock(rwlock->gate);
    if (rwlock->hasWriter && rwlock->writerThread == current) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_DEADLOCK);
    }
    const bool alreadyReader = rwlock->readers.find(current) != rwlock->readers.end();
    if (rwlock->hasWriter || (rwlock->waitingWriters > 0 && !alreadyReader)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_BUSY);
    }
    ++rwlock->readerCount;
    ++rwlock->readers[current];
    return ReturnOk(ctx);
}

int KernelExports::PthreadRwlockWrlock(HLE::CpuContext& ctx) {
    const uint64_t storageAddress = ctx[HLE::CpuRegister::Rdi];
    if (storageAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    uint64_t objectAddress = 0;
    std::shared_ptr<HostRwlock> rwlock;
    bool memoryFault = false;
    if (!ResolveRwlockObject(ctx, storageAddress, true, objectAddress, rwlock, memoryFault)) {
        return ReturnError(ctx, memoryFault ? HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT
                                           : HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    }
    const uint64_t current = CurrentGuestThread();
    std::unique_lock<std::mutex> lock(rwlock->gate);
    if ((rwlock->hasWriter && rwlock->writerThread == current) ||
        rwlock->readers.find(current) != rwlock->readers.end()) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_DEADLOCK);
    }
    const auto canAcquire = [&] { return !rwlock->hasWriter && rwlock->readerCount == 0; };
    if (!canAcquire()) {
        ++rwlock->waitingWriters;
        const bool acquired = WaitCancellable(ctx, rwlock->condition, lock, canAcquire);
        --rwlock->waitingWriters;
        if (!acquired) {
            rwlock->condition.notify_all();
            return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED);
        }
    }
    rwlock->hasWriter = true;
    rwlock->writerThread = current;
    return ReturnOk(ctx);
}

int KernelExports::PthreadRwlockTrywrlock(HLE::CpuContext& ctx) {
    const uint64_t storageAddress = ctx[HLE::CpuRegister::Rdi];
    if (storageAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    uint64_t objectAddress = 0;
    std::shared_ptr<HostRwlock> rwlock;
    bool memoryFault = false;
    if (!ResolveRwlockObject(ctx, storageAddress, true, objectAddress, rwlock, memoryFault)) {
        return ReturnError(ctx, memoryFault ? HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT
                                           : HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    }
    const uint64_t current = CurrentGuestThread();
    std::lock_guard<std::mutex> lock(rwlock->gate);
    if ((rwlock->hasWriter && rwlock->writerThread == current) ||
        rwlock->readers.find(current) != rwlock->readers.end()) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_DEADLOCK);
    }
    if (rwlock->hasWriter || rwlock->readerCount != 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_BUSY);
    }
    rwlock->hasWriter = true;
    rwlock->writerThread = current;
    return ReturnOk(ctx);
}

int KernelExports::PthreadRwlockUnlock(HLE::CpuContext& ctx) {
    const uint64_t storageAddress = ctx[HLE::CpuRegister::Rdi];
    if (storageAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    uint64_t objectAddress = 0;
    std::shared_ptr<HostRwlock> rwlock;
    bool memoryFault = false;
    if (!ResolveRwlockObject(ctx, storageAddress, false, objectAddress, rwlock, memoryFault)) {
        return ReturnError(ctx, memoryFault ? HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT
                                           : HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    }
    const uint64_t current = CurrentGuestThread();
    std::lock_guard<std::mutex> lock(rwlock->gate);
    if (rwlock->hasWriter && rwlock->writerThread == current) {
        rwlock->hasWriter = false;
        rwlock->writerThread = 0;
        rwlock->condition.notify_all();
        return ReturnOk(ctx);
    }
    auto reader = rwlock->readers.find(current);
    if (reader == rwlock->readers.end()) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_PERMISSION_DENIED);
    }
    --rwlock->readerCount;
    if (--reader->second == 0) rwlock->readers.erase(reader);
    if (rwlock->readerCount == 0 || rwlock->waitingWriters > 0) {
        rwlock->condition.notify_all();
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadCondattrInit(HLE::CpuContext& ctx) {
    const uint64_t attrAddress = ctx[HLE::CpuRegister::Rdi];
    if (attrAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    // shadPS4 allocates a small struct {int c_pshared; u32 c_clockid} and stores
    // its pointer in *attr. The arena cell is zeroed, which is the shadPS4
    // default: pshared 0, clock id 0 (Realtime).
    uint64_t attrPointer = 0;
    if (!AllocateSyncObject(ctx, attrPointer)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_condAttrs.insert(attrPointer);
    }
    if (!ctx.TryWriteUInt64(attrAddress, attrPointer)) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_condAttrs.erase(attrPointer);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadCondattrDestroy(HLE::CpuContext& ctx) {
    const uint64_t attrAddress = ctx[HLE::CpuRegister::Rdi];
    // shadPS4 returns POSIX_EINVAL (22) when the pointer argument or the stored
    // pointer is null, and clears *attr on success.
    if (attrAddress == 0) {
        ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(kPosixEinval));
        return kPosixEinval;
    }
    uint64_t attrPointer = 0;
    if (!ctx.TryReadUInt64(attrAddress, attrPointer)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    if (attrPointer == 0) {
        ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(kPosixEinval));
        return kPosixEinval;
    }
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_condAttrs.erase(attrPointer);
    }
    if (!ctx.TryWriteUInt64(attrAddress, 0)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadOnce(HLE::CpuContext& ctx) {
    const uint64_t controlAddress = ctx[HLE::CpuRegister::Rdi];
    const uint64_t initRoutine = ctx[HLE::CpuRegister::Rsi];
    const uint64_t initArgument = ctx[HLE::CpuRegister::Rdx];
    if (controlAddress == 0 || initRoutine == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    uint32_t controlState = 0;
    if (!ctx.TryReadUInt32(controlAddress, controlState)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    if (controlState == kPthreadOnceDone) return ReturnOk(ctx);
    if (controlState > kPthreadOnceWait) {
        ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(kPosixEinval));
        return kPosixEinval;
    }
    std::shared_ptr<HostOnceGate> once;
    {
        std::lock_guard<std::mutex> lock(g_onceGatesMutex);
        auto& entry = g_onceGates[controlAddress];
        if (!entry) entry = std::make_shared<HostOnceGate>();
        once = entry;
    }
    {
        std::unique_lock<std::mutex> lock(once->gate);
        for (;;) {
            uint32_t observed = 0;
            if (!ctx.TryReadUInt32(controlAddress, observed)) {
                return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
            }
            if (observed == kPthreadOnceDone || once->state == kPthreadOnceDone) {
                return ReturnOk(ctx);
            }
            if (observed > kPthreadOnceWait) {
                ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(kPosixEinval));
                return kPosixEinval;
            }
            if (ctx.IsCancellationRequested()) {
                return ReturnError(ctx, static_cast<HLE::OrbisGen2Result>(0x80020023));
            }
            if (observed == kPthreadOnceInProgress || observed == kPthreadOnceWait ||
                once->state == kPthreadOnceInProgress || once->state == kPthreadOnceWait) {
                // Another caller owns initialization. Publish Wait (3) to the
                // guest block and wait until the owner finishes (Done) or
                // resets the block (NeverDone, for example after a failure).
                once->state = kPthreadOnceWait;
                if (observed != kPthreadOnceWait &&
                    !ctx.TryWriteUInt32(controlAddress, kPthreadOnceWait)) {
                    return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
                }
                if (!WaitCancellable(ctx, once->condition, lock, [&] {
                        return once->state == kPthreadOnceDone ||
                               once->state == kPthreadOnceNeverDone;
                    })) {
                    return ReturnError(ctx, static_cast<HLE::OrbisGen2Result>(0x80020023));
                }
                continue;
            }
            // NeverDone (0) -> InProgress (2): this caller owns initialization.
            // Only the state word at +0 is touched; the mutex pointer at +8 is
            // guest storage and stays unchanged.
            if (!ctx.TryWriteUInt32(controlAddress, kPthreadOnceInProgress)) {
                return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
            }
            once->state = kPthreadOnceInProgress;
            break;
        }
    }
    // Release the gate before the guest call. Waiters poll with a short timeout
    // and can observe cancellation while the initializer runs.
    auto scheduler = HLE::GuestThreadExecution::GetScheduler();
    bool completed = false;
    std::string error;
    if (scheduler) completed = scheduler->TryCallGuestFunction(
        ctx, initRoutine, initArgument, error);
    else error = "no guest thread scheduler is installed";
    {
        std::lock_guard<std::mutex> lock(once->gate);
        if (!completed) {
            once->state = kPthreadOnceNeverDone;
            (void)ctx.TryWriteUInt32(controlAddress, kPthreadOnceNeverDone);
        } else {
            once->state = kPthreadOnceDone;
            (void)ctx.TryWriteUInt32(controlAddress, kPthreadOnceDone);
        }
        once->condition.notify_all();
    }
    if (!completed) {
        HLE::HleDiagnostics::Write(HLE::HleDiagnostic::HandlerFailure,
            "scePthreadOnce init routine failed: " + error);
        // SCE_KERNEL_ERROR_TRY_AGAIN: the routine did not complete; a later
        // call can try again.
        return ReturnError(ctx, static_cast<HLE::OrbisGen2Result>(0x80020023));
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadRwlockattrInit(HLE::CpuContext& ctx) {
    const uint64_t attrAddress = ctx[HLE::CpuRegister::Rdi];
    if (attrAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    const uint64_t attrHandle = AllocateSyncHandle();
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_rwlockAttrs[attrHandle] = 1; // Kyty defaults the rwlock attr type to 1.
    }
    if (!ctx.TryWriteUInt64(attrAddress, attrHandle)) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_rwlockAttrs.erase(attrHandle);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadRwlockattrDestroy(HLE::CpuContext& ctx) {
    const uint64_t attrAddress = ctx[HLE::CpuRegister::Rdi];
    if (attrAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    uint64_t attrHandle = 0;
    if (!ctx.TryReadUInt64(attrAddress, attrHandle)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    if (attrHandle != 0) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_rwlockAttrs.erase(attrHandle);
    }
    if (!ctx.TryWriteUInt64(attrAddress, 0)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadRwlockattrSettype(HLE::CpuContext& ctx) {
    const uint64_t attrAddress = ctx[HLE::CpuRegister::Rdi];
    const int32_t type = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    if (attrAddress == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    if (type < 0 || type > 2) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    uint64_t attrHandle = 0;
    if (!ctx.TryReadUInt64(attrAddress, attrHandle)) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    if (attrHandle == 0) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    }
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        auto found = g_rwlockAttrs.find(attrHandle);
        if (found == g_rwlockAttrs.end()) {
            return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
        }
        found->second = type;
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadCondInit(HLE::CpuContext& ctx) {
    const uint64_t address = ctx[HLE::CpuRegister::Rdi];
    if (address == 0) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    uint64_t objectAddress = 0;
    if (!AllocateSyncObject(ctx, objectAddress))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    auto condition = std::make_shared<HostCond>();
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_conditions[objectAddress] = condition;
    }
    if (!ctx.TryWriteUInt64(address, objectAddress)) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_conditions.erase(objectAddress);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadCondDestroy(HLE::CpuContext& ctx) {
    uint64_t objectAddress = 0;
    if (!ReadHandle(ctx, ctx[HLE::CpuRegister::Rdi], objectAddress))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    std::lock_guard<std::mutex> lock(g_syncMutex);
    // Existing destroy semantics leave the caller's storage bytes unchanged.
    // Invalidating the object mapping makes any later operation return NOT_FOUND.
    if (g_conditions.erase(objectAddress) == 0)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    return ReturnOk(ctx);
}

int KernelExports::PthreadCondWait(HLE::CpuContext& ctx) {
    uint64_t conditionObject = 0;
    uint64_t mutexObject = 0;
    if (!ReadHandle(ctx, ctx[HLE::CpuRegister::Rsi], mutexObject) ||
        !ResolveCondObject(ctx, ctx[HLE::CpuRegister::Rdi], conditionObject))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    auto condition = FindCond(conditionObject);
    auto mutex = FindMutex(mutexObject);
    if (!condition || !mutex) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    std::unique_lock<std::mutex> conditionLock(condition->gate);
    const uint64_t observed = condition->sequence;
    mutex->recursion.store(0, std::memory_order_relaxed);
    mutex->owner.store(0, std::memory_order_release);
    mutex->host.unlock();
    const bool woken = WaitCancellable(ctx, condition->condition, conditionLock,
        [&] { return condition->sequence != observed; });
    conditionLock.unlock();
    mutex->host.lock();
    mutex->recursion.store(1, std::memory_order_relaxed);
    mutex->owner.store(CurrentGuestThread(), std::memory_order_release);
    if (!woken)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED);
    return ReturnOk(ctx);
}

int KernelExports::PthreadCondSignal(HLE::CpuContext& ctx) {
    uint64_t objectAddress = 0;
    if (!ResolveCondObject(ctx, ctx[HLE::CpuRegister::Rdi], objectAddress))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    auto condition = FindCond(objectAddress);
    if (!condition) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    {
        std::lock_guard<std::mutex> lock(condition->gate);
        ++condition->sequence;
    }
    condition->condition.notify_one();
    return ReturnOk(ctx);
}

int KernelExports::PthreadCondBroadcast(HLE::CpuContext& ctx) {
    uint64_t objectAddress = 0;
    if (!ResolveCondObject(ctx, ctx[HLE::CpuRegister::Rdi], objectAddress))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    auto condition = FindCond(objectAddress);
    if (!condition) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    {
        std::lock_guard<std::mutex> lock(condition->gate);
        ++condition->sequence;
    }
    condition->condition.notify_all();
    return ReturnOk(ctx);
}

int KernelExports::PthreadCondTimedwaitCore(HLE::CpuContext& ctx,
    std::chrono::steady_clock::time_point deadline, bool posixStyle) {
    const auto fail = [&](HLE::OrbisGen2Result result, int posixError) {
        if (posixStyle) return ctx.SetReturn(posixError);
        return ReturnError(ctx, result);
    };
    const uint64_t conditionAddress = ctx[HLE::CpuRegister::Rdi];
    const uint64_t mutexAddress = ctx[HLE::CpuRegister::Rsi];
    if (conditionAddress == 0 || mutexAddress == 0)
        return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT, kPosixEinval);
    uint64_t mutexObject = 0;
    uint64_t conditionObject = 0;
    if (!ReadHandle(ctx, mutexAddress, mutexObject) ||
        !ResolveCondObject(ctx, conditionAddress, conditionObject))
        return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT, kPosixEfault);
    auto condition = FindCond(conditionObject);
    auto mutex = FindMutex(mutexObject);
    if (!condition || !mutex)
        return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND, kPosixEinval);
    std::unique_lock<std::mutex> conditionLock(condition->gate);
    const uint64_t observed = condition->sequence;
    mutex->recursion.store(0, std::memory_order_relaxed);
    mutex->owner.store(0, std::memory_order_release);
    mutex->host.unlock();
    bool timedOut = false;
    bool cancelled = false;
    while (condition->sequence == observed) {
        if (ctx.IsCancellationRequested()) {
            cancelled = true;
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timedOut = true;
            break;
        }
        // Wake at least every 20 ms so cancellation stays responsive when the
        // guest passes a long timeout.
        const auto sliceEnd = (std::min)(deadline, now + std::chrono::milliseconds(20));
        if (condition->condition.wait_until(conditionLock, sliceEnd) ==
                std::cv_status::timeout && condition->sequence == observed &&
            std::chrono::steady_clock::now() >= deadline) {
            timedOut = true;
            break;
        }
    }
    const bool woken = condition->sequence != observed;
    conditionLock.unlock();
    mutex->host.lock();
    mutex->recursion.store(1, std::memory_order_relaxed);
    mutex->owner.store(CurrentGuestThread(), std::memory_order_release);
    if (woken) return ReturnOk(ctx);
    if (timedOut && !cancelled)
        return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_TIMED_OUT, kPosixEtimedout);
    return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED, kPosixEintr);
}

int KernelExports::PthreadCondTimedwait(HLE::CpuContext& ctx) {
    const uint64_t timeoutAddress = ctx[HLE::CpuRegister::Rdx];
    if (timeoutAddress == 0) return ctx.SetReturn(kPosixEinval);
    uint64_t seconds = 0;
    uint64_t nanoseconds = 0;
    if (!ctx.TryReadUInt64(timeoutAddress, seconds) ||
        !ctx.TryReadUInt64(timeoutAddress + sizeof(uint64_t), nanoseconds))
        return ctx.SetReturn(kPosixEfault);
    if (nanoseconds >= 1000000000ULL) return ctx.SetReturn(kPosixEinval);
    // pthread_cond_timedwait uses CLOCK_REALTIME. Layra's condition attributes
    // do not select another clock yet, so the deadline is matched against
    // system_clock and then converted to a steady_clock span.
    const auto systemNow = std::chrono::system_clock::now();
    const auto steadyNow = std::chrono::steady_clock::now();
    constexpr uint64_t kMaxWaitSeconds = 365ULL * 24ULL * 3600ULL;
    const int64_t nowSeconds = std::chrono::duration_cast<std::chrono::seconds>(
        systemNow.time_since_epoch()).count();
    auto deadline = steadyNow;
    if (seconds > static_cast<uint64_t>(nowSeconds + static_cast<int64_t>(kMaxWaitSeconds))) {
        // Treat far-future deadlines as an effectively infinite wait.
        deadline = steadyNow + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::hours(24 * 365));
    } else {
        const auto absolute = std::chrono::system_clock::time_point(
            std::chrono::duration_cast<std::chrono::system_clock::duration>(
                std::chrono::seconds(static_cast<int64_t>(seconds)) +
                std::chrono::nanoseconds(static_cast<int64_t>(nanoseconds))));
        const auto remaining = absolute - systemNow;
        if (remaining > std::chrono::system_clock::duration::zero()) {
            deadline = steadyNow + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                remaining);
        }
    }
    return PthreadCondTimedwaitCore(ctx, deadline, true);
}

int KernelExports::PthreadSceCondTimedwait(HLE::CpuContext& ctx) {
    // scePthreadCondTimedwait takes a relative timeout in microseconds.
    const uint64_t microseconds = static_cast<uint32_t>(ctx[HLE::CpuRegister::Rdx]);
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::microseconds(microseconds);
    return PthreadCondTimedwaitCore(ctx, deadline, false);
}

int KernelExports::PthreadGetthreadid(HLE::CpuContext& ctx) {
    // scePthreadGetthreadid and pthread_getthreadid_np take no arguments and
    // return the calling thread's id.
    ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint32_t>(CurrentGuestThread()));
    return 0;
}

int KernelExports::PosixPthreadSetprio(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const int32_t priority = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    if (handle == 0) return ctx.SetReturn(kPosixEinval);
    {
        std::lock_guard<std::mutex> lock(g_dynamicSymbolMutex);
        g_threadPriorities[handle] = priority;
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadKeyCreateCore(HLE::CpuContext& ctx, bool posixStyle) {
    const auto fail = [&](HLE::OrbisGen2Result result, int posixError) {
        if (posixStyle) return ctx.SetReturn(posixError);
        return ReturnError(ctx, result);
    };
    const uint64_t keyAddress = ctx[HLE::CpuRegister::Rdi];
    const uint64_t destructor = ctx[HLE::CpuRegister::Rsi];
    if (keyAddress == 0)
        return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT, kPosixEinval);
    bool allocated = false;
    uint32_t createdKey = 0;
    {
        std::lock_guard<std::mutex> lock(g_pthreadKeyMutex);
        for (uint32_t index = 0; index < kMaxPthreadKeys; ++index) {
            if (g_pthreadKeys[index].sequence != 0) continue;
            createdKey = index;
            g_pthreadKeys[index].destructor = destructor;
            g_pthreadKeys[index].sequence = ++g_pthreadKeySequence;
            allocated = true;
            break;
        }
    }
    if (!allocated)
        return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_TRY_AGAIN, kPosixEagain);
    if (!ctx.Memory().TryWrite(keyAddress,
            reinterpret_cast<const uint8_t*>(&createdKey), sizeof(createdKey))) {
        std::lock_guard<std::mutex> lock(g_pthreadKeyMutex);
        g_pthreadKeys[createdKey] = {};
        return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT, kPosixEfault);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadKeyCreate(HLE::CpuContext& ctx) {
    return PthreadKeyCreateCore(ctx, false);
}

int KernelExports::PosixPthreadKeyCreate(HLE::CpuContext& ctx) {
    return PthreadKeyCreateCore(ctx, true);
}

int KernelExports::PthreadKeyDeleteCore(HLE::CpuContext& ctx, bool posixStyle) {
    const auto fail = [&](HLE::OrbisGen2Result result, int posixError) {
        if (posixStyle) return ctx.SetReturn(posixError);
        return ReturnError(ctx, result);
    };
    const uint32_t key = static_cast<uint32_t>(ctx[HLE::CpuRegister::Rdi]);
    if (key >= kMaxPthreadKeys)
        return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT, kPosixEinval);
    {
        std::lock_guard<std::mutex> lock(g_pthreadKeyMutex);
        if (g_pthreadKeys[key].sequence == 0)
            return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT, kPosixEinval);
        g_pthreadKeys[key] = {};
        for (auto& thread : g_pthreadSpecific) thread.second.erase(key);
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadKeyDelete(HLE::CpuContext& ctx) {
    return PthreadKeyDeleteCore(ctx, false);
}

int KernelExports::PosixPthreadKeyDelete(HLE::CpuContext& ctx) {
    return PthreadKeyDeleteCore(ctx, true);
}

int KernelExports::PthreadGetspecific(HLE::CpuContext& ctx) {
    const uint32_t key = static_cast<uint32_t>(ctx[HLE::CpuRegister::Rdi]);
    uint64_t value = 0;
    if (key < kMaxPthreadKeys) {
        std::lock_guard<std::mutex> lock(g_pthreadKeyMutex);
        const uint64_t sequence = g_pthreadKeys[key].sequence;
        if (sequence != 0) {
            const auto thread = g_pthreadSpecific.find(CurrentGuestThread());
            if (thread != g_pthreadSpecific.end()) {
                const auto entry = thread->second.find(key);
                if (entry != thread->second.end() && entry->second.sequence == sequence)
                    value = entry->second.value;
            }
        }
    }
    ctx.SetReg(HLE::CpuRegister::Rax, value);
    return 0;
}

int KernelExports::PthreadSetspecificCore(HLE::CpuContext& ctx, bool posixStyle) {
    const auto fail = [&](HLE::OrbisGen2Result result, int posixError) {
        if (posixStyle) return ctx.SetReturn(posixError);
        return ReturnError(ctx, result);
    };
    const uint32_t key = static_cast<uint32_t>(ctx[HLE::CpuRegister::Rdi]);
    const uint64_t value = ctx[HLE::CpuRegister::Rsi];
    if (key >= kMaxPthreadKeys)
        return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT, kPosixEinval);
    {
        std::lock_guard<std::mutex> lock(g_pthreadKeyMutex);
        const uint64_t sequence = g_pthreadKeys[key].sequence;
        if (sequence == 0)
            return fail(HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT, kPosixEinval);
        g_pthreadSpecific[CurrentGuestThread()][key] = PthreadSpecificValue{sequence, value};
    }
    return ReturnOk(ctx);
}

int KernelExports::PthreadSetspecific(HLE::CpuContext& ctx) {
    return PthreadSetspecificCore(ctx, false);
}

int KernelExports::PosixPthreadSetspecific(HLE::CpuContext& ctx) {
    return PthreadSetspecificCore(ctx, true);
}

int KernelExports::KernelCreateSema(HLE::CpuContext& ctx) {
    const uint64_t outAddress = ctx[HLE::CpuRegister::Rdi];
    const int32_t initialCount = static_cast<int32_t>(ctx[HLE::CpuRegister::Rcx]);
    const int32_t maximum = static_cast<int32_t>(ctx[HLE::CpuRegister::R8]);
    if (outAddress == 0 || initialCount < 0 || maximum <= 0 || initialCount > maximum)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    auto semaphore = std::make_shared<HostSema>();
    semaphore->count = initialCount;
    semaphore->maximum = maximum;
    const uint64_t handle = AllocateSyncHandle();
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_semaphores[handle] = semaphore;
    }
    if (!ctx.TryWriteUInt64(outAddress, handle)) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_semaphores.erase(handle);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    return ReturnOk(ctx);
}

int KernelExports::KernelWaitSema(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const int32_t needCount = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    auto semaphore = FindSema(handle);
    if (!semaphore) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    if (needCount < 1 || needCount > semaphore->maximum)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    std::unique_lock<std::mutex> lock(semaphore->gate);
    if (!WaitCancellable(ctx, semaphore->condition, lock,
                         [&] { return semaphore->count >= needCount; }))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED);
    semaphore->count -= needCount;
    return ReturnOk(ctx);
}

int KernelExports::KernelPollSema(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const int32_t needCount = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    auto semaphore = FindSema(handle);
    if (!semaphore) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    std::lock_guard<std::mutex> lock(semaphore->gate);
    if (semaphore->count < needCount) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_TRY_AGAIN);
    semaphore->count -= needCount;
    return ReturnOk(ctx);
}

int KernelExports::KernelSignalSema(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const int32_t count = (std::max)(1, static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]));
    auto semaphore = FindSema(handle);
    if (!semaphore) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    {
        std::lock_guard<std::mutex> lock(semaphore->gate);
        semaphore->count = (std::min)(static_cast<int64_t>(semaphore->maximum),
            semaphore->count + count);
    }
    semaphore->condition.notify_all();
    return ReturnOk(ctx);
}

int KernelExports::KernelDeleteSema(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    std::lock_guard<std::mutex> lock(g_syncMutex);
    if (g_semaphores.erase(handle) == 0)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    return ReturnOk(ctx);
}

int KernelExports::PosixSemInit(HLE::CpuContext& ctx) {
    const uint64_t semaphoreAddress = ctx[HLE::CpuRegister::Rdi];
    const uint64_t initialCount = ctx[HLE::CpuRegister::Rdx];
    if (semaphoreAddress == 0 ||
        initialCount > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
        return PosixFailure(ctx, kPosixEinval);
    }
    auto semaphore = std::make_shared<HostSema>();
    semaphore->count = static_cast<int64_t>(initialCount);
    semaphore->maximum = std::numeric_limits<int32_t>::max();
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_posixSemaphores[semaphoreAddress] = std::move(semaphore);
    }
    return ReturnOk(ctx);
}

int KernelExports::PosixSemWait(HLE::CpuContext& ctx) {
    const uint64_t semaphoreAddress = ctx[HLE::CpuRegister::Rdi];
    std::shared_ptr<HostSema> semaphore;
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        const auto found = g_posixSemaphores.find(semaphoreAddress);
        if (found != g_posixSemaphores.end()) semaphore = found->second;
    }
    if (!semaphore) return PosixFailure(ctx, kPosixEinval);
    std::unique_lock<std::mutex> lock(semaphore->gate);
    if (!WaitCancellable(ctx, semaphore->condition, lock,
                         [&] { return semaphore->count > 0; })) {
        return PosixFailure(ctx, kPosixEintr);
    }
    --semaphore->count;
    return ReturnOk(ctx);
}

int KernelExports::PosixSemPost(HLE::CpuContext& ctx) {
    const uint64_t semaphoreAddress = ctx[HLE::CpuRegister::Rdi];
    std::shared_ptr<HostSema> semaphore;
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        const auto found = g_posixSemaphores.find(semaphoreAddress);
        if (found != g_posixSemaphores.end()) semaphore = found->second;
    }
    if (!semaphore) return PosixFailure(ctx, kPosixEinval);
    {
        std::lock_guard<std::mutex> lock(semaphore->gate);
        semaphore->count = (std::min)(static_cast<int64_t>(semaphore->maximum),
            semaphore->count + 1);
    }
    semaphore->condition.notify_one();
    return ReturnOk(ctx);
}

int KernelExports::PosixSemDestroy(HLE::CpuContext& ctx) {
    const uint64_t semaphoreAddress = ctx[HLE::CpuRegister::Rdi];
    std::lock_guard<std::mutex> lock(g_syncMutex);
    if (g_posixSemaphores.erase(semaphoreAddress) == 0)
        return PosixFailure(ctx, kPosixEinval);
    return ReturnOk(ctx);
}

int KernelExports::KernelCreateEventFlag(HLE::CpuContext& ctx) {
    const uint64_t outAddress = ctx[HLE::CpuRegister::Rdi];
    const uint64_t initialBits = ctx[HLE::CpuRegister::Rcx];
    if (outAddress == 0) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    auto flag = std::make_shared<HostEventFlag>();
    flag->bits = initialBits;
    const uint64_t handle = AllocateSyncHandle();
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_eventFlags[handle] = flag;
    }
    if (!ctx.TryWriteUInt64(outAddress, handle)) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_eventFlags.erase(handle);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    return ReturnOk(ctx);
}

int KernelExports::KernelDeleteEventFlag(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    std::lock_guard<std::mutex> lock(g_syncMutex);
    if (g_eventFlags.erase(handle) == 0)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    return ReturnOk(ctx);
}

int KernelExports::KernelSetEventFlag(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const uint64_t bits = ctx[HLE::CpuRegister::Rsi];
    auto flag = FindEventFlag(handle);
    if (!flag) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    {
        std::lock_guard<std::mutex> lock(flag->gate);
        flag->bits |= bits;
    }
    flag->condition.notify_all();
    return ReturnOk(ctx);
}

int KernelExports::KernelClearEventFlag(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const uint64_t bits = ctx[HLE::CpuRegister::Rsi];
    auto flag = FindEventFlag(handle);
    if (!flag) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    {
        std::lock_guard<std::mutex> lock(flag->gate);
        flag->bits &= ~bits;
    }
    flag->condition.notify_all();
    return ReturnOk(ctx);
}

namespace {
bool EventConditionSatisfied(uint64_t current, uint64_t requested, uint32_t waitMode) {
    if ((waitMode & 0x0F) == kEventWaitOr) return (current & requested) != 0;
    return (current & requested) == requested;
}

int WaitEventFlagCore(HLE::CpuContext& ctx, bool pollOnly) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const uint64_t requested = ctx[HLE::CpuRegister::Rsi];
    const uint32_t waitMode = static_cast<uint32_t>(ctx[HLE::CpuRegister::Rdx]);
    const uint64_t outBitsAddress = ctx[HLE::CpuRegister::Rcx];
    auto flag = FindEventFlag(handle);
    if (!flag) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    std::unique_lock<std::mutex> lock(flag->gate);
    if (pollOnly) {
        if (!EventConditionSatisfied(flag->bits, requested, waitMode))
            return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_TIMED_OUT);
    } else if (!WaitCancellable(ctx, flag->condition, lock, [&] {
                   return EventConditionSatisfied(flag->bits, requested, waitMode);
               })) {
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED);
    }
    const uint64_t observed = flag->bits;
    if ((waitMode & kEventClearPattern) != 0) flag->bits &= ~requested;
    else if ((waitMode & kEventClearAll) != 0) flag->bits &= ~requested;
    lock.unlock();
    if (outBitsAddress != 0 && !ctx.TryWriteUInt64(outBitsAddress, observed))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    return ReturnOk(ctx);
}
} // namespace

int KernelExports::KernelWaitEventFlag(HLE::CpuContext& ctx) {
    return WaitEventFlagCore(ctx, false);
}

int KernelExports::KernelPollEventFlag(HLE::CpuContext& ctx) {
    return WaitEventFlagCore(ctx, true);
}

namespace {
uint64_t EqueueUserEventIdent(const HLE::CpuContext& ctx) {
    // The user event id is an int stored in a uintptr_t ident, so -1 becomes
    // 0xFFFFFFFFFFFFFFFF (SharpEmu KernelEventQueueCompatExports.cs).
    return static_cast<uint64_t>(static_cast<int64_t>(
        static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi])));
}

void QueueEqueueEventLocked(HostEqueue& equeue, const EqueueEvent& event) {
    for (auto& pending : equeue.pending) {
        if (pending.ident != event.ident || pending.filter != event.filter) continue;
        if (event.filter == kEqueueFilterUser) {
            pending = event;
        } else {
            const uint32_t fflags = (std::max)(pending.fflags + 1, event.fflags);
            pending = event;
            pending.fflags = fflags;
        }
        return;
    }
    equeue.pending.push_back(event);
}

void FireDueHrTimersLocked(HostEqueue& equeue, std::chrono::steady_clock::time_point now) {
    std::vector<std::pair<uint64_t, int32_t>> due;
    for (const auto& [key, timer] : equeue.timers) {
        if (timer.deadline <= now) due.push_back(key);
    }
    for (const auto& key : due) {
        const auto found = equeue.timers.find(key);
        if (found == equeue.timers.end()) continue;
        const HrTimerRecord timer = found->second;
        equeue.timers.erase(found);
        const uint64_t ident = static_cast<uint32_t>(key.second);
        equeue.registrations.erase({ident, kEqueueFilterHrTimer});
        EqueueEvent event;
        event.ident = ident;
        event.filter = kEqueueFilterHrTimer;
        event.flags = static_cast<uint16_t>(kEqueueFlagOneShot | kEqueueFlagClear);
        event.data = 1;
        event.userData = timer.userData;
        QueueEqueueEventLocked(equeue, event);
    }
}

std::optional<std::chrono::steady_clock::time_point> NextHrTimerDeadlineLocked(
    const HostEqueue& equeue) {
    if (equeue.timers.empty()) return std::nullopt;
    auto next = equeue.timers.begin()->second.deadline;
    for (const auto& [key, timer] : equeue.timers) {
        (void)key;
        if (timer.deadline < next) next = timer.deadline;
    }
    return next;
}

bool WriteEqueueEvent(HLE::CpuContext& ctx, uint64_t address, const EqueueEvent& event) {
    uint8_t raw[0x20]{};
    std::memcpy(raw + 0x00, &event.ident, sizeof(event.ident));
    std::memcpy(raw + 0x08, &event.filter, sizeof(event.filter));
    std::memcpy(raw + 0x0A, &event.flags, sizeof(event.flags));
    std::memcpy(raw + 0x0C, &event.fflags, sizeof(event.fflags));
    std::memcpy(raw + 0x10, &event.data, sizeof(event.data));
    std::memcpy(raw + 0x18, &event.userData, sizeof(event.userData));
    return ctx.Memory().TryWrite(address, raw, sizeof(raw));
}

int DequeueEqueueEventsLocked(HLE::CpuContext& ctx, HostEqueue& equeue,
                              uint64_t eventsAddress, size_t capacity) {
    FireDueHrTimersLocked(equeue, std::chrono::steady_clock::now());
    if (equeue.deleted) return 0;
    const size_t count = (std::min)(capacity, equeue.pending.size());
    std::vector<EqueueEvent> reserved;
    reserved.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        reserved.push_back(equeue.pending.front());
        equeue.pending.pop_front();
    }
    int delivered = 0;
    for (const auto& event : reserved) {
        if (!WriteEqueueEvent(ctx, eventsAddress + static_cast<uint64_t>(delivered) * 0x20, event)) break;
        ++delivered;
    }
    for (int i = 0; i < delivered; ++i) {
        if ((reserved[static_cast<size_t>(i)].flags & kEqueueFlagClear) == 0)
            equeue.pending.push_back(reserved[static_cast<size_t>(i)]);
    }
    return delivered;
}

uint64_t ReadEventU64(HLE::CpuContext& ctx, uint64_t address, uint64_t offset) {
    uint64_t value = 0;
    if (address != 0) ctx.TryReadUInt64(address + offset, value);
    return value;
}

uint32_t ReadEventU32(HLE::CpuContext& ctx, uint64_t address, uint64_t offset) {
    uint32_t value = 0;
    if (address != 0) ctx.TryReadUInt32(address + offset, value);
    return value;
}

uint16_t ReadEventU16(HLE::CpuContext& ctx, uint64_t address, uint64_t offset) {
    if (address == 0) return 0;
    uint16_t value = 0;
    uint8_t raw[2]{};
    if (ctx.Memory().TryRead(address + offset, raw, sizeof(raw)))
        std::memcpy(&value, raw, sizeof(raw));
    return value;
}

int RegisterUserEventCore(HLE::CpuContext& ctx, bool edge) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const auto equeue = FindEqueue(handle);
    if (!equeue) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    const uint64_t ident = EqueueUserEventIdent(ctx);
    std::lock_guard<std::mutex> lock(equeue->gate);
    if (equeue->deleted) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    equeue->registrations[{ident, kEqueueFilterUser}] =
        EqueueRegistration{0, static_cast<uint16_t>(edge ? kEqueueFlagClear : 0)};
    return ReturnOk(ctx);
}

int DeleteUserEventCore(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const auto equeue = FindEqueue(handle);
    if (!equeue) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    const uint64_t ident = EqueueUserEventIdent(ctx);
    std::lock_guard<std::mutex> lock(equeue->gate);
    if (equeue->deleted) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    if (equeue->registrations.erase({ident, kEqueueFilterUser}) == 0)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    for (auto it = equeue->pending.begin(); it != equeue->pending.end();) {
        if (it->ident == ident && it->filter == kEqueueFilterUser) it = equeue->pending.erase(it);
        else ++it;
    }
    return ReturnOk(ctx);
}
} // namespace

int KernelExports::KernelCreateEqueue(HLE::CpuContext& ctx) {
    const uint64_t outAddress = ctx[HLE::CpuRegister::Rdi];
    const uint64_t nameAddress = ctx[HLE::CpuRegister::Rsi];
    if (outAddress == 0 || nameAddress == 0)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    std::string name;
    if (!ctx.TryReadNullTerminatedUtf8(nameAddress, 0x400, name))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    if (name.size() >= 32)
        return ReturnError(ctx, static_cast<HLE::OrbisGen2Result>(0x8002003Fu));
    auto equeue = std::make_shared<HostEqueue>();
    const uint64_t handle = AllocateSyncHandle();
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_equeues[handle] = equeue;
    }
    if (!ctx.TryWriteUInt64(outAddress, handle)) {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_equeues.erase(handle);
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    return ReturnOk(ctx);
}

int KernelExports::KernelDeleteEqueue(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    std::shared_ptr<HostEqueue> equeue;
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        auto found = g_equeues.find(handle);
        if (found == g_equeues.end())
            return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
        equeue = found->second;
        g_equeues.erase(found);
    }
    if (equeue) {
        std::lock_guard<std::mutex> lock(equeue->gate);
        equeue->deleted = true;
        equeue->condition.notify_all();
    }
    return ReturnOk(ctx);
}

int KernelExports::KernelAddUserEvent(HLE::CpuContext& ctx) {
    return RegisterUserEventCore(ctx, false);
}

int KernelExports::KernelAddUserEventEdge(HLE::CpuContext& ctx) {
    return RegisterUserEventCore(ctx, true);
}

int KernelExports::KernelTriggerUserEvent(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const auto equeue = FindEqueue(handle);
    if (!equeue) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    const uint64_t ident = EqueueUserEventIdent(ctx);
    const uint64_t userData = ctx[HLE::CpuRegister::Rdx];
    {
        std::lock_guard<std::mutex> lock(equeue->gate);
        if (equeue->deleted) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
        const auto found = equeue->registrations.find({ident, kEqueueFilterUser});
        if (found == equeue->registrations.end())
            return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
        EqueueEvent event;
        event.ident = ident;
        event.filter = kEqueueFilterUser;
        event.flags = found->second.flags;
        event.userData = userData;
        QueueEqueueEventLocked(*equeue, event);
    }
    equeue->condition.notify_all();
    return ReturnOk(ctx);
}

int KernelExports::KernelDeleteUserEvent(HLE::CpuContext& ctx) {
    return DeleteUserEventCore(ctx);
}

int KernelExports::KernelWaitEqueue(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const uint64_t eventsAddress = ctx[HLE::CpuRegister::Rsi];
    const int32_t requestedCapacity = static_cast<int32_t>(ctx[HLE::CpuRegister::Rdx]);
    const uint64_t outCountAddress = ctx[HLE::CpuRegister::Rcx];
    const uint64_t timeoutAddress = ctx[HLE::CpuRegister::R8];
    const auto equeue = FindEqueue(handle);
    if (!equeue) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    if (eventsAddress == 0 || requestedCapacity < 1)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    const size_t capacity = static_cast<size_t>(requestedCapacity);
    uint32_t timeoutUsec = 0;
    if (timeoutAddress != 0 && !ctx.TryReadUInt32(timeoutAddress, timeoutUsec))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    std::unique_lock<std::mutex> lock(equeue->gate);
    int delivered = DequeueEqueueEventsLocked(ctx, *equeue, eventsAddress, capacity);
    if (outCountAddress != 0 && !ctx.TryWriteUInt32(outCountAddress, static_cast<uint32_t>(delivered)))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    if (delivered > 0) return ReturnOk(ctx);
    if (equeue->deleted) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_DELETED);
    if (timeoutAddress != 0 && timeoutUsec == 0)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_TIMED_OUT);
    const bool infinite = timeoutAddress == 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(timeoutUsec);
    while (!equeue->deleted && equeue->pending.empty()) {
        if (ctx.IsCancellationRequested())
            return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED);
        const auto now = std::chrono::steady_clock::now();
        if (!infinite && now >= deadline) break;
        FireDueHrTimersLocked(*equeue, now);
        if (!equeue->pending.empty() || equeue->deleted) break;
        auto wake = now + std::chrono::milliseconds(2);
        if (!infinite && deadline < wake) wake = deadline;
        const auto timerDeadline = NextHrTimerDeadlineLocked(*equeue);
        if (timerDeadline && *timerDeadline < wake) wake = *timerDeadline;
        if (wake <= now) wake = now + std::chrono::microseconds(100);
        equeue->condition.wait_until(lock, wake);
    }
    if (ctx.IsCancellationRequested())
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_CANCELED);
    delivered = DequeueEqueueEventsLocked(ctx, *equeue, eventsAddress, capacity);
    if (outCountAddress != 0 && !ctx.TryWriteUInt32(outCountAddress, static_cast<uint32_t>(delivered)))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    if (delivered > 0) return ReturnOk(ctx);
    if (equeue->deleted) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_DELETED);
    return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_TIMED_OUT);
}

int KernelExports::KernelGetEventId(HLE::CpuContext& ctx) {
    const uint64_t eventAddress = ctx[HLE::CpuRegister::Rdi];
    ctx.SetReg(HLE::CpuRegister::Rax, ReadEventU64(ctx, eventAddress, 0x00));
    return 0;
}

int KernelExports::KernelGetEventFilter(HLE::CpuContext& ctx) {
    const uint64_t eventAddress = ctx[HLE::CpuRegister::Rdi];
    const int16_t filter = static_cast<int16_t>(ReadEventU16(ctx, eventAddress, 0x08));
    ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(static_cast<uint32_t>(filter)));
    return 0;
}

int KernelExports::KernelGetEventData(HLE::CpuContext& ctx) {
    const uint64_t eventAddress = ctx[HLE::CpuRegister::Rdi];
    ctx.SetReg(HLE::CpuRegister::Rax, ReadEventU64(ctx, eventAddress, 0x10));
    return 0;
}

int KernelExports::KernelGetEventUserData(HLE::CpuContext& ctx) {
    const uint64_t eventAddress = ctx[HLE::CpuRegister::Rdi];
    ctx.SetReg(HLE::CpuRegister::Rax, ReadEventU64(ctx, eventAddress, 0x18));
    return 0;
}

int KernelExports::KernelGetEventFflags(HLE::CpuContext& ctx) {
    const uint64_t eventAddress = ctx[HLE::CpuRegister::Rdi];
    ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(ReadEventU32(ctx, eventAddress, 0x0C)));
    return 0;
}

int KernelExports::KernelGetEventError(HLE::CpuContext& ctx) {
    const uint64_t eventAddress = ctx[HLE::CpuRegister::Rdi];
    const uint32_t fflags = ReadEventU32(ctx, eventAddress, 0x0C);
    const int32_t error = fflags != 0 ? static_cast<int32_t>(0x80020000u | fflags) : 0;
    ctx.SetReg(HLE::CpuRegister::Rax, static_cast<uint64_t>(static_cast<int64_t>(error)));
    return 0;
}

int KernelExports::KernelGetKqueueFromEqueue(HLE::CpuContext& ctx) {
    ctx.SetReg(HLE::CpuRegister::Rax, ctx[HLE::CpuRegister::Rdi]);
    return 0;
}

int KernelExports::KernelAddHRTimerEvent(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const int32_t id = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    const uint64_t timespecAddress = ctx[HLE::CpuRegister::Rdx];
    const uint64_t userData = ctx[HLE::CpuRegister::Rcx];
    if (timespecAddress == 0)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    uint64_t seconds = 0, nanoseconds = 0;
    if (!ctx.TryReadUInt64(timespecAddress, seconds) ||
        !ctx.TryReadUInt64(timespecAddress + 8, nanoseconds))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    const auto equeue = FindEqueue(handle);
    if (!equeue) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    if (static_cast<int64_t>(seconds) < 0 || static_cast<int64_t>(nanoseconds) < 0 ||
        nanoseconds >= 1000000000ULL ||
        seconds > (static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()) - nanoseconds) / 1000000000ULL)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    const uint64_t totalNanoseconds = seconds * 1000000000ULL + nanoseconds;
    const auto now = std::chrono::steady_clock::now();
    const auto maxNanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::time_point::max() - now).count();
    if (totalNanoseconds > static_cast<uint64_t>((std::max)(int64_t{0}, maxNanoseconds)))
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    const auto deadline = now + std::chrono::nanoseconds(totalNanoseconds);
    const uint64_t ident = static_cast<uint32_t>(id);
    {
        std::lock_guard<std::mutex> lock(equeue->gate);
        if (equeue->deleted) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
        equeue->timers[{handle, id}] = HrTimerRecord{userData, deadline};
        equeue->registrations[{ident, kEqueueFilterHrTimer}] = EqueueRegistration{
            userData, static_cast<uint16_t>(kEqueueFlagOneShot | kEqueueFlagClear)};
        for (auto it = equeue->pending.begin(); it != equeue->pending.end();) {
            if (it->ident == ident && it->filter == kEqueueFilterHrTimer) it = equeue->pending.erase(it);
            else ++it;
        }
    }
    equeue->condition.notify_all();
    return ReturnOk(ctx);
}

int KernelExports::KernelDeleteHRTimerEvent(HLE::CpuContext& ctx) {
    const uint64_t handle = ctx[HLE::CpuRegister::Rdi];
    const int32_t id = static_cast<int32_t>(ctx[HLE::CpuRegister::Rsi]);
    const auto equeue = FindEqueue(handle);
    if (!equeue) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    std::lock_guard<std::mutex> lock(equeue->gate);
    if (equeue->deleted) return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    if (equeue->timers.erase({handle, id}) == 0)
        return ReturnError(ctx, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    const uint64_t ident = static_cast<uint32_t>(id);
    equeue->registrations.erase({ident, kEqueueFilterHrTimer});
    for (auto it = equeue->pending.begin(); it != equeue->pending.end();) {
        if (it->ident == ident && it->filter == kEqueueFilterHrTimer) it = equeue->pending.erase(it);
        else ++it;
    }
    return ReturnOk(ctx);
}

} // namespace Layra::Libs::Kernel
