# APR and AGC Dcb builder reference notes

Preparation notes only. No code was added for these items. Paths below are
relative to `LayraPS5/`. Reference clones are
`reference code for LayraPS5/SharpEmu` (HEAD `0d1edf0`) and
`reference code for LayraPS5/KytyPS5`.

## 1. APR command-buffer and path resolution APIs

Sources: SharpEmu `src/SharpEmu.Libs/Kernel/KernelAprCompatExports.cs`,
`src/SharpEmu.Libs/Kernel/KernelMemoryCompatExports.cs`,
`src/SharpEmu.Libs/Ampr/AmprFileRegistry.cs`,
`src/SharpEmu.Libs/Ampr/AmprExports.cs`,
`src/SharpEmu.Libs/Ampr/AmprExports.Queues.cs`; KytyPS5
`src/libs/libAmpr.cpp`, `src/kernel/fileSystem.h`,
`src/kernel/fileSystem.cpp`.

### Function signatures and return arguments

| Export (NID) | SharpEmu | KytyPS5 | Guest arguments (rdi, rsi, rdx, rcx, r8, r9) |
|---|---|---|---|
| `sceKernelAprResolveFilepathsToIds` (`WT-5NKy42fw`) | `KernelMemoryCompatExports.cs:2068-2125` | `libAmpr.cpp:358-364` | `paths`, `count`, `ids`, `errorIndex` |
| `sceKernelAprResolveFilepathsToIdsAndFileSizes` (`gEpBkcwxUjw`) | `:1795-1873` | `:404-411` | `paths`, `count`, `ids`, `sizes`, `errorIndex` |
| `sceKernelAprResolveFilepathsWithPrefixToIds` (`i3HWvW35jao`) | not implemented | `:413-421` | `prefix`, `paths`, `count`, `ids`, `errorIndex` |
| `sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes` (`w5fcCG+t31g`) | `:1885-1972` | `:422-431` | `prefix`, `paths`, `count`, `ids`, `sizes`, `errorIndex` |
| `sceKernelAprResolveFilepathsToIdsForEach` (`eYAh2vlCY-U`) | not implemented | `:433-440` | `paths`, `count`, `ids`, `results` |
| `sceKernelAprResolveFilepathsToIdsAndFileSizesForEach` (`QzB4O+bJQyA`) | not implemented | `:441-448` | `paths`, `count`, `ids`, `sizes`, `results` |
| `sceKernelAprResolveFilepathsWithPrefixToIdsForEach` (`VB-BtuIW8Xc`) | not implemented | `:450-458` | `prefix`, `paths`, `count`, `ids`, `results` |
| `sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizesForEach` (`C+Khtbbx2g8`) | `:1978-2055` | `:460-467` | `prefix`, `paths`, `count`, `ids`, `sizes`, `results` |
| `sceKernelAprGetFileSize` (`WvEu7yl3Ivg`) | `:2170-2215` | `:385-402` | `id`, `size` |
| `sceKernelAprGetFileStat` (`ApkYaHb8Sek`) | `:2134-2168` | `:366-383` | `id`, `stat` |
| `sceKernelAprSubmitCommandBuffer` (`eE4Szl8sil8`) | `KernelAprCompatExports.cs:123-152` | `libAmpr.cpp:478-483` | `commandBuffer`, `priority` |
| `sceKernelAprSubmitCommandBufferAndGetResult` (`ASoW5WE-UPo`) | `:26-84` | `:469-476` | `commandBuffer`, `priority`, `result`, `outSubmissionId` |
| `sceKernelAprSubmitCommandBufferAndGetId` (`qvMUCyyaCSI`) | `:154-189` | `:485-494` | `commandBuffer`, `priority`, `outSubmissionId` |
| `sceKernelAprWaitCommandBuffer` (`rqwFKI4PAiM`) | `:86-121` | `:496-501` | `submissionId` (rsi/rdx unused; SharpEmu logs them as waitArg1/waitArg2) |

The `_TEST` submit variants (`0ers1N4C9CY`, `Omr9X+YmT7I`) and
`sceKernelWaitCommandBufferCompletion` (`3GqBPApWgPY`) have no reference
implementation. `gEpBkcwxUjw` is treated like a file-probe call in
`RoutineImportResults.cs:29` and `DirectExecutionBackend.Imports.cs:1930`.

### ResolveFilepaths* semantics

SharpEmu:
- `count` must be 1..1024. Required pointers must be non-null. Invalid
  arguments return `ORBIS_GEN2_ERROR_INVALID_ARGUMENT` (`0x80020003`) and set
  errno `EINVAL`; bad guest memory returns `ORBIS_GEN2_ERROR_MEMORY_FAULT`
  (`0x80020101`) and errno `EFAULT`
  (`KernelMemoryCompatExports.cs:1803-1812, 2077-2085`).
- Non-ForEach variants stop at the first missing file. They write
  `ids[i] = 0xFFFFFFFF`, `sizes[i] = 0`, `*errorIndex = i` when non-null, set
  errno `ENOENT` (2), put `-1` in RAX, and return `-1`.
  Success writes ids/sizes and returns `0` with RAX `0`
  (`:1838-1866, 2094-2111`).
- The implemented `WithPrefix...AndFileSizesForEach` continues past misses.
  Per entry it writes `ids[i] = 0xFFFFFFFF`, `sizes[i] = 0`, and
  `results[i] = ORBIS_GEN2_ERROR_NOT_FOUND` (`0x80020002`) on miss; success
  writes the id/size and `results[i] = 0`. Returns the resolved count in RAX
  (`:2010-2053`).
- Prefix join inserts one `/` after trimming trailing/leading slashes
  (`:2057-2075`). Tests:
  `tests/SharpEmu.Libs.Tests/Ampr/AprStreamingContractTests.cs:266-309, 426-529`.

Kyty:
- `ResolvePathsCommon` (`src/libs/libAmpr.cpp:215-286`) validates pointers and
  count and requires at least one of `ids`, `sizes`, `results`. Errors return
  `KERNEL_ERROR_EINVAL`/`EFAULT` via `KernelSyscallResult` (`:348-356`), which
  converts negative kernel errors to `-1` with POSIX errno.
- Prefix is concatenated literally with no slash insertion (`:249-262`).
- ForEach returns the resolved count; each `results[i]` gets the kernel status
  (`0` or `KERNEL_ERROR_ENOENT` = `0x80020002`). Non-ForEach stops at the first
  miss, writes `ids[i] = 0xFFFFFFFF`, `sizes[i] = 0`, `*error_index = i`, and
  returns `-1` with errno `ENOENT` (`:269-285`).
- Missing paths are cached as failures; mounts can invalidate failed resolves
  (`:131-140`). `ResolveOnePath` logs missing paths (`:186-191`).

### File ID assignment and lookup

SharpEmu (`src/SharpEmu.Libs/Ampr/AmprFileRegistry.cs`):
- `RegisterAprResolvedPath` (`:75-119`): keyed by resolved host path; the same
  host file returns the same ID. New ID is `FNV-1a(guestPath) & 0x00FFFFFF`
  (nonzero), linearly probed to the next free 24-bit ID on collision. IDs are
  stable across runs for the same guest path except collisions.
- `TryGetHostPath` (`:122-137`): high bit set (`>= 0x80000000`) uses the
  separate resolved-ID table; otherwise checks the APR table then the 31-bit
  app0 compatibility alias table (`$/`, `/app0/`, `app0/`, bare relative;
  `:342-360, 419-424`). Ambiguous aliases fail lookup.
- Tests: `AprStreamingContractTests.cs:22-113` verify the same ID is shared by
  `ResolveFilepathsToIds`, `ResolveFilepathsToIdsAndFileSizes`,
  `WithPrefix...`, `GetFileStat`, `GetFileSize`, and
  `AmprAprCommandBufferReadFile`.

Kyty (`src/libs/libAmpr.cpp:35-180, 142-213`):
- IDs are sequential 1-based indices into `g_files` (`:178-181`), assigned when
  a guest path first resolves successfully; IDs are never released. Directory
  entries report `file_size = 0x10000` in resolve output but store size 0 in
  `g_files` (`:175-180`). IDs are stable only for the process lifetime and
  resolution order; they are not hash-based.

### GetFileSize / GetFileStat

- `sceKernelAprGetFileSize`: on success writes `uint64_t size` to `rsi` and
  returns `0` (RAX `0`). SharpEmu errors: null `size` → `INVALID_ARGUMENT`;
  unknown ID or missing host file → `NOT_FOUND`; write fault → `MEMORY_FAULT`
  (`KernelMemoryCompatExports.cs:2173-2215`). Kyty errors via `-1` + errno:
  null size → `EINVAL`; bad range → `EFAULT`; unknown ID → `ENOENT`
  (`libAmpr.cpp:385-402`). Directory size: SharpEmu `65536`
  (`KernelMemoryCompatExports.cs:7789-7853`); Kyty returns cached `g_files` size
  (0 for directories).
- `sceKernelAprGetFileStat`: writes a 120-byte `SceKernelStat` at `rsi`.
  Layout (SharpEmu `KernelMemoryCompatExports.cs:87-105, 7910-7941`; Kyty
  `src/kernel/fileSystem.h:14-37` uses the same): `st_dev` 0 (u32),
  `st_ino` 4 (u32), `st_mode` 8 (u16; regular `0x81FF`, directory `0x41FF`),
  `st_nlink` 10 (u16), `st_uid` 12, `st_gid` 16, `st_rdev` 20 (u32),
  `st_atim` 24, `st_mtim` 40, `st_ctim` 56 (each 16-byte timespec = int64 sec +
  int64 nsec), `st_size` 72 (int64), `st_blocks` 80 (int64), `st_blksize` 88
  (u32), `st_flags` 92 (u32), `st_gen` 96 (u32), `st_lspare` 100 (i32),
  `st_birthtim` 104 (16 bytes). Tests check size at `stat[72..]`
  (`AprStreamingContractTests.cs:99-105`). SharpEmu sets regular `st_size` to
  host file length and directory size to 65536; Kyty computes directory size
  from packed entries (`src/kernel/fileSystem.cpp:1177-1201`). Error behavior
  matches GetFileSize. SharpEmu notes a title previously dereferenced a null
  result pointer when GetFileStat was missing (`KernelMemoryCompatExports.cs:2127-2133`).

### Submit / Wait command buffer semantics

Shared ABI:
- Command buffers are prepared by `libSceAmpr` exports
  (`sceAmprAprCommandBufferConstructor`, `sceAmprCommandBufferSetBuffer`,
  `sceAmprAprCommandBufferReadFile`, write-address/wait commands); the kernel
  Apr* submit APIs take the command-buffer object pointer. SharpEmu command
  buffer header is 0x18 bytes: type +0x00, offset +0x04, num +0x08, size +0x0C,
  data ptr +0x10 (`src/SharpEmu.Libs/Ampr/AmprExports.cs:22-30, 237-300, 407-452`).
  Read-file records are 0x14 bytes normally, 0x18 when extended (`:30-43`).
- Submission IDs are 32-bit, incrementing, skipping 0
  (`KernelAprCompatExports.cs:45-49`; Kyty `libAmpr.cpp:289-297`).
- Result buffer (when supplied) is 8 bytes: `int32_t result` at +0 and
  `uint32_t errorOffset` at +4 (record offset of the failing command, 0 on
  success). SharpEmu `TryWriteAprResult` (`KernelAprCompatExports.cs:191-200`);
  Kyty `ResultBuffer` (`libAmpr.cpp:37-40, 318-329`).

SharpEmu (`KernelAprCompatExports.cs:26-189`,
`AmprExports.Queues.cs:33-66, 239-360`):
- `SubmitCommandBufferAndGetResult`: rdi=command buffer, rsi=priority,
  rdx=resultAddress (optional), rcx=outSubmissionId (optional). A null command
  buffer returns `INVALID_ARGUMENT`. Allocates an ID, submits to the
  per-(engine, priority) APR queue, and stores the submission so Wait can
  retrieve it. Writes uint32 ID at rcx if non-null. The result buffer is written
  inline or on the queue thread, and again by Wait. Returns `0` or a submission
  or write error (`MEMORY_FAULT` if the ID/result write fails).
- `SubmitCommandBuffer`: rdi=command buffer, rsi=priority; does not store a
  waitable submission and has no out ID; returns submit status.
- `SubmitCommandBufferAndGetId`: rdi=command buffer, rsi=priority,
  rdx=outSubmissionId; null buffer or out ID returns `INVALID_ARGUMENT`; stores
  a submission with no result address and supports Wait.
- `WaitCommandBuffer`: rdi=submission ID; blocks until the submission finishes;
  writes the 8-byte result to the stored result address if non-null (write
  failure → `MEMORY_FAULT`). Unknown, zero, or never-issued ID →
  `ORBIS_GEN2_ERROR_NOT_FOUND`. Once waited, the ID leaves the table; a repeated
  wait on an already-issued ID (`id <= _nextSubmissionId`) succeeds with `0`.
  Tests: `AmprCommandQueueTests.cs:91-160`, `AprAsyncSubmitTests.cs:224-250`.
- Async behavior: APR runs on the queue worker by default
  (`SHARPEMU_APR_ASYNC != "0"`, `AmprExports.Queues.cs:26-28`): submit returns
  before the buffer runs; per (engine, priority) queues preserve submit order
  (`AmprCommandQueueTests.cs:45-69`). If `SHARPEMU_APR_ASYNC=0` and the queue is
  idle with waits already met, the buffer can run inline (`:16-34`,
  `AmprExports.Queues.cs:293-318`). Buffers waiting on an address/counter park
  the queue, not the submitting thread; a failed read stops the buffer before
  later writes, and the result arrives when the buffer ends
  (`AprAsyncSubmitTests.cs:71-87, 224-250`).

Kyty (`libAmpr.cpp:469-501, 1068-1235`):
- `SubmitCommandBufferAndGetResult`: same 4 registers; null command buffer or
  `priority > 6` → `EINVAL` via `-1` + errno; invalid result/out-ID range →
  `EFAULT`. Allocates an ID only if `out_submission_id` is non-null, writes it,
  and queues commands on one APR worker with 7 priority queues
  (`:1188-1230`). `SubmitCommandBuffer` submits with no out ID/result pointer
  (ID 0, not waitable). `SubmitCommandBufferAndGetId` requires non-null out ID,
  else `EINVAL`.
- The worker executes commands in priority queue order (scans queue 0..6 for a
  ready front; waits hold only that queue; polls up to 100 us while blocked on
  waits) (`:1110-1186`). On command completion or first failure it writes the
  8-byte result to the result pointer, marks the submission complete, and drops
  it (`:1158-1182`). Failure result is the kernel error (negative `0x8002xxxx`)
  and `errorOffset` is the failing command record offset.
- `WaitCommandBuffer`: blocks until the ID completes, then removes it; unknown
  or already-waited ID returns `KERNEL_ERROR_ESRCH` (`0x80020003`) via `-1` +
  errno (differs from SharpEmu's repeat-wait success).

### Differences to record before implementation

- IDs: SharpEmu uses stable 24-bit FNV hash IDs with probing and app0 alias
  compatibility; Kyty uses sequential 1-based process-local IDs. Both are looked
  up through the same registry as read-file, GetFileSize, and GetFileStat.
- Repeat Wait: SharpEmu returns success for an already-issued ID after the
  first wait; Kyty returns ESRCH. Unknown IDs: SharpEmu NOT_FOUND; Kyty ESRCH
  (`0x80020003`).
- Error style: SharpEmu GetFileSize/GetFileStat return OrbisGen2Result codes
  (`0x80020002`, `0x80020101`, `0x80020003`); Kyty converts all negative kernel
  errors to `-1` plus POSIX errno via `KernelSyscallResult`. Resolve misses are
  `-1` with errno `ENOENT` in both.
- Prefix join: SharpEmu inserts `/` as needed; Kyty concatenates literally.
- SharpEmu has no implementation for prefix-ids-only variants, non-prefix
  ForEach variants, `_TEST` submit variants, or
  `sceKernelWaitCommandBufferCompletion`; Kyty implements all 8 resolve variants
  but still not the `_TEST` variants or `WaitCommandBufferCompletion`.
- Priority: Kyty validates APR priority 0..6; SharpEmu does not range-check in
  the handler.

### Reference log evidence

`reference logs for LayraPS5/SBSP The Cosmic Shake.txt` (Kyty log for
PPSA16527):
- Lines 11941-11947: `Equeue create: APREventQueue`, then six
  `AMPR event add` lines with `eq=0x0000000100000003`, ids 29950..29955,
  udata 0.
- Lines 11951, 11962: thread create/run `FAPREventQueueListener`, id 2, entry
  `0x901b60b80`, arg `0x10a0ed9fc0`, stack size 1,310,720.
- Lines 23000, 23004, 23008, 23012, 23094, 45211: `APR resolve missing path:
  /app0/... -> F:/PS5/PPSA16527-app0\...` for `icudt64l/lang/en_us_posix.res`,
  `lang/en_us.res`, `region/en_us_posix.res`, `region/en_us.res`,
  `curr/en_us.res`, and `cosmicshake/saved/preferences/editorkeybindings.txt`.
  These messages come from Kyty `libAmpr.cpp:190` (`ResolveOnePath`); they prove
  APR path resolution ran and tolerated missing files, but the Kyty log does not
  print argument registers, IDs, or return values for these calls.
- No `AprSubmitCommandBuffer`/`AprWaitCommandBuffer`/`AprResolveFilepaths*`
  call traces are present in any reference log. SharpEmu reference logs
  (`PPSA29344-...log`, `PPSA03130-...log`) contain only `H8AprKeZtNg` (an
  unrelated libc object symbol) and no APR HLE traces.

### Current LayraPS5 state (reference only)

- No APR exports are registered in LayraPS5 (`grep "sceKernelApr"` over `src`
  and `tests` finds no matches; `src/libs/kernel/runtime_compat_exports.h` has no
  Apr entries).
- In the 65-name PPSA29344 dlsym table, all APR names are unregistered with
  existing guest import stubs returning NOT_FOUND; this includes
  `WT-5NKy42fw`, `gEpBkcwxUjw`, `QzB4O+bJQyA`, `eYAh2vlCY-U`, `i3HWvW35jao`,
  `w5fcCG+t31g`, `C+Khtbbx2g8`, `VB-BtuIW8Xc`, `WvEu7yl3Ivg`, `ApkYaHb8Sek`,
  `eE4Szl8sil8`, `qvMUCyyaCSI`, `ASoW5WE-UPo`, `0ers1N4C9CY`,
  `Omr9X+YmT7I`, `rqwFKI4PAiM`; also `sceKernelWaitCommandBufferCompletion`
  (`3GqBPApWgPY`).
- `LayraRuntime::ResolveDynamicSymbol` (`src/core/runtime/layra_runtime.cpp`)
  computes the NID for libkernel pseudo-handles, tries registered exports, then
  `tryExisting(nid)` (reuses guest import stub), else returns failure (ESRCH).
  The recompiler's unresolved import path sets
  `RAX = ORBIS_GEN2_ERROR_NOT_FOUND` (`0xFFFFFFFF80020002`). `_TEST` names have
  no reference implementation to copy.

## 2. AGC Dcb* packet builders

Sources: SharpEmu `src/SharpEmu.Libs/Agc/AgcExports.cs`,
`AgcExports.RegisterPackets.cs`, `AgcExports.DrawPackets.cs`,
`AgcExports.Events.cs`, `AgcExports.PacketStubs.cs`,
`AgcExports.PacketWrites.cs`; KytyPS5 `src/libs/libAgcDriver.cpp`,
`src/libs/agc.h`, `src/libs/agc.cpp`. LayraPS5 current AGC exports:
`src/libs/agc/agc_exports.cpp`, `src/libs/agc/agc_exports.h`.

### Export IDs and matching GetSize exports

| Export | NID | GetSize export | NID | Size returned |
|---|---|---|---|---|
| `sceAgcDcbSetCxRegistersIndirect` | `ZvwO9euwYzc` | `sceAgcDcbSetCxRegistersIndirectGetSize` | `GBCh3zCihoU` | 20 bytes |
| `sceAgcDcbSetShRegistersIndirect` | `-HOOCn0JY48` | `sceAgcDcbSetShRegistersIndirectGetSize` | `nNlUtdDDvZ0` | 20 bytes |
| `sceAgcDcbSetUcRegistersIndirect` | `hvUfkUIQcOE` | `sceAgcDcbSetUcRegistersIndirectGetSize` | `UQGTw4xRlcM` | 20 bytes |
| `sceAgcDcbSetIndexCount` | `8N2tmT3jmC8` | `sceAgcDcbSetIndexCountGetSize` | `mljzuGDZRQ4` | 8 bytes |
| `sceAgcDcbEventWrite` | `aJf+j5yntiU` | `sceAgcDcbEventWriteGetSize` | `C4l9fB17t8w` | 8 or 16 bytes |

Refs: SharpEmu `AgcExports.RegisterPackets.cs:240-305`,
`AgcExports.DrawPackets.cs:61-89`, `AgcExports.Events.cs:43-98`; Kyty
`src/libs/libAgcDriver.cpp:99-109, 132-133`, `src/libs/agc.h:144-166, 209-211`.

### Command buffer model

- Guest `CommandBuffer` layout: cursor-up at `+0x10`, cursor-down at `+0x18`,
  buffer-full callback at `+0x20`, user data at `+0x28`, reserved dwords at
  `+0x30` (`AgcExports.cs:200-204`; Kyty `agc.cpp:247-256` also shows `bottom`
  `+0x00` and `top` `+0x08`).
- Builders allocate dwords from `cursor_up`, write the packet at the old cursor,
  then advance `cursor_up` by `packet_dwords * 4`. SharpEmu computes
  `nextCursor = cursorUp + sizeDwords * 4` and stores it before writing packet
  dwords (`AgcExports.cs:583-666`). Kyty `AllocateDW` returns `cursor_up` and
  advances `cursor_up += sizeDw` (`agc.cpp:301-313`).
- Free space is measured in dwords between the cursors minus `reserved_dw`.
  SharpEmu uses `unchecked((uint)((long)(cursorDown - cursorUp) / 4))`, then
  `Max(available, reserved) - reserved` (`AgcExports.cs:670-677`). If space is
  insufficient, both call the guest buffer-full callback if present, then
  re-read the cursors; without a callback, or on callback failure, they return
  null/0 and do not advance the cursor (`AgcExports.cs:583-655`; Kyty
  `agc.cpp:258-300`).
- No rollback on failed packet write: SharpEmu allocates/advances first, then
  writes (`AgcExports.cs:556-557`; `AgcPacketWrites.cs:13-14` notes neither
  emitter rolls the cursor back). Kyty advances in `AllocateDW` before filling
  the dwords.
- SharpEmu serializes command-buffer cursor updates per buffer with 64 striped
  locks (`AgcExports.cs:508-527`). Kyty has no lock in `CommandBuffer`.
- PM4 type-3 header: `0xC0000000 | (((length_dwords - 2) & 0x3FFF) << 16) |
  ((op & 0xFF) << 8) | ((reg & 0x3F) << 2)` (`AgcExports.cs:691-695`).
  `length_dwords` includes the header. Packets are pure dword arrays with no
  extra alignment or padding; guest VAs must be dword-aligned.

### sceAgcDcbSet{Cx,Sh,Uc}RegistersIndirect

- ABI: `(CommandBuffer* buf = RDI, const ShaderRegister* regs = RSI,
  uint32_t num_regs = RDX)`. `ShaderRegister` table entries are 8 bytes
  `{u32 offset, u32 value}` (`AgcExports.RegisterPackets.cs:20-21`).
- Emits one 5-dword packet (20 bytes):
  - dword 0: `Pm4(5, op, 0)`
  - dword 1: `(uint32_t)(regs & 0xFFFFFFFC)` (low 2 bits cleared)
  - dword 2: `(uint32_t)(regs >> 32)`
  - dword 3: `0x80000000`
  - dword 4: `num_regs & 0x3FFF`
  (`AgcExports.RegisterPackets.cs:330-350`; Kyty `agc.cpp:841-847`).
- Opcodes: Cx `0x9F`, Sh `0x63`, Uc `0x64` (`AgcExports.cs:50-52, 59`;
  Kyty `agc.cpp:820-828`). SharpEmu writes `Pm4(5, op, 0)` so register field R=0
  for all three. Kyty sets R=1 for Uc in Trinity mode, otherwise 0
  (`agc.cpp:837-839, 843`); Cx and Sh are R=0 in both.
- Behavior: does not read or copy the register table. It only checks `buf != 0`
  and room for 5 dwords. Returns packet address in RAX (0 on failure); C return
  is `ORBIS_GEN2_OK` (0). `num_regs` is truncated to 14 bits (`& 0x3FFF`).
- GetSize: takes no arguments; returns fixed 5 * 4 = 20 bytes regardless of
  `num_regs` (`AgcExports.RegisterPackets.cs:328`; Kyty
  `agc.cpp:2291-2294, 2318-2321`).

### sceAgcDcbSetIndexCount

- ABI: `(CommandBuffer* buf = RDI, uint32_t index_count = RSI)`.
- Emits 2 dwords (8 bytes): header `Pm4(2, 0x13 /* INDEX_BUFFER_SIZE */, 0)`,
  payload `max(index_count, 1)`. Count 0 still writes 1
  (`AgcExports.DrawPackets.cs:61-77`; Kyty `agc.cpp:2393-2408`).
- Advances cursor by 8 bytes; returns packet address in RAX (0 if `buf == 0` or
  no room). GetSize: no arguments; returns fixed 8 bytes
  (`AgcExports.DrawPackets.cs:79-89`; Kyty `agc.cpp:2410-2412`).

### sceAgcDcbEventWrite

- ABI: `(CommandBuffer* buf = RDI, uint8_t event_type = RSI,
  const void* address = RDX)`.
- SharpEmu rejects `buf == 0` or `event_type > 0x3F` (returns 0 in RAX). Packet
  shape:
  - Addressed events `0x38`, `0x39`: 4 dwords (16 bytes). dword 0 =
    `Pm4(4, 0x46, 0)`; dword 1 = `event_type | (1 << 8)`; dword 2 =
    `address & ~7`; dword 3 = `address >> 32`.
  - Events `0x07`, `0x0F`, `0x10`: 2 dwords (8 bytes). dword 1 =
    `event_type | (4 << 8)`.
  - Other types `<= 0x3F`: 2 dwords (8 bytes). dword 1 = `event_type`.
  (`AgcExports.Events.cs:43-75`; Kyty `agc.cpp:2910-2937` gives the same shapes.)
- Advances cursor by 16 bytes for `0x38`/`0x39`, else 8 bytes; returns packet
  address in RAX.
- GetSize takes event type as the first argument in `RDI` (not `RSI`).
  SharpEmu returns 16 for `0x38`/`0x39`, 8 for `<= 0x3F`, and 0 for `> 0x3F`
  (`AgcExports.Events.cs:84-98`). Kyty returns 16 for `(type & 0xFE) == 0x38`,
  else 8, without rejecting `> 0x3F` (`agc.cpp:2939-2942`).
- Related: `sceAgcAcbEventWrite` always writes the 2-dword form; its GetSize is
  8 bytes (`AgcExports.Events.cs:20-41, 73-81`).

### Return and ABI notes for Layra

- Both references return the new packet's guest address in RAX (0 on failure).
  SharpEmu's handler sets RAX to the pointer and returns `ORBIS_GEN2_OK` as the
  C int (`AgcExports.cs:679-683`). GetSize puts the byte size in RAX and returns
  that size as the int.
- Because Layra guest pointers are 64-bit, Layra builders must write the full
  64-bit pointer to RAX (`SetReg(Rax, address)`) and return `kOk`;
  `CpuContext::SetReturn(int)` would truncate the pointer.
- SharpEmu packet stubs independently confirm the exact dwords: indirect
  registers `AgcExports.PacketStubs.cs:88-89, 116-118`; index count clamped to
  at least 1 at `PacketStubs.cs:120-124`.

### Current LayraPS5 state (reference only)

- `src/libs/agc/agc_exports.cpp` currently registers 24
  `libSceAgc`/`libSceAgcDriver` exports (`kExports` at line 653): init/query/create
  shapes, counted no-op submissions, draw/dispatch/flip no-ops, and
  `sceAgcCbReleaseMem` label completion. It has no Dcb builder that writes a
  packet, no GetSize exports, and `State` (line 62) tracks only counters and
  first-log flags, not command-buffer state. The listed builder NIDs are not
  registered.
- `src/libs/agc/agc_exports.h:27-50` likewise has no command-buffer or packet
  fields.
