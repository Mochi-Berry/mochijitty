import { spawn, spawnSync } from "node:child_process";
import { existsSync, mkdirSync, readFileSync, unlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { ARCH_NAMES, archName as archNameOf, fnv1a64, MbcdReader, MbcdWriter, MBCD_SCHEMA_ID } from "./mbcd.js";

const HERE = dirname(fileURLToPath(import.meta.url));
const ROOT = resolve(HERE, "..");

/* Tier values are tier*2 so the LLVM tier at 1.5 and 2 fit exactly:
 *   0 MochiLLI | 2 VectorJet(1) | 3 LLVM(1.5) | 4 LLVM(2) | 6 VectorJet(3)
 *   8 MochiTurboJ(4) | 10 TurboJet(5) | 12 MochiTurboJ-PGO(6) | 14 MochiAuto(7) */
export const Tier = Object.freeze({
  MOCHILLI: 0,
  VECTORJET1: 2,
  LLVM1: 3,
  LLVM2: 4,
  VECTORJET: 6,
  MOCHITURBOJ: 8,
  TURBOJET: 10,
  MOCHITURBOJ_PGO: 12,
  AUTO: 14,
  // legacy aliases (pre-schema-3 names)
  MOCHIJIT: 0,
  MOCHILLVM: 3,
  SUPERBLOCK: 12,
});

export function archName(n) {
  return archNameOf(n);
}

function hostArch() {
  switch (process.arch) {
    case "x64":
      return 1;
    case "arm64":
      return 2;
    case "riscv64":
      return 3;
    case "arm":
      return 4;
    default:
      return 0;
  }
}

export function cachePath(dir, arch) {
  const name = typeof arch === "number" ? archName(arch) : String(arch);
  const base = String(dir ?? ".").replace(/[\\/]+$/, "") || ".";
  return base + "/mochijit-" + name + ".mbcd";
}

function canonicalSource(src) {
  return String(src).replace(/\r\n?/g, "\n").trim();
}

const IDENT = /[A-Za-z0-9_$]/;

function skipString(src, i) {
  const q = src[i];
  i++;
  while (i < src.length) {
    const c = src[i];
    if (c === "\\") {
      i += 2;
      continue;
    }
    if (c === q) return i + 1;
    i++;
  }
  return i;
}

function skipSpace(src, i) {
  for (;;) {
    while (i < src.length && /\s/.test(src[i])) i++;
    if (src[i] === "/" && src[i + 1] === "/") {
      const nl = src.indexOf("\n", i);
      i = nl < 0 ? src.length : nl + 1;
      continue;
    }
    if (src[i] === "/" && src[i + 1] === "*") {
      const end = src.indexOf("*/", i + 2);
      i = end < 0 ? src.length : end + 2;
      continue;
    }
    return i;
  }
}

function matchDelim(src, i, open, close) {
  let depth = 0;
  while (i < src.length) {
    const c = src[i];
    if (c === '"' || c === "'" || c === "`") {
      i = skipString(src, i);
      continue;
    }
    if (c === "/" && src[i + 1] === "/") {
      const nl = src.indexOf("\n", i);
      i = nl < 0 ? src.length : nl + 1;
      continue;
    }
    if (c === "/" && src[i + 1] === "*") {
      const end = src.indexOf("*/", i + 2);
      i = end < 0 ? src.length : end + 2;
      continue;
    }
    if (c === open) depth++;
    else if (c === close) {
      depth--;
      if (depth === 0) return i + 1;
    }
    i++;
  }
  return i;
}

function bodyEnd(src, start) {
  let i = skipSpace(src, start);
  if (src[i] === "(") i = skipSpace(src, matchDelim(src, i, "(", ")"));
  if (src[i] === "{") return matchDelim(src, i, "{", "}");
  while (i < src.length) {
    const c = src[i];
    if (c === '"' || c === "'" || c === "`") {
      i = skipString(src, i);
      continue;
    }
    if (c === "/" && src[i + 1] === "/") {
      const nl = src.indexOf("\n", i);
      i = nl < 0 ? src.length : nl + 1;
      continue;
    }
    if (c === "/" && src[i + 1] === "*") {
      const end = src.indexOf("*/", i + 2);
      i = end < 0 ? src.length : end + 2;
      continue;
    }
    if (c === ";") return i + 1;
    i++;
  }
  return i;
}

function isWordAt(src, i, w) {
  if (src.slice(i, i + w.length) !== w) return false;
  const before = i > 0 ? src[i - 1] : "";
  const after = i + w.length < src.length ? src[i + w.length] : "";
  return !IDENT.test(before) && !IDENT.test(after);
}

function loopEvents(src) {
  const ev = [];
  let i = 0;
  while (i < src.length) {
    const c = src[i];
    if (c === "/" && src[i + 1] === "/") {
      const nl = src.indexOf("\n", i);
      i = nl < 0 ? src.length : nl + 1;
      continue;
    }
    if (c === "/" && src[i + 1] === "*") {
      const end = src.indexOf("*/", i + 2);
      i = end < 0 ? src.length : end + 2;
      continue;
    }
    if (c === '"' || c === "'" || c === "`") {
      i = skipString(src, i);
      continue;
    }
    if (isWordAt(src, i, "for")) {
      ev.push({ pos: i, kw: "for" });
      i += 3;
      continue;
    }
    if (isWordAt(src, i, "while")) {
      ev.push({ pos: i, kw: "while" });
      i += 5;
      continue;
    }
    if (isWordAt(src, i, "do")) {
      ev.push({ pos: i, kw: "do" });
      i += 2;
      continue;
    }
    i++;
  }
  return ev;
}

function scanBlocks(src) {
  const events = loopEvents(src);
  const consumed = new Set();
  for (const e of events) {
    if (e.kw !== "do" || consumed.has(e.pos)) continue;
    const end = bodyEnd(src, e.pos + 2);
    let w = null;
    for (const x of events) {
      if (x.kw === "while" && x.pos >= end && (!w || x.pos < w.pos)) w = x;
    }
    if (w) consumed.add(w.pos);
  }
  const loops = events
    .filter((e) => !consumed.has(e.pos))
    .map((e) => ({ pos: e.pos, end: bodyEnd(src, e.pos + e.kw.length) }));
  loops.sort((a, b) => a.pos - b.pos);
  const blocks = [{ id: 0, kind: "entry" }];
  loops.forEach((l, idx) => blocks.push({ id: idx + 1, kind: "loop" }));
  return blocks;
}

export function registerSource(src, name) {
  const text = String(src);
  return {
    name: name ?? "",
    fnHash: fnv1a64(text),
    blocks: scanBlocks(text),
  };
}

export function loadCache(path) {
  return new MbcdReader(readFileSync(path));
}

export function lookupCache(reader, src, blockId = 0, tier = 0) {
  return reader.find(fnv1a64(String(src)), blockId, tier);
}

function nativePath() {
  return join(ROOT, "bin", process.platform === "win32" ? "mochijitty_native.exe" : "mochijitty_native");
}

export function compileSlice(opts = {}) {
  const native = nativePath();
  if (!existsSync(native)) throw new Error("native slice compiler not built: run make");
  let srcPath = opts.srcPath;
  let tmp = null;
  if (!srcPath) {
    if (opts.src && existsSync(opts.src)) {
      srcPath = opts.src;
    } else if (typeof opts.src === "string") {
      tmp = join(tmpdir(), "mochijitty-" + process.pid + "-" + Date.now() + ".js");
      writeFileSync(tmp, opts.src);
      srcPath = tmp;
    } else {
      throw new Error("compileSlice: src or srcPath required");
    }
  }
  const args = [
    "compile",
    "--src",
    srcPath,
    "--block",
    String(opts.block ?? opts.blockId ?? 0),
    "--tier",
    String(opts.tier ?? 0),
  ];
  if (opts.out) args.push("--out", opts.out);
  if (opts.name) args.push("--name", opts.name);
  if (opts.arch) args.push("--arch", archName(opts.arch));
  try {
    const r = spawnSync(native, args, { encoding: "utf8" });
    return { ok: r.status === 0, status: r.status, signal: r.signal, stdout: r.stdout || "", stderr: r.stderr || "" };
  } finally {
    if (tmp) {
      try {
        unlinkSync(tmp);
      } catch {}
    }
  }
}

/* Compile several blocks of one source in parallel processes (one worker per
 * block, each with its own cache dir) and merge the resulting dictionaries.
 * This is the mochimcp worker-pool shape: jobs are isolated slices, so no
 * worker ever recompiles another block. */
export async function bakeBlocks(opts = {}) {
  const native = nativePath();
  if (!existsSync(native)) throw new Error("native slice compiler not built: run make");
  const srcPath = opts.srcPath || opts.src;
  if (!srcPath || !existsSync(srcPath))
    throw new Error("bakeBlocks: an existing --src file is required");
  const blocks = (opts.blocks && opts.blocks.length ? opts.blocks : [1]).map(Number);
  const tier = Number(opts.tier ?? 6);
  const jobs = Math.max(1, Math.min(Number(opts.jobs ?? blocks.length), blocks.length));
  const workRoot = opts.workDir || join(tmpdir(), "mochijitty-bake-" + process.pid + "-" + Date.now());
  mkdirSync(workRoot, { recursive: true });
  const queue = blocks.slice();
  const produced = [];
  async function worker() {
    while (queue.length) {
      const block = queue.shift();
      const dir = join(workRoot, "b" + block);
      mkdirSync(dir, { recursive: true });
      const out = join(workRoot, "b" + block + ".mbcd");
      const args = ["compile", "--src", srcPath, "--block", String(block),
                    "--tier", String(tier), "--cache", dir, "--mbcd", out];
      await new Promise((res, rej) => {
        const p = spawn(native, args, { stdio: ["ignore", "pipe", "pipe"] });
        let text = "";
        p.stdout.on("data", (d) => (text += d));
        p.stderr.on("data", (d) => (text += d));
        p.on("close", (code) =>
          code === 0 ? res() : rej(new Error("block " + block + " failed: " + text)));
      });
      produced.push({ block, out });
    }
  }
  await Promise.all(Array.from({ length: jobs }, () => worker()));
  produced.sort((a, b) => a.block - b.block);
  let arch = hostArch();
  const entries = [];
  for (const p of produced) {
    const rd = new MbcdReader(readFileSync(p.out));
    if (!rd.verify()) throw new Error("invalid worker dictionary " + p.out);
    arch = rd.arch;
    for (const e of rd.list()) {
      const s = rd.slice({ fnHash: e.fnHash, blockId: e.blockId, tier: e.tier });
      entries.push({ ...e, code: s.code, meta: s.meta });
    }
  }
  const outPath = opts.out || join(workRoot, "merged.mbcd");
  exportCache(entries, outPath, { arch, cap: Math.max(16, entries.length) });
  return { out: outPath, blocks: produced.map((p) => p.block), entries: entries.length, jobs };
}

export function exportCache(entries, path, opts = {}) {
  const list = entries || [];
  const arch = opts.arch ?? list.find((e) => e && e.arch !== undefined)?.arch ?? hostArch();
  const writer = new MbcdWriter({ arch, buildId: opts.buildId ?? MBCD_SCHEMA_ID, cap: opts.cap ?? Math.max(16, list.length) });
  for (const e of list) writer.put(e);
  const buf = writer.toBuffer();
  if (path) writeFileSync(path, buf);
  return buf;
}

/* Cross-architecture bake: slice one block with the native compiler, compile
 * the portable C99 slice with clang for another target triple and store the
 * resulting .text as a RAW payload (symbols resolved by the loader at
 * runtime). One C99 slice, any clang target - no hand-written ARM emitter. */
export function crossBake(opts = {}) {
  const native = nativePath();
  if (!existsSync(native)) throw new Error("native slice compiler not built: run make");
  const srcPath = opts.srcPath || opts.src;
  if (!srcPath || !existsSync(srcPath))
    throw new Error("crossBake: an existing --src file is required");
  const target = opts.target;
  if (!target) throw new Error("crossBake: --target TRIPLE is required (e.g. aarch64-linux-gnu)");
  const cc = opts.cc || "clang";
  const objcopy = opts.objcopy || "llvm-objcopy";
  const blocks = (opts.blocks && opts.blocks.length ? opts.blocks : [1]).map(Number);
  const tier = Number(opts.tier ?? 6);
  const arch = typeof opts.arch === "number"
    ? opts.arch
    : Object.keys(ARCH_NAMES).find((k) => ARCH_NAMES[k] === String(opts.arch ?? "aarch64")) ?? 2;
  const workRoot = opts.workDir || join(tmpdir(), "mochijitty-cross-" + process.pid + "-" + Date.now());
  mkdirSync(workRoot, { recursive: true });
  const fnHash = fnv1a64(readFileSync(srcPath, "utf8"));
  const entries = [];
  for (const block of blocks) {
    const s = spawnSync(native, ["slice", "--src", srcPath, "--block", String(block)],
                        { encoding: "utf8" });
    if (s.status !== 0)
      throw new Error("slice block " + block + " failed: " + (s.stderr || s.stdout));
    const cPath = join(workRoot, "b" + block + ".c");
    const oPath = join(workRoot, "b" + block + ".o");
    const binPath = join(workRoot, "b" + block + ".text");
    writeFileSync(cPath, s.stdout);
    const c = spawnSync(cc, ["--target=" + target, "-O3", "-ffreestanding", "-fno-builtin",
                             "-c", cPath, "-o", oPath], { encoding: "utf8" });
    if (c.status !== 0)
      throw new Error("clang failed for block " + block + ": " + (c.stderr || c.stdout));
    const ob = spawnSync(objcopy, ["-O", "binary", "--only-section=.text", oPath, binPath],
                         { encoding: "utf8" });
    if (ob.status !== 0)
      throw new Error("objcopy failed for block " + block + ": " + (ob.stderr || ob.stdout));
    entries.push({
      fnHash, blockId: block, tier, kind: 0,
      code: readFileSync(binPath),
      meta: { name: opts.name || "slice", block, tier,
              arch: archNameOf(arch), entry_off: 0, symbols: [] },
    });
  }
  const outPath = opts.out || join(workRoot, "merged.mbcd");
  exportCache(entries, outPath, { arch, cap: Math.max(16, entries.length) });
  return { out: outPath, arch: archNameOf(arch), target, blocks, entries: entries.length };
}

/* Shared-library bake: slice one block with the native compiler, compile the
 * portable C99 slice into a real shared library (DLL / SO / DYLIB) and store
 * the library bytes in the .mbcd dictionary as a MBCD_KIND_DLL / _SO / _DYLIB
 * payload. Hot path: the engine extracts the library once, LoadLibrary/dlopen's
 * it and calls the exported symbol - no relocation patching per load. */
export function bakeShared(opts = {}) {
  const native = nativePath();
  if (!existsSync(native)) throw new Error("native slice compiler not built: run make");
  const srcPath = opts.srcPath || opts.src;
  if (!srcPath || !existsSync(srcPath))
    throw new Error("bakeShared: an existing --src file is required");
  const target = opts.target || "";
  const cc = opts.cc || (target ? "clang" : process.platform === "win32" ? "gcc" : "cc");
  const blocks = (opts.blocks && opts.blocks.length ? opts.blocks : [1]).map(Number);
  const tier = Number(opts.tier ?? 6);
  const arch = typeof opts.arch === "number"
    ? opts.arch
    : Object.keys(ARCH_NAMES).find((k) => ARCH_NAMES[k] === String(opts.arch ?? "x86_64")) ?? 1;
  const workRoot = opts.workDir || join(tmpdir(), "mochijitty-shared-" + process.pid + "-" + Date.now());
  mkdirSync(workRoot, { recursive: true });
  const fnHash = fnv1a64(readFileSync(srcPath, "utf8"));
  const entries = [];
  for (const block of blocks) {
    const s = spawnSync(native, ["slice", "--src", srcPath, "--block", String(block)],
                        { encoding: "utf8" });
    if (s.status !== 0)
      throw new Error("slice block " + block + " failed: " + (s.stderr || s.stdout));
    const cPath = join(workRoot, "b" + block + ".c");
    writeFileSync(cPath, s.stdout);
    const ext = target
      ? (target.includes("windows") ? ".dll" : target.includes("darwin") ? ".dylib" : ".so")
      : process.platform === "win32" ? ".dll" : process.platform === "darwin" ? ".dylib" : ".so";
    const kind = ext === ".dll" ? 1 : ext === ".dylib" ? 3 : 2;
    const libPath = join(workRoot, "b" + block + ext);
    const winHost = !target && process.platform === "win32";
    const args = target
      ? ["--target=" + target, "-O3", "-shared", "-fPIC", "-fuse-ld=lld", "-nostdlib",
         cPath, "-o", libPath]
      : winHost
        ? ["-O3", "-shared", "-Wl,--export-all-symbols", cPath, "-o", libPath]
        : ["-O3", "-shared", "-fPIC", "-rdynamic", cPath, "-o", libPath];
    /* clang on Windows defaults to the MSVC target: ask for mingw instead. */
    if (winHost && /clang/.test(cc)) args.unshift("--target=x86_64-w64-windows-gnu");
    const c = spawnSync(cc, args, { encoding: "utf8" });
    if (c.status !== 0)
      throw new Error(cc + " failed for block " + block + ": " + (c.stderr || c.stdout));
    entries.push({
      fnHash, blockId: block, tier, kind,
      code: readFileSync(libPath),
      meta: { name: opts.name || "slice", block, tier,
              arch: archNameOf(arch), entry: "mj_b" + block },
    });
  }
  const outPath = opts.out || join(workRoot, "shared.mbcd");
  exportCache(entries, outPath, { arch, cap: Math.max(16, entries.length) });
  return { out: outPath, arch: archNameOf(arch), target: target || "host",
           blocks, entries: entries.length, kinds: entries.map((e) => e.kind) };
}
