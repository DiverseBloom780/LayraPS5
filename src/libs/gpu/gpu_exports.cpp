// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu_exports.h"
#include "../../logging/log.h"

#include <cstdint>
#include <exception>
#include <string>
#include <vector>

namespace Layra::Libs::Gpu {

using namespace HLE;

void GpuExports::RegisterTestExports(
    ModuleManager& manager,
    std::shared_ptr<Core::Gpu::GraphicsService> service) {
    if (!service) {
        LOG_WARNING("GPU", "Graphics test export registration requested without a service.");
        return;
    }
    const auto handler = [service](CpuContext& context) {
        return GpuExports::GnmSubmitCommandBuffers(context, service);
    };
    if (!manager.RegisterExport({kTestNid, kTestName, kTestLibrary,
            Generation::Gen5, handler})) {
        LOG_WARNING("GPU", "Synthetic graphics submission export was rejected by the registry.");
        return;
    }
    LOG_INFO("GPU", "Registered synthetic test-only graphics submission export " +
        std::string(kTestLibrary) + "!" + kTestName + " (NID " + kTestNid + ").");
}

int GpuExports::GnmSubmitCommandBuffers(
    CpuContext& ctx,
    const std::shared_ptr<Core::Gpu::GraphicsService>& service) {
    try {
        if (ctx.IsCancellationRequested()) {
            if (service) service->CancelPending();
            ctx.SetReturn(-1);
            return -1;
        }
        const uint64_t rawCount = ctx[CpuRegister::Rdi];
        const uint64_t addressesAddress = ctx[CpuRegister::Rsi];
        const uint64_t sizesAddress = ctx[CpuRegister::Rdx];
        if (rawCount == 0 || rawCount > 512 || addressesAddress == 0 ||
            sizesAddress == 0) {
            ctx.SetReturn(-1);
            return -1;
        }
        const uint32_t count = static_cast<uint32_t>(rawCount);
        const uint64_t addressArrayBytes = static_cast<uint64_t>(count) * 8ull;
        const uint64_t sizeArrayBytes = static_cast<uint64_t>(count) * 4ull;
        if (addressesAddress > UINT64_MAX - addressArrayBytes ||
            sizesAddress > UINT64_MAX - sizeArrayBytes) {
            LOG_WARNING("GPU", "Synthetic graphics submission argument arrays overflow.");
            ctx.SetReturn(-1);
            return -1;
        }
        if (!service) {
            LOG_ERROR("GPU", "Synthetic graphics submission has no active runtime service.");
            ctx.SetReturn(-1);
            return -1;
        }

        std::vector<Core::Gpu::GpuSubmissionRange> ranges;
        ranges.reserve(count);
        for (uint32_t index = 0; index < count; ++index) {
            uint64_t address = 0;
            uint32_t size = 0;
            if (!ctx.TryReadUInt64(addressesAddress + static_cast<uint64_t>(index) * 8,
                                   address) ||
                !ctx.TryReadUInt32(sizesAddress + static_cast<uint64_t>(index) * 4,
                                   size)) {
                LOG_WARNING("GPU", "Synthetic graphics submission argument arrays are unreadable.");
                ctx.SetReturn(-1);
                return -1;
            }
            if (address == 0 || size == 0 || (size % 4u) != 0 ||
                address > UINT64_MAX - size) {
                LOG_WARNING("GPU", "Synthetic graphics submission contains an invalid buffer range.");
                ctx.SetReturn(-1);
                return -1;
            }
            ranges.push_back({address, size});
        }

        Core::Gpu::GpuExecutionResult result;
        std::string error;
        if (!service->Submit(ranges, result, error)) {
            LOG_WARNING("GPU", "Guest graphics submission failed: " + error);
            ctx.SetReturn(-1);
            return -1;
        }
        // Submit() owns the cancellation checks before parse, before queue
        // submission and before writeback. A cancellation that races after the
        // service has committed success must not turn the same submission into
        // a guest-visible failure with a successful counter.
        ctx.SetReturn(0);
        return 0;
    } catch (const std::exception& error) {
        LOG_ERROR("GPU", std::string("Guest graphics submission raised a host exception: ") +
            error.what());
        ctx.SetReturn(-1);
        return -1;
    } catch (...) {
        LOG_ERROR("GPU", "Guest graphics submission raised an unknown host exception.");
        ctx.SetReturn(-1);
        return -1;
    }
}

} // namespace Layra::Libs::Gpu
