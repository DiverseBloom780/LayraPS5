# Headless diagnostics

`LayraPS5.exe --diagnose <eboot.bin>` runs one bounded guest session and writes a
versioned JSONL trace. The diagnostics are observers. They never skip, patch or
synthesize guest state. A guest fault is reported as a fault, and a deadline is
reported as `Timeout`, not as successful initialization.

## Usage

```text
LayraPS5.exe --diagnose <eboot.bin>
  [--content-root <dir>] [--data-root <dir>] [--trace <file.jsonl>]
  [--timeout-seconds <1..86400>]
  [--stop-after load|init|entry|run] [--cpu recompiler]
  [--observe full|progress|none]
  [--xref <0xADDR|0xSTART-0xEND|module+0xOFFSET[:SIZE]>]
  [--disasm <0xADDR|module+0xOFFSET>] [--disasm-count <1..4096>]
  [--watch-read <spec>] [--watch-write <spec>] [--watch-range <spec>]
  [--reloc <module+0xOFFSET[:SIZE]|module+0xSTART-0xEND>]
  [--trace-reg <module+0xOFFSET:COUNT>]
  [--stop-on-unresolved-required]
  [--watch-limit <1..100000>] [--xref-limit <1..1000000>]
  [--progress-interval-seconds <1..3600>]
```

The data root must be outside the read-only content root. The trace is created
before loading; a session that fails during setup still closes the file with a
`session_summary` event. `--stop-after` sets a cooperative stop at the named
stage and reports `stop_after_reached=true`.

### Address specifications

| Form | Meaning |
|---|---|
| `0xADDR` | one address, watched for 8 bytes |
| `0xSTART-0xEND` | half-open range `[START, END)` |
| `module+0xOFFSET` | module-relative address; resolved after load |
| `module+0xOFFSET:SIZE` | module-relative range of `SIZE` bytes |

Module names are matched case-insensitively against the loaded module graph.
Unknown modules leave the watch unresolved and are reported; they are not
guessed. A watch range is capped at 16 MiB.

## Relocation filter

`--reloc <module+0xOFFSET[:SIZE]>` or `--reloc <module+0xSTART-0xEND>` is a
bounded, read-only loader filter. It logs every relocation whose target falls
in the half-open range, with target, module, type, NID, symbol value, addend and
final value. The range is capped at 16 MiB; detail is capped at 64 matches and the loader
logs a final match count when it is installed. An unknown module produces a
`relocation watch module not found` trace event with `matches=0`. It does not change relocation results and is not a substitute for a
missing writer: `matches=0` proves only that no relocation in the loaded images
targets that range. `LAYRA_RELOC_WATCH=<0xSTART>-<0xEND>` remains as a developer
environment fallback.

## Register trace

`--trace-reg <module+0xOFFSET:COUNT>` forces one-instruction blocks inside the
bounded window of `COUNT * 15` bytes (capped at 1 MiB) and records a `trace_reg` event after each instruction with
the instruction text, GPRs and RFLAGS. `COUNT` is capped at 100000. The trace is
read-only and does not change guest state; it also works with `--observe none`.
It is intended for short windows around a fault, not whole-program tracing.

## Trace schema

Every line is one JSON object:

```json
{"schema":1,"seq":1,"ts_ms":0,"elapsed_ms":0,
 "category":"execution","stage":"progress","message":"execution progress",
 "fields":{"instructions":"1234"}}
```

`session_summary` is the last line. It includes `outcome`, `detail`,
`last_stage`, `exit_code`, `guest_result`, `backend`, `timed_out`,
`stop_after_reached`, `shutdown_complete`, `retained_workers` and
`teardown=explicit|forced`.

Important categories:

- `session`: input identity (path, size, format, FNV-1a hash), options.
- `loader`: module graph, mapped regions, import classification, import summary.
- `stage`, `runtime`, `cpu`: lifecycle and backend transitions.
- `phase`: `load`, `init` and `entry` elapsed milliseconds.
- `trace_reg`: post-instruction GPR/RFLAGS and instruction text from
  `--trace-reg`.
- `execution`: progress snapshots, thread events, final summary.
- `watch`: read/write hits, old/new bytes, RIP and module offset, registers,
  recent HLE calls.
- `xref`: static instruction references and the scan summary.
- `hle`, `gpu`, `video_out`: HLE, GPU and VideoOut observations.

## Watch semantics

Watches cover checked scalar, vector and string memory helpers, plus guest
memory writes observed before and after every HLE call. A guest hit records the
address, width, read/write kind, old and new bytes when available, RIP and
module-relative location, thread handle, general registers and the last HLE
calls. HLE snapshot hits record the changed span, old/new bytes, caller RIP and
thread, but no GPR snapshot because the HLE boundary does not carry a guest
register frame. The recorder keeps the last known value; it never reads or
writes guest state behind the guest's back. HLE snapshots read at most 4096
bytes per watched range and share the same `--watch-limit` as guest hits.

`--watch-limit` bounds the number of emitted hits per session (default 256).
After the limit, execution continues but hit events stop.

`--watch-read 0xADDR` does **not** observe instruction fetch. To prove that a
code address executes, use a data watch that the code reads, the static
`--xref` scan, or the recorded hot-block addresses.

## Xref scan

`--xref` scans mapped executable image regions with Zydis, plus relocation
slots whose targets match. Synthetic regions and HLE stubs are excluded. Hits
include `from`, `target`, module-relative locations, instruction text,
relocation symbol/library when applicable, and `truncated`.

The scan is bounded by 2 seconds, 64 MiB, 4 million instructions and the
`--xref-limit`. A bounded scan sets `truncated=true`; it is not evidence that a
reference is absent. The scan runs synchronously after load, so keep the time
budget in mind for large images.

## Observer modes

`--observe full` (default) installs all watches and per-memory callbacks.
`--observe progress` skips per-memory callbacks and hot-block bookkeeping; block
and instruction counts remain exact through lock-free counters. `--observe
none` installs no execution observer, so progress events are absent. The mode
changes measurement cost only; guest execution and faults are unchanged. On the
same Atlas 5 s workload, full measured 5.79M instructions/s and progress 7.29M/s.

## Disassembly probe

`--disasm <spec>` decodes up to `--disasm-count` instructions (default 32, maximum
4096) from real guest memory after load, using the same address forms as watches.
Each `disasm/scan` event records address, module location, length and text; a
decode failure emits `disasm/error` and stops that probe. The probe is read-only
and bounded, and it is the correct way to inspect code when the SELF payload on
disk does not match the loaded mapping.

`LAYRA_HLE_TRACE=1` is an opt-in stderr trace of every HLE call with its library,
name, first six SysV arguments and RAX result. It changes no result and is not
enabled by default. The trace is unbounded: use it only for short bounded runs
or filter its output.

`--trace-reg` is **not implemented**. Register provenance still requires a
future per-block or per-instruction trace; do not infer it from this harness.

## Progress semantics

`execution/progress` is emitted every `--progress-interval-seconds` and
`execution/summary` at completion or deadline. Fields include host seconds,
instructions, blocks, unique counts, rate, HLE calls, thread counts, long and
blocking HLE calls, unresolved required hits, watch events, current RIP and
module offset, top blocks/HLE calls, GPU submissions, frames, first GPU error,
and stall/loop heuristics.

The loop and busy-wait fields are reports only. The runtime never skips a
suspected loop. `stalled=true` means no block retired for at least
`max(2000 ms, 2 * interval)`.

## Required imports

`--stop-on-unresolved-required` stops the first time a non-weak unresolved HLE
import stub is reached. The trace records the stub, NID, module offset and
caller registers. The session exits 1 with `Unsupported operation`; no success
is fabricated. Weak unresolved imports keep their existing path.

## Shutdown

`RunDiagnosticSession` performs explicit teardown in-process. The execution
path already requests scheduler cancellation and joins workers before it
returns; `LayraRuntime::Shutdown` then releases HLE data, graphics/audio/pad/
VideoOut services, module registry and guest memory. `Shutdown` refuses to run
while the runtime is loading, initializing or running. It returns normally when
teardown is complete so tests can run several sessions in one process.

The CLI uses `_Exit` only when a worker is retained or explicit teardown did not
complete. The summary reports `teardown=forced` in that case. A timeout while
the loader is still resolving a large relocation table is reported as
`ShutdownTimeout`, not as `Timeout`, because the worker did not stop within the
cooperative grace period.

## Bounds and non-goals

- Diagnostics do not add game-specific bypasses, fake pointers, fake objects or
  invented success returns.
- Watch and xref limits are hard caps. They bound trace size, not guest
  execution.
- The trace is a measurement tool. It does not decrypt SELF/PKG/PFS and does not
  supply system modules; only game-supplied PRX/SPRX modules are loaded and
  system libraries are supplied through HLE.
