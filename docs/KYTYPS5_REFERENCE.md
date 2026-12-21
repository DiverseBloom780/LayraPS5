# KytyPS5 architecture reference

## Snapshot and scope

A shallow clone (`--depth 1 --no-tags`) was created on 2026-12-19 at
`reference code for LayraPS5/KytyPS5` from `https://github.com/KytyPS5/KytyPS5.git`.

- Verified `HEAD`: `d3e325159e5ce6cdb580c6f6b360430489fd0cda` (2026-12-02, `main`).
- License: GPL-2.0 (per `LICENSE`; third-party notices are in `LICENSES`).
- The repository contains `3rdparty/` as git submodules that were not fetched. Read
  the in-tree source as reference only; a submodule may need a separate clone.

KytyPS5 is a C++ PS5 translation layer for Windows, Linux and macOS, based on a
modified Kyty. Upstream reports that Spider-Man 2 boots and A Plague Tale: Requiem
reaches in-game on it. LayraPS5 uses it only as a design and ABI reference, and
writes its own implementation.

## Layout observed

- `src/kernel/`: memory, file system, pthread, event flag, semaphore, event queue,
  sync on address, descriptors.
- `src/loader/`: ELF/PRX loading, runtime linker, additional/system content, game
  patches, symbol database, guest instruction patcher, x64 instruction emulator.
- `src/libs/`: guest library HLE. Relevant to LayraPS5's current initializer
  blockers: `libNpWebApi2.cpp`, `libNpEntitlementAccess.cpp`, `libNpAuth.cpp`,
  `libNpCommerce.cpp`, `libHttp.cpp`, `libHttp2.cpp`, `libJson2.cpp`, `libRtc.cpp`.
- `src/graphics/`: guest GPU command processing, shader handling and the Vulkan
  host renderer (`guest_gpu`, `host_gpu`, `presentation`, `shader`).
- `src/launcher/`: GUI frontend.

## Use in LayraPS5

- Cross-check the export names, NIDs, argument registers and structure layouts of
  the NP, HTTP, JSON and RTC services that LayraPS5 currently leaves unresolved.
- Cross-check how KytyPS5 starts preloaded/system modules and resolves missing
  dependencies during initializer execution.
- Do not copy implementation bodies. Record upstream URL, commit, file, license and
  modifications in any file that adapts code from this tree.

## Limits of this review

This snapshot is a reference, not a PS5 hardware specification. It does not change
LayraPS5's verified compatibility status in [COMPATIBILITY.md](COMPATIBILITY.md).
