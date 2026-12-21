# Phase 1 loader and runtime notes

> **Historical record.** This documents the Phase 1 decisions and the limitations
> as they stood then. Later work superseded several of the limitations below:
> dependency module discovery and dependency-ordered initializers (Phase 3B) and
> guest static TLS (Phase 3C/3C.1). Current status lives in
> [COMPATIBILITY.md](COMPATIBILITY.md) and [DEVELOPER_HANDOVER.md](DEVELOPER_HANDOVER.md).

## Decisions

- Treat file offsets, ELF virtual addresses, and host pointers as distinct values. Validate additions and ranges before converting between them.
- Parse the mapped `PT_DYNAMIC` table once for relocations, dynamic symbols, and initialization metadata. Reject malformed relocation and initializer ranges rather than reporting a successful load with partially applied metadata.
- Index defined global and weak dynamic symbols using `DT_SCE_SYMTABSZ` when present, or a bounded relocation/hash-table count when available.
- Run main-image initialization in ELF order: `DT_PREINIT_ARRAY`, `DT_INIT`, then `DT_INIT_ARRAY`. Call initializers as guest functions, with a guest return address and no process-entry argument frame.
- Keep the existing Windows native execution and memory design for this phase. Non-Windows native guest mapping is explicitly unsupported; the current code does not pretend that bookkeeping-only regions are executable memory.

## Current limitations

- The runtime still loads only the main ELF/SELF image. It does not resolve `DT_NEEDED`, discover or map PRX/SCE modules, or order initialization across module dependencies.
- TLS metadata is identified, but per-thread template copying, module IDs across independently loaded images, and ABI-complete static TLS layout are not implemented.
- Runtime symbol indexing covers dynamic symbols. Section-header symbol fallback and richer symbol-name/NID aliases remain future work.
- Relocation support is limited to the x86-64 relocation types implemented in the loader. Unsupported types fail loading with an explicit error. Cross-module symbol resolution and COPY/GOT-specific relocations remain unimplemented.
- Windows page mappings still need a broader permission audit for overlapping ELF segments and loader writes into read-only pages. Linux `mmap` support is not implemented.

## Validation

`LayraPS5LoaderTests` uses a synthetic ET_DYN image to check address rebasing, dynamic symbol extraction, initializer metadata ordering, malformed program-header rejection, and memory range validation. It does not establish game compatibility or validate proprietary executable formats.
