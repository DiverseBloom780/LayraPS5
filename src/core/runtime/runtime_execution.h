// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include "../../hle/orbis_result.h"

namespace Layra::Core::Runtime {

enum class RuntimeState {
    Idle,
    Loading,
    Initializing,
    Running,
    Stopping,
    Stopped,
    Failed,
};

enum class ExecutionOutcome {
    Pending,
    GuestReturned,
    GuestRequestedExit,
    CooperativelyCancelled,
    ExecutableLoadFailure,
    InitializerFailure,
    UnsupportedOperation,
    GuestException,
    HostBackendFailure,
    ShutdownTimeout,
};

struct RuntimeExecutionResult {
    ExecutionOutcome outcome = ExecutionOutcome::Pending;
    HLE::OrbisGen2Result guestResult = HLE::OrbisGen2Result::ORBIS_GEN2_OK;
    std::string diagnostic;

    bool Succeeded() const noexcept {
        return outcome == ExecutionOutcome::GuestReturned ||
            outcome == ExecutionOutcome::GuestRequestedExit;
    }
};

struct RuntimeSnapshot {
    RuntimeState state = RuntimeState::Idle;
    RuntimeExecutionResult result;
};

struct AsyncExecutionState {
    mutable std::mutex mutex;
    std::condition_variable changed;
    bool finished = false;
    RuntimeExecutionResult result;
};

class RuntimeExecutionTask {
public:
    ~RuntimeExecutionTask();
    RuntimeExecutionTask(const RuntimeExecutionTask&) = delete;
    RuntimeExecutionTask& operator=(const RuntimeExecutionTask&) = delete;

    void RequestStop() noexcept;
    bool WaitFor(std::chrono::milliseconds timeout) const;
    bool IsFinished() const;
    RuntimeExecutionResult Result() const;
    RuntimeExecutionResult SnapshotResult() const;
    void Join();
    void Detach();

private:
    friend class LayraRuntime;
    RuntimeExecutionTask(std::shared_ptr<std::atomic_bool> stopToken,
                         std::shared_ptr<AsyncExecutionState> state,
                         std::function<void()> requestStop);

    std::shared_ptr<std::atomic_bool> stopToken_;
    std::shared_ptr<AsyncExecutionState> state_;
    std::function<void()> requestStop_;
    mutable std::atomic_bool waitTimedOut_{false};
    mutable std::mutex threadMutex_;
    std::thread worker_;
};

bool IsValidRuntimeTransition(RuntimeState from, RuntimeState to) noexcept;
const char* RuntimeStateName(RuntimeState state) noexcept;
const char* ExecutionOutcomeName(ExecutionOutcome outcome) noexcept;

} // namespace Layra::Core::Runtime
