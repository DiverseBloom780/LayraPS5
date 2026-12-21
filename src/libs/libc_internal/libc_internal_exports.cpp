// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#include "libc_internal_exports.h"

#include "../../hle/hle_data_symbols.h"
#include "../../logging/log.h"

#include <iomanip>
#include <sstream>

namespace Layra::Libs::LibcInternal {

using namespace HLE;

namespace {

int ReturnCtypeTable(CpuContext& ctx, HleDataSymbols::LibcCtypeTable table) {
    // The tables live in the runtime's guest data page. Returning a host
    // pointer here would make every guest index dereference host memory.
    if (HleDataSymbols::Active() == nullptr) {
        LOG_ERROR("LIBC_INTERNAL", "ctype accessor called without an active HLE data page");
        return ctx.SetReturn(OrbisGen2Result::ORBIS_GEN2_ERROR_NOT_FOUND);
    }
    const uint64_t address = HleDataSymbols::LibcCtypeTableAddress(table);
    std::ostringstream addressText;
    addressText << "0x" << std::hex << address;
    LOG_INFO("LIBC_INTERNAL", std::string("ctype accessor ") +
        (table == HleDataSymbols::LibcCtypeTable::Ctype ? "_Getpctype" :
         table == HleDataSymbols::LibcCtypeTable::ToLower ? "_Getptolower" :
         "_Getptoupper") + " -> " + addressText.str());
    ctx.SetReg(CpuRegister::Rax, address);
    return 0;
}

} // namespace

void LibcInternalExports::RegisterExports(ModuleManager& manager) {
    const auto gen = Generation::Gen4 | Generation::Gen5;
    manager.RegisterExport({HleDataSymbols::kGetPctypeNid, "_Getpctype",
        "libSceLibcInternal", gen, GetPctype});
    manager.RegisterExport({HleDataSymbols::kGetPtoLowerNid, "_Getptolower",
        "libSceLibcInternal", gen, GetPtoLower});
    manager.RegisterExport({HleDataSymbols::kGetPtoUpperNid, "_Getptoupper",
        "libSceLibcInternal", gen, GetPtoUpper});
    LOG_INFO("LIBC_INTERNAL", "Registered libSceLibcInternal C-locale ctype accessors.");
}

int LibcInternalExports::GetPctype(CpuContext& ctx) {
    return ReturnCtypeTable(ctx, HleDataSymbols::LibcCtypeTable::Ctype);
}

int LibcInternalExports::GetPtoLower(CpuContext& ctx) {
    return ReturnCtypeTable(ctx, HleDataSymbols::LibcCtypeTable::ToLower);
}

int LibcInternalExports::GetPtoUpper(CpuContext& ctx) {
    return ReturnCtypeTable(ctx, HleDataSymbols::LibcCtypeTable::ToUpper);
}

} // namespace Layra::Libs::LibcInternal
