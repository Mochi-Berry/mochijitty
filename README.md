# mochijitty

JIT owner, slice compiler and `.mbcd` dictionary for MochiBerry.

## Tiers (value = tier * 2)

| Tier | Value | Name | Storage |
| ---- | ----: | ---- | ------- |
| 0 | 0 | MochiLLI | internal (RAM: threaded interpreter + copy-and-patch) |
| 1 | 2 | VectorJet(1) | internal (RAM; affine blocks via LLVM ORC, C99 vector fallback) |
| 1.5 | 3 | LLVM(1.5) | internal (RAM, LLVM ORC LLJIT) |
| 2 | 4 | VectorJet(2) | external (.mbcd: LLVM-style vector policy payload) |
| 3 | 6 | VectorJet(3) | external (.mbcd: vector + superblock slicing) |
| 4 | 8 | MochiTurboJ(4) | external (.mbcd: template emitter + entry guards) |
| 5 | 10 | TurboJet(5) | external (.mbcd: PGO + persistent dictionary) |
| 6 | 12 | MochiTurboJ-PGO(6) | external (.mbcd: aggressive peel/frameless policy) |
| 7 | 14 | MochiAuto(7) | policy tier (resolves to a concrete tier) |

Internal tiers (`mj_tier_internal()`) never touch the `.mbcd` dictionary;
external tiers (`mj_tier_external()`) are persisted by `mj_cache_export()` and
rejected from load when they are internal.

- `include/mbacd.h`, `include/mochijitty.h` - C contracts
- `docs/DESIGN.md` - architecture (tiers 0-5, slicing, ownership, migration)
- `docs/MBCD-FORMAT.md` - the `.mbcd` binary format
- `src/` - C core (`mbcd`, slicer, C99 emitter, cache, Mailard bridge)
- `script/` - JS face (`index.js`) and CLI (`cli.js`, `--mcp` for mochimcp)
- `test/` - `mbcd_selftest`, `slice_test`, `bench_1m` (1M loop < 1 ms)

## Build

```sh
make            # library + all tests
make test       # run every test
make bench      # 1M-iteration budget check (0.068 ms measured on the dev host)
```

Requires MinGW gcc (Windows) or any C99 compiler with `dlopen`/`LoadLibrary`.

## One-shot slice compile

```sh
# compile only block 1 (a loop body) at tier 3; --out defaults to the
# canonical per-arch dictionary name for the host/target arch
node script/cli.js bake --src sum.js --block 1 --tier 3 --shared
# -> ./MochiJitty-x86_64.mbcd   (aarch64/riscv64/arm for cross targets)

# load one block back - no recompilation (CLI tiers are human 2..5;
# stored .mbcd tier values are 4, 6, 8, 10)
node script/cli.js slice --mbcd MochiJitty-x86_64.mbcd --fn <fnHash> --block 1 --tier 3
```

The JS face is the same API: `import { compileSlice, exportCache } from 'mochijitty'`.


### Cold compile speed: `MJ_CC=mcc`

External tiers spawn the C compiler on a cache miss. The default compiler is gcc
(`-O3`, best loop latency ~0.20 ms). Setting `MJ_CC` to mochicc `mcc.exe`
compiles a slice in ~40-55 ms instead of ~460-680 ms (latency ~0.34 ms,
warm dictionary load ~2 ms):

```sh
MJ_CC=E:/mochicc/mcc.exe ./bin/mochijitty_native bench --src app.js --block 1 --tier 6
```

## Relationship to the engine

`libmochiberry` keeps the interpreter and the Tier 0/1 bootstrap emitter
(`mbjs-turboj`); `mochijitty` owns tier policy, slicing, codegen dispatch,
loading and the persistent dictionary. The `.mbcd` files are arch-specific
and shareable as dynamic-library dictionaries:
`MochiJitty-x86_64.mbcd`, `MochiJitty-aarch64.mbcd`,
`MochiJitty-riscv64.mbcd`, `MochiJitty-arm.mbcd`. Copy one to another
machine/process with the same arch+OS and tier 2-5 slices load without
recompiling; the loader validates schema (4), arch, payload kind/OS,
compiler ABI and CPU features (e.g. AVX2) before executing anything, and
rejects corrupt (CRC) or wrong-arch files. Legacy `mochijit-<arch>.mbcd`
files are still read as a warm-start fallback; new exports always use the
canonical `MochiJitty-<arch>.mbcd` name.
