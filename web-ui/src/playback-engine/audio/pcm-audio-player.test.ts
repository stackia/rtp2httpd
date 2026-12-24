import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { createDefaultConfig } from "../config";
import { setupLiveSync } from "../mse/live-sync";
import { resetIdleAudioOutputForTesting } from "./audio-output";
import { resetLastKnownLagForTesting } from "./output-lag";
import { PCMAudioPlayer } from "./pcm-audio-player";

// Closed-loop simulation: a video clock, an audio device with a configurable
// output latency and a live stream, all on fake time. Sample values carry their
// own stream time, so what is "heard" can be compared with the video.

const RATE = 1000;
const STEP_MS = 10;

vi.mock("../utils/logger", () => {
  const log = () => {};
  return { default: { e: log, w: log, i: log, v: log, d: log } };
});

vi.mock("./wasm-stretcher", () => ({
  WasmStretcher: {
    create: async () => {
      let ratio = 1;
      let carry = 0;
      return {
        sampleRate: RATE,
        channels: 1,
        position: 0,
        setRatio(next: number) {
          ratio = next;
        },
        process(input: Float32Array) {
          const exact = input.length / ratio + carry;
          const frames = Math.round(exact);
          carry = exact - frames;
          this.position += input.length;
          return Float32Array.from({ length: frames }, (_, i) => input[Math.floor((i * input.length) / frames)]);
        },
        reset() {
          this.position = 0;
          carry = 0;
        },
        destroy() {},
      };
    },
  },
}));

interface Source {
  samples: Float32Array;
  start: number;
  stop: number;
}

class FakeAudioContext {
  static latency = 0.03;
  static current: FakeAudioContext;
  static created = 0;
  /** Time a state change takes, during which `state` still shows the old value. */
  static transitionMs = 0;
  /** Autoplay policy: resume() stays pending. */
  static blocked = false;
  frozen = false;
  state = "running";
  sampleRate = RATE;
  destination = {};
  currentTime = 1;
  onstatechange: (() => void) | null = null;
  sources: Source[] = [];
  /** Render log: context time -> stream time of the rendered sample (null = silence). */
  rendered: { at: number; stream: number | null }[] = [];

  constructor(readonly options?: AudioContextOptions) {
    FakeAudioContext.current = this;
    FakeAudioContext.created++;
    if (FakeAudioContext.blocked) this.state = "suspended";
  }
  createMediaStreamDestination() {
    return { stream: {} };
  }
  get outputLatency() {
    return this.state === "running" ? FakeAudioContext.latency : 0;
  }
  createGain() {
    const gain = { value: 1, cancelScheduledValues() {}, setValueAtTime() {}, linearRampToValueAtTime() {} };
    return { gain, connect() {}, disconnect() {} };
  }
  createBuffer(_channels: number, length: number, sampleRate: number) {
    const data = new Float32Array(length);
    return { length, duration: length / sampleRate, sampleRate, numberOfChannels: 1, getChannelData: () => data };
  }
  createBufferSource() {
    const source: Source = { samples: new Float32Array(), start: 0, stop: Number.POSITIVE_INFINITY };
    return {
      buffer: null as { getChannelData: () => Float32Array } | null,
      connect() {},
      disconnect() {},
      start: function (this: { buffer: { getChannelData: () => Float32Array } }, at: number) {
        source.samples = this.buffer.getChannelData();
        source.start = at;
        FakeAudioContext.current.sources.push(source);
      },
      stop: (at?: number) => {
        source.stop = at ?? FakeAudioContext.current.currentTime;
      },
    };
  }
  async resume() {
    if (FakeAudioContext.blocked) return new Promise<void>(() => {});
    await this.transition();
    this.setState("running");
  }
  async suspend() {
    await this.transition();
    this.setState("suspended");
  }
  async close() {
    this.state = "closed";
  }
  private async transition() {
    if (FakeAudioContext.transitionMs > 0) {
      await new Promise((resolve) => setTimeout(resolve, FakeAudioContext.transitionMs));
    }
  }
  setState(state: string) {
    if (this.state === state) return;
    this.state = state;
    this.onstatechange?.();
  }
  advance(seconds: number) {
    if (this.state !== "running" || this.frozen) return;
    const at = this.currentTime;
    const indexIn = (s: Source) => Math.floor((at - s.start) * RATE + 1e-6);
    const playing = this.sources.find((s) => at < s.stop && indexIn(s) >= 0 && indexIn(s) < s.samples.length);
    this.rendered.push({ at, stream: playing ? playing.samples[indexIn(playing)] : null });
    this.currentTime += seconds;
  }
  heard(): number | null {
    if (this.state !== "running") return null;
    const at = this.currentTime - FakeAudioContext.latency;
    let last: number | null = null;
    for (let i = this.rendered.length - 1; i >= 0; i--) {
      if (this.rendered[i].at <= at) {
        last = this.rendered[i].stream;
        break;
      }
    }
    return last;
  }
}

class FakeVideo extends EventTarget {
  currentTime = 0;
  paused = false;
  seeking = false;
  readyState = 4;
  volume = 1;
  muted = false;
  playbackRate = 1;
  error: object | null = null;
  webkitPresentationMode = "inline";
  pause() {
    this.paused = true;
    this.dispatchEvent(new Event("pause"));
  }
  play() {
    this.paused = false;
    this.dispatchEvent(new Event("play"));
  }
}

class FakeAudioElement {
  static current: FakeAudioElement | null = null;
  paused = true;
  volume = 1;
  srcObject: unknown = null;
  constructor() {
    FakeAudioElement.current = this;
  }
  setAttribute() {}
  async play() {
    this.paused = false;
  }
  pause() {
    this.paused = true;
  }
}

const players: PCMAudioPlayer[] = [];

class Simulation {
  video = new FakeVideo();
  config = { ...createDefaultConfig(), wasmDecoders: { mp2: "decoder.wasm" } };
  player = new PCMAudioPlayer(this.config);
  edge: number;
  resyncs = 0;
  onStep: (() => void) | null = null;
  failed = vi.fn();
  private elapsed = 0;

  constructor(
    readonly buffered: number,
    video: Partial<FakeVideo> = {},
  ) {
    Object.assign(this.video, video);
    this.edge = 0;
    players.push(this.player);
    void this.player.init();
    this.player.onStartupSyncFailed = this.failed;
    this.player.onResyncFailed = this.failed;
    this.player.attachVideo(this.video as unknown as HTMLVideoElement);
    const internals = this.player as unknown as { cancelChain: (smooth?: boolean) => void };
    const cancelChain = internals.cancelChain.bind(this.player);
    internals.cancelChain = (smooth) => {
      this.resyncs++;
      cancelChain(smooth);
    };
    this.feedTo(buffered);
  }

  private feedTo(end: number) {
    while (this.edge + 0.024 <= end) {
      const start = this.edge;
      const samples = Float32Array.from({ length: 24 }, (_, i) => start + i / RATE);
      this.edge = Math.round((start + 0.024) * RATE) / RATE;
      this.player.feed(samples, 1, RATE, start);
    }
  }

  /** Runs for `seconds`, returning heard-minus-video for every audible step. */
  async run(seconds: number) {
    const offsets: (number | null)[] = [];
    for (let t = 0; t < seconds * 1000; t += STEP_MS) {
      this.elapsed += STEP_MS;
      FakeAudioContext.current.advance(STEP_MS / 1000);
      if (!this.video.paused) this.video.currentTime += (STEP_MS / 1000) * this.video.playbackRate;
      this.feedTo(this.buffered + this.elapsed / 1000);
      if (!this.video.paused && this.elapsed % 250 === 0) this.video.dispatchEvent(new Event("timeupdate"));
      this.onStep?.();
      await vi.advanceTimersByTimeAsync(STEP_MS);
      const heard = FakeAudioContext.current.heard();
      offsets.push(heard === null ? null : heard - this.video.currentTime);
    }
    return offsets;
  }
}

function maxAbs(offsets: (number | null)[]): number {
  return Math.max(...offsets.map((o) => (o === null ? Number.POSITIVE_INFINITY : Math.abs(o))));
}

const documentStub = Object.assign(new EventTarget(), {
  visibilityState: "visible",
  pictureInPictureElement: null as FakeVideo | null,
  documentElement: { dataset: { playerPlatform: "desktop" } },
  createElement: () => new FakeAudioElement(),
});

function setVisibility(state: "visible" | "hidden") {
  documentStub.visibilityState = state;
  documentStub.dispatchEvent(new Event("visibilitychange"));
}

beforeEach(() => {
  vi.useFakeTimers();
  vi.setSystemTime(100_000);
  resetLastKnownLagForTesting();
  FakeAudioContext.latency = 0.03;
  FakeAudioContext.created = 0;
  FakeAudioContext.transitionMs = 0;
  FakeAudioContext.blocked = false;
  FakeAudioElement.current = null;
  documentStub.visibilityState = "visible";
  documentStub.pictureInPictureElement = null;
  documentStub.documentElement.dataset.playerPlatform = "desktop";
  vi.stubGlobal("document", documentStub);
  vi.stubGlobal("AudioContext", FakeAudioContext);
  vi.stubGlobal("HTMLMediaElement", { HAVE_FUTURE_DATA: 3 });
});

afterEach(() => {
  for (const player of players.splice(0)) player.destroy();
  resetIdleAudioOutputForTesting();
  vi.useRealTimers();
  vi.unstubAllGlobals();
});

describe("PCMAudioPlayer output lag compensation", () => {
  it.each([0.03, 0.25, 0.8, 2])("is heard in sync with a %f s output lag", async (latency) => {
    FakeAudioContext.latency = latency;
    const sim = new Simulation(3);
    await sim.run(latency + 1);
    expect(maxAbs(await sim.run(5))).toBeLessThan(0.03);
    expect(sim.resyncs).toBeLessThanOrEqual(1);
  });

  it("requests the playback output class", () => {
    new Simulation(1);
    expect(FakeAudioContext.current.options).toEqual({ latencyHint: "playback" });
  });

  it("starts in sync without audible catch-up", async () => {
    FakeAudioContext.latency = 0.25;
    const sim = new Simulation(3);
    const audible = (await sim.run(1.5)).filter((offset) => offset !== null).slice(1);
    expect(maxAbs(audible)).toBeLessThan(0.03);
  });

  it("waits at startup until PCM covers the lag", async () => {
    FakeAudioContext.latency = 0.25;
    const sim = new Simulation(0.1);
    await sim.run(1.5);
    expect(sim.video.playbackRate).toBe(1);
    expect(maxAbs(await sim.run(3))).toBeLessThan(0.03);
  });

  it("re-syncs after seek, pause and return from background", async () => {
    FakeAudioContext.latency = 0.25;
    const sim = new Simulation(6);
    await sim.run(2);

    sim.video.seeking = true;
    sim.video.dispatchEvent(new Event("seeking"));
    sim.video.currentTime -= 1;
    sim.video.seeking = false;
    sim.video.dispatchEvent(new Event("seeked"));
    await sim.run(0.5);
    expect(maxAbs(await sim.run(1))).toBeLessThan(0.03);

    sim.video.pause();
    await sim.run(1);
    sim.video.play();
    await sim.run(0.5);
    expect(maxAbs(await sim.run(1))).toBeLessThan(0.03);

    setVisibility("hidden");
    await sim.run(3);
    setVisibility("visible");
    await sim.run(4);
    expect(maxAbs(await sim.run(1))).toBeLessThan(0.03);
    expect(sim.failed).not.toHaveBeenCalled();
  });

  it.each([
    [0.03, 0.25],
    [0.25, 0.03],
    [0.03, 2],
    [2, 0.03],
  ])("converges after the route changes from %f s to %f s", async (before, after) => {
    FakeAudioContext.latency = before;
    const sim = new Simulation(4);
    await sim.run(before + 1);
    const resyncs = sim.resyncs;
    FakeAudioContext.latency = after;
    await sim.run(5);
    expect(maxAbs(await sim.run(3))).toBeLessThan(0.03);
    expect(sim.resyncs - resyncs).toBeLessThanOrEqual(1);
  });

  it("stays continuous when the lag exceeds the buffered PCM", async () => {
    FakeAudioContext.latency = 0.03;
    const sim = new Simulation(1.5);
    await sim.run(2);
    const resyncs = sim.resyncs;
    FakeAudioContext.latency = 2;
    await sim.run(12);
    const offsets = await sim.run(5);
    expect(offsets).not.toContain(null);
    // 2 s of lag against 1.5 s of buffer: late by the difference plus the minimum lead.
    expect(maxAbs(offsets)).toBeLessThan(0.75);
    expect(sim.resyncs - resyncs).toBeLessThanOrEqual(1);
  });

  it("lets live sync build the buffer that the lag needs", async () => {
    FakeAudioContext.latency = 0.03;
    const sim = new Simulation(1.5);
    const video = sim.video as unknown as HTMLVideoElement;
    const stop = setupLiveSync(
      video,
      sim.config,
      () => sim.edge - sim.video.currentTime,
      () => true,
      () => sim.player.getOutputLagStatus(),
    );
    await sim.run(2);
    expect(sim.video.playbackRate).toBe(1);
    FakeAudioContext.latency = 2;
    await sim.run(24);
    expect(sim.video.playbackRate).toBe(1);
    // Within the hysteresis of the slowdown.
    expect(maxAbs(await sim.run(5))).toBeLessThan(0.06);
    stop();
  });
});

describe("PCMAudioPlayer play state", () => {
  const context = () => FakeAudioContext.current;
  const element = () => FakeAudioElement.current as FakeAudioElement;
  const audible = (offsets: (number | null)[]) => offsets.some((offset) => offset !== null);

  describe.each(["desktop", "ios"])("on %s", (platform) => {
    beforeEach(() => {
      documentStub.documentElement.dataset.playerPlatform = platform;
    });

    function expectOutput(running: boolean) {
      expect(context().state).toBe(running ? "running" : "suspended");
      if (platform === "ios") expect(element().paused).toBe(!running);
    }

    it("follows pause and play, visible and in background", async () => {
      const sim = new Simulation(3);
      await sim.run(1);
      for (const visibility of ["visible", "hidden"] as const) {
        setVisibility(visibility);
        await sim.run(1);
        expectOutput(true);
        sim.video.pause();
        await sim.run(1);
        expectOutput(false);
        sim.video.play();
        await sim.run(1);
        expectOutput(true);
        expect(audible(await sim.run(1))).toBe(true);
      }
    });

    it("ends in the last requested state when changes overlap", async () => {
      FakeAudioContext.transitionMs = 100;
      const sim = new Simulation(3);
      await sim.run(1);

      sim.video.pause();
      await sim.run(0.5);
      sim.video.play();
      sim.video.pause();
      await sim.run(1);
      expectOutput(false);

      sim.video.play();
      await sim.run(0.05);
      sim.video.pause();
      await sim.run(1);
      expectOutput(false);

      sim.video.play();
      await sim.run(1);
      sim.video.pause();
      await sim.run(0.05);
      sim.video.play();
      await sim.run(2);
      expectOutput(true);
      expect(maxAbs(await sim.run(1))).toBeLessThan(0.03);
    });

    it("stays silent when created for a paused video", async () => {
      const sim = new Simulation(3, { paused: true });
      expect(audible(await sim.run(1))).toBe(false);
      expectOutput(false);
      sim.video.play();
      await sim.run(1);
      expectOutput(true);
      expect(maxAbs(await sim.run(1))).toBeLessThan(0.03);
    });

    it("stops an output that the system restarts while paused", async () => {
      const sim = new Simulation(3);
      await sim.run(1);
      sim.video.pause();
      await sim.run(0.5);
      context().setState("interrupted");
      context().setState("running");
      if (platform === "ios") await element().play();
      expect(audible(await sim.run(1))).toBe(false);
      expectOutput(false);
    });

    it("restarts an output that the system stopped while playing", async () => {
      const sim = new Simulation(3);
      await sim.run(1);
      context().setState("suspended");
      if (platform === "ios") element().pause();
      await sim.run(2);
      expectOutput(true);
      expect(maxAbs(await sim.run(1))).toBeLessThan(0.03);
    });

    it("stops when the media element fails", async () => {
      const sim = new Simulation(3);
      await sim.run(1);
      sim.video.error = {};
      await sim.run(0.5);
      expectOutput(false);
    });
  });

  it("recovers from an interruption without a visibility change", async () => {
    const sim = new Simulation(3);
    await sim.run(1);
    sim.video.pause();
    context().setState("interrupted");
    await sim.run(2);
    sim.video.play();
    await sim.run(3);
    expect(context().state).toBe("running");
    expect(maxAbs(await sim.run(1))).toBeLessThan(0.03);
    expect(sim.failed).not.toHaveBeenCalled();
  });

  it("starts on the next user gesture when blocked", async () => {
    FakeAudioContext.blocked = true;
    const sim = new Simulation(3);
    await sim.run(1);
    FakeAudioContext.blocked = false;
    documentStub.dispatchEvent(new Event("touchend"));
    await sim.run(0.02);
    expect(context().state).toBe("running");
    await sim.run(1);
    expect(maxAbs(await sim.run(1))).toBeLessThan(0.03);
  });

  it("keeps the unlocked output for the next stream", async () => {
    documentStub.documentElement.dataset.playerPlatform = "ios";
    const first = new Simulation(3);
    await first.run(1);
    first.player.destroy();
    await vi.advanceTimersByTimeAsync(10);
    expect(context().state).toBe("suspended");
    expect(element().paused).toBe(true);

    FakeAudioContext.current.sources = [];
    FakeAudioContext.current.rendered = [];
    const second = new Simulation(3);
    await second.run(1);
    expect(FakeAudioContext.created).toBe(1);
    expect(element().paused).toBe(false);
    expect(maxAbs(await second.run(1))).toBeLessThan(0.03);
  });

  it("plays a stream started in background and aligns it on return", async () => {
    documentStub.visibilityState = "hidden";
    // PCM trails the video, which cannot be slowed down for it here.
    const sim = new Simulation(0.2, { currentTime: 0.5 });
    await sim.run(1);
    expect(audible(await sim.run(1))).toBe(true);
    // The picture is behind the live edge again once the page is back.
    sim.video.currentTime -= 1.5;
    setVisibility("visible");
    await sim.run(6);
    expect(maxAbs(await sim.run(1))).toBeLessThan(0.03);
    expect(sim.failed).not.toHaveBeenCalled();
  });

  it.each(["standard", "webkit"])("keeps %s picture-in-picture in sync over a hidden page", async (api) => {
    const sim = new Simulation(6);
    await sim.run(1);
    if (api === "standard") documentStub.pictureInPictureElement = sim.video;
    else sim.video.webkitPresentationMode = "picture-in-picture";
    setVisibility("hidden");
    sim.video.playbackRate = 1.2;
    sim.video.dispatchEvent(new Event("ratechange"));
    await sim.run(4);
    expect(maxAbs(await sim.run(2))).toBeLessThan(0.05);
  });

  it("plays at the video's tempo in background after an unfinished correction", async () => {
    const sim = new Simulation(6);
    await sim.run(2);
    // Put the audio 0.4 s behind and leave while it is catching up.
    sim.video.currentTime += 0.4;
    await sim.run(0.3);
    setVisibility("hidden");
    await sim.run(1.5);
    const offsets = (await sim.run(4)).map((offset) => offset ?? Number.POSITIVE_INFINITY);
    expect(Math.abs(offsets[offsets.length - 1] - offsets[0])).toBeLessThan(0.02);
  });

  it("restarts, then replaces an output whose clock stands still", async () => {
    const sim = new Simulation(3);
    await sim.run(1);
    const first = context();
    const suspend = vi.spyOn(first, "suspend");
    first.frozen = true;
    await sim.run(4);
    expect(suspend).toHaveBeenCalledTimes(1);
    expect(first.state).toBe("running");
    await sim.run(5);
    expect(first.state).toBe("closed");
    expect(context()).not.toBe(first);
    expect(maxAbs(await sim.run(1))).toBeLessThan(0.03);
  });
});
