import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { defaultConfig } from "../config";

vi.hoisted(() => vi.stubGlobal("self", globalThis));

const { createMediaSourceController } = await import("./media-source");

class FakeSourceBuffer extends EventTarget {
  updating = false;
  appended = 0;
  buffered = { length: 0 };
  appendBuffer() {
    this.updating = true;
    this.appended++;
  }
  finishAppend() {
    this.updating = false;
    this.dispatchEvent(new Event("updateend"));
  }
}

class FakeMediaSource extends EventTarget {
  static isTypeSupported = () => true;
  static current: FakeMediaSource;
  readyState = "closed";
  /** Name of the error thrown for audio, if any. */
  audioError: string | null = null;
  readonly buffers: FakeSourceBuffer[] = [];
  readonly endOfStream = vi.fn(() => {
    this.readyState = "ended";
  });
  constructor() {
    super();
    FakeMediaSource.current = this;
  }
  addSourceBuffer(mimeType: string) {
    if (this.audioError && mimeType.startsWith("audio")) {
      throw Object.assign(new Error("failed"), { name: this.audioError });
    }
    const buffer = new FakeSourceBuffer();
    this.buffers.push(buffer);
    return buffer;
  }
}

function open() {
  const video = Object.assign(new EventTarget(), { currentTime: 0, src: "" }) as unknown as HTMLVideoElement;
  const mse = createMediaSourceController(video, defaultConfig);
  mse.onError = vi.fn();
  mse.open(() => {});
  const source = FakeMediaSource.current;
  source.readyState = "open";
  source.dispatchEvent(new Event("sourceopen"));
  return { mse, source };
}

const data = () => new ArrayBuffer(8);

beforeEach(() => {
  vi.stubGlobal("MediaSource", FakeMediaSource);
  vi.spyOn(URL, "createObjectURL").mockReturnValue("blob:test");
  vi.spyOn(console, "error").mockImplementation(() => {});
});
afterEach(() => {
  vi.restoreAllMocks();
});

describe("end of stream", () => {
  it.each(["QuotaExceededError", "NotSupportedError"])(
    "is signalled when a late audio track is rejected with %s",
    (name) => {
      const { mse, source } = open();
      mse.appendInit({ track: "video", data: data(), codec: "avc1.640028", container: "video/mp4" });
      source.buffers[0].finishAppend();
      source.audioError = name;
      mse.appendInit({ track: "audio", data: data(), codec: "flac", container: "audio/mp4" });
      mse.appendMedia("audio", data());
      mse.appendMedia("video", data());
      mse.appendMedia("audio", data());
      mse.endOfStream();
      expect(source.endOfStream).not.toHaveBeenCalled();
      source.buffers[0].finishAppend();
      expect(source.buffers[0].appended).toBe(2);
      expect(source.endOfStream).toHaveBeenCalledOnce();
      expect(mse.onError).toHaveBeenCalledOnce();
    },
  );

  it("waits until the segments of all tracks are appended", () => {
    const { mse, source } = open();
    for (const track of ["video", "audio"] as const) {
      mse.appendInit({
        track,
        data: data(),
        codec: track === "video" ? "avc1.640028" : "flac",
        container: `${track}/mp4`,
      });
      mse.appendMedia(track, data());
    }
    mse.endOfStream();
    const [video, audio] = source.buffers;
    video.finishAppend();
    video.finishAppend();
    audio.finishAppend();
    expect(source.endOfStream).not.toHaveBeenCalled();
    audio.finishAppend();
    expect([video.appended, audio.appended]).toEqual([2, 2]);
    expect(source.endOfStream).toHaveBeenCalledOnce();
  });
});
