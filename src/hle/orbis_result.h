// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Layra::HLE {

/// Synthetic kernel-style result codes used by the Gen5 runtime.
/// Prefixed with ORBIS_GEN2 to distinguish from PS4-oriented ORBIS_* codes.
/// Ported from SharpEmu.HLE.OrbisGen2Result.
enum class OrbisGen2Result : int32_t {
    /// Indicates successful completion.
    ORBIS_GEN2_OK = 0,

    /// Operation is not permitted for the calling thread.
    ORBIS_GEN2_ERROR_PERMISSION_DENIED = static_cast<int32_t>(0x80020001),

    /// Requested export was not found.
    ORBIS_GEN2_ERROR_NOT_FOUND = static_cast<int32_t>(0x80020002),

    /// One or more arguments were invalid.
    ORBIS_GEN2_ERROR_INVALID_ARGUMENT = static_cast<int32_t>(0x80020003),

    /// Item already exists.
    ORBIS_GEN2_ERROR_ALREADY_EXISTS = static_cast<int32_t>(0x80020004),

    /// Completing the operation would deadlock.
    ORBIS_GEN2_ERROR_DEADLOCK = static_cast<int32_t>(0x8002000B),

    /// Waited-on object was deleted while the caller was blocked.
    ORBIS_GEN2_ERROR_DELETED = static_cast<int32_t>(0x8002000D),

    /// Target resource is busy.
    ORBIS_GEN2_ERROR_BUSY = static_cast<int32_t>(0x80020010),

    /// Operation should be retried later.
    ORBIS_GEN2_ERROR_TRY_AGAIN = static_cast<int32_t>(0x80020023),

    /// Operation timed out.
    ORBIS_GEN2_ERROR_TIMED_OUT = static_cast<int32_t>(0x8002003C),

    /// Blocked wait was canceled.
    ORBIS_GEN2_ERROR_CANCELED = static_cast<int32_t>(0x80020055),

    /// Behavior is recognized but not implemented yet.
    ORBIS_GEN2_ERROR_NOT_IMPLEMENTED = static_cast<int32_t>(0x8002FFFF),

    /// Memory access failed.
    ORBIS_GEN2_ERROR_MEMORY_FAULT = static_cast<int32_t>(0x80020101),

    /// CPU execution trapped on an unsupported instruction.
    ORBIS_GEN2_ERROR_CPU_TRAP = static_cast<int32_t>(0x80020102),
};

} // namespace Layra::HLE
