/*
 * shared_selftest.js - .mbcd as a dictionary of shared libraries.
 *
 * Slices one loop block, compiles the C99 slice into a real shared library
 * (DLL / SO / DYLIB) and stores its bytes in the dictionary with kind
 * MBCD_KIND_DLL / _SO / _DYLIB. Verifies the entry decodes with the right
 * kind and that the payload is a genuine PE / ELF / Mach-O image.
 *
 * Override the compiler with MJ_CC.
 */
import assert from "node:assert";
import { existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { bakeShared } from "../script/index.js";
import { MbcdReader } from "../script/mbcd.js";

const clang = process.env.MJ_CLANG || (process.platform === "win32" ? "E:/bfkrt/LLVM-12-win64/bin/clang.exe" : "clang");

const dir = mkdtempSync(join(tmpdir(), "mj-shared-"));
try {
  const src = join(dir, "loop.js");
  writeFileSync(src, "(function(n){var s=0;for(var i=1;i<=n;i++){s+=i;}return s;})");
  const out = join(dir, "MochiJitty-x86_64.mbcd");

  const r = bakeShared({ src, blocks: [1], tier: 6, out, workDir: join(dir, "work") });
  const expectedKind = process.platform === "win32" ? 1 : process.platform === "darwin" ? 3 : 2;
  assert.deepEqual(r.kinds, [expectedKind]);
  console.log("PASS shared bake wrote " + out);

  const rd = new MbcdReader(readFileSync(out));
  assert.ok(rd.verify(), "dictionary verifies");
  console.log("PASS dictionary verifies");

  const e = rd.list()[0];
  assert.equal(e.kind, expectedKind);
  const s = rd.slice({ fnHash: e.fnHash, blockId: e.blockId, tier: e.tier });
  assert.equal(s.meta.entry, "mj_b1");
  assert.ok(s.code.length > 0);
  console.log("PASS block " + e.blockId + " is a shared library (" + s.code.length + " bytes, entry " + s.meta.entry + ")");

  const magic = s.code.slice(0, 4);
  const isPe = magic[0] === 0x4d && magic[1] === 0x5a;                    /* MZ   */
  const isElf = magic[0] === 0x7f && magic[1] === 0x45 && magic[2] === 0x4c && magic[3] === 0x46;
  const isMachO = magic[0] === 0xcf && magic[1] === 0xfa && magic[2] === 0xed && magic[3] === 0xfe;
  assert.ok(isPe || isElf || isMachO, "payload is a real shared library image");
  console.log("PASS payload is " + (isPe ? "PE" : isElf ? "ELF" : "Mach-O"));

  if (clang.includes("/") && !existsSync(clang)) {
    console.log("cross shared bake skipped: clang not found");
  } else {
    /* same slice for aarch64: an ELF AArch64 shared object, kind SO */
    const xout = join(dir, "MochiJitty-aarch64.mbcd");
    const xr = bakeShared({ src, blocks: [1], tier: 6, arch: "aarch64",
                            target: "aarch64-linux-gnu", cc: clang, out: xout,
                            workDir: join(dir, "work-arm") });
    assert.deepEqual(xr.kinds, [2]);
    const xrd = new MbcdReader(readFileSync(xout));
    const xe = xrd.list()[0];
    const xs = xrd.slice({ fnHash: xe.fnHash, blockId: xe.blockId, tier: xe.tier });
    const xc = xs.code;
    const machine = xc[18] | (xc[19] << 8);
    assert.equal(String.fromCharCode(...xc.slice(0, 4)), "\x7fELF");
    assert.equal(xc[4], 2, "ELF64");
    assert.equal(machine, 183, "AArch64");
    console.log("PASS cross shared bake is an ELF AArch64 SO (" + xc.length + " bytes)");
  }

  console.log("ALL SHARED-LIB TESTS PASSED");
} finally {
  rmSync(dir, { recursive: true, force: true });
}
