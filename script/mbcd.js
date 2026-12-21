const BANNER_SIZE = 128;
const HEADER_SIZE = 64;   // structured header size (located at BANNER_SIZE)
const ENTRY_SIZE = 48;
const VERSION = 2;
const INDEX_OFF = BANNER_SIZE + HEADER_SIZE;

// Field-schema fingerprint, matching the C side (MJ_DICT_SCHEMA_ID = 2u).
// A dictionary must be stamped with the schema its field meanings belong to;
// otherwise the C engine refuses it rather than misreading the tier numbers.
export const MBCD_SCHEMA_ID = 2n;

export const ARCH_NAMES = Object.freeze({
  1: "x86_64",
  2: "aarch64",
  3: "riscv64",
  4: "arm",
});

const FNV_OFFSET = 0xcbf29ce484222325n;
const FNV_PRIME = 0x100000001b3n;
const MASK64 = 0xffffffffffffffffn;

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let n = 0; n < 256; n++) {
    let c = n;
    for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    t[n] = c >>> 0;
  }
  return t;
})();

function utf8Encode(str) {
  const out = [];
  for (const ch of String(str)) {
    const c = ch.codePointAt(0);
    if (c < 0x80) out.push(c);
    else if (c < 0x800) out.push(0xc0 | (c >> 6), 0x80 | (c & 63));
    else if (c < 0x10000) out.push(0xe0 | (c >> 12), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
    else out.push(0xf0 | (c >> 18), 0x80 | ((c >> 12) & 63), 0x80 | ((c >> 6) & 63), 0x80 | (c & 63));
  }
  return Uint8Array.from(out);
}

function utf8Decode(bytes) {
  let s = "";
  let i = 0;
  const len = bytes.length;
  while (i < len) {
    const b = bytes[i++];
    let c;
    if (b < 0x80) {
      c = b;
    } else if (b < 0xe0) {
      if (i + 1 > len) break;
      c = ((b & 31) << 6) | (bytes[i++] & 63);
    } else if (b < 0xf0) {
      if (i + 2 > len) break;
      c = ((b & 15) << 12) | ((bytes[i++] & 63) << 6) | (bytes[i++] & 63);
    } else {
      if (i + 3 > len) break;
      c = ((b & 7) << 18) | ((bytes[i++] & 63) << 12) | ((bytes[i++] & 63) << 6) | (bytes[i++] & 63);
    }
    s += String.fromCodePoint(c);
  }
  return s;
}

export function toBytes(d) {
  if (d instanceof Uint8Array) return new Uint8Array(d.buffer, d.byteOffset, d.byteLength);
  if (typeof d === "string") return utf8Encode(d);
  if (d instanceof ArrayBuffer) return new Uint8Array(d);
  if (Array.isArray(d)) return Uint8Array.from(d);
  if (d === undefined || d === null) return new Uint8Array(0);
  throw new TypeError("mbcd: expected string, Uint8Array, Buffer or ArrayBuffer");
}

export function crc32(data) {
  const b = toBytes(data);
  let c = 0xffffffff;
  for (let i = 0; i < b.length; i++) c = CRC_TABLE[(c ^ b[i]) & 0xff] ^ (c >>> 8);
  return (c ^ 0xffffffff) >>> 0;
}

export function fnv1a64(data) {
  const b = toBytes(data);
  let h = FNV_OFFSET;
  for (let i = 0; i < b.length; i++) h = ((h ^ BigInt(b[i])) * FNV_PRIME) & MASK64;
  return h;
}

export function archName(n) {
  return ARCH_NAMES[n] ?? String(n);
}

function normHash(v) {
  if (typeof v === "bigint") return v & MASK64;
  if (typeof v === "number") return BigInt(v) & MASK64;
  if (typeof v === "string") {
    const s = v.trim().replace(/^0x/i, "");
    if (!s) throw new TypeError("mbcd: empty fn hash");
    return BigInt("0x" + s) & MASK64;
  }
  throw new TypeError("mbcd: invalid fn hash");
}

function align64(n) {
  return Math.ceil(n / 64) * 64;
}

function metaBytes(meta) {
  if (meta === undefined || meta === null) return new Uint8Array(0);
  const b = utf8Encode(typeof meta === "string" ? meta : JSON.stringify(meta));
  const out = new Uint8Array(b.length + 1); // trailing NUL for the C reader
  out.set(b);
  return out;
}

function relocBytes(reloc) {
  if (reloc === undefined || reloc === null) return new Uint8Array(0);
  if (reloc instanceof Uint8Array) return toBytes(reloc);
  if (Array.isArray(reloc)) {
    const out = new Uint8Array(reloc.length * 16);
    const dv = new DataView(out.buffer);
    reloc.forEach((r, i) => {
      const o = i * 16;
      dv.setUint32(o, r.off >>> 0, true);
      dv.setUint32(o + 4, r.type >>> 0, true);
      dv.setUint32(o + 8, r.sym >>> 0, true);
      dv.setUint32(o + 12, (r.addend ?? 0) >>> 0, true);
    });
    return out;
  }
  return toBytes(reloc);
}

export function parseHeader(buf) {
  const b = toBytes(buf);
  if (b.length < BANNER_SIZE) throw new Error('mbcd: file too small');
  const bannerMagic = new TextDecoder().decode(b.subarray(0, 5));
  if (bannerMagic !== 'MBCD1') {
    if (new TextDecoder().decode(b.subarray(0, 4)) === 'MBCD') throw new Error('mbcd: v1 format is too old to reinterpret; re-bake');
    throw new Error('mbcd: bad banner magic');
  }
  if (b.length < BANNER_SIZE + HEADER_SIZE) throw new Error('mbcd: file too small');
  const dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
  const hb = BANNER_SIZE;
  if (new TextDecoder().decode(b.subarray(hb, hb + 5)) !== 'MBCD1') throw new Error('mbcd: bad structured header magic');
  const version = dv.getUint16(hb + 5, true);
  if (version !== VERSION) throw new Error('mbcd: unsupported version ' + version);
  const headerSize = dv.getUint16(hb + 7, true);
  if (headerSize !== HEADER_SIZE) throw new Error('mbcd: bad header size ' + headerSize);
  const arch = dv.getUint32(hb + 9, true);
  const flags = dv.getUint32(hb + 13, true);
  const buildId = dv.getBigUint64(hb + 17, true);
  const indexOff = Number(dv.getBigUint64(hb + 25, true));
  const indexCount = dv.getUint32(hb + 33, true);
  const indexCap = dv.getUint32(hb + 37, true);
  const dataOff = Number(dv.getBigUint64(hb + 41, true));
  const dataEnd = Number(dv.getBigUint64(hb + 49, true));
  const headerCrc = dv.getUint32(hb + 57, true);
  if (crc32(b.subarray(hb, hb + 57)) !== headerCrc) throw new Error('mbcd: header crc mismatch');
  if (indexOff !== INDEX_OFF || indexCount > indexCap) throw new Error('mbcd: bad index');
  if (indexOff + indexCap * ENTRY_SIZE > b.length) throw new Error('mbcd: index out of bounds');
  if (dataOff < indexOff + indexCap * ENTRY_SIZE) throw new Error('mbcd: data area overlaps index');
  if ((dataOff & 63) !== 0) throw new Error('mbcd: data offset not 64-byte aligned');
  if (dataOff > dataEnd || dataEnd > b.length) throw new Error('mbcd: bad data area');
  return { version, headerSize, arch, flags, buildId, indexOff, indexCount, indexCap, dataOff, dataEnd, headerCrc };
}

export class MbcdReader {
  constructor(buf) {
    this.buf = toBytes(buf);
    this.header = parseHeader(this.buf);
    const dv = this.dv();
    this.entries = [];
    for (let i = 0; i < this.header.indexCount; i++) {
      const o = this.header.indexOff + i * ENTRY_SIZE;
      this.entries.push({
        fnHash: dv.getBigUint64(o, true),
        blockId: dv.getUint32(o + 8, true),
        tier: dv.getUint8(o + 12),
        kind: dv.getUint8(o + 13),
        flags: dv.getUint16(o + 14, true),
        cpuFeatures: dv.getUint32(o + 16, true),
        codeOff: dv.getUint32(o + 20, true),
        codeLen: dv.getUint32(o + 24, true),
        relocOff: dv.getUint32(o + 28, true),
        relocLen: dv.getUint32(o + 32, true),
        metaOff: dv.getUint32(o + 36, true),
        metaLen: dv.getUint32(o + 40, true),
        crc32: dv.getUint32(o + 44, true),
      });
    }
  }

  dv() {
    return new DataView(this.buf.buffer, this.buf.byteOffset, this.buf.byteLength);
  }

  get count() {
    return this.header.indexCount;
  }

  get arch() {
    return this.header.arch;
  }

  get buildId() {
    return this.header.buildId;
  }

  list() {
    return this.entries.map((e) => ({ ...e }));
  }

  find(fnHash, blockId = 0, tier = 0) {
    const h = normHash(fnHash);
    const b = Number(blockId) >>> 0;
    const t = Number(tier) & 0xff;
    let found = null;
    for (const e of this.entries) if (e.fnHash === h && e.blockId === b && e.tier === t) found = e;
    return found;
  }

  slice(key) {
    const e = this.find(key.fnHash ?? key.fn ?? key.hash, key.blockId ?? key.block ?? 0, key.tier ?? 0);
    if (!e) throw new Error("mbcd: entry not found");
    if (e.codeOff + e.codeLen > this.buf.length) throw new Error("mbcd: code out of bounds");
    const code = this.buf.slice(e.codeOff, e.codeOff + e.codeLen);
    if (e.codeLen && crc32(code) !== e.crc32) throw new Error("mbcd: code crc mismatch");
    let meta = null;
    if (e.metaLen) {
      if (e.metaOff + e.metaLen > this.buf.length) throw new Error("mbcd: meta out of bounds");
      meta = JSON.parse(utf8Decode(this.buf.subarray(e.metaOff, e.metaOff + e.metaLen)));
    }
    return { entry: { ...e }, code, meta };
  }

  verify() {
    const h = this.header;
    const check = (off, len, what) => {
      if (!len) return;
      if (off < h.dataOff || off + len > h.dataEnd || off + len > this.buf.length) {
        throw new Error("mbcd: " + what + " out of bounds");
      }
    };
    for (const e of this.entries) {
      check(e.codeOff, e.codeLen, "code");
      check(e.relocOff, e.relocLen, "reloc");
      check(e.metaOff, e.metaLen, "meta");
      if (e.codeLen && crc32(this.buf.subarray(e.codeOff, e.codeOff + e.codeLen)) !== e.crc32) {
        throw new Error("mbcd: code crc mismatch");
      }
      if (e.metaLen) JSON.parse(utf8Decode(this.buf.subarray(e.metaOff, e.metaOff + e.metaLen)));
    }
    return true;
  }
}

export class MbcdWriter {
  constructor(opts = {}) {
    this.arch = opts.arch ?? 1;
    this.buildId = opts.buildId ?? MBCD_SCHEMA_ID;
    this.flags = opts.flags ?? 0;
    this.cap = opts.cap ?? 16;
    this.entries = [];
  }

  put(e) {
    if (e.fnHash === undefined) throw new Error("mbcd: put needs fnHash");
    this.entries.push({ ...e });
    return this;
  }

  toBuffer() {
    let cap = Math.max(1, this.cap >>> 0);
    while (this.entries.length > cap) cap *= 2;
    const indexOff = INDEX_OFF;
    const dataOff = align64(indexOff + cap * ENTRY_SIZE);
    const prepared = this.entries.map((e) => ({
      ...e,
      codeBytes: toBytes(e.code ?? new Uint8Array(0)),
      relocBytes: relocBytes(e.reloc),
      metaBytes: metaBytes(e.meta),
    }));
    for (const p of prepared) p.metaLen = p.metaBytes.length ? p.metaBytes.length - 1 : 0;
    let cursor = dataOff;
    for (const p of prepared) {
      p.codeOff = p.codeBytes.length ? cursor : 0;
      cursor += p.codeBytes.length;
      p.relocOff = p.relocBytes.length ? cursor : 0;
      cursor += p.relocBytes.length;
      p.metaOff = p.metaBytes.length ? cursor : 0;
      cursor += p.metaBytes.length;
    }
    const dataEnd = cursor;
    const out = new Uint8Array(dataEnd);
    const dv = new DataView(out.buffer);
    // ASCII banner (128 bytes, NUL padded) — head/hexdump/file friendly.
    const banner =
      "MBCD1 - MochiBerry Cache Dictionary v2\n" +
      `arch=${archName(this.arch)} flags=0x${(this.flags ?? 0).toString(16)} build_id=0x${BigInt(this.buildId ?? 0).toString(16).padStart(16, "0")} entries=${prepared.length}\n`;
    out.set(utf8Encode(banner), 0);
    // Structured header at offset BANNER_SIZE.
    const hb = BANNER_SIZE;
    out[hb] = 0x4d;
    out[hb + 1] = 0x42;
    out[hb + 2] = 0x43;
    out[hb + 3] = 0x44;
    out[hb + 4] = 0x31; // "1"
    dv.setUint16(hb + 5, VERSION, true);
    dv.setUint16(hb + 7, HEADER_SIZE, true);
    dv.setUint32(hb + 9, this.arch >>> 0, true);
    dv.setUint32(hb + 13, (this.flags ?? 0) >>> 0, true);
    dv.setBigUint64(hb + 17, BigInt(this.buildId ?? 0), true);
    dv.setBigUint64(hb + 25, BigInt(indexOff), true);
    dv.setUint32(hb + 33, prepared.length, true);
    dv.setUint32(hb + 37, cap, true);
    dv.setBigUint64(hb + 41, BigInt(dataOff), true);
    dv.setBigUint64(hb + 49, BigInt(dataEnd), true);
    prepared.forEach((p, i) => {
      const o = indexOff + i * ENTRY_SIZE;
      dv.setBigUint64(o, normHash(p.fnHash), true);
      dv.setUint32(o + 8, Number(p.blockId ?? 0) >>> 0, true);
      dv.setUint8(o + 12, (p.tier ?? 0) & 0xff);
      dv.setUint8(o + 13, (p.kind ?? 0) & 0xff);
      dv.setUint16(o + 14, (p.flags ?? 0) & 0xffff, true);
      dv.setUint32(o + 16, (p.cpuFeatures ?? 0) >>> 0, true);
      dv.setUint32(o + 20, p.codeOff, true);
      dv.setUint32(o + 24, p.codeBytes.length, true);
      dv.setUint32(o + 28, p.relocOff, true);
      dv.setUint32(o + 32, p.relocBytes.length, true);
      dv.setUint32(o + 36, p.metaOff, true);
      dv.setUint32(o + 40, p.metaLen, true);
      dv.setUint32(o + 44, crc32(p.codeBytes), true);
      if (p.codeBytes.length) out.set(p.codeBytes, p.codeOff);
      if (p.relocBytes.length) out.set(p.relocBytes, p.relocOff);
      if (p.metaBytes.length) out.set(p.metaBytes, p.metaOff);
    });
    dv.setUint32(hb + 57, crc32(out.subarray(hb, hb + 57)), true);
    return out;
  }
}

export { HEADER_SIZE, BANNER_SIZE, INDEX_OFF, ENTRY_SIZE, VERSION };
