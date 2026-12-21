# Phase 3C: Guest TLS Foundation

## Status

**Incomplete.** Startup static TLS templates, external static TLS relocation,
and guest-side mutation continuity through process entry are verified on the
current Windows host. Dynamic TLS and PS5 ABI compatibility are not proven.

**Phase 3C.1 update:** native FS execution and HLE host-state restoration pass
synthetic tests on the current Windows host. Runtime startup now registers
startup templates, allocates and attaches a primary context before guest
initializers, and tears it down after dispatch returns. Provider-aware
cross-module static TLS relocations are implemented and tested for an
executable importing TLS from a dependency. Generic ELF `__tls_get_addr`
resolves IDs already present in the startup static block; dynamic TLS/DTV
allocation is not implemented. A dedicated three-module native guest test now
verifies initializer-to-entry continuity across A, B, main, and an HLE
transition in 100 full runtime iterations. PS5 TCB compatibility remains open. See
[Phase 3C.1: Native Guest FS TLS](Phase3C1_Native_TLS.md).

## Implemented

- `GuestTlsManager` registers startup module templates by stable, nonzero module
  ID. It validates file size versus memory size, power-of-two alignment, ELF
  alignment bias, duplicate IDs, supported maximum sizes, and overflow.
- Static blocks use AMD64 Variant II's TP-relative placement rule. Each
  `GuestTlsContext` receives a distinct mapped guest address range, zero-filled
  by guest memory mapping, then populated from each module's initialization
  image. Context destruction requests release of its exact mapping.
- The SELF/ELF loader now computes the static offset as startup TLS modules are
  loaded. `DTPOFF64` applies a checked symbol-plus-addend calculation;
  `TPOFF64` writes the signed TP-relative result; `DTPMOD64` writes the local
  module ID. Provider-aware external TLS symbols carry provider ID, offset,
  module size, static offset, binding, and module name through dependency-scope
  resolution. TLS symbols are excluded from ordinary function/data lookup.
  Missing providers, invalid offsets, and ambiguous strong providers fail
  explicitly. Dynamic TLS/DTV models are unsupported.
- Runtime startup registers PT_TLS templates by loader-assigned process-local
  ID, validates sizes/alignment/image metadata, checks each static offset
  against the loader, and attaches a primary context before preinitializers.
  A separate 100-run startup/teardown test checks context mapping release. A
  synthetic guest fixture verifies generic ELF resolver lookup and TLS value
  continuity across HLE dispatches. The `runtime_guest_tls_continuity` test
  executes actual FS-relative loads/stores in dependency A, dependency B, and
  main initializers, performs an HLE call, then verifies all values at process
  entry. It repeats 100 independent runtimes and includes a pre-entry
  context-replacement negative control.

## ABI evidence and assumptions

The implementation follows the generic x86-64 ELF Variant II layout used by
the local SharpEmu reference. SharpEmu is GPL-2.0-or-later; LayraPS5's code here
was written independently, and no source was copied. This layout is a working
generic AMD64 assumption, **not verified PS5 ABI behavior**.

The TCB words currently seeded by `GuestTlsManager` match the existing
SharpEmu-compatible startup shim in this codebase. Their PS5 field meanings and
the magic value are not independently confirmed. FreeBSD AMD64 source defines
its own `tcb_self`, `tcb_dtv`, and `tcb_thread` at offsets 0, 8, and 16; that is
not proof of PS5 fields. Generic ELF TLS describes per-thread DTV entries
indexed by process-local module ID and a dynamic resolver. LayraPS5 has a
generic ELF `__tls_get_addr` handler for startup static TLS IDs, but no DTV or
lazy dynamic TLS allocation. PS5 TCB, FS/GS conventions, module-ID rules, and
runtime TLS behavior remain open. No claim is made for dynamic TLS, runtime-loaded TLS
modules, guest pthreads, destructors, or module unload.

Windows documents `PF_RDWRFSGSBASE_AVAILABLE` as the availability signal for
`RDFSBASE`, `RDGSBASE`, `WRFSBASE`, and `WRGSBASE`. Windows x64 uses GS for its
TEB/TLS pointer, while the public x64 `CONTEXT` structure exposes `SegFs` and
`SegGs` selectors but no FS-base member. Therefore `SetThreadContext` alone is
not a validated way to establish guest FS base. Phase 3C.1 adds a guarded
FSGSBASE trampoline and HLE/exception/cancellation restore path, validated on
the current Windows host. This is not a guarantee for every Windows version or
machine; broader guest execution remains outside the verified capability.

References:

- [Microsoft `IsProcessorFeaturePresent` and `PF_RDWRFSGSBASE_AVAILABLE`](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-isprocessorfeaturepresent)
- [Microsoft x64 `CONTEXT` structure](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-context)
- [Microsoft PE TLS behavior and x64 GS use for the TEB](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format)
- [x86-64 psABI project](https://gitlab.com/x86-psABIs/x86-64-ABI)
- [Drepper ELF TLS paper](https://www.uclibc.org/docs/tls.pdf)
- [FreeBSD libc TLS source](https://cgit.freebsd.org/src/tree/lib/libc/gen/tls.c?id=95ee2897e98f5d444f26ed2334cc7c439f9c16c6)
- SharpEmu local reference: `SharpEmu.HLE/GuestTlsTemplate.cs`,
  `SharpEmu.Core/Loader/SelfLoader.cs`, and
  `SharpEmu.Core/Cpu/Native/DirectExecutionBackend.cs`.

## Tests

The synthetic TLS tests cover PT_TLS metadata and static offset extraction,
module ID stability, alignment and bias, malformed size/alignment, overflow,
initial image copying, zero fill, independent guest contexts, mapping release,
and local/external `DTPMOD64`, `DTPOFF64`, and `TPOFF64` values. Runtime tests
load two TLS-bearing dependencies, resolve an executable TLS import to its
provider, run initializers and entry, and repeat startup and teardown 100
times. The resolver fixture executes guest code that looks up a startup static
TLS module through a generic ELF `tls_index`, then checks reads and writes
survive HLE dispatches. Separate native tests exercise real FS-relative
instructions, HLE continuity, host `thread_local`, independent contexts,
cancellation, and an access violation. `runtime_guest_tls_continuity` covers
actual FS-relative guest accesses across three runtime modules, HLE, and process
entry over 100 independent startups; its negative control replaces the primary
context before entry and requires the guest verification trap to occur. A
100-round memory regression test exercises partial
unmap across reservation granules; transactional rollback for partial mapping
failures and ownership of overlapping mappings remain open.

## Remaining work

1. Extend provider tests to weak definitions, sibling scope, malformed metadata,
   and invalid addends.
2. Implement dynamic TLS resolver and DTV only when the target ABI is
   established.
3. Confirm PS5 TCB and TLS behavior from primary Orbis evidence or legally
   distributable homebrew fixtures before describing it as verified.
