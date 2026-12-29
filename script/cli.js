#!/usr/bin/env node
import { spawnSync } from "node:child_process";
import { existsSync, readFileSync, writeFileSync } from "node:fs";
import { basename, dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { createInterface } from "node:readline";
import { archName, bakeBlocks, bakeShared, cachePath, crossBake, exportCache, loadCache, normalizeArch, registerSource } from "./index.js";

const HERE = dirname(fileURLToPath(import.meta.url));
const ROOT = resolve(HERE, "..");
const VERSION = "0.1.0";

function hex64(v) {
  return BigInt(v).toString(16).padStart(16, "0");
}

function bytesToHex(b) {
  let s = "";
  for (const x of b) s += x.toString(16).padStart(2, "0");
  return s;
}

function parseArgs(args) {
  const opts = {};
  const flags = new Set();
  for (let i = 0; i < args.length; i++) {
    const a = args[i];
    if (a.startsWith("--")) {
      const key = a.slice(2);
      if (key === "json" || key === "help" || key === "shared") {
        flags.add(key);
        continue;
      }
      const v = args[++i];
      if (v === undefined) throw new Error("missing value for --" + key);
      opts[key] = v;
    } else if (a.startsWith("-")) {
      flags.add(a.slice(1));
    }
  }
  return { opts, flags };
}

function nativePath() {
  return join(ROOT, "bin", process.platform === "win32" ? "mochijitty_native.exe" : "mochijitty_native");
}

function infoOf(reader) {
  return {
    arch: archName(reader.arch),
    archId: reader.arch,
    count: reader.count,
    buildId: reader.buildId.toString(),
    entries: reader.list().map((e) => ({
      fnHash: hex64(e.fnHash),
      block: e.blockId,
      tier: e.tier,
      kind: e.kind,
      codeLen: e.codeLen,
    })),
  };
}

function cmdRegister(args) {
  const { opts, flags } = parseArgs(args);
  if (!opts.src) throw new Error("register needs --src FILE");
  const reg = registerSource(readFileSync(opts.src, "utf8"), basename(opts.src));
  const safe = { name: reg.name, fnHash: hex64(reg.fnHash), blocks: reg.blocks };
  if (flags.has("json")) {
    process.stdout.write(JSON.stringify(safe, null, 2) + "\n");
    return;
  }
  process.stdout.write("function " + safe.name + " fnHash=" + safe.fnHash + "\n");
  for (const b of reg.blocks) process.stdout.write("  [" + b.id + "] " + b.kind + "\n");
}

function cmdInfo(args) {
  const { opts } = parseArgs(args);
  if (!opts.mbcd) throw new Error("info needs --mbcd FILE");
  process.stdout.write(JSON.stringify(infoOf(loadCache(opts.mbcd)), null, 2) + "\n");
}

/* CLI tiers are human tier numbers (2, 3, 4, 5); stored .mbcd tier values
 * are tier*2 (4, 6, 8, 10) so 1.5 fits. Convert once, here. */
function tierValue(v) {
  const t = Number(v ?? 3);
  const map = { "0": 0, "1": 2, "1.5": 3, "2": 4, "3": 6, "4": 8, "5": 10, "6": 12, "7": 14 };
  if (!(String(t) in map)) throw new Error("invalid tier " + v + " (use 0, 1, 1.5, 2, 3, 4, 5, 6, 7)");
  return map[String(t)];
}

function cmdSlice(args) {
  const { opts } = parseArgs(args);
  if (!opts.mbcd) throw new Error("slice needs --mbcd FILE");
  if (!opts.fn) throw new Error("slice needs --fn HEX");
  const reader = loadCache(opts.mbcd);
  const r = reader.slice({ fnHash: opts.fn, blockId: Number(opts.block ?? 0), tier: tierValue(opts.tier ?? 3) });
  process.stdout.write(
    JSON.stringify(
      {
        fnHash: hex64(r.entry.fnHash),
        block: r.entry.blockId,
        tier: r.entry.tier,
        kind: r.entry.kind,
        codeLen: r.code.length,
        meta: r.meta,
      },
      null,
      2,
    ) + "\n",
  );
  if (opts.out) writeFileSync(opts.out, r.code);
}

async function cmdBake(args) {
  const { opts, flags } = parseArgs(args);
  if (!opts.src || opts.tier === undefined) {
    throw new Error("bake needs --src FILE --tier T [--out FILE.mbcd] (with --block N or --blocks 1,2,3)");
  }
  if (!opts.out) {
    const arch = normalizeArch(opts.arch ??
      (opts.target?.startsWith("aarch64") ? "aarch64"
       : opts.target?.startsWith("riscv64") ? "riscv64"
       : opts.target?.startsWith("arm") ? "arm"
       : process.arch === "arm64" ? "aarch64"
       : process.arch === "riscv64" ? "riscv64" : "x86_64"));
    opts.out = cachePath(".", arch);
  }
  const blocks = opts.blocks
    ? String(opts.blocks).split(",").map(Number)
    : [Number(opts.block ?? 1)];
  const r = flags.has("shared")
    ? bakeShared({
        src: opts.src,
        blocks,
        tier: tierValue(opts.tier),
        arch: opts.arch,
        target: opts.target,
        cc: opts.cc,
        out: opts.out,
      })
    : opts.arch || opts.target
    ? crossBake({
        src: opts.src,
        blocks,
        tier: tierValue(opts.tier),
        arch: opts.arch ?? "aarch64",
        target: opts.target ?? "aarch64-linux-gnu",
        cc: opts.cc,
        objcopy: opts.objcopy,
        out: opts.out,
      })
    : await bakeBlocks({
        src: opts.src,
        blocks,
        tier: tierValue(opts.tier),
        jobs: Number(opts.jobs ?? blocks.length),
        out: opts.out,
      });
  process.stdout.write(JSON.stringify(r) + "\n");
}

function runMcp() {
  const write = (msg) => process.stdout.write(JSON.stringify(msg) + "\n");
  const handlers = {
    initialize: (p) => ({
      protocolVersion: p.protocolVersion || "2024-11-05",
      serverInfo: { name: "mochijitty", version: VERSION },
      capabilities: { tools: { listChanged: false }, logging: {} },
    }),
    ping: () => ({}),
    "mochijitty/register": (p) => {
      const src = p.src ?? readFileSync(p.path, "utf8");
      const reg = registerSource(src, p.name || "anon");
      return { name: reg.name, fnHash: hex64(reg.fnHash), blocks: reg.blocks };
    },
    "mochijitty/slice": (p) => {
      if (!p.mbcd) throw new Error("mochijitty/slice needs mbcd");
      const r = loadCache(p.mbcd).slice({ fnHash: p.fn, blockId: p.block ?? 0, tier: p.tier ?? 0 });
      return {
        fnHash: hex64(r.entry.fnHash),
        block: r.entry.blockId,
        tier: r.entry.tier,
        kind: r.entry.kind,
        codeLen: r.code.length,
        codeHex: bytesToHex(r.code),
        meta: r.meta,
      };
    },
    "mochijitty/info": (p) => {
      if (!p.mbcd) throw new Error("mochijitty/info needs mbcd");
      return infoOf(loadCache(p.mbcd));
    },
    "mochijitty/export": (p) => {
      if (!p.path) throw new Error("mochijitty/export needs path");
      const entries = p.entries || [];
      exportCache(entries, p.path, { arch: p.arch, buildId: p.buildId });
      return { path: p.path, count: entries.length };
    },
  };
  const rl = createInterface({ input: process.stdin });
  rl.on("line", (line) => {
    const text = line.trim();
    if (!text) return;
    let msg;
    try {
      msg = JSON.parse(text);
    } catch (e) {
      write({ jsonrpc: "2.0", id: null, error: { code: -32700, message: "parse error: " + e.message } });
      return;
    }
    const hasId = msg && Object.prototype.hasOwnProperty.call(msg, "id");
    const id = msg && msg.id;
    if (!msg || typeof msg !== "object" || typeof msg.method !== "string") {
      if (hasId) write({ jsonrpc: "2.0", id, error: { code: -32600, message: "invalid request" } });
      return;
    }
    const h = handlers[msg.method];
    if (!h) {
      if (hasId) write({ jsonrpc: "2.0", id, error: { code: -32601, message: "method not found: " + msg.method } });
      return;
    }
    try {
      const result = h(msg.params || {});
      if (hasId) write({ jsonrpc: "2.0", id, result });
    } catch (e) {
      if (hasId) write({ jsonrpc: "2.0", id, error: { code: -32000, message: String((e && e.message) || e) } });
    }
  });
}

function usage() {
  const text = [
    "mochijitty " + VERSION + " - JIT slice compiler and .mbcd dictionary",
    "",
    "usage: mochijitty <command> [options]",
    "",
    "  register --src FILE [--json]                          block table of a source",
    "  info --mbcd FILE                                      arch, count, entries",
    "  slice --mbcd FILE --fn HEX --block N --tier T [--out FILE]",
    "  bake --src FILE --tier T [--out MochiJitty-<arch>.mbcd] [--block N | --blocks 1,2,3] [--jobs J]",
    "       [--arch aarch64 --target TRIPLE --cc CLANG --objcopy OBJCOPY]  cross bake",
    "       [--shared]  bake a shared library (DLL/SO/DYLIB) into the dictionary",
    "  mcp                                                   JSON-RPC 2.0 over stdin/stdout",
    "  --help                                                this message",
  ].join("\n");
  process.stdout.write(text + "\n");
}

async function main(argv) {
  const cmd = argv[0];
  const rest = argv.slice(1);
  if (!cmd || cmd === "--help" || cmd === "-h" || cmd === "help") {
    usage();
    return;
  }
  switch (cmd) {
    case "register":
      return cmdRegister(rest);
    case "info":
      return cmdInfo(rest);
    case "slice":
      return cmdSlice(rest);
    case "bake":
      return cmdBake(rest);
    case "mcp":
      return runMcp();
    default:
      throw new Error("unknown command: " + cmd);
  }
}

main(process.argv.slice(2)).catch((e) => {
  process.stderr.write("mochijitty: " + String((e && e.message) || e) + "\n");
  process.exit(1);
});
