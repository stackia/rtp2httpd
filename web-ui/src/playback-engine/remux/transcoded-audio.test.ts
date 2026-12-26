import { describe, expect, it, vi } from "vitest";
import type { AudioTranscoder, DecodedPayload } from "../transcode/mp2-transcoder";
import MP4Remuxer from "./mp4-remuxer";

// Browser detection reads the worker global scope at import time.
vi.hoisted(() => vi.stubGlobal("self", globalThis));

const BLOCK = 1152;
const VIDEO_FRAME_MS = 40;
/** Source clock at the start of each test stream. */
const EPOCH = 1_000_000;

/**
 * Stands in for the WASM transcoder. "PCM" samples are source timestamps (ms),
 * so that every output sample reveals which source time it carries. NaN marks
 * silence.
 */
class TimestampTranscoder implements AudioTranscoder {
  private decoded: number[] = [];
  private block: number[] = [];
  decoderResets = 0;

  decode(payload: Uint8Array): DecodedPayload | null {
    const [startMs, samples, sampleRate, channels, samplesBeforeInput] = new Float64Array(payload.slice().buffer);
    if (samples === 0) return null;
    this.decoded = Array.from({ length: samples }, (_, i) => startMs + (i * 1000) / sampleRate);
    return { samples, sampleRate, channels, samplesBeforeInput };
  }
  resetDecoder() {
    this.decoderResets++;
  }
  startEncoder() {
    this.block = [];
  }
  encodeDecoded(skip: number) {
    return this.encode(this.decoded.slice(skip));
  }
  encodeSilence(samples: number) {
    return this.encode(new Array(samples).fill(Number.NaN));
  }
  private encode(samples: number[]) {
    const frames: Uint8Array[] = [];
    for (const sample of samples) {
      this.block.push(sample);
      if (this.block.length === BLOCK) {
        frames.push(new Uint8Array(new Float64Array(this.block).buffer));
        this.block = [];
      }
    }
    return frames;
  }
}

function boxes(data: Uint8Array): Record<string, Uint8Array> {
  const result: Record<string, Uint8Array> = {};
  const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  for (let offset = 0; offset < data.byteLength; offset += view.getUint32(offset)) {
    const type = String.fromCharCode(...data.subarray(offset + 4, offset + 8));
    result[type] = data.subarray(offset + 8, offset + view.getUint32(offset));
  }
  return result;
}
const u32 = (data: Uint8Array, offset: number) => new DataView(data.buffer, data.byteOffset).getUint32(offset);

function parseInit(data: ArrayBufferLike) {
  const { mdia } = boxes(boxes(boxes(new Uint8Array(data)).moov).trak);
  const { mdhd, minf } = boxes(mdia);
  const { stsd } = boxes(boxes(minf).stbl);
  return { timescale: u32(mdhd, 12), entries: boxes(stsd.subarray(8)) };
}

function parseFragment(data: ArrayBufferLike) {
  const bytes = new Uint8Array(data);
  const { moof, mdat } = boxes(bytes);
  const { tfdt, trun } = boxes(boxes(moof).traf);
  const start = tfdt[0] === 1 ? u32(tfdt, 4) * 2 ** 32 + u32(tfdt, 8) : u32(tfdt, 4);
  const samples = Array.from({ length: u32(trun, 4) }, (_, i) => ({
    duration: u32(trun, 12 + 16 * i),
    size: u32(trun, 16 + 16 * i),
    cts: u32(trun, 24 + 16 * i) | 0,
  }));
  expect(u32(trun, 8)).toBe(mdat.byteOffset);
  expect(samples.reduce((sum, sample) => sum + sample.size, 0)).toBe(mdat.byteLength);
  return { start, samples, mdat };
}

interface Options {
  sampleRate?: number;
  channels?: number;
  hasVideo?: boolean;
  offsetMs?: number;
  transcoderReady?: boolean;
  maxAudioLagMs?: number;
}
/** Setting for HLS, whose segments may interleave audio loosely. */
const HLS_LAG_MS = 10_000;

class Harness {
  readonly remuxer: MP4Remuxer;
  readonly transcoder = new TimestampTranscoder();
  readonly inits: { track: string; codec: string; data: ArrayBufferLike }[] = [];
  /** Source timestamp of every output audio sample, by output position. */
  readonly audio: number[] = [];
  /** First output position covered by `audio`. */
  audioStart = -1;
  /** Output presentation time by source presentation time. */
  readonly video = new Map<number, number>();
  readonly sampleRate: number;
  readonly channels: number;
  private timescale = 0;

  constructor({
    sampleRate = 48000,
    channels = 2,
    hasVideo = true,
    offsetMs = 0,
    transcoderReady = true,
    maxAudioLagMs,
  }: Options = {}) {
    this.remuxer = new MP4Remuxer({ maxAudioLagMs });
    this.sampleRate = sampleRate;
    this.channels = channels;
    const { remuxer } = this;
    remuxer.setDtsBaseOffset(offsetMs);
    remuxer.onInitSegment = (track, segment) => {
      this.inits.push({ track, codec: segment.codec, data: segment.data });
      if (track === "audio") this.timescale = parseInit(segment.data).timescale;
    };
    remuxer.onMediaSegment = (track, segment) => {
      const { start, samples, mdat } = parseFragment(segment.data);
      if (track === "video") {
        let dts = start;
        samples.forEach((sample, i) => {
          this.video.set(new DataView(mdat.buffer, mdat.byteOffset).getFloat64(i * 12 + 4), dts + sample.cts);
          dts += sample.duration;
        });
        return;
      }
      expect(this.timescale).toBe(this.sampleRate);
      if (this.audioStart < 0) this.audioStart = start;
      // Consecutive fragments leave no gap and never overlap.
      expect(start).toBe(this.audioStart + this.audio.length);
      for (const sample of samples) expect(sample.duration).toBe(BLOCK);
      for (const value of new Float64Array(mdat.slice().buffer)) this.audio.push(value);
    };
    if (transcoderReady) remuxer.setAudioTranscoder(this.transcoder);
    if (hasVideo)
      this.metadata("video", { codec: "hvc1.1", hvcc: new Uint8Array(), refSampleDuration: VIDEO_FRAME_MS });
    this.metadata("audio", { codec: "mp2", audioSampleRate: sampleRate, channelCount: channels });
  }

  metadata(type: string, metadata: Record<string, unknown>) {
    const producer = {} as { onTrackMetadata: (...args: unknown[]) => void; onDataAvailable: () => void };
    this.remuxer.bindDataSource(producer);
    producer.onTrackMetadata(type, { type, id: type === "video" ? 1 : 2, timescale: 1000, duration: 0, ...metadata });
  }

  pushVideo(fromMs: number, toMs: number, cts = 80) {
    for (let dts = fromMs; dts < toMs; dts += VIDEO_FRAME_MS) {
      const data = new Uint8Array(8);
      new DataView(data.buffer).setFloat64(0, dts + cts);
      const sample = {
        units: [{ data, lengthPrefixed: false }],
        dts,
        pts: dts + cts,
        cts,
        length: 12,
        isKeyframe: true,
      };
      this.remuxer.remux(null, { type: "video", id: 1, sequenceNumber: 0, samples: [sample], length: 12 }, true);
    }
  }

  /** Push payloads of whole frames covering the source interval. */
  pushAudio(fromMs: number, toMs: number, { frames = 3, sourceOffsetMs = 0, jitter = (_i: number): number => 0 } = {}) {
    const count = frames * BLOCK;
    const payloads = Math.round(((toMs - fromMs) * this.sampleRate) / 1000 / count);
    for (let i = 0; i < payloads; i++) {
      const startMs = fromMs + (i * count * 1000) / this.sampleRate;
      this.pushPayload(startMs, count, startMs + sourceOffsetMs + jitter(i));
    }
  }

  pushPayload(startMs: number, samples: number, ptsMs: number | undefined, samplesBeforeInput = 0, format?: number[]) {
    const [rate, channels] = format ?? [this.sampleRate, this.channels];
    const fields = new Float64Array([startMs, samples, rate, channels, samplesBeforeInput]);
    this.remuxer.pushMp2Payload(new Uint8Array(fields.buffer), ptsMs);
  }

  /** Interleave video and audio of one source interval in 240 ms steps, as a multiplexer does. */
  pushBoth(fromMs: number, toMs: number, sourceOffsetMs = 0) {
    for (let start = fromMs; start < toMs; start += 240) {
      this.pushVideo(start, start + 240);
      this.pushAudio(start + 80, start + 320, { frames: 1, sourceOffsetMs });
    }
  }

  /** End the current TS input; the next one is spliced to it. */
  nextInput() {
    this.remuxer.flushStashedSamples();
    this.remuxer.resetTranscodedAudioInput();
    this.remuxer.setTsSegmentContinuityNormalization(true);
  }

  audioAt(outputMs: number): number {
    return this.audio[Math.round((outputMs * this.sampleRate) / 1000) - this.audioStart];
  }

  /** Audio minus video position (ms) at the video frame with the given source timestamp. */
  syncError(sourceMs: number): number {
    const outputMs = this.video.get(sourceMs);
    if (outputMs === undefined) throw new Error(`No video frame at ${sourceMs}`);
    return this.audioAt(outputMs) - sourceMs;
  }

  silentMs(): number {
    return (this.audio.filter(Number.isNaN).length * 1000) / this.sampleRate;
  }
}

describe("FLAC in fMP4", () => {
  it.each([
    [48000, 2],
    [44100, 1],
  ])("describes %i Hz audio with %i channel(s)", (sampleRate, channels) => {
    const { inits } = new Harness({ sampleRate, channels });
    expect(inits.map((init) => init.track)).toEqual(["video", "audio"]);
    expect(inits[1].codec).toBe("flac");
    const { timescale, entries } = parseInit(inits[1].data);
    expect(timescale).toBe(sampleRate);
    const { fLaC } = entries;
    expect([u32(fLaC, 4), fLaC[17], fLaC[19], u32(fLaC, 24)]).toEqual([1, channels, 16, sampleRate * 65536]);
    const { dfLa } = boxes(fLaC.subarray(28));
    expect(Array.from(dfLa.subarray(0, 8))).toEqual([0, 0, 0, 0, 0x80, 0, 0, 34]);
    const info = dfLa.subarray(8);
    expect([(info[0] << 8) | info[1], (info[2] << 8) | info[3]]).toEqual([BLOCK, BLOCK]);
    expect(u32(info, 10) >>> 12).toBe(sampleRate);
    expect(((u32(info, 10) >>> 9) & 7) + 1).toBe(channels);
    expect(((u32(info, 10) >>> 4) & 31) + 1).toBe(16);
    expect(info).toHaveLength(34);
  });

  it("writes 64-bit decode times once they exceed 32 bits", () => {
    const offsetMs = 30 * 3600 * 1000;
    const stream = new Harness({ offsetMs });
    stream.pushBoth(EPOCH, EPOCH + 960);
    expect(stream.audioStart).toBe(offsetMs * 48);
    expect(stream.syncError(EPOCH + 480)).toBeCloseTo(0, 1);
  });
});

describe("transcoded audio timeline", () => {
  it("maps audio like video and starts both together", () => {
    const stream = new Harness({ offsetMs: 5000 });
    stream.pushBoth(EPOCH, EPOCH + 2400);
    expect(stream.audioStart).toBe(5000 * 48);
    expect(stream.video.get(EPOCH + 80)).toBe(5000);
    expect(stream.silentMs()).toBe(0);
    for (const at of [80, 480, 2000]) expect(stream.syncError(EPOCH + at)).toBeCloseTo(0, 1);
  });

  it("trims audio from before the first frame and fills a late start with silence", () => {
    const early = new Harness();
    early.pushAudio(EPOCH - 100, EPOCH + 200, { frames: 1 });
    early.pushVideo(EPOCH, EPOCH + 400);
    early.pushAudio(EPOCH - 100 + 312, EPOCH + 900);
    expect(early.audio[0]).toBeCloseTo(EPOCH + 80, 1);
    expect(early.syncError(EPOCH + 320)).toBeCloseTo(0, 1);

    const late = new Harness();
    late.pushVideo(EPOCH, EPOCH + 1200);
    late.pushAudio(EPOCH + 380, EPOCH + 1400);
    expect(late.audioStart).toBe(0);
    expect(late.silentMs()).toBeCloseTo(300, 1);
    expect(late.syncError(EPOCH + 480)).toBeCloseTo(0, 1);
  });

  it("waits for the transcoder without losing audio", () => {
    const stream = new Harness({ transcoderReady: false });
    stream.pushBoth(EPOCH, EPOCH + 4800);
    expect(stream.audio).toHaveLength(0);
    stream.remuxer.setAudioTranscoder(stream.transcoder);
    expect(stream.silentMs()).toBe(0);
    expect(stream.syncError(EPOCH + 80)).toBeCloseTo(0, 1);
    expect(stream.syncError(EPOCH + 4400)).toBeCloseTo(0, 1);
  });

  it("ignores timestamp jitter and payloads without a timestamp", () => {
    const stream = new Harness();
    stream.pushVideo(EPOCH, EPOCH + 2000);
    stream.pushAudio(EPOCH + 80, EPOCH + 1016, { jitter: (i) => [0, 24, -24, 11][i % 4] });
    stream.pushPayload(EPOCH + 1016, BLOCK, undefined);
    stream.pushAudio(EPOCH + 1040, EPOCH + 2000);
    expect(stream.silentMs()).toBe(0);
    for (let i = 1; i < stream.audio.length; i++) {
      expect(stream.audio[i] - stream.audio[i - 1]).toBeCloseTo(1 / 48, 4);
    }
  });

  it("accounts for a frame that began in the previous payload", () => {
    const stream = new Harness();
    stream.pushVideo(EPOCH, EPOCH + 1000);
    // The timestamp belongs to the second frame of the payload.
    stream.pushPayload(EPOCH + 80, BLOCK * 3, EPOCH + 104, BLOCK);
    expect(stream.audio[0]).toBeCloseTo(EPOCH + 80, 3);
  });

  it("does not drift at 44.1 kHz", () => {
    const stream = new Harness({ sampleRate: 44100 });
    const end = 10 * 60 * 1000;
    let position = 0;
    let videoEnd = 0;
    while (position < end * 44.1) {
      // Payloads carry 90 kHz timestamps.
      const pts = Math.round((position / 44100) * 90000) / 90;
      for (; videoEnd < pts + 500; videoEnd += VIDEO_FRAME_MS) {
        stream.pushVideo(EPOCH + videoEnd, EPOCH + videoEnd + VIDEO_FRAME_MS);
      }
      stream.pushPayload(EPOCH + 80 + pts, BLOCK * 8, EPOCH + 80 + pts);
      position += BLOCK * 8;
    }
    expect(Math.abs(stream.syncError(EPOCH + end - 960))).toBeLessThan(1);
  });

  it("replaces audio lost in transit with silence", () => {
    const stream = new Harness();
    stream.pushVideo(EPOCH, EPOCH + 3000);
    stream.pushAudio(EPOCH + 80, EPOCH + 1088);
    // Three frames vanish without a transport error, one more with it.
    stream.pushAudio(EPOCH + 1160, EPOCH + 2024);
    stream.remuxer.insertAudioDiscontinuity();
    stream.pushAudio(EPOCH + 2048, EPOCH + 3000);
    stream.remuxer.flushStashedSamples();
    expect(stream.silentMs()).toBeCloseTo(96, 1);
    for (const at of [1040, 1200, 2000, 2080, 2920]) expect(stream.syncError(EPOCH + at)).toBeCloseTo(0, 1);
  });

  it("trims repeated audio", () => {
    const stream = new Harness();
    stream.pushVideo(EPOCH, EPOCH + 3000);
    stream.pushAudio(EPOCH + 80, EPOCH + 2024);
    stream.pushAudio(EPOCH + 1016, EPOCH + 3000);
    expect(stream.silentMs()).toBe(0);
    for (const at of [1040, 2000, 2080, 2800]) expect(stream.syncError(EPOCH + at)).toBeCloseTo(0, 1);
  });

  it.each([2000, 3_600_000])("follows video across a %i ms gap in the source", (gap) => {
    const stream = new Harness();
    stream.pushBoth(EPOCH, EPOCH + 2400);
    stream.remuxer.flushStashedSamples();
    stream.remuxer.insertDiscontinuity();
    // Audio can arrive before the first frame that defines the new mapping.
    const resumed = EPOCH + 2400 + gap;
    stream.pushAudio(resumed - 160, resumed + 80, { frames: 1 });
    stream.pushBoth(resumed, resumed + 2400);
    expect(stream.video.get(resumed + 80)).toBe(2400);
    expect(Math.abs(stream.syncError(resumed + 480))).toBeLessThanOrEqual(10);
    expect(Math.abs(stream.syncError(resumed + 2000))).toBeLessThanOrEqual(10);
    expect(stream.syncError(EPOCH + 2000)).toBeCloseTo(0, 1);
  });

  // The longest overlap has more payloads than are kept waiting for video.
  it.each([960, 3840, 8160, 15120, 129840])("splices catchup segments that overlap by %i ms", (overlap) => {
    const stream = new Harness();
    const end = EPOCH + overlap + 960;
    stream.pushBoth(EPOCH, end);
    stream.nextInput();
    stream.pushBoth(end - overlap, end + 4800);
    expect(stream.silentMs()).toBe(0);
    expect(Math.abs((stream.audioStart + stream.audio.length) / 48 - (overlap + 960 + 4800))).toBeLessThan(100);
    for (const at of [-400, 400, 4400]) expect(Math.abs(stream.syncError(end + at))).toBeLessThanOrEqual(10);
  });

  it("does not repeat overlapping audio that was missing before", () => {
    const stream = new Harness();
    stream.pushBoth(EPOCH, EPOCH + 2400);
    stream.pushVideo(EPOCH + 2400, EPOCH + 24000);
    stream.nextInput();
    stream.pushBoth(EPOCH + 4800, EPOCH + 28800);
    for (const at of [22000, 24400, 28400]) {
      expect(Math.abs(stream.syncError(EPOCH + at))).toBeLessThanOrEqual(10);
    }
  });

  it.each([7_200_000, -900_000])("does not repeat overlapping audio on a clock %i ms off", (sourceOffsetMs) => {
    const stream = new Harness();
    stream.pushBoth(EPOCH, EPOCH + 9600, sourceOffsetMs);
    stream.nextInput();
    stream.pushPayload(EPOCH + 1440, BLOCK, undefined);
    stream.pushBoth(EPOCH + 1440, EPOCH + 14400, sourceOffsetMs);
    expect(stream.silentMs()).toBe(0);
    expect(Math.abs(stream.audio.length / 48 - 14400)).toBeLessThan(100);
  });

  it("keeps playing when the audio clock jumps back later in a spliced input", () => {
    const stream = new Harness();
    stream.pushBoth(EPOCH, EPOCH + 9600);
    stream.nextInput();
    stream.pushBoth(EPOCH + 8640, EPOCH + 12000);
    const before = stream.audio.length;
    stream.remuxer.insertAudioDiscontinuity();
    stream.pushVideo(EPOCH + 12000, EPOCH + 14400);
    stream.pushAudio(EPOCH + 12080, EPOCH + 14400, { sourceOffsetMs: -900_000 });
    expect((stream.audio.length - before) / 48).toBeGreaterThan(2000);
    expect(stream.silentMs()).toBe(0);
  });

  it.each([undefined, HLS_LAG_MS])("plays audio on an unrelated clock back to back (lag %s)", (maxAudioLagMs) => {
    const stream = new Harness({ maxAudioLagMs });
    stream.pushVideo(EPOCH, EPOCH + 2000);
    stream.pushAudio(EPOCH, EPOCH + 2000, { sourceOffsetMs: 7_200_000 });
    stream.remuxer.flushStashedSamples();
    expect(stream.silentMs()).toBe(0);
    expect(stream.audioStart).toBe(0);
    expect(stream.audio.length / 48).toBeGreaterThan(1900);
  });

  it("keeps the track going with silence while audio is missing, then realigns", () => {
    const stream = new Harness();
    stream.pushBoth(EPOCH, EPOCH + 2400);
    stream.pushVideo(EPOCH + 2400, EPOCH + 12000);
    const audioEndMs = (stream.audioStart + stream.audio.length) / 48;
    expect(audioEndMs).toBeGreaterThan(12000 - 3000 - 300);
    stream.pushBoth(EPOCH + 12000, EPOCH + 14400);
    expect(stream.syncError(EPOCH + 14000)).toBeCloseTo(0, 1);
  });

  it.each([4000, 6000, 8000, 12000, 20000])("realigns HLS audio after it was missing for %i ms", (gap) => {
    const stream = new Harness({ maxAudioLagMs: HLS_LAG_MS });
    const resumed = EPOCH + 2400 + gap;
    stream.pushBoth(EPOCH, EPOCH + 2400);
    stream.pushVideo(EPOCH + 2400, resumed);
    stream.pushBoth(resumed, resumed + 4800);
    for (const at of [480, 4400]) expect(stream.syncError(resumed + at)).toBeCloseTo(0, 1);
  });

  it.each([6000, 8000, 12000])("aligns HLS audio that starts %i ms after video", (delay) => {
    const stream = new Harness({ maxAudioLagMs: HLS_LAG_MS });
    stream.pushVideo(EPOCH, EPOCH + delay);
    stream.pushBoth(EPOCH + delay, EPOCH + delay + 4800);
    for (const at of [480, 4400]) expect(stream.syncError(EPOCH + delay + at)).toBeCloseTo(0, 1);
  });

  it.each([0, BLOCK / 2])("continues with another codec after a discontinuity (%i extra samples)", (extra) => {
    const stream = new Harness();
    stream.pushBoth(EPOCH, EPOCH + 2400);
    if (extra) stream.pushPayload(EPOCH + 2480, extra, EPOCH + 2480);
    stream.remuxer.flushStashedSamples();
    stream.remuxer.insertDiscontinuity();
    const { decoderResets } = stream.transcoder;
    stream.remuxer.onInitSegment = () => {};
    stream.metadata("audio", { codec: "mp4a.40.2", config: [0x11, 0x90], refSampleDuration: 1024 / 48 });
    const mp2EndMs = (stream.audioStart + stream.audio.length) / 48;
    expect(mp2EndMs).toBe(extra ? 2424 : 2400);

    const starts: number[] = [];
    stream.remuxer.onMediaSegment = (_track, segment) => {
      starts.push(parseFragment(segment.data).start);
    };
    const samples = [0, 1, 2].map((i) => {
      const dts = EPOCH + 2480 + (i * 1024) / 48;
      return { unit: new Uint8Array(4), length: 4, dts, pts: dts };
    });
    stream.remuxer.remux({ type: "audio", id: 2, sequenceNumber: 0, samples, length: 12 }, null, true);
    expect(starts).toEqual([mp2EndMs]);
    // A later return to MP2 starts with a clean decoder.
    expect(stream.transcoder.decoderResets).toBe(decoderResets + 1);
  });

  it("starts the timeline itself in audio-only streams", () => {
    const stream = new Harness({ hasVideo: false, offsetMs: 1000 });
    stream.pushAudio(EPOCH, EPOCH + 1000);
    expect(stream.inits.map((init) => init.track)).toEqual(["audio"]);
    expect(stream.audioStart).toBe(48000);
    expect(stream.audio[0]).toBe(EPOCH);
  });

  it("announces a format change before its audio and continues the timeline", () => {
    const stream = new Harness();
    stream.pushVideo(EPOCH, EPOCH + 3000);
    stream.pushAudio(EPOCH + 80, EPOCH + 992);
    const events: string[] = [];
    let start = 0;
    stream.remuxer.onInitSegment = (track, segment) => {
      events.push(`init ${track} ${parseInit(segment.data).timescale}`);
    };
    stream.remuxer.onMediaSegment = (track, segment) => {
      start = parseFragment(segment.data).start;
      events.push(`media ${track}`);
    };
    stream.pushPayload(EPOCH + 992, BLOCK * 20, EPOCH + 992, 0, [44100, 1]);
    expect(events).toEqual(["init audio 44100", "media audio"]);
    expect(Math.abs((start / 44100) * 1000 - 912)).toBeLessThan(25);
  });

  it("completes the last block at the end of the stream", () => {
    const stream = new Harness();
    stream.pushVideo(EPOCH, EPOCH + 1000);
    stream.pushPayload(EPOCH + 90, BLOCK * 2, EPOCH + 90);
    stream.remuxer.finishTranscodedAudio();
    expect(stream.audio).toHaveLength(BLOCK * 3);
    expect(stream.audio.filter((sample) => !Number.isNaN(sample))).toHaveLength(BLOCK * 2);
  });

  it("delivers audio without waiting for a batch while batching is off", () => {
    const delivered = (batching: boolean) => {
      const stream = new Harness();
      stream.remuxer.setMediaBatching(batching);
      stream.pushVideo(EPOCH, EPOCH + 40);
      stream.pushAudio(EPOCH + 80, EPOCH + 200, { frames: 1 });
      return stream.audio.length;
    };
    expect(delivered(false)).toBe(BLOCK * 5);
    expect(delivered(true)).toBeLessThan(BLOCK * 5);
  });
});
