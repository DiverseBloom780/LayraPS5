# Phase 3C.1: Native Guest FS TLS

## Status

**Incomplete.** Native AMD64 FS-relative execution works in isolated tests on
this Windows machine. The executable startup pipeline registers PT_TLS
templates, allocates one runtime-owned context before guest initializers, and
attaches it through initializers and process entry. A synthetic two-dependency
TLS process reaches entry and passed 100 create/run/teardown iterations.
Provider-aware cross-module `DTPMOD64`, `DTPOFF64`, and `TPOFF64` relocation is
implemented and covered by a synthetic runtime loader fixture. A generic ELF
`__tls_get_addr` HLE handler can resolve module IDs already present in the
startup static TLS context. Dynamic TLS/DTV, end-to-end TLS writes across three
actual runtime initializers and process entry, and PS5-specific TCB compatibility
remain unverified.

## Capability probe

The isolated `LayraPS5NativeTlsProbe` test first checks Windows
`PF_RDWRFSGSBASE_AVAILABLE` (feature value 22), then launches a child process
with a 10-second wait bound. In that process a worker records its own FS and GS
bases, changes FS base to a test allocation, performs MASM FS-relative reads
and writes, restores the saved FS base, checks its host `thread_local` value,
checks GS, and joins normally. The child prevents an instruction fault from
terminating the parent test runner.

On the current host the probe passed. The Windows feature query is used rather
than CPUID alone; the actual instruction sequence then verifies it in a child.
Unsupported environments return CTest's skip code 77. This is a host-specific
capability result, not a Windows-version-independent guarantee.

## Backend mechanism

When a dispatch has a validated `GuestTlsContext`, the Windows backend checks
`PF_RDWRFSGSBASE_AVAILABLE` and creates a short executable bootstrap thunk. The
thunk saves RAX/R11, captures the worker's actual FS base into backend-owned
storage, installs the guest FS base with `WRFSBASE`, restores those guest
registers, and transfers to the requested entry point without calling C++ on
the guest stack. GS is not written by the bootstrap.

At a VEH entry, the handler reads the active guest FS base and switches to the
saved worker FS base before HLE or other host-side C++ handling. If execution
resumes, the handler restores the captured guest FS value immediately before
returning `EXCEPTION_CONTINUE_EXECUTION`. On a terminal trap it restores and
checks the saved host FS base before restoring the original worker `CONTEXT`;
the worker then follows the existing normal `GuestThreadProc` return path.
The backend does not use `CONTEXT.SegFs` as a base setter. Forced
`TerminateThread` fallbacks were removed from the touched setup/wait paths.

The probe and native guest test show that Windows exception dispatch and this
VEH path worked with guest FS installed on the current Windows build. The
synthetic guest executes real `FS:[TP-8]` reads and writes, crosses two HLE
traps, and the HLE handler observes its host `thread_local` value across those
calls. The same synthetic stress test also covers two startup TLS modules,
separate logical contexts, a cooperative cancellation boundary, a guest access
violation, and 100 fresh execution/teardown iterations.

After runtime integration, `build-phase3c1` built both Debug and Release and
each full CTest run passed all 15 tests. The multi-module test includes 100
runtime startup/teardown iterations with two TLS-bearing dependencies.

## Logical TLS ownership

`LayraRuntime` registers TLS-bearing modules in process-local module-ID order,
checks captured template metadata and computed offsets against the loader's
values, and logs the resulting layout. It allocates the primary context before
preinitializers and retains it through dependency initializers, executable
initializers, and process entry. Once the native worker returns, the runtime
detaches and releases the context. A two-module runtime fixture reaches process
entry, and 100 runtime startup/teardown loops check that TLS mappings are
released. The fixture does not yet mutate TLS through FS-relative instructions
and check persistence at process entry.

The repeated teardown exposed that Windows guest mappings are reserved per
64 KiB allocation granule. `NativeVirtualMemory::Unmap` now decommits each
granule piece separately, matching the allocation strategy, before releasing
unused reservations. Partial unmap splits the tracked region and retains
neighboring pages and a reservation while another tracked range uses that
granule. A 100-round test maps across multiple granules, removes an interior
range, verifies both neighbors, then checks reservation release after the final
range is removed. A complete transaction rollback for failures partway through
`Map` (reserve, commit, or protection) is not yet covered; overlapping ELF
segments also share backing pages without per-owner reference counts, so a
partial unmap of overlapping logical owners needs further design and tests.

## Generic ELF resolver scope

`src/hle/generic_tls_resolver.h` registers the ELF `__tls_get_addr` spelling as
a generic HLE export (not a Sony NID). It accepts the AMD64 ELF two-word
`tls_index` through RDI, resolves `(module ID, offset)` in the attached context,
and returns the guest address in RAX. The initial implementation resolves only
modules allocated in the startup static TLS block; it does not lazily allocate
dynamic TLS or maintain a DTV. A synthetic guest instruction fixture calls the
handler across HLE dispatch, reads and writes its TLS value, and verifies the
value persists across dispatches. Replacing the attached context makes lookup
fail through the guest's error branch. This is evidence for LayraPS5's generic
ELF plumbing only, not for Orbis import identity or Sony's resolver ABI.

## Relocations and ABI scope

`DTPMOD64`, `DTPOFF64`, and `TPOFF64` support local symbols, symbol-index-zero
relocations with relocation-specific semantics, and external TLS symbols
resolved through a provider-aware dependency-scope map. The map carries the
provider TLS module ID, symbol offset, module size, static offset, binding, and
provider name. TLS exports are excluded from ordinary function/data resolution.
Missing providers, non-TLS definitions, bad offsets, and ambiguous strong
providers fail explicitly. Synthetic tests check provider ID, DTPOFF value,
TPOFF value, and missing-provider diagnostics; a runtime fixture resolves an
executable import to a TLS-bearing dependency. No dynamic TLS/DTV model or
`__tls_get_addr` implementation is supported.

### ABI evidence table

| Topic | Public evidence | LayraPS5 / PS5 status |
|---|---|---|
| Thread pointer | Generic x86-64 ELF TLS uses FS and Variant II. FreeBSD AMD64 code uses a TCB at TP. | Generic behavior documented; PS5 use is inferred from AMD64 and SharpEmu, not confirmed by Sony. |
| TCB offsets | FreeBSD AMD64 defines `tcb_self` at 0, `tcb_dtv` at 8, and `tcb_thread` at 16. | FreeBSD-specific only. LayraPS5's extra seeded words/magic are assumptions, not verified PS5 fields. |
| DTV | Generic ELF TLS indexes per-thread DTV entries by process-local module ID; cited FreeBSD libc code uses `dtv[module + 1]`. | LayraPS5 has no DTV. FreeBSD indexing is not proof of PS5 behavior. |
| Module IDs | Generic ELF TLS uses process-local IDs; generic ABI descriptions require executable ID 1. | LayraPS5 currently uses dependency-first order; whether PS5 requires executable ID 1 is unresolved. |
| Static alignment | Generic AMD64 Variant II puts startup TLS below TP and applies per-module size/alignment. | Synthetic layout tested; exact PS5 alignment/bias requirements unverified. |
| Dynamic TLS address | Generic ELF `__tls_get_addr` takes a `tls_index` pair; Drepper and x86-64 psABI describe the generic model. | Generic HLE spelling and startup-static lookup implemented; dynamic DTV allocation remains unsupported. Orbis identity/calling convention unverified. |
| PS5 kernel/libc | No public primary Sony/Orbis source located that defines TCB/DTV fields, module IDs, or resolver calling convention. | Unknown. PS4-specific behavior is not used as proof. |

Sources: [Drepper's ELF TLS paper](https://www.uclibc.org/docs/tls.pdf),
[FreeBSD libc TLS implementation](https://github.com/freebsd/freebsd-src/blob/95ee2897e98f5d444f26ed2334cc7c439f9c16c6/lib/libc/gen/tls.c#L1201-L1219),
and the [x86-64 psABI project](https://gitlab.com/x86-psABIs/x86-64-ABI).
These generic references do not establish Sony ABI compatibility.

### Revision-pinned research notes

| Source and revision | File / lines | Observation | Evidence quality |
|---|---|---|---|
| Drepper, *ELF Handling For Thread-Local Storage*, v0.20 (2005-12-21) | PDF, AMD64 ABI / dynamic access sections, pp. 9–13 | Documents ELF TLS models and the dynamic resolver interface. Generic ELF evidence; not a Sony ABI statement. | Primary generic ABI design paper; specification-level, not target validation. |
| FreeBSD `src`, commit `95ee2897e98f5d444f26ed2334cc7c439f9c16c6` | [`sys/x86/include/tls.h` lines 390–425](https://github.com/freebsd/freebsd-src/blob/95ee2897e98f5d444f26ed2334cc7c439f9c16c6/sys/x86/include/tls.h#L390-L425); [`lib/libc/gen/tls.c` lines 1201–1219](https://github.com/freebsd/freebsd-src/blob/95ee2897e98f5d444f26ed2334cc7c439f9c16c6/lib/libc/gen/tls.c#L1201-L1219) | FreeBSD declares Variant II, TCB self/DTV/thread fields, FS-based access, and its resolver's `dtv[module+1] + offset`. These offsets and indexing are FreeBSD-specific. | Primary implementation evidence for FreeBSD only. |
| shadPS4, commit `1510fcf9c3079b8764a387e6435f40627a5f46ff` | [`src/core/linker.cpp` lines 2083–2148](https://github.com/shadps4-emu/shadPS4/blob/1510fcf9c3079b8764a387e6435f40627a5f46ff/src/core/linker.cpp#L2083-L2148) | Shows its per-thread DTV generation update, `module_index + 1` entry, lazy allocation, template copy, BSS zeroing, and `addr + offset`. | Emulator implementation comparison for PS4; not PS5 ABI evidence and not a source of copied code. |
| PS5Dev PS5SDK, commit `a2e03a2a0231a3a3397fa6cd087a01ca6d04f273` | [`README.md` lines 168–174](https://github.com/PS5Dev/PS5SDK/blob/a2e03a2a0231a3a3397fa6cd087a01ca6d04f273/README.md#L168-L174) | Describes an in-progress SDK focused mainly on payloads/simple homebrew and says full homebrew support and CRT/Sony-specific support are incomplete. It does not specify TCB/DTV/TLS resolver behavior. | Primary public project statement; absence of ABI details is not proof of behavior. |

The public sources reviewed here do not establish PS5 TCB field offsets,
self-pointer requirements, DTV format, TLS module numbering, static layout,
native resolver identity, or guest library expectations. No distributable PS5
homebrew fixture with compiler-generated **native ELF TLS** and observable
`__tls_get_addr` behavior was found in this pass. Any future fixture must
distinguish native ELF TLS from Clang `__emutls_get_address`; the latter is not
validation of native TLS. The generic AMD64 resolver is therefore synthetic
support only.

## References and licensing

- [Microsoft `IsProcessorFeaturePresent`](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-isprocessorfeaturepresent)
- [Microsoft x64 `CONTEXT`](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-context)
- [Microsoft PE TLS and x64 GS/TEB behavior](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format)
- [x86-64 psABI project](https://gitlab.com/x86-psABIs/x86-64-ABI)
- SharpEmu local files: `SharpEmu.HLE/GuestTlsTemplate.cs`,
  `SharpEmu.Core/Loader/SelfLoader.cs`, and
  `SharpEmu.Core/Cpu/Native/DirectExecutionBackend.cs`.

The implementation remains GPL-2.0-or-later. SharpEmu informed the architecture;
its implementation code was not copied.

## Remaining blockers

1. Extend external TLS fixture coverage for weak definitions, sibling provider
   scope, malformed provider metadata, and invalid addends.
2. Implement dynamic TLS/DTV only after the applicable target ABI is supported
   by reliable PS5 evidence; otherwise reject those models explicitly.
3. Add injectable FSGSBASE-unavailable, worker setup, bootstrap, and HLE failure
   tests. Existing synthetic coverage exercises normal host FS/GS preservation,
   HLE transitions, cancellation, access violation, and runtime teardown, but
   does not inject every requested setup failure.
4. Make `Map` failure cleanup transactional and define ownership for overlapping
   mappings before supporting partial unmap across overlapping segments.
5. Direct native execution cannot prevent guest `WRGSBASE` (or every FS-base
   modification) before it executes. A safe pre-execution enforcement strategy
   remains required before broad guest compatibility can be claimed.

## Final-pass acceptance status

The runtime guest TLS continuity milestone is now implemented and verified with
a synthetic three-module runtime fixture. Phase 3C.1 remains **incomplete** as a
whole: deterministic failure injection, transaction-safe partial `Map` rollback,
an enforceable native instruction policy, dynamic TLS, and PS5-specific ABI
evidence are still missing. Direct guest execution remains explicitly
experimental; restoring host FS around handled transitions does not sandbox
valid `WRFSBASE`/`WRGSBASE`, native syscalls, or arbitrary guest control flow.

## Final-pass verification record

| Configuration | Build | CTest | Skipped |
|---|---|---:|---:|
| Debug | `cmake --build build-phase3c1 --config Debug --parallel 8` succeeded | 17/17 passed | 0 |
| Release | `cmake --build build-phase3c1 --config Release --parallel 8` succeeded | 17/17 passed | 0 |

The new `runtime_guest_tls_continuity` CTest passed independently in both
configurations and within each complete suite. It completed 100 positive full
runtime launches and one negative context-replacement run. Each positive run
checks fresh template values (A=10, B=20, main=30), zero-filled TLS BSS, the
A→B→main initializer order, guest FS writes (111/222/333), HLE return
continuity, process-entry values, provider-specific TPOFF64 values, and runtime
teardown. The negative control replaces the primary context after all
initializers but before entry; guest entry raises its verification trap and
writes no final-value report.

The partial-unmap mapping regression completed 100 rounds. The separate generic
resolver guest fixture passed, as did the native FS probe.

No deterministic injected-failure matrix was added for capability detection,
TLS allocation, worker creation/bootstrap, HLE failure, runtime partial startup,
or reentrancy. Existing cancellation and guest access-violation coverage are
normal-path tests, not full injected cleanup assertions. Diagnostics now make
unrestricted native execution experimental explicit; detailed opt-in tracing
for every TLS lifecycle event and unsupported instruction is not complete.

## Runtime guest TLS continuity milestone

The separately registered `runtime_guest_tls_continuity` test constructs a
dependency chain `eboot.bin → libtls_b.so → libtls_a.so`, which the runtime
initializes in deterministic postorder: A, B, then main. Each ELF has a PT_TLS
template with a 4-byte initialized value, 12 bytes of zero-fill space, and
alignment 16, 32, or 64. A/B/main start with 10/20/30. The guest instructions
check each initial value and a BSS word of zero before mutating TLS.

Guest fixture code uses TPOFF64 relocations to load each signed TP-relative
offset, then executes the following instruction pattern (the displacement
points to the runtime-relocated slot):

```text
4C 8B 1D xx xx xx xx    mov r11, [rip + TPOFF64_slot]
64 41 8B 03             mov eax, fs:[r11]
3D vv vv vv vv          cmp eax, expected
0F 85 xx xx xx xx       jne verification_failure
```

TLS writes are guest `mov eax, value` followed by `mov fs:[r11], eax`. A
verification failure executes `UD2`, which the native backend reports as a
guest exception. Stage markers in guest memory additionally enforce the order:
A changes stage 0→1, B requires 1 and changes it to 2, main requires 2 and
changes it to 3, and process entry requires 3 and changes it to 4. B's access to
`tls_a`, and main's accesses to `tls_a` and `tls_b`, use undefined TLS symbols
resolved by the runtime loader to their provider modules; the test reads the
main image's relocated slots and compares them to the actual provider static
offsets.

The main initializer sets its TLS to 333, calls a registered synthetic HLE
export through its relocated JUMP_SLOT, then verifies all three values again.
Process entry rechecks the values and writes 111/222/333 to a guest report
region; the C++ test validates that guest-written report and the successful
runtime outcome. `Require` checks execute in Release as well as Debug.

For the negative control, the one-shot test hook in `LayraRuntime` runs after
all module initializers and before process entry. It installs a freshly
initialized logical TLS context. Entry sees 10/20/30 instead of 111/222/333,
executes its guest `UD2` verification path, and never writes its final report.
The CTest confirms the runtime did not report `GuestReturned`, the initial
report is intact, and no final values were recorded.
