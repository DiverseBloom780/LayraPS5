// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "i_cpu_backend.h"

namespace Layra::Core::Cpu {

/// Compatibility name retained for callers that specifically inject the
/// existing native implementation. New execution engines use ICpuBackend.
using INativeCpuBackend = ICpuBackend;

} // namespace Layra::Core::Cpu
