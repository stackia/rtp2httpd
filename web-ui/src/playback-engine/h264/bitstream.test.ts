import { describe, expect, it } from "vitest";
import { BitReader, BitWriter, escapeRbsp, findRbspStopBit, patchEscapedFields, unescapeRbsp } from "./bitstream";

function random(seed: number): () => number {
  let x = seed >>> 0;
  return () => {
    x = (x * 1664525 + 1013904223) >>> 0;
    return x;
  };
}

function zeroHeavyBytes(rand: () => number, length: number): Uint8Array {
  const out = new Uint8Array(length);
  for (let i = 0; i < length; i++) {
    const r = rand();
    out[i] = r % 3 === 0 ? 0 : r % 7 === 0 ? (r >>> 8) % 4 : (r >>> 8) & 0xff;
  }
  return out;
}

function hasStartCodeEmulation(nal: Uint8Array): boolean {
  for (let i = 2; i < nal.length; i++) {
    if (nal[i - 2] === 0 && nal[i - 1] === 0 && nal[i] <= 2) {
      return true;
    }
  }
  return nal.length > 0 && nal[nal.length - 1] === 0;
}

describe("emulation prevention", () => {
  it("round-trips arbitrary RBSP and never emits start code prefixes", () => {
    const rand = random(7);
    for (let n = 0; n < 500; n++) {
      const rbsp = zeroHeavyBytes(rand, 2 + (rand() % 64));
      rbsp[0] = 0x65;
      rbsp[rbsp.length - 1] |= 0x80; // the byte holding rbsp_stop_one_bit
      const nal = escapeRbsp(rbsp);
      expect(hasStartCodeEmulation(nal)).toBe(false);
      expect([...unescapeRbsp(nal)]).toEqual([...rbsp]);
    }
  });

  it("protects trailing cabac_zero_words", () => {
    const rbsp = new Uint8Array([0x65, 0x88, 0x80, 0x00, 0x00]);
    const nal = escapeRbsp(rbsp);
    expect([...nal]).toEqual([0x65, 0x88, 0x80, 0x00, 0x00, 0x03]);
    expect([...unescapeRbsp(nal)]).toEqual([...rbsp]);
  });

  it("returns the input unchanged when no escaping is needed", () => {
    const data = new Uint8Array([0x65, 0x88, 0x84, 0x00, 0x10]);
    expect(escapeRbsp(data)).toBe(data);
    expect(unescapeRbsp(data)).toBe(data);
  });
});

describe("BitReader / BitWriter", () => {
  it("writes and reads fixed-width and Exp-Golomb values", () => {
    const w = new BitWriter();
    const values = [0, 1, 2, 3, 7, 8, 254, 255, 256, 65535, 1 << 20];
    for (const v of values) {
      w.ue(v);
      w.se(v % 2 ? -v : v);
      w.u(13, v & 0x1fff);
    }
    w.trailingBits();
    const r = new BitReader(w.finish());
    for (const v of values) {
      expect(r.ue()).toBe(v);
      expect(r.se()).toBe(v % 2 ? -v : v);
      expect(r.u(13)).toBe(v & 0x1fff);
    }
  });

  it("copies unaligned bit ranges", () => {
    const rand = random(3);
    const src = zeroHeavyBytes(rand, 40);
    for (let start = 0; start < 40; start += 3) {
      for (const end of [start, start + 1, start + 9, start + 80, 320]) {
        if (end < start || end > 320) continue;
        const w = new BitWriter();
        w.u(3, 5);
        w.copyBits(src, start, end);
        expect(w.bitLength).toBe(3 + end - start);
        const r = new BitReader(w.finish(), 3);
        const ref = new BitReader(src, start);
        for (let i = start; i < end; i++) {
          expect(r.u1()).toBe(ref.u1());
        }
      }
    }
  });

  it("reads bytes at any bit position", () => {
    const src = zeroHeavyBytes(random(5), 12);
    for (let shift = 0; shift < 8; shift++) {
      const w = new BitWriter();
      w.u(8, 0xff);
      w.copyBits(new Uint8Array(1), 0, shift);
      w.copyBits(src, 0, 96);
      w.trailingBits();
      const r = new BitReader(w.finish(), 8 + shift);
      expect([...r.bytes(12)]).toEqual([...src]);
      expect(r.pos).toBe(104 + shift);
    }
  });

  it("finds the stop bit", () => {
    expect(findRbspStopBit(new Uint8Array([0x65, 0x80]))).toBe(8);
    expect(findRbspStopBit(new Uint8Array([0x65, 0x81, 0x00, 0x00]))).toBe(15);
    expect(findRbspStopBit(new Uint8Array([0, 0]))).toBe(-1);
  });
});

describe("patchEscapedFields", () => {
  it("matches a full unescape/patch/escape rewrite or declines", () => {
    const rand = random(11);
    let patched = 0;
    for (let n = 0; n < 2000; n++) {
      const rbsp = zeroHeavyBytes(rand, 8 + (rand() % 24));
      rbsp[0] = 0x41;
      rbsp[rbsp.length - 1] = 0x80;
      const nal = escapeRbsp(rbsp);
      const bits = 1 + (rand() % 16);
      const bitPos = 8 + (rand() % ((rbsp.length - 3) * 8 - bits));
      const value = rand() % 2 ** bits;

      const expectedRbsp = rbsp.slice();
      for (let i = 0; i < bits; i++) {
        const p = bitPos + i;
        const bit = Math.floor(value / 2 ** (bits - 1 - i)) & 1;
        if (bit) {
          expectedRbsp[p >> 3] |= 0x80 >> (p & 7);
        } else {
          expectedRbsp[p >> 3] &= ~(0x80 >> (p & 7));
        }
      }

      const copy = nal.slice();
      if (patchEscapedFields(copy, [{ bitPos, bits, value }])) {
        patched++;
        expect(hasStartCodeEmulation(copy)).toBe(false);
        expect([...unescapeRbsp(copy)]).toEqual([...expectedRbsp]);
      } else {
        expect([...copy]).toEqual([...nal]);
      }
    }
    expect(patched).toBeGreaterThan(1000);
  });
});
