// LayraPS5 - PS5 Emulator
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>

#include "../../hle/module_manager.h"
#include "../../hle/cpu_context.h"

namespace Layra::Libs::Kernel {

class GuestFileSystem;

/// Kernel file-descriptor and POSIX I/O exports. The registered NIDs and the
/// return/errno convention are adapted from
/// SharpEmu.Libs/Kernel/KernelMemoryCompatExports.cs and KernelExports.cs
/// (GPL-2.0-or-later). Other file-system operations remain implemented in
/// GuestFileSystem but are not registered without verified NIDs.
class KernelFileExports {
public:
    /// Registers handlers bound to the runtime-owned filesystem, so guest
    /// descriptors are closed with that runtime rather than through a
    /// process-wide singleton.
    static void RegisterExports(HLE::ModuleManager& manager,
                                std::shared_ptr<GuestFileSystem> fileSystem);

private:
    static int KernelOpen(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int KernelClose(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int KernelRead(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int KernelWrite(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int PosixOpen(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int PosixRead(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int PosixWrite(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int PosixClose(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int KernelLseek(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int KernelFstat(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int KernelStat(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int KernelMkdir(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int KernelRmdir(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int KernelUnlink(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int KernelRename(HLE::CpuContext& ctx, GuestFileSystem& files);
    static int KernelAprResolveFilepathsToIdsAndFileSizes(HLE::CpuContext& ctx,
                                                         GuestFileSystem& files);
};

} // namespace Layra::Libs::Kernel
