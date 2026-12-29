import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { mkdirSync, writeFileSync, readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { crc32, fnv1a64, MbcdReader, MbcdWriter, MBCD_SCHEMA_ID } from "../script/mbcd.js";
import { cachePath, registerSource } from "../script/index.js";

const HERE = dirname(fileURLToPath(import.meta.url));
const CLI = join(HERE, "..", "script", "cli.js");
import { tmpdir } from "node:os";
const TMP = process.env.MJ_TEST_CACHE_DIR
  ? join(process.env.MJ_TEST_CACHE_DIR, "js")
  : join(tmpdir(), "mochijitty-test", "js");
mkdirSync(TMP, { recursive: true });

let passed = 0;
let failed = 0;

function test(name, fn) {
  try {
    fn();
    passed++;
    console.log("PASS " + name);
  } catch (e) {
    failed++;
    console.log("FAIL " + name + ": " + ((e && e.message) || e));
  }
}

function runCli(args, input) {
  return spawnSync(process.execPath, [CLI, ...args], { encoding: "utf8", input, cwd: join(HERE, "..") });
}

test("fnv1a64 known vectors", () => {
  assert.equal(fnv1a64(""), 0xcbf29ce484222325n);
  assert.equal(fnv1a64("a"), 0xaf63dc4c8601ec8cn);
});

test("crc32 known vector", () => {
  assert.equal(crc32("123456789"), 0xcbf43926);
});

function sampleWriter() {
  const w = new MbcdWriter({ arch: 1, buildId: 42n, cap: 4 });
  w.put({ fnHash: 0x1111n, blockId: 0, tier: 0, code: Uint8Array.from([1, 2, 3, 4, 5]), meta: { name: "a", entry: 0 } });
  w.put({
    fnHash: 0x1111n,
    blockId: 1,
    tier: 3,
    code: Uint8Array.from([9, 9, 9]),
    reloc: [{ off: 0, type: 1, sym: 0, addend: 0 }],
    meta: { symbols: ["x"], entry: 0 },
  });
  w.put({ fnHash: 0x2222n, blockId: 0, tier: 5, kind: 1, flags: 1, cpuFeatures: 2, code: Uint8Array.from([0xde, 0xad, 0xbe, 0xef]) });
  return w;
}

test("writer to reader roundtrip with metadata", () => {
  const r = new MbcdReader(sampleWriter().toBuffer());
  assert.equal(r.count, 3);
  assert.equal(r.arch, 1);
  assert.equal(r.buildId, 42n);
  assert.equal(r.list().length, 3);
  const s = r.slice({ fnHash: 0x1111n, blockId: 1, tier: 3 });
  assert.deepEqual([...s.code], [9, 9, 9]);
  assert.deepEqual(s.meta, { symbols: ["x"], entry: 0 });
  assert.equal(s.entry.relocLen, 16);
  const s0 = r.slice({ fnHash: 0x1111n, blockId: 0, tier: 0 });
  assert.deepEqual([...s0.code], [1, 2, 3, 4, 5]);
  assert.equal(s0.meta.name, "a");
  const s2 = r.slice({ fnHash: "2222", blockId: 0, tier: 5 });
  assert.equal(s2.entry.kind, 1);
  assert.equal(s2.meta, null);
});

test("slice returns only the requested code bytes", () => {
  const r = new MbcdReader(sampleWriter().toBuffer());
  const a = r.slice({ fnHash: 0x1111n, blockId: 0, tier: 0 });
  assert.equal(a.code.length, 5);
  assert.deepEqual([...a.code], [1, 2, 3, 4, 5]);
});

test("verify catches a corrupted code byte", () => {
  const buf = sampleWriter().toBuffer();
  const r = new MbcdReader(buf);
  assert.equal(r.verify(), true);
  const off = r.list()[0].codeOff;
  const bad = Uint8Array.from(buf);
  bad[off] ^= 0xff;
  const r2 = new MbcdReader(bad);
  assert.throws(() => r2.verify(), /crc mismatch/);
});

test("registerSource counts blocks", () => {
  assert.equal(registerSource("function f(){ for (let i = 0; i < 3; i++) { s += i; } }", "f").blocks.length, 2);
  assert.equal(registerSource("for (;;) { while (x) { y(); } }", "n").blocks.length, 3);
  assert.equal(registerSource("do { x(); } while (y);", "d").blocks.length, 2);
  const mixed = registerSource('const a = "for(;;)"; // while (1)\n/* do {} while (0) */ while (real) {}', "m");
  assert.equal(mixed.blocks.length, 2);
  assert.deepEqual(mixed.blocks.map((b) => b.kind), ["entry", "loop"]);
});

test("cachePath naming", () => {
  assert.equal(cachePath("/tmp/c", "x86_64"), "/tmp/c/MochiJitty-x86_64.mbcd");
  assert.equal(cachePath("/tmp/c/", 1), "/tmp/c/MochiJitty-x86_64.mbcd");
  assert.equal(cachePath("/tmp/c", "Aarch64"), "/tmp/c/MochiJitty-aarch64.mbcd");
  assert.equal(cachePath("/tmp/c", "riscv"), "/tmp/c/MochiJitty-riscv64.mbcd");
  assert.equal(MBCD_SCHEMA_ID, 4n);
  assert.equal(new MbcdWriter({ arch: 2 }).buildId, 4n);
});

test("CLI info on a temp file", () => {
  const file = join(TMP, "info.mbcd");
  writeFileSync(file, sampleWriter().toBuffer());
  const r = runCli(["info", "--mbcd", file]);
  assert.equal(r.status, 0, r.stderr);
  assert.match(r.stdout, /x86_64/);
  assert.match(r.stdout, /"count": 3/);
});

test("mcp loop answers two JSON-RPC lines", () => {
  const input =
    JSON.stringify({ jsonrpc: "2.0", id: 1, method: "initialize", params: {} }) +
    "\n" +
    JSON.stringify({ jsonrpc: "2.0", id: 2, method: "ping" }) +
    "\n";
  const r = runCli(["mcp"], input);
  assert.equal(r.status, 0, r.stderr);
  const lines = r.stdout.split("\n").filter((l) => l.trim());
  assert.equal(lines.length, 2);
  const a = JSON.parse(lines[0]);
  const b = JSON.parse(lines[1]);
  assert.equal(a.id, 1);
  assert.equal(a.result.serverInfo.name, "mochijitty");
  assert.equal(b.id, 2);
  assert.deepEqual(b.result, {});
});

if (failed) {
  console.log(failed + " FAILED, " + passed + " passed");
  process.exit(1);
}
console.log("ALL JS TESTS PASSED");
