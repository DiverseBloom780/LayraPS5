// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "exported_function.h"
#include "cpu_context.h"

namespace Layra::HLE {

/// Generic AMD64 ELF __tls_get_addr bridge. It is intentionally registered by
/// the generic ELF symbol name, not a fabricated Sony NID or Orbis export.
inline ExportedFunction MakeGenericTlsResolverExport() {
    return {"__tls_get_addr", "__tls_get_addr", "generic-elf-tls", Generation::Gen5,
        [](CpuContext& context) {
            const uint64_t indexAddress = context.GetReg(CpuRegister::Rdi);
            uint64_t moduleId = 0;
            uint64_t offset = 0;
            if (indexAddress > UINT64_MAX - sizeof(uint64_t) ||
                !context.TryReadUInt64(indexAddress, moduleId) ||
                !context.TryReadUInt64(indexAddress + sizeof(uint64_t), offset) ||
                moduleId == 0 || moduleId > UINT32_MAX || !context.tlsAddressResolver) {
                const int32_t error = static_cast<int32_t>(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
                context.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<int64_t>(error)));
                return error;
            }
            try {
                context.SetReg(CpuRegister::Rax,
                    context.tlsAddressResolver(static_cast<uint32_t>(moduleId), offset));
                return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_OK);
            } catch (...) {
                const int32_t error = static_cast<int32_t>(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
                context.SetReg(CpuRegister::Rax, static_cast<uint64_t>(static_cast<int64_t>(error)));
                return error;
            }
        }};
}

} // namespace Layra::HLE
