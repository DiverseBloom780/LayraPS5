// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "runtime_execution.h"

namespace Layra::Core::Runtime {

RuntimeExecutionTask::RuntimeExecutionTask(
    std::shared_ptr<std::atomic_bool> stopToken,
    std::shared_ptr<AsyncExecutionState> state,
    std::function<void()> requestStop)
    : stopToken_(std::move(stopToken))
    , state_(std::move(state))
    , requestStop_(std::move(requestStop))
{}

RuntimeExecutionTask::~RuntimeExecutionTask() {
    if (!IsFinished()) RequestStop();
    if (IsFinished()) Join();
    else Detach();
}

void RuntimeExecutionTask::RequestStop() noexcept {
    if (requestStop_) {
        try { requestStop_(); }
        catch (...) { if (stopToken_) stopToken_->store(true, std::memory_order_release); }
    } else if (stopToken_) {
        stopToken_->store(true, std::memory_order_release);
    }
}

bool RuntimeExecutionTask::WaitFor(std::chrono::milliseconds timeout) const {
    std::unique_lock<std::mutex> lock(state_->mutex);
    const bool finished = state_->changed.wait_for(lock, timeout, [&] { return state_->finished; });
    if (!finished && stopToken_ && stopToken_->load(std::memory_order_acquire)) {
        waitTimedOut_.store(true, std::memory_order_release);
    }
    return finished;
}

bool RuntimeExecutionTask::IsFinished() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->finished;
}

RuntimeExecutionResult RuntimeExecutionTask::Result() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->result;
}

RuntimeExecutionResult RuntimeExecutionTask::SnapshotResult() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->finished) return state_->result;
    if (waitTimedOut_.load(std::memory_order_acquire) && stopToken_ &&
        stopToken_->load(std::memory_order_acquire)) {
        return {ExecutionOutcome::ShutdownTimeout, HLE::OrbisGen2Result::ORBIS_GEN2_ERROR_TIMED_OUT,
                "Guest execution has not reached a cooperative stop boundary; its resources remain owned by the worker."};
    }
    return {ExecutionOutcome::Pending, HLE::OrbisGen2Result::ORBIS_GEN2_OK,
            "Guest execution is still active."};
}

void RuntimeExecutionTask::Join() {
    std::lock_guard<std::mutex> lock(threadMutex_);
    if (worker_.joinable()) worker_.join();
}

void RuntimeExecutionTask::Detach() {
    std::lock_guard<std::mutex> lock(threadMutex_);
    if (worker_.joinable()) worker_.detach();
}

bool IsValidRuntimeTransition(RuntimeState from, RuntimeState to) noexcept {
    switch (from) {
    case RuntimeState::Idle:
        return to == RuntimeState::Loading;
    case RuntimeState::Loading:
        return to == RuntimeState::Initializing || to == RuntimeState::Stopping ||
            to == RuntimeState::Stopped || to == RuntimeState::Failed;
    case RuntimeState::Initializing:
        return to == RuntimeState::Running || to == RuntimeState::Stopping ||
            to == RuntimeState::Stopped || to == RuntimeState::Failed;
    case RuntimeState::Running:
        return to == RuntimeState::Stopping || to == RuntimeState::Stopped || to == RuntimeState::Failed;
    case RuntimeState::Stopping:
        return to == RuntimeState::Stopped || to == RuntimeState::Failed;
    case RuntimeState::Stopped:
    case RuntimeState::Failed:
        return to == RuntimeState::Loading;
    }
    return false;
}

const char* RuntimeStateName(RuntimeState state) noexcept {
    switch (state) {
    case RuntimeState::Idle: return "Idle";
    case RuntimeState::Loading: return "Loading";
    case RuntimeState::Initializing: return "Initializing";
    case RuntimeState::Running: return "Running";
    case RuntimeState::Stopping: return "Stopping";
    case RuntimeState::Stopped: return "Stopped";
    case RuntimeState::Failed: return "Failed";
    }
    return "Unknown";
}

const char* ExecutionOutcomeName(ExecutionOutcome outcome) noexcept {
    switch (outcome) {
    case ExecutionOutcome::Pending: return "Pending";
    case ExecutionOutcome::GuestReturned: return "Guest returned";
    case ExecutionOutcome::GuestRequestedExit: return "Guest requested exit";
    case ExecutionOutcome::CooperativelyCancelled: return "Cooperatively cancelled";
    case ExecutionOutcome::ExecutableLoadFailure: return "Executable load failure";
    case ExecutionOutcome::InitializerFailure: return "Initializer failure";
    case ExecutionOutcome::UnsupportedOperation: return "Unsupported operation";
    case ExecutionOutcome::GuestException: return "Guest exception";
    case ExecutionOutcome::HostBackendFailure: return "Host backend failure";
    case ExecutionOutcome::ShutdownTimeout: return "Shutdown timeout";
    }
    return "Unknown";
}

} // namespace Layra::Core::Runtime
