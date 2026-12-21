// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>

extern "C" uint64_t LayraReadFsBase();
extern "C" uint64_t LayraReadGsBase();
extern "C" void LayraWriteFsBase(uint64_t base);
extern "C" int LayraRunFsRelativeProbe(void* region, uint64_t expected,
                                        uint64_t* originalFsBase, uint64_t writeValue);

namespace {
// PF_RDWRFSGSBASE_AVAILABLE is 22 in the Windows SDK contract.
constexpr DWORD kPfReadWriteFsGsBaseAvailable = 22;
constexpr DWORD kChildTimeoutMs = 10000;
thread_local uint64_t gHostThreadLocal = 0x5A17D00DCAFEBEEFULL;

int ChildMain() {
    if (!IsProcessorFeaturePresent(kPfReadWriteFsGsBaseAvailable)) {
        std::cout << "UNSUPPORTED: Windows does not report user-mode FSGSBASE availability.\n";
        return 77;
    }

    auto* region = static_cast<uint64_t*>(VirtualAlloc(nullptr, 0x10000,
        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!region) {
        std::cerr << "FAIL: VirtualAlloc for the isolated TLS probe failed.\n";
        return 2;
    }
    region[0] = 0x123456789ABCDEF0ULL;
    region[1] = 0;

    std::atomic<int> workerResult{3};
    std::thread worker([&] {
        const uint64_t originalFs = LayraReadFsBase();
        const uint64_t originalGs = LayraReadGsBase();
        const uint64_t localBefore = gHostThreadLocal;
        uint64_t capturedFs = UINT64_MAX;
        int probePassed = 0;
        __try {
            probePassed = LayraRunFsRelativeProbe(region, region[0], &capturedFs,
                0x0BADF00D11223344ULL);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            // The child is isolated. Restore only when the assembly probe had
            // already recorded a valid base before a later instruction faulted.
            if (capturedFs != UINT64_MAX) LayraWriteFsBase(capturedFs);
            workerResult.store(4, std::memory_order_release);
            return;
        }

        const uint64_t restoredFs = LayraReadFsBase();
        const uint64_t restoredGs = LayraReadGsBase();
        const bool hostTlsIntact = (&gHostThreadLocal != nullptr) &&
            gHostThreadLocal == localBefore && localBefore == 0x5A17D00DCAFEBEEFULL;
        const bool fsRestored = capturedFs == originalFs && restoredFs == originalFs;
        const bool gsPreserved = restoredGs == originalGs;
        const bool memoryVerified = probePassed == 1 && region[1] == 0x0BADF00D11223344ULL;
        if (!fsRestored || !gsPreserved || !hostTlsIntact || !memoryVerified) {
            std::cerr << "Verification: probe=" << probePassed << " fs=" << std::hex << originalFs
                      << "/" << capturedFs << "/" << restoredFs << " gs=" << originalGs << "/"
                      << restoredGs << " tls=" << hostTlsIntact << " memory=" << region[1] << "\n";
        }
        workerResult.store(fsRestored && gsPreserved && hostTlsIntact && memoryVerified ? 0 : 5,
            std::memory_order_release);
    });
    worker.join();
    const int result = workerResult.load(std::memory_order_acquire);
    VirtualFree(region, 0, MEM_RELEASE);

    if (result == 0) {
        std::cout << "PASS: actual FS-relative load/store succeeded; worker FS base and GS base were restored/preserved; host thread_local remained intact; worker joined normally.\n";
        return 0;
    }
    if (result == 4) std::cerr << "UNSUPPORTED: FSGSBASE instruction or FS-relative operation faulted in the isolated child.\n";
    else std::cerr << "FAIL: native FS probe verification failed (code " << result << ").\n";
    return result == 4 ? 77 : 2;
}

int ParentMain() {
    wchar_t executable[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, executable, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        std::cerr << "FAIL: could not resolve probe executable path.\n";
        return 2;
    }
    std::wstring commandLine = L"\"" + std::wstring(executable, length) + L"\" --child";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    HANDLE childRead = nullptr;
    HANDLE childWrite = nullptr;
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    if (!CreatePipe(&childRead, &childWrite, &security, 0) ||
        !SetHandleInformation(childRead, HANDLE_FLAG_INHERIT, 0)) {
        std::cerr << "FAIL: could not create isolated child output pipe.\n";
        if (childRead) CloseHandle(childRead);
        if (childWrite) CloseHandle(childWrite);
        return 2;
    }
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = childWrite;
    startup.hStdError = childWrite;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable, commandLine.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        std::cerr << "FAIL: could not launch isolated native TLS child (Win32 " << GetLastError() << ").\n";
        CloseHandle(childRead);
        CloseHandle(childWrite);
        return 2;
    }
    CloseHandle(childWrite);

    const DWORD waitResult = WaitForSingleObject(process.hProcess, kChildTimeoutMs);
    if (waitResult == WAIT_TIMEOUT) {
        TerminateProcess(process.hProcess, 124);
        WaitForSingleObject(process.hProcess, INFINITE);
        std::cerr << "FAIL: isolated native TLS child exceeded the 10 second timeout and was terminated.\n";
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(childRead);
        return 2;
    }
    if (waitResult != WAIT_OBJECT_0) {
        std::cerr << "FAIL: waiting for isolated native TLS child failed.\n";
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(childRead);
        return 2;
    }
    std::string childOutput;
    char outputBuffer[512];
    DWORD bytesRead = 0;
    while (ReadFile(childRead, outputBuffer, sizeof(outputBuffer), &bytesRead, nullptr) && bytesRead != 0)
        childOutput.append(outputBuffer, bytesRead);
    CloseHandle(childRead);
    DWORD childExit = 0;
    GetExitCodeProcess(process.hProcess, &childExit);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (!childOutput.empty()) std::cout << childOutput;
    if (childExit == 0) {
        std::cout << "PASS: isolated child verified Windows FSGSBASE and worker FS-relative access.\n";
        return 0;
    }
    if (childExit == 77) {
        std::cout << "UNSUPPORTED: isolated child reported that native FS-base support is unavailable.\n";
        return 77;
    }
    std::cerr << "FAIL: isolated child failed with exit code " << childExit << ".\n";
    return 2;
}
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--child") return ChildMain();
    return ParentMain();
}
