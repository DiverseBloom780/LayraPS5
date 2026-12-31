// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "guest_thread_execution.h"
#include "guest_exception_handlers.h"
#include "../core/diagnostics/mb3_canary_diag.h"
#include "hle_diagnostics.h"
#include "../core/cpu/recompiler/recompiler_backend.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <sstream>
#include <stdexcept>

namespace Layra::HLE {
namespace {
constexpr uint64_t kThreadStackBase = 0x7FF200000000ULL;
constexpr uint64_t kThreadStackSize = 0x00200000ULL;
constexpr uint64_t kThreadStackStride = 0x00400000ULL;
constexpr uint64_t kSyntheticTlsBase = 0x7FFD00000000ULL;
constexpr uint64_t kSyntheticTlsStride = 0x00040000ULL;
constexpr uint64_t kSyntheticTlsSize = 0x00020000ULL;
constexpr uint64_t kThreadReturnStub = 0x7FFDC0000000ULL;
constexpr uint64_t kThreadTlsPrefix = 0x1000ULL;
// Exception stacks are separate from normal guest stacks so a handler can run
// even after the interrupted frame has been corrupted. The address and layout
// are emulator-internal, not a retail signal-stack ABI.
constexpr uint64_t kExceptionStackBase = 0x7FF300000000ULL;
constexpr uint64_t kExceptionStackSize = 0x00040000ULL;
constexpr uint64_t kExceptionStackStride = 0x00080000ULL;
constexpr int kMaxExceptionRetries = 4;

struct GuestExceptionContextSnapshot {
    uint64_t gpr[kCpuRegisterCount]{};
    uint64_t rip = 0;
    uint64_t flags = 0;
    uint64_t fsBase = 0;
    uint64_t gsBase = 0;
    uint64_t xcr0 = 0;
    uint32_t mxcsr = 0;
    uint16_t fpuControlWord = 0;
    uint64_t xmm[16][2]{};
    uint64_t ymmUpper[16][2]{};
};

GuestExceptionContextSnapshot CaptureContext(const CpuContext& context) {
    GuestExceptionContextSnapshot snapshot;
    for (int i = 0; i < kCpuRegisterCount; ++i)
        snapshot.gpr[i] = context.GetReg(static_cast<CpuRegister>(i));
    snapshot.rip = context.rip;
    snapshot.flags = context.rflags;
    snapshot.fsBase = context.fsBase;
    snapshot.gsBase = context.gsBase;
    snapshot.xcr0 = context.xcr0;
    snapshot.mxcsr = context.mxcsr;
    snapshot.fpuControlWord = context.fpuControlWord;
    for (int i = 0; i < 16; ++i) {
        context.GetXmmRegister(i, snapshot.xmm[i][0], snapshot.xmm[i][1]);
        context.GetYmmUpper(i, snapshot.ymmUpper[i][0], snapshot.ymmUpper[i][1]);
    }
    return snapshot;
}

void RestoreContext(CpuContext& context, const GuestExceptionContextSnapshot& snapshot) {
    for (int i = 0; i < kCpuRegisterCount; ++i)
        context.SetReg(static_cast<CpuRegister>(i), snapshot.gpr[i]);
    context.rip = snapshot.rip;
    context.rflags = snapshot.flags;
    context.fsBase = snapshot.fsBase;
    context.gsBase = snapshot.gsBase;
    context.xcr0 = snapshot.xcr0;
    context.mxcsr = snapshot.mxcsr;
    context.fpuControlWord = snapshot.fpuControlWord;
    for (int i = 0; i < 16; ++i) {
        context.SetXmmRegister(i, snapshot.xmm[i][0], snapshot.xmm[i][1]);
        context.SetYmmUpper(i, snapshot.ymmUpper[i][0], snapshot.ymmUpper[i][1]);
    }
}

int ExceptionSignalForResult(OrbisGen2Result result, const std::string& error) {
    if (result == OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT) return 11; // SIGSEGV
    if (result == OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP) {
        return error.find("divide") != std::string::npos ? 8 : 4; // SIGFPE / SIGILL
    }
    return 0;
}

std::string HexAddress(uint64_t value) {
    std::ostringstream out;
    out << "0x" << std::hex << value;
    return out.str();
}


bool WriteWord(Core::Memory::IVirtualMemory& memory, uint64_t address, uint64_t value) {
    return memory.TryWrite(address, reinterpret_cast<const uint8_t*>(&value), sizeof(value));
}
} // namespace

thread_local uint64_t GuestThreadExecution::t_currentGuestThreadHandle = 0;
thread_local uint64_t GuestThreadExecution::t_currentFiberAddress = 0;

GuestThreadScheduler::GuestThreadScheduler(
    std::shared_ptr<Core::Memory::IVirtualMemory> memory,
    std::shared_ptr<ModuleManager> moduleManager,
    Core::Loader::GuestTlsManager* tlsManager,
    Generation generation,
    std::unordered_map<uint64_t, std::string> importStubs,
    std::unordered_map<std::string, uint64_t> runtimeSymbols,
    std::shared_ptr<std::atomic_bool> cancellationToken,
    std::shared_ptr<Core::Diagnostics::IExecutionObserver> observer)
    : memory_(std::move(memory))
    , moduleManager_(std::move(moduleManager))
    , tlsManager_(tlsManager)
    , generation_(generation)
    , importStubs_(std::move(importStubs))
    , runtimeSymbols_(std::move(runtimeSymbols))
    , cancellationToken_(std::move(cancellationToken))
    , observer_(std::move(observer)) {
    if (!memory_) throw std::invalid_argument("Guest thread scheduler requires live guest memory.");
}

GuestThreadScheduler::~GuestThreadScheduler() {
    // The last reference can be released by a worker itself after it completes.
    // Shutdown handles that case by detaching instead of self-joining.
    (void)Shutdown(std::chrono::milliseconds(0));
}

size_t GuestThreadScheduler::Shutdown(std::chrono::milliseconds grace) {
    shutdownToken_->store(true, std::memory_order_release);
    std::vector<std::shared_ptr<ThreadState>> states;
    {
        std::lock_guard<std::mutex> lock(threadsMutex_);
        shuttingDown_ = true;
        for (auto& [handle, state] : threads_) {
            (void)handle;
            if (state && !state->isMain) states.push_back(state);
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + grace;
    size_t detached = 0;
    for (auto& state : states) {
        if (!state->worker.joinable()) continue;
        if (state->worker.get_id() == std::this_thread::get_id()) {
            state->worker.detach();
            state->detached = true;
            ++detached;
            continue;
        }
        {
            std::unique_lock<std::mutex> lock(state->gate);
            if (!state->completedCondition.wait_until(lock, deadline,
                    [&state] { return state->completed; })) {
                HleDiagnostics::Write(HleDiagnostic::ThreadLifecycle,
                    "Guest thread handle=" + std::to_string(state->handle) +
                    " did not stop within the shutdown grace period; state=" +
                    state->state + " rip=0x" + [&] {
                        std::ostringstream out; out << std::hex << state->rip;
                        return out.str();
                    }() + ". The worker is detached with retained memory and state.", true);
                state->worker.detach();
                state->detached = true;
                NotifyThread(*state, Core::Diagnostics::GuestThreadEventKind::Detached);
                ++detached;
                continue;
            }
        }
        state->worker.join();
    }
    return detached;
}

bool GuestThreadScheduler::HasLiveWorkers() {
    std::vector<std::shared_ptr<ThreadState>> states;
    {
        std::lock_guard<std::mutex> lock(threadsMutex_);
        for (const auto& [handle, state] : threads_) {
            (void)handle;
            if (state && !state->isMain) states.push_back(state);
        }
    }
    for (auto& state : states) {
        std::lock_guard<std::mutex> lock(state->gate);
        if (!state->completed) return true;
    }
    return false;
}

void GuestThreadScheduler::RegisterGuestThreadContext(uint64_t threadHandle, CpuContext* context) {
    (void)threadHandle;
    (void)context;
    // The scheduler owns the CpuContext of every worker it creates. The primary
    // runtime context is stack-owned by the dispatcher and must never be placed
    // in a unique_ptr here.
}

uint64_t GuestThreadScheduler::AllocateThreadHandle() {
    uint64_t handle = nextHandle_.fetch_add(1, std::memory_order_relaxed);
    if (handle == 0) handle = nextHandle_.fetch_add(1, std::memory_order_relaxed);
    return handle;
}

uint64_t GuestThreadScheduler::RegisterMainThread(CpuContext* context) {
    auto state = std::make_shared<ThreadState>();
    state->handle = AllocateThreadHandle();
    state->name = "main";
    state->state = "running";
    state->isMain = true;
    (void)context;
    std::lock_guard<std::mutex> lock(threadsMutex_);
    threads_[state->handle] = state;
    NotifyThread(*state, Core::Diagnostics::GuestThreadEventKind::Created);
    return state->handle;
}

bool GuestThreadScheduler::TryGetGuestThreadStackBounds(uint64_t threadHandle,
                                                        uint64_t& outStackBase,
                                                        uint64_t& outStackSize) {
    outStackBase = 0;
    outStackSize = 0;
    if (threadHandle == 0) return false;
    auto state = FindThread(threadHandle);
    if (!state || state->stackBase == 0 || state->stackSize == 0 ||
        state->stackBase > UINT64_MAX - state->stackSize) return false;
    outStackBase = state->stackBase;
    outStackSize = state->stackSize;
    return true;
}

void GuestThreadScheduler::FinishMainThread() {
    std::shared_ptr<ThreadState> mainThread;
    {
        std::lock_guard<std::mutex> lock(threadsMutex_);
        for (auto& [handle, state] : threads_) {
            (void)handle;
            if (state->isMain) {
                mainThread = state;
                break;
            }
        }
        if (!mainThread || mainThread->state == "exited" || mainThread->state == "joined") {
            return;
        }
        mainThread->state = "exited";
        mainThread->completedCondition.notify_all();
    }
    NotifyThread(*mainThread, Core::Diagnostics::GuestThreadEventKind::Exited);
}

void GuestThreadScheduler::NotifyThread(const ThreadState& state,
                                        Core::Diagnostics::GuestThreadEventKind kind) {
    if (!observer_) return;
    Core::Diagnostics::GuestThreadObservation observation;
    observation.handle = state.handle;
    observation.name = state.name;
    observation.state = state.state;
    observation.rip = state.rip;
    observation.kind = kind;
    observer_->OnThreadEvent(observation);
}

std::shared_ptr<GuestThreadScheduler::ThreadState> GuestThreadScheduler::FindThread(uint64_t handle) {
    std::lock_guard<std::mutex> lock(threadsMutex_);
    auto found = threads_.find(handle);
    return found == threads_.end() ? nullptr : found->second;
}

bool GuestThreadScheduler::TryMapThreadStack(ThreadState& state, std::string& outError) {
    for (int attempt = 0; attempt < 256; ++attempt) {
        const uint64_t slot = nextStackSlot_.fetch_add(1, std::memory_order_relaxed);
        const uint64_t base = kThreadStackBase + slot * kThreadStackStride;
        try {
            memory_->Map(base, kThreadStackSize, 0, nullptr, 0,
                Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write);
            state.stackBase = base;
            state.stackSize = kThreadStackSize;
            return true;
        } catch (...) {
            // A fixed slot can be occupied by a host image under ASLR; try the
            // next reservation instead of failing pthread_create spuriously.
        }
    }
    outError = "could not reserve a guest thread stack";
    return false;
}

bool GuestThreadScheduler::TryMapSyntheticTls(ThreadState& state, std::string& outError) {
    const uint64_t slot = state.handle & 0xFFFULL;
    const uint64_t base = kSyntheticTlsBase + slot * kSyntheticTlsStride;
    try {
        memory_->Map(base, kSyntheticTlsSize, 0, nullptr, 0,
            Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write);
    } catch (...) {
        outError = "could not reserve a guest thread TLS/TCB region";
        return false;
    }
    const uint64_t threadPointer = base + kThreadTlsPrefix;
    if (!WriteWord(*memory_, threadPointer - 0xF0, 0) ||
        !WriteWord(*memory_, threadPointer + 0x00, threadPointer) ||
        !WriteWord(*memory_, threadPointer + 0x10, threadPointer) ||
        !WriteWord(*memory_, threadPointer + 0x28, 0xC0DEC0DECAFEBA00ULL) ||
        !WriteWord(*memory_, threadPointer + 0x800, 0xC0DEC0DECAFEBA00ULL) ||
        !WriteWord(*memory_, threadPointer + 0x810, 0xC0DEC0DECAFEBA00ULL) ||
        !WriteWord(*memory_, threadPointer + 0x60, threadPointer)) {
        memory_->Unmap(base, kSyntheticTlsSize);
        outError = "could not initialize the guest thread TCB";
        return false;
    }
    state.syntheticTlsBase = base;
    state.syntheticTlsSize = kSyntheticTlsSize;
    return true;
}

bool GuestThreadScheduler::TryMapExceptionStack(ThreadState& state, std::string& outError) {
    if (state.exceptionStackBase != 0) return true;
    for (int attempt = 0; attempt < 256; ++attempt) {
        const uint64_t slot = nextExceptionStackSlot_.fetch_add(1, std::memory_order_relaxed);
        const uint64_t base = kExceptionStackBase + slot * kExceptionStackStride;
        try {
            memory_->Map(base, kExceptionStackSize, 0, nullptr, 0,
                Core::Loader::ProgramHeaderFlags::Read | Core::Loader::ProgramHeaderFlags::Write);
            state.exceptionStackBase = base;
            state.exceptionStackSize = kExceptionStackSize;
            return true;
        } catch (...) {
            // Fixed reservations can collide with host images under ASLR.
        }
    }
    outError = "could not reserve a guest exception stack";
    return false;
}

bool GuestThreadScheduler::TryRunGuestExceptionHandler(
    ThreadState& state, CpuContext& context, uint64_t handler, int signum,
    uint64_t resumeRip, std::string& outError) {
    if (handler < 0x10000) {
        outError = "guest exception handler address is invalid";
        return false;
    }
    ::Layra::Core::Diagnostics::Mb3Canary::NoteMarker(
        "guest_exception_handler", handler, static_cast<uint64_t>(signum));
    if (!TryMapExceptionStack(state, outError)) return false;

    const GuestExceptionContextSnapshot saved = CaptureContext(context);
    const uint64_t alignedTop = (state.exceptionStackBase + state.exceptionStackSize) & ~0xFULL;
    const uint64_t stackPointer = alignedTop - sizeof(uint64_t);
    if (!context.TryWriteUInt64(stackPointer, kThreadReturnStub)) {
        outError = "could not write the guest exception return address";
        return false;
    }

    context.rip = handler;
    context.SetReg(CpuRegister::Rsp, stackPointer);
    context.SetReg(CpuRegister::Rdi, static_cast<uint64_t>(signum));
    context.SetReg(CpuRegister::Rsi, 0);
    context.SetReg(CpuRegister::Rdx, 0);

    auto backend = std::make_shared<Core::Cpu::Recompiler::RecompilerBackend>();
    backend->SetModuleManager(moduleManager_);
    Core::Cpu::CpuExecutionOptions options;
    options.cancellationToken = cancellationToken_;
    OrbisGen2Result result = OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP;
    const bool executed = backend->TryExecute(context, handler, generation_, importStubs_,
        runtimeSymbols_, options, result);
    const bool success = executed && result == OrbisGen2Result::ORBIS_GEN2_OK;
    if (!success) {
        outError = executed
            ? "guest exception handler returned result " + std::to_string(static_cast<int>(result))
            : "guest exception handler failed: " + backend->LastError();
    }

    // The handler's architectural register changes are deliberately not
    // applied to the interrupted context. It can communicate through guest
    // memory and re-enter the faulting instruction after a successful return,
    // matching the minimal (signum, 0, 0) synthetic ABI used here.
    RestoreContext(context, saved);
    context.rip = resumeRip;
    return success;
}

bool GuestThreadScheduler::TryCallGuestFunction(CpuContext& context, uint64_t functionAddress,
                                                uint64_t argument, std::string& outError) {
    if (functionAddress < 0x10000) {
        outError = "nested guest call address is invalid";
        return false;
    }
    std::shared_ptr<ThreadState> state = FindThread(GuestThreadExecution::CurrentGuestThreadHandle());
    if (!state && context.guestThreadId != 0) state = FindThread(context.guestThreadId);
    if (!state) {
        outError = "nested guest call has no guest thread state";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(state->gate);
        if (state->callingGuestFunction) {
            outError = "guest thread is already in a nested guest call";
            return false;
        }
        state->callingGuestFunction = true;
    }
    struct NestedCallGuard {
        ThreadState* state;
        ~NestedCallGuard() {
            std::lock_guard<std::mutex> lock(state->gate);
            state->callingGuestFunction = false;
        }
    } guard{state.get()};

    if (!TryMapExceptionStack(*state, outError)) return false;
    const GuestExceptionContextSnapshot saved = CaptureContext(context);
    const uint64_t alignedTop = (state->exceptionStackBase + state->exceptionStackSize) & ~0xFULL;
    const uint64_t stackPointer = alignedTop - sizeof(uint64_t);
    if (!context.TryWriteUInt64(stackPointer, kThreadReturnStub)) {
        outError = "could not write the nested guest call return address";
        RestoreContext(context, saved);
        return false;
    }

    context.rip = functionAddress;
    context.SetReg(CpuRegister::Rsp, stackPointer);
    context.SetReg(CpuRegister::Rdi, argument);
    context.SetReg(CpuRegister::Rsi, 0);
    context.SetReg(CpuRegister::Rdx, 0);

    // The nested dispatch keeps the outer call's heartbeat record: the thread
    // is already registered as live by the dispatcher that invoked the HLE.
    auto backend = std::make_shared<Core::Cpu::Recompiler::RecompilerBackend>();
    backend->SetTrackLiveThread(false);
    backend->SetModuleManager(moduleManager_);
    Core::Cpu::CpuExecutionOptions options;
    options.cancellationToken = cancellationToken_;
    OrbisGen2Result result = OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP;
    const bool executed = backend->TryExecute(context, functionAddress, generation_, importStubs_,
        runtimeSymbols_, options, result);
    const bool success = executed && result == OrbisGen2Result::ORBIS_GEN2_OK;
    if (!success) {
        outError = executed
            ? "nested guest call returned result " + std::to_string(static_cast<int>(result))
            : "nested guest call failed: " + backend->LastError();
    }
    RestoreContext(context, saved);
    return success;
}

bool GuestThreadScheduler::TryDeliverPendingException(ThreadState& state, CpuContext& context,
                                                       std::string& outError) {
    uint64_t handler = 0;
    int signum = 0;
    {
        std::lock_guard<std::mutex> lock(state.gate);
        if (!state.pendingException) return true;
        state.pendingException = false;
        handler = state.pendingExceptionHandler;
        signum = state.pendingExceptionSignal;
        state.deliveringException = true;
    }
    const uint64_t resumeRip = context.rip;
    const bool delivered = TryRunGuestExceptionHandler(state, context, handler, signum,
                                                       resumeRip, outError);
    {
        std::lock_guard<std::mutex> lock(state.gate);
        state.deliveringException = false;
    }
    return delivered;
}

bool GuestThreadScheduler::TryStartThread(
    CpuContext& creatorContext,
    const GuestThreadStartRequest& request,
    std::string& outError) {
    (void)creatorContext;
    if (request.entryPoint == 0) {
        outError = "guest thread entry point is null";
        return false;
    }
    auto state = std::make_shared<ThreadState>();
    state->handle = request.threadHandle != 0 ? request.threadHandle : AllocateThreadHandle();
    state->name = request.name;
    state->argument = request.argument;
    state->state = "starting";
    {
        std::lock_guard<std::mutex> lock(threadsMutex_);
        if (shuttingDown_) {
            outError = "guest thread scheduler is shutting down";
            return false;
        }
        if (threads_.find(state->handle) != threads_.end()) {
            outError = "guest thread handle is already in use";
            return false;
        }
    }
    if (!TryMapThreadStack(*state, outError)) return false;
    if (tlsManager_ && !tlsManager_->Snapshot().modules.empty()) {
        try {
            state->tlsContext = tlsManager_->CreateThreadContext(memory_);
        } catch (const std::exception& error) {
            memory_->Unmap(state->stackBase, state->stackSize);
            outError = std::string("could not create guest thread TLS context: ") + error.what();
            return false;
        }
    } else if (!TryMapSyntheticTls(*state, outError)) {
        memory_->Unmap(state->stackBase, state->stackSize);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(threadsMutex_);
        if (shuttingDown_) {
            memory_->Unmap(state->stackBase, state->stackSize);
            if (state->syntheticTlsSize) memory_->Unmap(state->syntheticTlsBase, state->syntheticTlsSize);
            outError = "guest thread scheduler is shutting down";
            return false;
        }
        threads_[state->handle] = state;
    }
    try {
        // Hold the scheduler for the worker's lifetime. A detached worker then
        // keeps its memory, module manager and thread state alive even after
        // the runtime releases its scheduler reference.
        auto self = shared_from_this();
        state->worker = std::thread([self, state, entry = request.entryPoint,
                                     argument = request.argument] {
            self->RunThread(state, entry, argument);
        });
    } catch (const std::exception& error) {
        {
            std::lock_guard<std::mutex> lock(threadsMutex_);
            threads_.erase(state->handle);
        }
        memory_->Unmap(state->stackBase, state->stackSize);
        if (state->syntheticTlsSize) memory_->Unmap(state->syntheticTlsBase, state->syntheticTlsSize);
        outError = std::string("could not start host worker for guest thread: ") + error.what();
        return false;
    }
    HleDiagnostics::Write(HleDiagnostic::ThreadLifecycle,
        "Created guest thread handle=" + std::to_string(state->handle) +
        " name='" + state->name + "' entry=0x" + [&] {
            std::ostringstream out; out << std::hex << request.entryPoint; return out.str();
        }() + ".");
    NotifyThread(*state, Core::Diagnostics::GuestThreadEventKind::Created);
    return true;
}

void GuestThreadScheduler::RunThread(std::shared_ptr<ThreadState> state, uint64_t entryPoint, uint64_t argument) {
    GuestThreadExecution::SetCurrentGuestThreadHandle(state->handle);
    auto context = std::make_unique<CpuContext>(*memory_, generation_, cancellationToken_,
                                                 shutdownToken_);
    context->guestThreadId = state->handle;
    context->rip = entryPoint;
    context->rflags = 0x202;
    context->SetReg(CpuRegister::Rsp, state->stackBase + state->stackSize - sizeof(uint64_t));
    context->SetReg(CpuRegister::Rbp, 0);
    context->SetReg(CpuRegister::Rdi, argument);
    context->SetReg(CpuRegister::Rsi, 0);
    context->SetReg(CpuRegister::Rdx, 0);
    if (!context->TryWriteUInt64(state->stackBase + state->stackSize - sizeof(uint64_t), kThreadReturnStub)) {
        state->error = "could not write the guest thread return stub";
        state->state = "failed";
        state->completed = true;
        state->completedCondition.notify_all();
        return;
    }
    if (state->tlsContext) {
        const auto tls = state->tlsContext;
        context->fsBase = tls->ThreadPointer();
        context->tlsAddressResolver = [tls](uint32_t moduleId, uint64_t offset) {
            return tls->ResolveAddress(moduleId, offset);
        };
    } else {
        context->fsBase = state->syntheticTlsBase + kThreadTlsPrefix;
    }
    {
        std::lock_guard<std::mutex> lock(state->gate);
        state->state = "running";
        state->rip = entryPoint;
    }
    NotifyThread(*state, Core::Diagnostics::GuestThreadEventKind::Running);
    auto backend = std::make_shared<Core::Cpu::Recompiler::RecompilerBackend>();
    backend->SetModuleManager(moduleManager_);
    OrbisGen2Result result = OrbisGen2Result::ORBIS_GEN2_ERROR_CPU_TRAP;
    Core::Cpu::CpuExecutionOptions options;
    options.cancellationToken = cancellationToken_;
    bool executed = false;
    std::string error;
    uint64_t runEntry = entryPoint;
    int exceptionRetries = 0;
    for (;;) {
        executed = backend->TryExecute(*context, runEntry, generation_, importStubs_,
            runtimeSymbols_, options, result);
        if (executed && result == OrbisGen2Result::ORBIS_GEN2_OK) break;

        const std::string backendError = backend->LastError();
        const int signal = ExceptionSignalForResult(result, backendError);
        uint64_t handler = 0;
        if (signal != 0 && exceptionRetries < kMaxExceptionRetries &&
            GuestExceptionHandlers::TryGet(signal, handler)) {
            std::string deliveryError;
            const uint64_t faultRip = context->rip;
            const uint64_t faultAddress = backend->LastFaultAddress();
            const std::string faultClass = backend->LastFaultClassification();
            if (TryRunGuestExceptionHandler(*state, *context, handler, signal,
                                            faultRip, deliveryError)) {
                ++exceptionRetries;
                // The recompiler now exits a block with state.rip set to the
                // exact faulting instruction and preserves all GPR/RSP/RFLAGS/
                // SIMD/TLS state up to that point. Retry there, not at the
                // thread entry: earlier side effects and pre-fault stores must
                // not be replayed.
                runEntry = context->rip;
                continue;
            }
            error = deliveryError.empty() ? backendError : deliveryError;
            if (!faultClass.empty()) {
                error += " (classification " + faultClass + ", rip " +
                         HexAddress(faultRip) + ", address " +
                         HexAddress(faultAddress) + ")";
            }
            break;
        }
        if (signal != 0 && exceptionRetries >= kMaxExceptionRetries) {
            const std::string faultClass = backend->LastFaultClassification();
            error = "guest exception retry limit exceeded (signal " +
                std::to_string(signal) + ", classification " +
                (faultClass.empty() ? "unknown" : faultClass) + ", rip " +
                HexAddress(context->rip) + ", address " +
                HexAddress(backend->LastFaultAddress()) + ")";
        }
        else
            error = executed ? "guest thread completed with result " +
                std::to_string(static_cast<int>(result)) : backendError;
        break;
    }

    if (executed && result == OrbisGen2Result::ORBIS_GEN2_OK) {
        // sceKernelRaiseException from another thread is delivered at this
        // scheduler safe point. The recompiler has no asynchronous interrupt
        // hook, so a worker cannot be preempted mid-block.
        std::string deliveryError;
        if (!TryDeliverPendingException(*state, *context, deliveryError) && error.empty())
            error = deliveryError;
    }

    uint64_t returnValue = context->GetReg(CpuRegister::Rax);
    // Drop the resolver's shared ownership before joined-thread cleanup can
    // release the TLS/DTV mapping; this stopped context no longer executes.
    context->tlsAddressResolver = {};
    if (error.empty() && !executed) error = backend->LastError();
    else if (result != OrbisGen2Result::ORBIS_GEN2_OK && error.empty())
        error = "guest thread completed with result " + std::to_string(static_cast<int>(result));
    uint64_t exceptionStackBase = 0;
    uint64_t exceptionStackSize = 0;
    {
        std::lock_guard<std::mutex> lock(state->gate);
        exceptionStackBase = state->exceptionStackBase;
        exceptionStackSize = state->exceptionStackSize;
        state->exceptionStackBase = 0;
        state->exceptionStackSize = 0;
        state->pendingException = false;
        state->pendingExceptionHandler = 0;
        state->pendingExceptionSignal = 0;
        state->deliveringException = false;
    }
    if (exceptionStackBase != 0 && exceptionStackSize != 0 &&
        !memory_->Unmap(exceptionStackBase, exceptionStackSize)) {
        HleDiagnostics::Write(HleDiagnostic::ThreadLifecycle,
            "Could not release guest exception stack at " + HexAddress(exceptionStackBase) + ".", true);
    }
    {
        std::lock_guard<std::mutex> lock(state->gate);
        state->result = returnValue;
        state->rip = context->rip;
        state->context = std::move(context);
        state->error = std::move(error);
        state->state = state->error.empty() ? "exited" : "failed";
        state->completed = true;
    }
    state->completedCondition.notify_all();
    std::string lifecycle = "Guest thread handle=" + std::to_string(state->handle) + " " +
        state->state + " rip=0x" + [&] {
            std::ostringstream out; out << std::hex << state->rip; return out.str();
        }();
    if (!state->error.empty()) {
        std::string reason = state->error;
        for (char& character : reason) {
            if (character == '\n' || character == '\r') character = ' ';
        }
        if (reason.size() > 640) {
            reason.resize(640);
            reason += "...";
        }
        lifecycle += " reason=" + reason;
    } else {
        lifecycle += ".";
    }
    HleDiagnostics::Write(HleDiagnostic::ThreadLifecycle, lifecycle);
    NotifyThread(*state, state->error.empty() ? Core::Diagnostics::GuestThreadEventKind::Exited
                                              : Core::Diagnostics::GuestThreadEventKind::Failed);
}

bool GuestThreadScheduler::TryJoinThread(
    CpuContext& callerContext,
    uint64_t threadHandle,
    uint64_t& outReturnValue,
    std::string& outError) {
    (void)callerContext;
    if (threadHandle == 0 || threadHandle == GuestThreadExecution::CurrentGuestThreadHandle()) {
        outError = "thread cannot join itself";
        return false;
    }
    auto state = FindThread(threadHandle);
    if (!state) {
        outError = "thread handle was not found";
        return false;
    }
    if (state->isMain) {
        outError = "cannot join the primary guest thread";
        return false;
    }
    std::unique_lock<std::mutex> lock(state->gate);
    while (!state->completed) {
        if (shuttingDown_ ||
            shutdownToken_->load(std::memory_order_acquire)) {
            outError = "join canceled by runtime shutdown";
            return false;
        }
        state->completedCondition.wait_for(lock, std::chrono::milliseconds(10));
    }
    if (state->joined) {
        outError = "thread has already been joined";
        return false;
    }
    state->joined = true;
    outReturnValue = state->result;
    if (!state->error.empty()) outError = state->error;
    lock.unlock();
    if (state->worker.joinable()) state->worker.join();
    lock.lock();
    state->state = "joined";
    NotifyThread(*state, Core::Diagnostics::GuestThreadEventKind::Joined);
    // Release the per-thread TLS/DTV mapping once the worker can no longer
    // execute. The scheduler keeps the state snapshot for diagnostics, but no
    // guest thread can reference this logical TLS area after a successful join.
    state->tlsContext.reset();
    if (state->syntheticTlsSize != 0) {
        memory_->Unmap(state->syntheticTlsBase, state->syntheticTlsSize);
        state->syntheticTlsBase = 0;
        state->syntheticTlsSize = 0;
    }
    return true;
}

bool GuestThreadScheduler::TryRaiseGuestException(CpuContext& callerContext,
                                                   uint64_t targetHandle,
                                                   uint64_t handler, int signum,
                                                   std::string& outError) {
    if (targetHandle == 0 || handler < 0x10000 ||
        !GuestExceptionHandlers::IsAllowedSignal(signum)) {
        outError = "invalid guest exception delivery request";
        return false;
    }
    auto state = FindThread(targetHandle);
    if (!state) {
        outError = "unknown guest exception target " + HexAddress(targetHandle);
        return false;
    }

    if (state->isMain) {
        if (GuestThreadExecution::CurrentGuestThreadHandle() != targetHandle) {
            outError = "primary guest exception target is not the calling thread";
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(state->gate);
            if (state->deliveringException) {
                outError = "nested primary guest exception delivery is unsupported";
                return false;
            }
            state->deliveringException = true;
        }
        const bool delivered = TryRunGuestExceptionHandler(*state, callerContext, handler,
                                                           signum, callerContext.rip, outError);
        {
            std::lock_guard<std::mutex> lock(state->gate);
            state->deliveringException = false;
        }
        return delivered;
    }

    {
        std::lock_guard<std::mutex> lock(state->gate);
        if (state->completed) {
            outError = "guest exception target has already exited";
            return false;
        }
        // Preserve the first queued signal. The recompiler has no asynchronous
        // interrupt point, so the target consumes this at its next safe point.
        if (!state->pendingException) {
            state->pendingException = true;
            state->pendingExceptionHandler = handler;
            state->pendingExceptionSignal = signum;
        }
    }
    return true;
}

void GuestThreadScheduler::Pump(CpuContext& callerContext, const std::string& reason) {
    (void)callerContext;
    (void)reason;
    std::this_thread::yield();
}

int GuestThreadScheduler::WakeBlockedThreads(const std::string& wakeKey, int maxCount) {
    (void)wakeKey;
    (void)maxCount;
    return 0;
}

std::vector<GuestThreadSnapshot> GuestThreadScheduler::SnapshotThreads() {
    std::vector<std::shared_ptr<ThreadState>> states;
    {
        std::lock_guard<std::mutex> lock(threadsMutex_);
        for (auto& [handle, state] : threads_) {
            (void)handle;
            if (state) states.push_back(state);
        }
    }
    std::vector<GuestThreadSnapshot> result;
    result.reserve(states.size());
    for (const auto& state : states) {
        GuestThreadSnapshot snapshot;
        snapshot.threadHandle = state->handle;
        snapshot.name = state->name;
        {
            std::lock_guard<std::mutex> lock(state->gate);
            snapshot.state = state->state;
            snapshot.rip = state->rip;
        }
        snapshot.blockReason = state->error;
        result.push_back(std::move(snapshot));
    }
    return result;
}

void GuestThreadScheduler::SetDispatchContext(
    std::unordered_map<uint64_t, std::string> importStubs,
    std::unordered_map<std::string, uint64_t> runtimeSymbols) {
    std::lock_guard<std::mutex> lock(threadsMutex_);
    importStubs_ = std::move(importStubs);
    runtimeSymbols_ = std::move(runtimeSymbols);
}

void GuestThreadExecution::SetScheduler(std::shared_ptr<IGuestThreadScheduler> scheduler) {
    std::lock_guard<std::mutex> lock(s_schedulerMutex);
    s_scheduler = std::move(scheduler);
}

std::shared_ptr<IGuestThreadScheduler> GuestThreadExecution::GetScheduler() {
    std::lock_guard<std::mutex> lock(s_schedulerMutex);
    return s_scheduler;
}

bool GuestThreadExecution::IsGuestThread() {
    return t_currentGuestThreadHandle != 0;
}

uint64_t GuestThreadExecution::CurrentGuestThreadHandle() {
    return t_currentGuestThreadHandle;
}

void GuestThreadExecution::SetCurrentGuestThreadHandle(uint64_t handle) {
    t_currentGuestThreadHandle = handle;
}

uint64_t GuestThreadExecution::CurrentFiberAddress() {
    return t_currentFiberAddress;
}

void GuestThreadExecution::SetCurrentFiberAddress(uint64_t addr) {
    t_currentFiberAddress = addr;
}

void GuestThreadExecution::Pump(CpuContext& callerContext, const std::string& reason) {
    auto sched = GetScheduler();
    if (sched) {
        sched->Pump(callerContext, reason);
    }
}

int GuestThreadExecution::WakeBlockedThreads(const std::string& wakeKey, int maxCount) {
    auto sched = GetScheduler();
    return sched ? sched->WakeBlockedThreads(wakeKey, maxCount) : 0;
}

} // namespace Layra::HLE
