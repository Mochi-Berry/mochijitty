# mochijitty - JIT ownership, slicing and the .mbcd dictionary

Status: v0 implemented in this tree. This document is the contract for the
rebuild of MochiJIT / MochiTurboJ.

## 1. Why a rebuild

Today the JIT is embedded in libmochiberry:

| file | role |
| --- | --- |
| `libmochiberry/mbjs-jit.c` | JIT policy, CC backend, persistent `.so` cache, hot tracker |
| `libmochiberry/mbjs-turboj.c` | Tier 0 template emitter + Tier 1 guards/deopt (x86-64 only) |
| `mochijsnative/script/deep.js` (`Jit`) | JS face: `jitNew/jitCompile/jitInvoke/jitInfo/jitStats/jitCleanup` |
| `bcf/cmochicode-aot/src/mailard` | Mailard: `.mbcc` annotations + MLIR-text pass driver |
| `mochi_modules/mochimcp` | MCP JSON-RPC server with a parallel job/worker pool |

Problems this rebuild fixes:

1. **No slicing.** Any compile is all-or-nothing for a function; there is no
   way to say "compile only block 7 of loop 3 at tier 2".
2. **No persistent, arch-aware artifact store.** The CC backend caches one
   `.so` per function; there is no dictionary of hot blocks, no cross-arch
   naming, no per-block metadata.
3. **One arch.** Tier 0/1 emit x86-64 only.
4. **JIT ownership is split** between the engine, the JS module and the
   compiler tree.

## 2. Target ownership

`mochijitty` owns:

- tier policy and promotion (which block goes to which tier, when);
- block slicing (function -> blocks, block -> compile unit);
- codegen dispatch (template asm, Mailard/LLVM, C99/vectorized);
- artifact loading (DLL/SO/DYLIB or raw code + relocations);
- the `.mbcd` dictionary (read/write/slice/verify/export/import).

libmochiberry keeps: the interpreter, value representation, the MBJS ABI and
a thin external-JIT hook. The Tier 0/1 emitter is consumed through the public
`mbjs_turbo_*` API during phase 1 and moves into `mochijitty/src` in phase 2
(see §9).

## 3. Tiers

Tier values are stored as **tier × 2**. MochiLLVM sits at 1.5 and 2, and an
integer scale cannot hold 1.5 without colliding with VectorJet at 1 or 2, so
the enum doubles every tier number. The values are therefore *not* contiguous:
0, 2, 3, 4, 6, 8, 10. `mj_tier_valid()` rejects the gaps, which a range check
could not do.

| Value | Tier | Name | Storage | Backend | When |
| --- | --- | --- | --- | --- | --- |
| 0 | 0 | MochiLLI | internal (RAM) | in-process threaded interpreter + copy-and-patch (`mj_tier0_run`) | portable baseline / fallback |
| 2 | 1 | VectorJet(1) | internal (RAM) | LLVM ORC for affine blocks (fast startup), C99 vector fallback | hot loop, vectorizable |
| 3 | 1.5 | LLVM(1.5) | internal (RAM) | **LLVM ORC LLJIT** in-process (`mj_llvm.c`) | hot block, mid-tier lowering |
| 4 | 2 | VectorJet(2) | external (.mbcd) | LLVM-style vector policy -> DLL/SO payload | vectorizable hot block |
| 6 | 3 | VectorJet(3) | external (.mbcd) | gcc `-O3 -mavx2 -ftree-vectorize -funroll-loops -ftree-slp-vectorize -fpeel-loops` | very hot loop / superblock |
| 8 | 4 | MochiTurboJ(4) | external (.mbcd) | gcc `-O3 -mavx2` template + entry guards | warm block |
| 10 | 5 | TurboJet(5) | external (.mbcd) | gcc `-O3 -mavx2 -funroll-loops` | across sessions (PGO) |
| 12 | 6 | MochiTurboJ-PGO(6) | external (.mbcd) | gcc `-O3 -mavx2 -funroll-loops -fpeel-loops -fomit-frame-pointer` | profiled hot block |
| 14 | 7 | MochiAuto(7) | policy | resolves to best available tier | default request |

**Internal vs external storage (`mj_tier_internal` / `mj_tier_external`).**

- **Internal tiers (0, 1, 1.5)** live only in RAM for the lifetime of the
  process: they are cheap to build (threaded/copy-and-patch, fast vector
  compile, in-process LLVM ORC JIT) and are **never written to `.mbcd`**.
  Their metadata carries `"storage":"internal","persist":false`.
- **External tiers (2, 3, 4, 5, 6)** are heavyweight codegen products
  (DLL/SO/DYLIB payloads) that are persisted into the per-arch `.mbcd`
  dictionary, so the next process starts without warmup. Their metadata
  carries `"storage":"external","persist":true`. The dictionary writer and
  loader both refuse non-external entries.
- **Tier 7 (MochiAuto)** is a policy request: it resolves to the best
  concrete tier this host can run (in-process LLVM 1.5 when available,
  otherwise external VectorJet 3) and records `tier_requested` and
  `resolved_tier` in the block metadata.

**The policy is behaviour, not a label.** The tiers do genuinely different
work today:

- **Tier 0 (MochiLLI)** executes the affine block in-process — no C compiler,
  no DLL, no `.mbcd` artifact. Metadata carries
  `"executed_in_process":true`. The non-affine subset is *refused* with an
  explanation rather than silently compiled. Inside libmochiberry the same
  tier 0 is the interpreter itself: threaded dispatch plus native
  copy-and-patch stencils.
- **Tier 1.5 (LLVM)** lowers the affine block to LLVM IR and lowers it with
  LLVM ORC LLJIT at load time (`mj_llvm.c`, LLVM 22 verified, MCJIT is broken
  on this host so it is never used). Metadata carries `"jit":"llvm-orc"`,
  `policy` `llvm1`, and `storage: internal`.
- **Tiers 1, 2, 3 (VectorJet), 4 and 5 (MochiTurboJ/TurboJet), 6
  (MochiTurboJ-PGO)** slice the block to C99 and compile it with a per-tier
  gcc policy (`mj_emit_policy_for_tier`). The policy id is mixed into the
  artifact tag, so two tiers can never share a DLL, and the metadata records
  `tier_name`, `policy`, `opt` and `storage`.

The dictionary schema id (`MJ_DICT_SCHEMA_ID`, now 4) is stamped by every
export and checked on every load, because renumbering/storage changes alter
what a stored tier number *means*.

Promotion is per block, not per function: a loop body can be tier 3 while the
function entry stays tier 1. Demotion on deopt goes back one tier and marks the
block "no-vector" when the guard fails twice for the same reason.

The 1M-iteration budget (< 1 ms) is a *tier 3+ supported-subset* target:
pure-integer loops with no calls, no allocations and no observable side
effects, everything else deopts. See §8.

## 4. Slicing model

```
source -> blocks:  [0] function entry
                   [1..n] one per loop body (for/while/do), source order
                         (outer loop first; do-while counts once)
```

A slice is one block. `mj_compile_slice(engine, src, name, block_id, tier)`
compiles exactly that block:

- variables live before the loop become int64 parameters of the slice;
- a name used with a subscript (`a[i]`) and never assigned as a scalar becomes
  a pointer field instead: the struct slot holds an address, the copied body
  indexes it directly, a null guard runs once at entry (`if (!a) return 0;`)
  and nothing checks bounds per iteration (element type is int64: the caller
  passes a matching buffer). The entry metadata records the
  split in `"field_types":"i64,...,ptr,..."` next to `"fields"`;
- variables assigned in the loop and live after it are returned;
- the loop body is emitted as a standalone native function
  `long long mj_b<id>_t<tier>(long long ...)`;
- guards live at the block boundary: the wrapper checks argument types once,
  runs the unboxed block and boxes the result. No per-operation deopt in
  tier 4+.

Because a block is a self-contained function, compiling block 7 never
recompiles block 3, the function or another tier. That is the "slice" promise.

## 5. Codegen paths

- **T0/T1**: reuse the engine emitter (`mbjs_turbo_compile`) unchanged.
- **T2/T3**: Mailard parses `@mailard.*` annotations from the `.mbcc` block,
  runs passes and emits MLIR text; the LLVM bridge lowers MLIR/LLVM IR to an
  object. When LLVM is not available (`MAILARD_WITH_LLVM=OFF`, or libs absent)
  Mailard emits C99 and `cc -O3 -mavx2` produces the payload. Both results are
  stored the same way in `.mbcd` (kind RAW object vs DLL/SO).
- **T4**: same path with block-boundary guards and a register-allocated loop
  IR (the slice signature above).
- **T5**: T4 + a profile record (trip counts, type map) in the entry metadata;
  the dictionary is reloaded on the next process start.

The "DynASM but portable" property comes from separating the *emitter* (a
template/stencil set per arch) from the *artifact* (a relocatable block stored
in `.mbcd`): any backend that can produce a block payload can feed the same
loader.

## 6. .mbcd

See `MBCD-FORMAT.md`. One file per arch:

```
MochiJitty-x86_64.mbcd  MochiJitty-aarch64.mbcd  MochiJitty-riscv64.mbcd
```

Key: `(fn_hash, block_id, tier)`. The payload is either raw position
independent code + relocations, or a DLL/SO/DYLIB. Metadata is JSON and
carries the symbol table, entry symbol, source hash, CPU features and profile.
Slicing reads the index entry and the one payload range - never the others.

## 7. Module integration

- **mochimailard** (Mailard C API): `mailard_parse_mbcc`, `mailard_run_passes`,
  `mailard_emit_mlir/c99/llvm`, `mailard_meta_get("tier")`.
- **mochillvm** (MochiLLVM): LLVM-C lowering of the block IR when present;
  absent -> C99 fallback. LLVM 12 lives at `E:/bfkrt/LLVM-12-win64`.
- **mochijsnative**: `Jit` class maps to `mj_new` / `mj_compile_slice` /
  `mj_entry`; `jitStats` reports per-tier counters.
- **mochimcp**: `mochijitty serve --mcp` exposes `mochijitty/register`,
  `mochijitty/slice`, `mochijitty/compile`, `mochijitty/export`, `mochijitty/info`
  as JSON-RPC jobs; `jobs` + worker pool give the parallel compile the user
  asked for. The C core is sequential per engine; parallelism is one engine
  per worker.
- **mochibake**: the slicing driver / CLI (`mochijitty bake ...`) that walks a
  `.mbcc` tree and fills the `.mbcd` block by block.

## 8. Performance budget

Measured on the dev host (Windows x86-64, MinGW gcc 15.1) with a QueryPerformanceCounter
harness, 1,000,000 integer iterations, warmed:

| loop form | -O2 plain | -O2 + per-op checks (tier 0/1 shape) | -O3 -mavx2 (tier 3) |
| --- | --- | --- | --- |
| `s += i` | 0.27-0.42 ms | 0.48 ms | ~0.1-0.3 ms |
| `s += i & 7` | 0.27 ms | 0.49 ms | ~0.1-0.3 ms |

So < 1 ms for 1M iterations is reachable on this host even with per-op checks,
provided values stay in registers. The current TurboJet measures 5-10 ms for
`sum(1..1M)` because of boxing/stack traffic per iteration, not because the
loop body is intrinsically slow. Tier 4 (register values, block guards) closes
that gap; tier 3 (vectorization) adds the rest. The benchmark
`test/bench_1m.c` asserts the budget and prints the measured number.

Measured v0 result: the real slice path (scan -> extract -> C99 -> DLL ->
`mj_entry`) runs the 1M sum loop in **0.068 ms** (best of 5, 1 ms budget) and
reloads the same block from `MochiJitty-x86_64.mbcd` with the same result. The
emit-level test measures 0.076 ms for the same loop.

This budget is for the supported subset. Calls, allocations, string/object
work and deopting blocks are explicitly out of it.

## 9. Migration of the embedded JIT

Phase 1 (this tree): mochijitty owns the dictionary, slicing, codegen dispatch
and the JS/CLI surface; libmochiberry is unchanged and tiers 0/1 are reached
through `mbjs_turbo_*`.
Phase 2: **done** - `mbjs_jit_set_external()` is in `mbjs-jit.h/.c`; the
compile path asks the provider before the embedded tiers, and
`make integration` (integration/mbjs_external_test.c) proves the engine runs a
mochijitty-compiled block: sum(1000)=500500.
Phase 3: **done** - the canonical source is `mochijitty/src/mbjs-turboj.c`;
`E:/bcf/mochiberry/mbjs-turboj.c` is a one-line shim that includes it, so the
engine build keeps a single copy and the duplicate emitter is gone.
Phase 4: `.mbcd` becomes the default cache for both the direct tier and the CC
backend; the old per-function `.so` cache is retired.

Shared-library dictionary: `.mbcd` entries carry `MBCD_KIND_DLL/SO/DYLIB`
payloads next to RAW code, so one dictionary holds both machine-code slices and
real shared libraries. `bakeShared()` / `bake --shared` compile a C99 slice into
a DLL/SO/DYLIB and store its bytes; the engine extracts the library once,
LoadLibrary/dlopen's it and calls the exported symbol (no per-load relocation
patching). Verified by `test/cache_test.c` (C: bytes -> load -> call) and
`test/shared_selftest.js` (JS: bake -> dictionary -> PE/ELF/Mach-O).

Each phase is independently verifiable with `test-turboj` plus
`test/mbcd_selftest.c` and `test/bench_1m.c`.

## 10. v0 scope (what is real in this tree)

- `mbcd.c`: full v1 format read/write/slice/verify (delegated + tested).
- `mj_slice.c`: block scanner + slice signature extraction.
- `mj_emit_c99.c`: block -> C99 -> DLL -> callable entry (auto-vectorizable).
- `mj_cache.c`: dictionary load/export, `MochiJitty-<arch>.mbcd` naming.
- `mj_mailard.c`: bridge to the Mailard C API (annotations, MLIR text).
- `script/index.js`: JS face; `script/cli.js`: `mochijitty` CLI and `--mcp`.
- tests: `mbcd_selftest`, `slice_test`, `emit_test`, `mailard_test`,
  `js_selftest`, `bench_1m`.
- parallel bake: `mochijitty bake --blocks 1,2,3 --jobs 3` runs one process per
  block (each with its own cache dir) and merges the dictionaries.
- C<->JS dictionary interop (both directions).

Not in v0: the LLVM-C lowering itself (Mailard bridge + C99 path shipped),
ARM64 raw emitter, PGO collection, the engine-side external-JIT hook
(migration phase 2).

## 11. Perf notes (re-measured 2026-12-21, host x86_64)

All figures below were produced by `test/gen_bench.c`, which generates its
harness from the real `mj_extract_slice()` output and refuses to run if the
peephole did not fire. The verbatim column is the source loop copied
unchanged - that is exactly what the emitter emits when the peephole does not
match. Both functions live in one translation unit, so compiler and flags are
identical for the pair.

1M-iteration i64 loop `s = s*31 + i`, best of 7, three separate runs
(deviation < 2%):

| toolchain | flags | verbatim | emitter | speedup |
|---|---|---|---|---|
| gcc 15.1.0 | -O0 | 2.170 ms | 0.338 ms | 6.42x |
| gcc 15.1.0 | -O2 | 0.813 ms | 0.203 ms | 4.01x |
| gcc 15.1.0 | -O3 | 0.814 ms | 0.203 ms | 4.00x |
| clang 22.1.6 | -O0 | 2.446 ms | 0.341 ms | 7.20x |
| clang 22.1.6 | -O2 | 0.205 ms | 0.068 ms | 3.03x |
| clang 22.1.6 | -O3 | 0.205 ms | 0.068 ms | 3.03x |

Every combination exits 0 and computes the reference value.

Both compilers already unroll and reassociate this shape on their own to some
degree; clang additionally recognises the arithmetic series in a *plain sum*
loop as closed form. That recognition does **not** happen for the `s*31 + i`
recurrence, which is why the emitter still wins 3.03x under clang and 4.01x
under gcc at -O2. Earlier notes claimed the emitter's reassociation was
redundant whenever clang was used; the measurement contradicts that.

### On the old "mcc (mochicc) 3.1 ms" row

There is no `mochicc`/`mcc` binary in this tree. The tool is `cmochi.exe`
(`mbjsc`, a JS -> C99 transpiler) in `E:/bcf/cmochicode-aot`; it has no
optimiser of its own, so the meaningful measurement is its emitted C compiled
by the host compiler.

`cmochi.exe bench/loop.js --emit-c99` emits the accumulator and the induction
variable as `volatile`:

```c
volatile int64_t sum = 0;
for (volatile int i = 0; ((i < 1000000) != 0); i += 1) (void)(sum += i);
```

`volatile` forces a store per iteration and forbids the optimiser from
unrolling, vectorising or closing the form, so the loop runs at memory speed
regardless of `-O`. Measured by `test/mochicc_bench.c` (1M iterations, best
of 7, three runs):

| variant | gcc -O0 | gcc -O2 | gcc -O3 | clang -O2 |
|---|---|---|---|---|
| as emitted (volatile kept) | 2.05 ms | 2.05 ms | 2.00 ms | 2.19 ms |
| identical minus `volatile` | 2.18 ms | ~0 ms (closed form) | ~0 ms | ~0 ms |

Two conclusions. The old 3.1 ms figure was in the right ballpark but was
never reproducible here; and the cost is the `volatile`, not the transpiler:
removing the qualifier drops the same loop to closed form under -O2.

#### The `volatile` was being over-applied (fixed)

The setjmp rule is real: an automatic object modified between `setjmp` and
`longjmp` has an indeterminate value afterwards unless it is `volatile`, so
locals assigned inside a `try` block must live in memory. But
`vol_pass()` scanned the whole function body and marked every assignment, so
a plain loop with no `try` anywhere also became `volatile` - and paid the
full ~2 ms.

Fixed in `ccompiler/emit_stmt_prepass.c` by adding `vol_scan_try()`, which
descends only into `try` subtrees (and skips nested functions, which have
their own frame and their own pass). Verified in both directions:

| input | before | after |
|---|---|---|
| loop, no `try` | `volatile int64_t sum` / `volatile int i` | `int64_t sum` / `int i` |
| assignment inside `try` | `volatile int s` | `volatile int s` (unchanged) |

Effect on the 1M loop, gcc -O2, best of 7: **2.003 ms → below timer
resolution** (the optimiser closes the form). Across the 32 `examples/*.js`
files, `volatile` uses drop from **101 to 3**, with all 32 programs producing
byte-identical output before and after the change, and the 3 survivors are
exactly the ones in `examples/exception.js` that genuinely sit in `try`
subtrees. That file's output (`through-3-frames l3`, `loop 104`,
`inner nested`, ...) is unchanged.

`mj_cc_default()` is `MJ_CC` env, else `clang` found in PATH, else `gcc`
on Windows, `cc` elsewhere. The old tcc probes were removed. The DLL artifact
tag hashes the compiler identity too, so changing `MJ_CC` never reuses a
stale library.

## 12. Dictionary warm start

`mj_new()` loads `MochiJitty-<arch>.mbcd` from the cache dir when the file
exists, and every successful `mj_compile_slice()` rewrites the dictionary
(best effort). Measured on the 1M-loop block: cold startup 350 ms (slice +
C compile + link), warm startup 15 ms (open dictionary, extract DLL, load).

Entries are only reused by the compiler that baked them: the entry metadata
carries `"cc":"gcc"|"clang"|...` and the loader skips a mismatching entry.
Switching `MJ_CC` therefore costs one re-bake, never a stale library.

`mj_cache_load()` returns `MJ_OK` when the dictionary describes blocks the
engine already holds. A dictionary load after the implicit warm start in
`mj_new()` is a no-op on the block table but is still a success; it returns
`MJ_NO_CACHE` only when nothing at all could be reused. This matters because
an artifact DLL that is already mapped on Windows cannot be rewritten, so
"already present" has to count as loaded rather than as a miss.

## 13. Affine loop peephole in the slice emitter

`mj_extract_slice()` matches exactly one shape before falling back to a
verbatim body:

```c
for (i = A; i <= N; i++) { s = s * K + i; }   /* or i < N */
```

Optionally with `var`/`let`/`const` in the init clause. Both bound forms are
supported and emitted differently: `<=` uses `mjt_i + 7 <= mjt_n` for the
8-wide group and `mjt_i <= mjt_n` for the tail, `<` uses `mjt_i + 8 <= mjt_n`
and `mjt_i < mjt_n`, so the exclusive bound never gains an extra iteration.

Nothing else is rewritten: the matcher consumes tokens one by one
(`mj_match_affine`) and any deviation - `i--`, a non-literal step, a `%` in
the body, two statements, extra code after the closing brace - aborts the
match and the loop is copied through untouched. There is no partial
transformation. A descending loop is deliberately not matched: its
reassociation needs a different constant set, and a narrow-but-correct
peephole is worth more here than a broad one.

On a match the block is emitted 8x unrolled and reassociated in unsigned
arithmetic (defined wrap; the signed original is UB on overflow):

```c
for (; mjt_i + 7 <= mjt_n; mjt_i += 8)
    mjt_s = mjt_s * K8 + mjt_i * Ka + Kb;
for (; mjt_i <= mjt_n; mjt_i++)
    mjt_s = mjt_s * K + mjt_i;
```

with `K8 = K^8`, `Ka = sum(K^e, e=0..7)` and `Kb = sum((7-e)*K^e, e=0..7)`.
The multiplicative and additive dependency chains then run in parallel
instead of as one 8-step serial chain, which is what clang does and gcc does
not (section 11).

Safety rails: the emitted temporaries are `mjt_s`/`mjt_i`/`mjt_n` and the
peephole is skipped if any of those names is already a state field, so user
code cannot be shadowed. The unsigned loop is guarded by `n >= 0` and `i` is
written back as a `long long`.

Verification is compile-and-run, not string matching alone:

- `slice_test` compiles the extracted block and compares it against the
  reference loop for `<=` with n in {0,1,7,8,9,1000,12345,1000000}, for
  start 5 / K 7 (including n < start), and for `<` with
  n in {0,1,2,7,8,9,15,100000}. The exclusive-bound case also asserts
  `i` ends at n, not n+1.
- A differential fuzz checks the closed-form constants rather than a few
  hand-picked cases: 12 (`start`, `K`, bound-form) combinations times 13
  bounds = 156 comparisons. All 12 blocks are renamed and compiled into one
  translation unit, so the analytic `Ka`/`Kb`/`K8` derivation is validated in
  a single compile. A deliberately broken `Kb` makes four checks fail, which
  is how the fuzz was shown to have teeth.
- `bench_1m` runs an affine block through the full engine path
  (slice -> C99 -> DLL -> `mj_entry`) and compares six bounds against the
  reference recurrence, proving the peephole survives real compilation and
  linking rather than only the slice text.
