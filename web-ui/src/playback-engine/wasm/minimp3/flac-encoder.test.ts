import { readFileSync } from "node:fs";
import { beforeAll, describe, expect, it } from "vitest";

const BLOCK = 1152;

interface Encoder {
  memory: WebAssembly.Memory;
  _initialize(): void;
  malloc(bytes: number): number;
  flac_encoder_create(rate: number, channels: number): number;
  flac_encoder_max_frame_bytes(): number;
  flac_encoder_write(
    encoder: number,
    pcm: number,
    samples: number,
    output: number,
    capacity: number,
    sizes: number,
  ): number;
}

let module: WebAssembly.Module;
beforeAll(async () => {
  module = await WebAssembly.compile(readFileSync(new URL("./mp2_decoder.wasm", import.meta.url)));
});

/** Encode interleaved PCM in writes of the given sizes (samples per channel, repeated). */
async function encode(pcm: Int16Array, rate: number, channels: number, writes = [BLOCK]) {
  const instance = await WebAssembly.instantiate(module, { env: { emscripten_notify_memory_growth() {} } });
  const x = instance.exports as unknown as Encoder;
  x._initialize();
  const encoder = x.flac_encoder_create(rate, channels);
  const maxWrite = Math.max(...writes);
  const maxFrames = Math.ceil(maxWrite / BLOCK) + 1;
  const capacity = maxFrames * x.flac_encoder_max_frame_bytes();
  const input = x.malloc(maxWrite * channels * 2);
  const output = x.malloc(capacity);
  const sizes = x.malloc(maxFrames * 4);
  const frames: Uint8Array[] = [];
  const total = pcm.length / channels;
  for (let done = 0, i = 0; done < total; i++) {
    const count = Math.min(writes[i % writes.length], total - done);
    new Int16Array(x.memory.buffer, input).set(pcm.subarray(done * channels, (done + count) * channels));
    const written = x.flac_encoder_write(encoder, input, count, output, capacity, sizes);
    let offset = output;
    for (const size of new Int32Array(x.memory.buffer, sizes, written)) {
      frames.push(new Uint8Array(x.memory.buffer, offset, size).slice());
      offset += size;
    }
    done += count;
  }
  return { frames, x, encoder, output, sizes, capacity };
}

function crc(bytes: Uint8Array, width: 8 | 16, polynomial: number): number {
  const top = 1 << (width - 1);
  let value = 0;
  for (const byte of bytes) {
    value ^= byte << (width - 8);
    for (let bit = 0; bit < 8; bit++) {
      value = value & top ? (value << 1) ^ polynomial : value << 1;
    }
    value &= 2 ** width - 1;
  }
  return value;
}

/** Decoder for the FLAC subset the encoder may produce, written against RFC 9639. */
function decodeFrame(frame: Uint8Array) {
  let position = 0;
  const bit = () => {
    const value = (frame[position >> 3] >> (7 - (position & 7))) & 1;
    position++;
    return value;
  };
  const unsigned = (count: number) => {
    let value = 0;
    for (let i = 0; i < count; i++) value = value * 2 + bit();
    return value;
  };
  const signed = (count: number) => {
    const value = unsigned(count);
    return value >= 2 ** (count - 1) ? value - 2 ** count : value;
  };

  expect(unsigned(16)).toBe(0xfff8);
  expect(unsigned(4)).toBe(3);
  const rate = { 5: 16000, 6: 22050, 7: 24000, 8: 32000, 9: 44100, 10: 48000 }[unsigned(4)];
  const assignment = unsigned(4);
  expect(unsigned(4)).toBe(0b1000);
  let frameNumber = unsigned(8);
  if (frameNumber >= 0x80) {
    const bytes = Math.clz32(~(frameNumber << 24));
    frameNumber &= 0x7f >> bytes;
    for (let i = 1; i < bytes; i++) {
      expect(unsigned(2)).toBe(0b10);
      frameNumber = frameNumber * 64 + unsigned(6);
    }
  }
  const headerBytes = position / 8;
  expect(unsigned(8)).toBe(crc(frame.subarray(0, headerBytes), 8, 0x07));

  const subframe = (sampleBits: number): number[] => {
    expect(bit()).toBe(0);
    const type = unsigned(6);
    expect(bit()).toBe(0);
    if (type === 0) return new Array(BLOCK).fill(signed(sampleBits));
    if (type === 1) return Array.from({ length: BLOCK }, () => signed(sampleBits));
    const order = type - 8;
    expect(order).toBeGreaterThanOrEqual(0);
    expect(order).toBeLessThanOrEqual(4);
    const samples = Array.from({ length: order }, () => signed(sampleBits));
    expect(unsigned(2)).toBe(0);
    const partitions = 2 ** unsigned(4);
    const coefficients = [[], [1], [2, -1], [3, -3, 1], [4, -6, 4, -1]][order];
    for (let partition = 0; partition < partitions; partition++) {
      const parameter = unsigned(4);
      expect(parameter).toBeLessThan(15);
      while (samples.length < ((partition + 1) * BLOCK) / partitions) {
        let quotient = 0;
        while (!bit()) quotient++;
        const folded = quotient * 2 ** parameter + unsigned(parameter);
        const error = folded % 2 ? -(folded + 1) / 2 : folded / 2;
        const history = samples.length;
        samples.push(coefficients.reduce((sum, c, i) => sum + c * samples[history - 1 - i], error));
      }
    }
    return samples;
  };

  let channels: number[][];
  if (assignment === 0) {
    channels = [subframe(16)];
  } else if (assignment === 1) {
    channels = [subframe(16), subframe(16)];
  } else if (assignment === 8) {
    const [left, side] = [subframe(16), subframe(17)];
    channels = [left, left.map((l, i) => l - side[i])];
  } else if (assignment === 9) {
    const [side, right] = [subframe(17), subframe(16)];
    channels = [right.map((r, i) => r + side[i]), right];
  } else {
    expect(assignment).toBe(10);
    const [mid, side] = [subframe(16), subframe(17)];
    const doubled = mid.map((m, i) => m * 2 + (side[i] & 1));
    channels = [doubled.map((d, i) => (d + side[i]) / 2), doubled.map((d, i) => (d - side[i]) / 2)];
  }
  while (position % 8) expect(bit()).toBe(0);
  expect(unsigned(16)).toBe(crc(frame.subarray(0, frame.length - 2), 16, 0x8005));
  expect(position).toBe(frame.length * 8);
  return { frameNumber, rate, assignment, channels };
}

function decode(frames: Uint8Array[]) {
  const decoded = frames.map(decodeFrame);
  decoded.forEach((frame, i) => {
    expect(frame.frameNumber).toBe(i);
  });
  const channelCount = decoded[0].channels.length;
  const pcm = new Int16Array(frames.length * BLOCK * channelCount);
  decoded.forEach((frame, f) => {
    frame.channels.forEach((channel, c) => {
      channel.forEach((sample, i) => {
        expect(Math.abs(sample + 0.5)).toBeLessThan(32769);
        pcm[(f * BLOCK + i) * channelCount + c] = sample;
      });
    });
  });
  return { pcm, assignments: new Set(decoded.map((frame) => frame.assignment)), rate: decoded[0].rate };
}

let seed = 1;
function random(): number {
  seed = (seed * 48271) % 2147483647;
  return seed / 2147483647 - 0.5;
}

/** Interleaved PCM from a per-sample function returning one value per channel. */
function signal(samples: number, generate: (i: number) => number[]): Int16Array {
  return Int16Array.from(Array.from({ length: samples }, (_, i) => generate(i)).flat(), (value) =>
    Math.max(-32768, Math.min(32767, Math.round(value))),
  );
}
const tone = (i: number, period: number, amplitude: number) => amplitude * Math.sin((2 * Math.PI * i) / period);

describe("FLAC encoder", () => {
  it.each<[string, (i: number) => number[]]>([
    ["mono tone", (i) => [tone(i, 100, 12000)]],
    ["mono noise at full scale", () => [random() * 65535]],
    ["mono extremes", (i) => [i % 2 ? 32767 : -32768]],
    ["independent channels", (i) => [tone(i, 100, 9000) + random() * 40, tone(i, 37, 9000) + random() * 40]],
    ["identical channels", (i) => new Array(2).fill(tone(i, 80, 20000))],
    ["opposite extremes", (i) => (i % 3 ? [32767, -32768] : [-32768, 32767])],
    ["opposite noise", () => [random() * 65535, random() * 65535]],
    ["silence", () => [0, 0]],
    ["constant offset", () => [-32768, 32767]],
    ["impulse", (i) => [i === 700 ? 32767 : 0, i === 1500 ? -32768 : 0]],
    ["loud start in a quiet block", (i) => [i % BLOCK < 100 ? random() * 60000 : random() * 4, 0]],
    ["quiet left channel", (i) => [random() * 4, tone(i, 50, 25000) + random() * 500]],
  ])("round-trips %s", async (_name, generate) => {
    const pcm = signal(BLOCK * 3, generate);
    const { frames, x } = await encode(pcm, 48000, generate(0).length);
    expect(frames).toHaveLength(3);
    expect(Math.max(...frames.map((frame) => frame.length))).toBeLessThanOrEqual(x.flac_encoder_max_frame_bytes());
    expect(decode(frames).pcm).toEqual(pcm);
  });

  it("uses stereo decorrelation and compresses", async () => {
    const correlated = signal(BLOCK * 8, (i) => {
      const common = tone(i, 90, 9000) + random() * 300;
      return [common + random() * 8, common + random() * 8];
    });
    const { frames } = await encode(correlated, 48000, 2);
    const { assignments } = decode(frames);
    expect(assignments).not.toContain(1);
    const bytes = frames.reduce((sum, frame) => sum + frame.length, 0);
    expect(bytes).toBeLessThan(correlated.byteLength * 0.45);
  });

  it.each([16000, 22050, 24000, 32000, 44100, 48000])("signals %i Hz", async (rate) => {
    const { frames } = await encode(new Int16Array(BLOCK), rate, 1);
    expect(decode(frames).rate).toBe(rate);
  });

  it("does not depend on how the input is divided", async () => {
    const pcm = signal(BLOCK * 6, (i) => [tone(i, 70, 8000) + random() * 100, tone(i, 71, 8000)]);
    const { frames } = await encode(pcm, 44100, 2);
    const { frames: divided } = await encode(pcm, 44100, 2, [1, 1151, 97, 3000, 333]);
    expect(divided).toEqual(frames);
  });

  it("keeps an incomplete block, writes silence, and numbers long streams", async () => {
    const { frames, x, encoder, output, capacity, sizes } = await encode(new Int16Array(100).fill(5), 48000, 1);
    expect(frames).toHaveLength(0);
    const last = () => new Uint8Array(x.memory.buffer, output, new Int32Array(x.memory.buffer, sizes, 1)[0]).slice();
    expect(x.flac_encoder_write(encoder, 0, BLOCK - 100, output, capacity, sizes)).toBe(1);
    expect(decodeFrame(last()).channels[0]).toEqual(Array.from({ length: BLOCK }, (_, i) => (i < 100 ? 5 : 0)));
    for (let number = 1; number <= 70000; number++) {
      x.flac_encoder_write(encoder, 0, BLOCK, output, capacity, sizes);
      if ([127, 128, 2047, 2048, 65535, 65536, 70000].includes(number)) {
        expect(decodeFrame(last()).frameNumber).toBe(number);
      }
    }
  });

  it("refuses output that could overflow without consuming input", async () => {
    const { x, encoder, output, capacity, sizes } = await encode(new Int16Array(0), 48000, 2);
    expect(x.flac_encoder_write(encoder, 0, 50 * BLOCK, output, capacity, sizes)).toBe(-1);
    expect(x.flac_encoder_write(encoder, 0, BLOCK, output, capacity, sizes)).toBe(1);
    expect(x.flac_encoder_create(48000, 3)).toBe(0);
  });
});
