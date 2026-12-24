import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import type { Mp2Transcoder } from "../transcode/mp2-transcoder";

const demuxers: FakeDemuxer[] = [];
const loaders: { onComplete: () => void; onDataArrival: (data: Uint8Array, start: number) => number }[] = [];

class FakeDemuxer {
  static probe() {
    return { match: true };
  }
  onTrackMetadata: (type: string, metadata: unknown) => void = () => {};
  onDataAvailable: (audio: unknown, video: unknown, force?: boolean) => void = () => {};
  onRawAudioData: (payload: { data: Uint8Array; pts: number }) => void = () => {};
  constructor() {
    demuxers.push(this);
  }
  parseChunks = (data: Uint8Array) => data.byteLength;
  destroy() {}
  flushPendingVideoField() {}
  flushPendingPESPackets() {}
  flushSegmentBoundary() {}
  resetSegmentBoundary() {}
}

vi.hoisted(() => vi.stubGlobal("self", globalThis));
vi.mock("../demux/ts-demuxer", () => ({ default: FakeDemuxer }));
vi.mock("../io/fetch-loader", () => ({
  default: class {
    onComplete = () => {};
    onDataArrival = () => 0;
    constructor() {
      loaders.push(this);
    }
    open() {}
    destroy() {}
  },
}));

const { default: Pipeline } = await import("./pipeline");
const { createDefaultConfig } = await import("../config");
const { Mp2Transcoder: Transcoder } = await import("../transcode/mp2-transcoder");

const fakeTranscoder = {
  decode: () => ({ samples: 1152, sampleRate: 48000, channels: 2, samplesBeforeInput: 0 }),
  resetDecoder() {},
  startEncoder() {},
  encodeDecoded: () => [new Uint8Array(16)],
  encodeSilence: () => [],
  destroy: vi.fn(),
} as unknown as Mp2Transcoder;

let events: string[];
let settle: { resolve: (transcoder: Mp2Transcoder) => void; reject: (error: Error) => void };
let load: ReturnType<typeof vi.spyOn>;

const flush = () => new Promise((resolve) => setTimeout(resolve));

function createPipeline() {
  const pipeline = new Pipeline(
    [{ url: "http://host/a.ts", duration: 10 }],
    { ...createDefaultConfig(), wasmDecoders: { mp2: "http://host/mp2.wasm" } },
    {
      onInitSegment: (type) => events.push(`init ${type}`),
      onMediaSegment: (type) => events.push(`media ${type}`),
      onLoadingComplete: () => events.push("complete"),
      onIOError: (type) => events.push(`io error ${type}`),
      onDemuxError: (type, _info, track) => events.push(`error ${type} ${track?.track} ${track?.codec}`),
      onHlsInfo() {},
      onMediaInfo() {},
    },
  );
  pipeline.start();
  return pipeline;
}

/** Deliver the start of a stream with video and MP2 audio. */
async function deliverMedia() {
  await flush();
  loaders[loaders.length - 1].onDataArrival(new Uint8Array(188), 0);
  const demuxer = demuxers[demuxers.length - 1];
  const track = { timescale: 1000, duration: 0 };
  demuxer.onTrackMetadata("video", { ...track, type: "video", id: 1, codec: "hvc1.1", hvcc: new Uint8Array() });
  demuxer.onTrackMetadata("audio", {
    ...track,
    type: "audio",
    id: 2,
    codec: "mp2",
    audioSampleRate: 48000,
    channelCount: 2,
  });
  demuxer.onRawAudioData({ data: new Uint8Array(96), pts: 1000 });
  const samples = [1000, 1040].map((dts) => ({ units: [], dts, pts: dts, cts: 0, length: 0, isKeyframe: true }));
  demuxer.onDataAvailable(null, { type: "video", id: 1, sequenceNumber: 0, samples, length: 0 }, true);
}

beforeEach(() => {
  events = [];
  load = vi.spyOn(Transcoder, "load").mockImplementation(
    () =>
      new Promise((resolve, reject) => {
        settle = { resolve, reject };
      }),
  );
});
afterEach(() => {
  vi.restoreAllMocks();
});

describe("Pipeline MP2 transcoder loading", () => {
  it("holds back the audio track and media, and the end of the stream, until the transcoder is ready", async () => {
    createPipeline();
    await deliverMedia();
    loaders[loaders.length - 1].onComplete();
    await flush();
    expect(events).toEqual(["init video"]);

    settle.resolve(fakeTranscoder);
    await flush();
    expect(events.slice(0, 2)).toEqual(["init video", "init audio"]);
    expect(events).toContain("media video");
    expect(events).toContain("media audio");
    expect(events[events.length - 1]).toBe("complete");
  });

  it("plays video only when the transcoder cannot be loaded, and retries for the next stream", async () => {
    vi.spyOn(console, "error").mockImplementation(() => {});
    const pipeline = createPipeline();
    await deliverMedia();
    settle.reject(new Error("HTTP 404"));
    await flush();
    expect(events).toEqual(["init video", "error CodecUnsupported audio mp2", "media video"]);

    events = [];
    pipeline.loadSegments([{ url: "http://host/b.ts", duration: 10 }]);
    await deliverMedia();
    settle.resolve(fakeTranscoder);
    await flush();
    expect(load).toHaveBeenCalledTimes(2);
    expect(events).toContain("media audio");
  });

  describe("when loading fails after audio has changed to another codec", () => {
    const aac = { timescale: 1000, duration: 0, type: "audio", id: 2, codec: "mp4a.40.2", config: [0x11, 0x90] };
    const deliverAac = () =>
      demuxers[demuxers.length - 1].onTrackMetadata("audio", {
        ...aac,
        audioSampleRate: 48000,
        channelCount: 2,
        refSampleDuration: 1024 / 48,
      });
    beforeEach(() => {
      vi.spyOn(console, "error").mockImplementation(() => {});
    });

    it("does not report an error for the next stream, and loads again when MP2 appears", async () => {
      const pipeline = createPipeline();
      await deliverMedia();
      pipeline.loadSegments([{ url: "http://host/b.ts", duration: 10 }]);
      await flush();
      loaders[loaders.length - 1].onDataArrival(new Uint8Array(188), 0);
      events = [];
      deliverAac();
      settle.reject(new Error("HTTP 404"));
      await flush();
      expect(events).toEqual(["init audio"]);

      await deliverMedia();
      settle.resolve(fakeTranscoder);
      await flush();
      expect(load).toHaveBeenCalledTimes(2);
      expect(events).toContain("media audio");
    });

    it("keeps the new audio of the same stream", async () => {
      createPipeline();
      await deliverMedia();
      deliverAac();
      settle.reject(new Error("HTTP 404"));
      await flush();
      expect(events).toEqual(["init video", "media video", "init audio"]);
    });
  });

  it("discards held output when another stream is loaded", async () => {
    const pipeline = createPipeline();
    await deliverMedia();
    events = [];
    pipeline.loadSegments([{ url: "http://host/b.ts", duration: 10 }]);
    settle.resolve(fakeTranscoder);
    await flush();
    expect(events).toEqual([]);

    // The transcoder that finished loading serves the new stream.
    await deliverMedia();
    expect(events.slice(0, 2)).toEqual(["init video", "init audio"]);
    expect(load).toHaveBeenCalledTimes(1);
  });

  it("releases a transcoder that finishes loading after destruction", async () => {
    const pipeline = createPipeline();
    await deliverMedia();
    pipeline.destroy();
    settle.resolve(fakeTranscoder);
    await flush();
    expect(fakeTranscoder.destroy).toHaveBeenCalledOnce();
    expect(events).toEqual(["init video"]);
  });
});
