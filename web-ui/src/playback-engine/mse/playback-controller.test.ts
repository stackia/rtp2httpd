import { afterEach, describe, expect, it, vi } from "vitest";
import { defaultConfig } from "../config";

vi.hoisted(() => vi.stubGlobal("self", globalThis));
vi.mock("../worker/transmux-worker.ts?worker&inline", () => ({ default: class {} }));
vi.mock("./media-source", () => ({
  createMediaSourceController: () => ({ open() {}, setDuration() {}, destroy() {} }),
}));

const { createMSEPlaybackController } = await import("./playback-controller");

/** Video that is ten seconds behind the end of its buffer. */
class LateVideo extends EventTarget {
  currentTime = 10;
  playbackRate = 1;
  buffered = { length: 1, start: () => 0, end: () => 20 };
}

function setup() {
  const video = new LateVideo();
  const controller = createMSEPlaybackController(video as unknown as HTMLVideoElement, defaultConfig);
  controller.onSeekNeeded = vi.fn();
  return { video, controller, load: () => controller.loadSegments([{ url: "http://example.test/live" }]) };
}

let destroy: (() => void) | undefined;
afterEach(() => destroy?.());

describe("live sync", () => {
  it.each([true, false])("can be set before the stream is loaded (%s)", (enabled) => {
    const { video, controller, load } = setup();
    destroy = () => controller.destroy();
    controller.setLiveSync(enabled);
    load();
    video.dispatchEvent(new Event("timeupdate"));
    expect(video.playbackRate).toBe(enabled ? defaultConfig.liveSyncPlaybackRate : 1);

    // The setting outlives a stop.
    controller.suspend();
    load();
    video.dispatchEvent(new Event("timeupdate"));
    expect(video.playbackRate).toBe(enabled ? defaultConfig.liveSyncPlaybackRate : 1);
  });
});

describe("seeking", () => {
  it("stays in the buffer when possible and otherwise asks for another stream", () => {
    const { video, controller, load } = setup();
    destroy = () => controller.destroy();
    load();
    controller.seek(5);
    expect(video.currentTime).toBe(5);
    controller.goLive(100);
    expect(video.currentTime).toBe(20 - defaultConfig.liveSyncTargetLatency);
    expect(controller.onSeekNeeded).not.toHaveBeenCalled();
    controller.seek(30);
    expect(controller.onSeekNeeded).toHaveBeenCalledExactlyOnceWith(30);
  });
});
