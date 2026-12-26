/**
 * Bit-level helpers for rewriting H.264 NAL units without touching slice data.
 *
 * NAL payloads are kept in their escaped (emulation-prevented) form everywhere
 * else in the pipeline; these helpers convert to RBSP for parsing and back.
 */

export class BitstreamError extends Error {}

/** Remove emulation_prevention_three_byte (00 00 03 -> 00 00). */
export function unescapeRbsp(nal: Uint8Array): Uint8Array {
  let epbCount = 0;
  for (let i = 2; i < nal.length; i++) {
    if (nal[i] === 3 && nal[i - 1] === 0 && nal[i - 2] === 0) {
      epbCount++;
      i += 2;
    }
  }
  if (epbCount === 0) {
    return nal;
  }

  const out = new Uint8Array(nal.length - epbCount);
  let zeros = 0;
  let o = 0;
  for (let i = 0; i < nal.length; i++) {
    const b = nal[i];
    if (zeros >= 2 && b === 3) {
      zeros = 0;
      continue;
    }
    out[o++] = b;
    zeros = b === 0 ? zeros + 1 : 0;
  }
  return out.subarray(0, o);
}

/** Insert emulation_prevention_three_byte where the RBSP would emulate a start code. */
export function escapeRbsp(rbsp: Uint8Array): Uint8Array {
  let needed = 0;
  let zeros = 0;
  for (let i = 0; i < rbsp.length; i++) {
    const b = rbsp[i];
    if (zeros >= 2 && b <= 3) {
      needed++;
      zeros = 0;
    }
    zeros = b === 0 ? zeros + 1 : 0;
  }
  const trailingZero = rbsp.length > 0 && rbsp[rbsp.length - 1] === 0;
  if (needed === 0 && !trailingZero) {
    return rbsp;
  }

  const out = new Uint8Array(rbsp.length + needed + (trailingZero ? 1 : 0));
  let o = 0;
  zeros = 0;
  for (let i = 0; i < rbsp.length; i++) {
    const b = rbsp[i];
    if (zeros >= 2 && b <= 3) {
      out[o++] = 3;
      zeros = 0;
    }
    out[o++] = b;
    zeros = b === 0 ? zeros + 1 : 0;
  }
  if (trailingZero) {
    // A NAL unit must not end with 0x00 (cabac_zero_word tails).
    out[o++] = 3;
  }
  return out.subarray(0, o);
}

export class BitReader {
  private readonly data: Uint8Array;
  private readonly totalBits: number;
  pos: number;

  constructor(data: Uint8Array, bitOffset = 0) {
    this.data = data;
    this.totalBits = data.length * 8;
    this.pos = bitOffset;
  }

  bitsLeft(): number {
    return this.totalBits - this.pos;
  }

  u1(): number {
    if (this.pos >= this.totalBits) {
      throw new BitstreamError("read past end of RBSP");
    }
    const bit = (this.data[this.pos >> 3] >> (7 - (this.pos & 7))) & 1;
    this.pos++;
    return bit;
  }

  u(n: number): number {
    if (n === 0) {
      return 0;
    }
    if (n > 32 || this.pos + n > this.totalBits) {
      throw new BitstreamError("read past end of RBSP");
    }
    let v = 0;
    for (let i = 0; i < n; i++) {
      v = v * 2 + this.u1();
    }
    return v;
  }

  /** Read `n` whole bytes, which need not be aligned. */
  bytes(n: number): Uint8Array {
    if (this.pos + n * 8 > this.totalBits) {
      throw new BitstreamError("read past end of RBSP");
    }
    const start = this.pos >> 3;
    const shift = this.pos & 7;
    this.pos += n * 8;
    if (shift === 0) {
      return this.data.subarray(start, start + n);
    }
    const out = new Uint8Array(n);
    for (let i = 0; i < n; i++) {
      out[i] = (this.data[start + i] << shift) | (this.data[start + i + 1] >> (8 - shift));
    }
    return out;
  }

  ue(): number {
    let zeros = 0;
    while (this.u1() === 0) {
      zeros++;
      if (zeros > 31) {
        throw new BitstreamError("invalid Exp-Golomb code");
      }
    }
    return 2 ** zeros - 1 + this.u(zeros);
  }

  se(): number {
    const k = this.ue();
    return k & 1 ? (k + 1) / 2 : 0 - k / 2;
  }
}

export class BitWriter {
  private buf: Uint8Array;
  private bitPos = 0;

  constructor(capacityBytes = 64) {
    this.buf = new Uint8Array(Math.max(16, capacityBytes));
  }

  get bitLength(): number {
    return this.bitPos;
  }

  private ensure(extraBits: number): void {
    const neededBytes = (this.bitPos + extraBits + 7) >> 3;
    if (neededBytes <= this.buf.length) {
      return;
    }
    let size = this.buf.length * 2;
    while (size < neededBytes) {
      size *= 2;
    }
    const next = new Uint8Array(size);
    next.set(this.buf);
    this.buf = next;
  }

  u1(bit: number): void {
    this.ensure(1);
    if (bit) {
      this.buf[this.bitPos >> 3] |= 0x80 >> (this.bitPos & 7);
    }
    this.bitPos++;
  }

  u(n: number, value: number): void {
    for (let i = n - 1; i >= 0; i--) {
      this.u1(Math.floor(value / 2 ** i) & 1);
    }
  }

  ue(value: number): void {
    const v = value + 1;
    const bits = Math.floor(Math.log2(v)) + 1;
    this.u(bits - 1, 0);
    this.u(bits, v);
  }

  se(value: number): void {
    this.ue(value > 0 ? 2 * value - 1 : -2 * value);
  }

  /** Copy bits [startBit, endBit) from `src`. */
  copyBits(src: Uint8Array, startBit: number, endBit: number): void {
    this.ensure(endBit - startBit);
    let pos = startBit;
    // Bit-by-bit until both sides are byte aligned, then bulk copy.
    while (pos < endBit && ((pos & 7) !== 0 || (this.bitPos & 7) !== 0)) {
      this.u1((src[pos >> 3] >> (7 - (pos & 7))) & 1);
      pos++;
    }
    const wholeBytes = (endBit - pos) >> 3;
    if (wholeBytes > 0) {
      this.buf.set(src.subarray(pos >> 3, (pos >> 3) + wholeBytes), this.bitPos >> 3);
      this.bitPos += wholeBytes * 8;
      pos += wholeBytes * 8;
    }
    while (pos < endBit) {
      this.u1((src[pos >> 3] >> (7 - (pos & 7))) & 1);
      pos++;
    }
  }

  /** Append whole bytes; the writer must be byte aligned. */
  bytes(src: Uint8Array): void {
    if ((this.bitPos & 7) !== 0) {
      throw new BitstreamError("BitWriter.bytes() requires byte alignment");
    }
    this.ensure(src.length * 8);
    this.buf.set(src, this.bitPos >> 3);
    this.bitPos += src.length * 8;
  }

  isByteAligned(): boolean {
    return (this.bitPos & 7) === 0;
  }

  /** rbsp_trailing_bits(): stop bit followed by zero alignment bits. */
  trailingBits(): void {
    this.u1(1);
    while (!this.isByteAligned()) {
      this.u1(0);
    }
  }

  finish(): Uint8Array {
    return this.buf.slice(0, (this.bitPos + 7) >> 3);
  }
}

/** Bit position of the rbsp_stop_one_bit (last set bit), or -1. */
export function findRbspStopBit(rbsp: Uint8Array): number {
  for (let i = rbsp.length - 1; i >= 0; i--) {
    const b = rbsp[i];
    if (b !== 0) {
      let bit = 7;
      while (((b >> (7 - bit)) & 1) === 0) {
        bit--;
      }
      return i * 8 + bit;
    }
  }
  return -1;
}

/**
 * Overwrite fixed-width fields of an escaped NAL unit in place.
 *
 * Positions are RBSP bit offsets. Returns false (leaving `nal` untouched) when
 * the change would interact with emulation prevention, so callers can fall
 * back to a full unescape/escape rewrite.
 */
export function patchEscapedFields(
  nal: Uint8Array,
  fields: { bitPos: number; bits: number; value: number }[],
): boolean {
  if (fields.length === 0) {
    return true;
  }
  let maxRbspByte = 0;
  for (const f of fields) {
    maxRbspByte = Math.max(maxRbspByte, (f.bitPos + f.bits - 1) >> 3);
  }

  // Map RBSP byte offsets to escaped offsets for the prefix that changes.
  // An emulation prevention byte whose two preceding zero bytes could include a
  // patched byte forces the slow path.
  const map: number[] = [];
  let zeros = 0;
  let r = 0;
  let lastIndex = -1;
  for (let i = 0; i < nal.length && r <= maxRbspByte + 2; i++) {
    const b = nal[i];
    if (zeros >= 2 && b === 3) {
      zeros = 0;
      if (r <= maxRbspByte + 2) {
        return false;
      }
      continue;
    }
    map[r++] = i;
    lastIndex = i;
    zeros = b === 0 ? zeros + 1 : 0;
  }
  if (r <= maxRbspByte || lastIndex < 0) {
    return false;
  }

  const prefix = new Uint8Array(maxRbspByte + 1);
  for (let k = 0; k <= maxRbspByte; k++) {
    prefix[k] = nal[map[k]];
  }
  for (const f of fields) {
    for (let i = 0; i < f.bits; i++) {
      const bit = Math.floor(f.value / 2 ** (f.bits - 1 - i)) & 1;
      const p = f.bitPos + i;
      const mask = 0x80 >> (p & 7);
      if (bit) {
        prefix[p >> 3] |= mask;
      } else {
        prefix[p >> 3] &= ~mask;
      }
    }
  }

  // Reject if the patched prefix plus the following two bytes would need escaping.
  const tailLen = Math.min(2, nal.length - (map[maxRbspByte] + 1));
  const check = new Uint8Array(prefix.length + tailLen);
  check.set(prefix);
  for (let k = 0; k < tailLen; k++) {
    check[prefix.length + k] = nal[map[maxRbspByte] + 1 + k];
  }
  zeros = 0;
  for (let k = 0; k < check.length; k++) {
    const b = check[k];
    if (zeros >= 2 && b <= 3) {
      return false;
    }
    zeros = b === 0 ? zeros + 1 : 0;
  }

  for (let k = 0; k <= maxRbspByte; k++) {
    nal[map[k]] = prefix[k];
  }
  return true;
}
