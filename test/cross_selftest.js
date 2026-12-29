/*
 * cross_selftest.js - portable cross-architecture bake.
 *
 * Slices one loop block with the native compiler, compiles the C99 slice with
 * clang for aarch64-linux-gnu and stores the .text as a RAW payload in
 * MochiJitty-aarch64.mbcd. Verifies the dictionary and that the payload is real
 * AArch64 code. Skips (exit 0) when clang/objcopy are not installed.
 *
 * Override tool paths with MJ_CLANG / MJ_OBJCOPY.
 */
import assert from "node:assert";
import { existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { crossBake } from "../script/index.js";
import { MbcdReader } from "../script/mbcd.js";

const clang = process.env.MJ_CLANG || (process.platform === "win32" ? "E:/bfkrt/LLVM-12-win64/bin/clang.exe" : "clang");
const objcopy = process.env.MJ_OBJCOPY || (process.platform === "win32" ? "E:/bfkrt/LLVM-12-win64/bin/llvm-objcopy.exe" : undefined);
if ((clang.includes("/") && !existsSync(clang)) || (objcopy && objcopy.includes("/") && !existsSync(objcopy))) {
  console.log("cross tests skipped: clang/objcopy not found");
  process.exit(0);
}

const dir = mkdtempSync(join(tmpdir(), "mj-cross-"));
try {
  const src = join(dir, "loop.js");
  writeFileSync(src, "(function(n){var s=0;for(var i=1;i<=n;i++){s+=i;}return s;})");
  const out = join(dir, "MochiJitty-aarch64.mbcd");

  const r = crossBake({
    src, blocks: [1], tier: 6, arch: "aarch64", target: "aarch64-linux-gnu",
    cc: clang, objcopy, out,
  });
  assert.equal(r.arch, "aarch64");
  console.log("PASS cross bake wrote " + out);

  const rd = new MbcdReader(readFileSync(out));
  assert.ok(rd.verify(), "dictionary verifies");
  assert.equal(rd.arch, 2);
  console.log("PASS dictionary arch is aarch64");

  const e = rd.list()[0];
  assert.equal(e.kind, 0);
  const s = rd.slice({ fnHash: e.fnHash, blockId: e.blockId, tier: e.tier });
  assert.equal(s.meta.arch, "aarch64");
  assert.ok(s.code.length > 0);
  console.log("PASS block " + e.blockId + " is a RAW payload (" + s.code.length + " bytes)");

  const ret = [0xc0, 0x03, 0x5f, 0xd6]; /* AArch64: ret */
  let hasRet = false;
  for (let i = 0; i + 4 <= s.code.length && !hasRet; i++)
    hasRet = ret.every((b, k) => s.code[i + k] === b);
  assert.ok(hasRet, "AArch64 ret instruction present");
  console.log("PASS payload is AArch64 machine code");

  console.log("ALL CROSS TESTS PASSED");
} finally {
  rmSync(dir, { recursive: true, force: true });
}
