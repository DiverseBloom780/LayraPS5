// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Minimal libSceAgc / libSceAgcDriver HLE surface. This is an independent
// implementation written for LayraPS5. The guest ABI facts it relies on
// (NID identifiers, register order, structure offsets and result codes) were
// cross-checked against the local SharpEmu and KytyPS5 reference snapshots
// under "reference code for LayraPS5". No GPU work is executed here.

#pragma once

#include <cstdint>

#include "../../hle/module_manager.h"

namespace Layra::Libs::Agc {

/// HLE surface for the AGC imports observed in the PPSA29344 eboot.
/// Init/create calls return fake handles, query calls write plausible
/// defaults, and submission calls are counted no-ops. The fence shape
/// (sceAgcCbReleaseMem) completes an explicit label pointer immediately so
/// guest polling does not wait for GPU work that never runs.
class AgcExports {
public:
    static void RegisterExports(HLE::ModuleManager& manager);
    static void ResetState();

    struct Stats {
        uint64_t initCalls = 0;
        uint64_t defaultsQueries = 0;
        uint64_t createShaders = 0;
        uint64_t createPrimStates = 0;
        uint64_t interpolantMappings = 0;
        uint64_t owners = 0;
        uint64_t resources = 0;
        uint64_t submissions = 0;
        uint64_t draws = 0;
        uint64_t dispatches = 0;
        uint64_t flips = 0;
        uint64_t suspendPoints = 0;
        uint64_t releaseMemCalls = 0;
        uint64_t labelsCompleted = 0;
    };

    static Stats GetStats();
};

} // namespace Layra::Libs::Agc
