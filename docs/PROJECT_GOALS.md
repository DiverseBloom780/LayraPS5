# Project goals

## Objective

Build a Windows x64 C++ PS5 emulation foundation that can grow toward real retail-game compatibility. The long-term target list and compatibility status are tracked in [COMPATIBILITY.md](COMPATIBILITY.md). That ambition is not a statement that current code can boot or play those games.

## Engineering goals

1. Preserve and harden ELF/SELF loading, relocations, dependency initialization, TLS, guest memory, HLE, and runtime lifecycle.
2. Provide interchangeable CPU backends over one runtime-owned context and HLE boundary.
3. Add a mediated x86-64 recompiler with explicit instruction coverage, faults, cancellation, diagnostics, and cache invalidation.
4. Build the kernel, synchronization, filesystem, audio, input, graphics command processor, shader pipeline, renderer, and desktop frontend incrementally against lawful synthetic/homebrew tests.
5. Keep Windows functionality first while keeping common guest-memory logic portable enough for a later Linux backend.
6. Document verified behavior, limitations, test evidence, and third-party licensing at each milestone.

## Non-goals for a foundation milestone

Passing synthetic tests does not establish retail compatibility, security isolation, accurate PS5 specifications, or acceptable game performance. Native execution is not equivalent to process isolation. Unsupported services must remain explicit and diagnosable.
