// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "exported_function.h"
#include "cpu_context.h"

namespace Layra::HLE {

/// AMD64 __tls_get_addr handler shared by the libKernel NID vNe1w4diLCs
/// export and the generic ELF-by-name bridge. The argument points at
/// {module_id, offset}; the result is the current thread's TLS block plus
/// offset. Resolution failures (unknown module, offset outside the block, no
/// thread TLS context) publish a null pointer with an OK result, matching
/// SharpEmu GuestTlsTemplate.ResolveAddress, rather than a fake pointer.
inline int TlsGetAddr(CpuContext& context) {
    const uint64_t indexAddress = context.GetReg(CpuRegister::Rdi);
    if (indexAddress == 0) return context.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_INVALID_ARGUMENT);
    if (indexAddress > UINT64_MAX - sizeof(uint64_t)) {
        return context.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    uint64_t moduleId = 0;
    uint64_t offset = 0;
    if (!context.TryReadUInt64(indexAddress, moduleId) ||
        !context.TryReadUInt64(indexAddress + sizeof(uint64_t), offset)) {
        return context.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_MEMORY_FAULT);
    }
    uint64_t address = 0;
    if (context.fsBase != 0 && moduleId != 0 && moduleId <= UINT32_MAX &&
        context.tlsAddressResolver) {
        try {
            address = context.tlsAddressResolver(static_cast<uint32_t>(moduleId), offset);
        } catch (...) {
            address = 0;
        }
    }
    context.SetReg(CpuRegister::Rax, address);
    return static_cast<int>(OrbisGen2Result::ORBIS_GEN2_OK);
}

/// libKernel __tls_get_addr (NID vNe1w4diLCs). The runtime registers this in
/// place of the generic alias so ELF symbol imports keep one unambiguous name.
inline ExportedFunction MakeTlsGetAddrExport() {
    return {"vNe1w4diLCs", "__tls_get_addr", "libKernel", Generation::Gen4 | Generation::Gen5,
        TlsGetAddr};
}

/// Generic AMD64 ELF __tls_get_addr bridge used by standalone loader fixtures.
inline ExportedFunction MakeGenericTlsResolverExport() {
    return {"__tls_get_addr", "__tls_get_addr", "generic-elf-tls", Generation::Gen5,
        TlsGetAddr};
}

} // namespace Layra::HLE
