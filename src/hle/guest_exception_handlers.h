// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include "orbis_result.h"

namespace Layra::HLE {

/// Process-wide guest exception handler table.
///
/// The NIDs and the allowed-signal set are derived from the pinned SharpEmu
/// reference (KernelExceptionCompatExports.cs). The handler ABI used by the
/// runtime is intentionally synthetic: the handler receives
/// (signum, 0, 0), not a retail ucontext or an emulator-specific structure.
class GuestExceptionHandlers {
public:
    static bool IsAllowedSignal(int signum);
    static bool Install(int signum, uint64_t handler, OrbisGen2Result& outResult);
    static bool Remove(int signum, OrbisGen2Result& outResult);
    static bool TryGet(int signum, uint64_t& outHandler);

    /// Test/runtime teardown helper. This clears only the host-side handler
    /// table; it does not touch guest memory.
    static void ClearAll();
};

} // namespace Layra::HLE
