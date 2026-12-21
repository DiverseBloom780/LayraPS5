# Phase 3B: Guest Module Management

## Scope and ownership

`GuestModuleRegistry` is process-scoped and distinct from `HLE::ModuleManager`. It owns metadata and shared `SelfImage` references for startup-loaded guest modules. Each `SelfImage` records its own mapped regions, dependency names, imported symbol relocations and their resolution kind, defined global and weak symbols, initializer/finalizer addresses, and TLS template data. The runtime worker retains the loaded process through initialization and guest execution. The virtual address space and module images are released with runtime destruction; failed module discovery or relocation clears the partially built process immediately.

The module state model includes Discovered, Mapped, Relocated, Initialized, and Failed. The current runtime registers a module after relocation succeeds, then records initialization success; transient discovery/mapping states are not externally observable yet. Dependencies are visited once and initialized in deterministic dependency-first traversal order. The main image's preinitializers run before dependency initializers; its `DT_INIT` and `DT_INIT_ARRAY` run after its guest dependencies. Shared modules are loaded and initialized once. Finalizer addresses are collected in reverse `DT_FINI_ARRAY` order followed by `DT_FINI`; execution is deferred until shutdown ABI and failure semantics are established.

## Dependency metadata and search

The loader reads standard ELF `DT_NEEDED` names and the two SCE tags `DT_SCE_NEEDED_MODULE` and `DT_SCE_NEEDED_MODULE_NEXT`, whose use is present in the local SharpEmu reference. The SCE tags are interpreted as offsets into the dynamic string table, following that implementation. Unknown SCE dynlib metadata and per-symbol import-library records are not inferred.

`LayraRuntime::SetModuleSearchPaths` configures guest module directories. With no explicit paths, runtime searches only the executable directory and its `sce_module` child. Dependency names must be single path components; canonical resolved files must remain under a configured root. Discovery is bounded to 256 modules, deduplicates canonical file paths, and reports cycles, duplicate names resolving to different files, and missing modules. Arbitrary host search paths and traversal are rejected.

The current discovery preflight requires dependency metadata and its string table to be backed by file data in a loadable segment. Encrypted/compressed SELF dependencies that do not expose this metadata in the current input representation cannot be discovered. Such cases fail with a diagnostic rather than being guessed.

## Resolution and relocation

Guest exports retain their symbol name, address, size, and ELF binding. An importing module receives symbols only from its declared guest dependency scope and transitive dependencies. One strong definition wins over weak definitions. Multiple distinct strong definitions are rejected as ambiguous; weak-only resolution follows stable dependency order. The same NID/name can therefore be distinguished by module ownership in diagnostics, but per-import library-qualified matching is not implemented where the image does not expose verified identity metadata.

Guest definitions are considered before an HLE stub is created. Remaining HLE imports continue through the existing NID registry. HLE registry dispatch is still NID-keyed, so duplicate NIDs in distinct HLE libraries cannot yet be selected by import-library identity. Unresolved diagnostics include the requesting module and state when library identity was unavailable.

The current relocation path supports the existing validated x86-64 set, including `R_X86_64_64`, `PC32`, `PLT32`, `PC64`, `GLOB_DAT`, `JUMP_SLOT`, `32`, `32S`, `SIZE32`, `SIZE64`, `RELATIVE`, and `RELATIVE64`. Guest symbol addresses are applied to the same forms as HLE stubs. Unsupported types fail explicitly. The synthetic multi-module test executes a guest `JUMP_SLOT` relocation and a supported HLE `JUMP_SLOT`; the loader's generic guest-symbol branch also covers the other supported symbol relocations, which still need dedicated execution fixtures.

Mapping uses the existing virtual memory allocator: the main image gets its preferred base if free, while shared modules use a searched module range. If discovery, mapping, relocation, or initialization fails before guest entry, process mappings are cleared once guest dispatch has returned. There is no runtime `dlopen`/`dlclose` or arbitrary unload support.

## TLS and remaining limits

`SelfImage` and `GuestModule` preserve the PT_TLS module ID, initialized image bytes, image address, file size, memory size, and alignment. No guest TLS allocation, FS/GS setup, or TLS relocation behavior was added. TLS relocations that the existing loader can numerically process do not imply that guest TLS execution is supported; Phase 3C must provide per-thread blocks and lifecycle semantics before such modules can run reliably.

The multi-module synthetic test covers transitive and shared dependencies, dependency initializer order and once-only initialization, guest-to-guest symbol resolution, HLE import dispatch, repeated teardown, missing files, cycles, unsafe paths, malformed dependency offsets, and unsupported-relocation rollback. A separate synthetic HLE wait verifies cooperative cancellation during a dependency initializer. PT_TLS metadata is retained, while runtime startup refuses TLS-bearing modules until Phase 3C supplies guest thread TLS. Exact Sony per-symbol import-library identities, additional SCE dynlib formats, SELF dependency extraction for opaque payloads, finalizer execution, and non-`JUMP_SLOT` cross-module execution remain open.
