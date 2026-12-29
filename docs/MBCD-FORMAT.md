# MBCD v1 - MochiBerry Bytecode Cache Dictionary

Binary container for compiled hot blocks. Little-endian, 64-byte header,
fixed-capacity index table, append-only data area.

## Layout

```
+0                      header (64 B)
+64                     index[0..cap)
+data_off (aligned 64)   data area: [code][reloc][meta] per entry, appended
+file_size              end of file
```

### Header (64 bytes)

| off | size | field |
| --- | --- | --- |
| 0 | 4 | magic `"MBCD"` |
| 4 | 2 | version (1) |
| 6 | 2 | header size (64) |
| 8 | 4 | arch (MbcdArch: 1 x86_64, 2 aarch64, 3 riscv64, 4 arm) |
| 12 | 4 | flags |
| 16 | 8 | build_id (engine/build fingerprint, 0 = any) |
| 24 | 8 | index_off (64) |
| 32 | 4 | index_count |
| 36 | 4 | index_cap |
| 40 | 8 | data_off |
| 48 | 8 | data_end |
| 56 | 4 | header crc32 |
| 60 | 4 | reserved (0) |

### Index entry (48 bytes)

| off | size | field |
| --- | --- | --- |
| 0 | 8 | fn_hash (FNV-1a 64 of the canonical function source) |
| 8 | 4 | block_id (0 = function entry) |
| 12 | 1 | tier (0..5) |
| 13 | 1 | kind (0 raw, 1 dll, 2 so, 3 dylib) |
| 14 | 2 | flags (bit0 AVX2, bit1 AVX512, bit2 NEON, bit3 SVE, bit4 EXEC) |
| 16 | 4 | cpu_features (required) |
| 20 | 4 | code_off |
| 24 | 4 | code_len |
| 28 | 4 | reloc_off |
| 32 | 4 | reloc_len |
| 36 | 4 | meta_off |
| 40 | 4 | meta_len |
| 44 | 4 | crc32 of the code payload |

## Keys and lookup

Key = `(fn_hash, block_id, tier)`. `mbcd_find` is a linear scan in insertion
order (the index is small: hundreds of entries). A later entry with the same
key shadows an earlier one for lookup; insertion keeps history so a damaged
entry can be ignored without rewriting the file.

## Payloads

- `RAW`: position-independent machine code. `reloc` is an array of
  `{ u32 off; u32 type; u32 sym; u32 addend; }` (16 B each). `type` 0 = ABS32,
  1 = REL32. `sym` indexes the symbol names in the entry metadata:
  `{"symbols":["mbjs_NewInt32","mbjs_ToInt32"],"entry":0}`. The loader resolves
  the symbols against the host engine and patches `off` in a writable copy
  (implemented by `mj_load_raw()` in `src/mj_load.c`, tested by
  `test/raw_test.c`).
- `DLL` / `SO` / `DYLIB`: a complete shared library. The loader extracts the
  payload to `cache_dir/<fn_hash>-<block>-<tier>.<ext>` and `LoadLibrary` /
  `dlopen`s it; the entry symbol comes from metadata `{"entry":"mj_loop_3"}`.
  The OS loader applies relocations, so `reloc_len` is 0.

## Metadata JSON

Stored with a trailing NUL that is **not** counted in `meta_len`: the C reader
returns it as a C string, JS readers use exactly `meta_len` bytes.

```json
{
  "name": "sum", "block": 1, "tier": 3, "arch": "x86_64",
  "cpu": ["avx2"], "entry": "mj_b1_t3", "src_hash": "9f2c...",
  "created": 1766000000, "ver": "0.1.0",
  "symbols": [], "profile": {"calls": 12, "trip": 1000000}
}
```

## Slicing algorithm

1. validate header (magic, version, header size, header crc, bounds);
2. scan the index for the key (respect arch/build_id compatibility);
3. check `cpu_features` against the host;
4. return `data + code_off` (or extract+load when kind != RAW);
5. never read another entry's payload.

## Integrity and concurrency

- header crc32 covers bytes 0..56;
- each entry's `crc32` covers its code payload; meta/reloc are covered by
  bounds checks plus JSON validation;
- writers append to `data_end` and update one index slot; concurrent readers
  of an already-written entry are safe. v1 has one writer per file (the
  engine lock lives in `mj_cache.c`).

## Naming

`MochiJitty-<arch>.mbcd` with arch in `{x86_64, aarch64, riscv64, arm}`
(aliases `Aarch64`/`arm64`/`amd64`/`riscv` normalize to those names). A file
is arch-specific: the header records it and the loader rejects a mismatch.
Legacy `mochijit-<arch>.mbcd` files load as a warm-start fallback only.
Sharing: copy the file to another process/machine with the same arch+OS;
tier 2-5 entries (stored tier values 4, 6, 8, 10) load without recompiling.
Before executing a slice the loader validates dictionary schema
(`build_id` = 4, written identically by the C and JS/mochibake writers),
arch, payload kind vs OS (DLL/SO/DYLIB), entry metadata arch/os/compiler
ABI (`posix-cc` vs `mingw` vs `msvc`), CPU feature requirements, and the
per-entry CRC32.

`mbcd_create()` creates the directories leading to the path before returning.
A dictionary is frequently the first file written into a fresh cache
directory, and `fopen()` does not create parents; without this, a clean tree
failed at `mbcd_close()` with a NULL `FILE` and no useful error.

## Versioning

`version` bumps for incompatible layout changes. Readers reject a newer major
version; writers always emit the current one. `build_id` lets an engine ignore
a dictionary produced by an incompatible engine build without deleting it.
