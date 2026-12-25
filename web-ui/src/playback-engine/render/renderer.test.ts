import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { createVideoRenderPipeline, type VideoRenderPipeline } from ".";

const { present, upload, filterRender } = vi.hoisted(() => ({
  present: vi.fn(),
  upload: vi.fn(),
  filterRender: vi.fn(),
}));

// Exercise the real pipeline and frame scheduling; GPU output is checked in a browser.
vi.mock("./presenters", () => ({
  PassthroughPresenter: class {
    init() {}
    present = present;
    destroy() {}
  },
}));
vi.mock("./fsr", () => ({
  FsrPresenter: class {
    init() {}
    present = present;
    releaseTransientResources() {}
    destroy() {}
  },
}));
vi.mock("./denoise", () => ({
  TemporalDenoiser: class {
    init() {}
    render(_gl: unknown, texture: unknown) {
      return texture;
    }
    reset() {}
    releaseTransientResources() {}
    destroy() {}
  },
}));
vi.mock("./filters/bwdif", () => ({}));
vi.mock("./filters/types", () => ({
  createFilter: (name: string) => ({ name, historyFrames: 2, init() {}, render: filterRender, destroy() {} }),
}));

class TestVideo extends EventTarget {
  videoWidth = 768;
  videoHeight = 576;
  readyState = 1;
  paused = true;
  playbackRate = 1;
  private nextHandle = 0;
  private callbacks = new Map<number, VideoFrameRequestCallback>();

  requestVideoFrameCallback(callback: VideoFrameRequestCallback): number {
    const handle = ++this.nextHandle;
    this.callbacks.set(handle, callback);
    return handle;
  }

  cancelVideoFrameCallback(handle: number): void {
    this.callbacks.delete(handle);
  }

  /** `now` is on the time origin of the window that holds the video. */
  deliverFrame(mediaTime = 0, now = mediaTime * 1000): void {
    const callbacks = [...this.callbacks.values()];
    this.callbacks.clear();
    for (const callback of callbacks) {
      callback(now, {
        width: 720,
        height: 576,
        mediaTime,
        presentationTime: now,
        expectedDisplayTime: now,
        presentedFrames: Math.round(mediaTime * 25) + 1,
        processingDuration: 0,
      });
    }
  }
}

class TestWindow {
  private nextHandle = 0;
  private callbacks = new Map<number, FrameRequestCallback>();

  requestAnimationFrame = (callback: FrameRequestCallback): number => {
    const handle = ++this.nextHandle;
    this.callbacks.set(handle, callback);
    return handle;
  };

  cancelAnimationFrame = (handle: number): void => {
    this.callbacks.delete(handle);
  };

  tick(now: number): void {
    const callbacks = [...this.callbacks.values()];
    this.callbacks.clear();
    for (const callback of callbacks) callback(now);
  }
}

function createCanvas(): HTMLCanvasElement {
  const gl = {
    getParameter: () => 4096,
    createTexture: () => ({}),
    createFramebuffer: () => ({}),
    checkFramebufferStatus: () => 0x8cd5,
    FRAMEBUFFER_COMPLETE: 0x8cd5,
    texSubImage2D: upload,
    bindTexture() {},
    texStorage2D() {},
    texImage2D() {},
    texParameteri() {},
    activeTexture() {},
    bindFramebuffer() {},
    framebufferTexture2D() {},
    viewport() {},
    clearColor() {},
    clear() {},
    deleteTexture() {},
    deleteFramebuffer() {},
  };
  return Object.assign(new EventTarget(), {
    width: 300,
    height: 150,
    parentElement: null,
    ownerDocument: { defaultView: window },
    getContext: () => gl,
  }) as unknown as HTMLCanvasElement;
}

describe("first decoded video frame", () => {
  let pipeline: VideoRenderPipeline;

  beforeEach(() => {
    vi.clearAllMocks();
    vi.stubGlobal("HTMLVideoElement", TestVideo);
    vi.stubGlobal("HTMLMediaElement", { HAVE_CURRENT_DATA: 2 });
    vi.stubGlobal("window", new TestWindow());
  });

  afterEach(() => {
    pipeline?.destroy();
    vi.unstubAllGlobals();
  });

  it.each([
    { enhancement: true, deinterlace: false },
    { enhancement: false, deinterlace: true },
    { enhancement: true, deinterlace: true },
  ])("presents without waiting for a second frame: %o", ({ enhancement, deinterlace }) => {
    const video = new TestVideo();
    const canvas = createCanvas();
    pipeline = createVideoRenderPipeline(video as unknown as HTMLVideoElement, canvas);
    pipeline.setPictureEnhancementEnabled(enhancement);
    pipeline.setAutoDeinterlaceEnabled(deinterlace);
    pipeline.setScanType("interlaced");

    // Chromium can deliver rVFC before it advances readyState to HAVE_CURRENT_DATA.
    video.deliverFrame();

    expect(pipeline.active).toBe(true);
    expect(upload).toHaveBeenCalledTimes(1);
    expect(present).toHaveBeenCalledTimes(1);
    expect(present.mock.calls[0].slice(2, 6)).toEqual([720, 576, 768, 576]);
    expect([canvas.width, canvas.height]).toEqual([768, 576]);
  });

  it("does not upload or filter the first frame twice when it was already primed", () => {
    const video = new TestVideo();
    video.readyState = 2;
    pipeline = createVideoRenderPipeline(video as unknown as HTMLVideoElement, createCanvas());

    video.deliverFrame();

    expect(upload).toHaveBeenCalledTimes(1);
    expect(present).toHaveBeenCalledTimes(1);

    video.deliverFrame(0.04);

    expect(upload).toHaveBeenCalledTimes(2);
    expect(present).toHaveBeenCalledTimes(2);
  });

  it("keeps raw video when both processing features are disabled", () => {
    const video = new TestVideo();
    pipeline = createVideoRenderPipeline(video as unknown as HTMLVideoElement, createCanvas());
    pipeline.setPictureEnhancementEnabled(false);
    pipeline.setAutoDeinterlaceEnabled(false);
    pipeline.setScanType("interlaced");

    video.deliverFrame();

    expect(pipeline.active).toBe(false);
    expect(upload).not.toHaveBeenCalled();
    expect(present).not.toHaveBeenCalled();
  });
});

describe("field presentation", () => {
  const REFRESH_MS = 1000 / 60;
  let pipeline: VideoRenderPipeline;
  let video: TestVideo;
  let canvas: HTMLCanvasElement;

  beforeEach(() => {
    vi.clearAllMocks();
    vi.stubGlobal("HTMLVideoElement", TestVideo);
    vi.stubGlobal("HTMLMediaElement", { HAVE_CURRENT_DATA: 2 });
    vi.stubGlobal("window", new TestWindow());
    video = new TestVideo();
    video.paused = false;
    canvas = createCanvas();
    pipeline = createVideoRenderPipeline(video as unknown as HTMLVideoElement, canvas);
    pipeline.setPictureEnhancementEnabled(false);
    pipeline.setScanType("interlaced");
  });

  afterEach(() => {
    pipeline?.destroy();
    vi.unstubAllGlobals();
  });

  /**
   * Play 25 fps video on a 60 Hz display. `arrivals` lists the refresh on which each
   * frame arrives; `origin` is the time origin offset of the window that shows it.
   * Returns the refreshes on which a field was drawn.
   */
  function play(clock: TestWindow, arrivals: number[], origin = 0, firstFrame = 0): number[] {
    const drawn: number[] = [];
    for (let refresh = arrivals[0]; refresh <= (arrivals.at(-1) as number); refresh++) {
      const now = origin + refresh * REFRESH_MS;
      const before = present.mock.calls.length;
      const frame = arrivals.indexOf(refresh);
      if (frame >= 0) video.deliverFrame((firstFrame + frame) * 0.04, now);
      clock.tick(now);
      const count = present.mock.calls.length - before;
      expect(count).toBeLessThanOrEqual(1);
      if (count) drawn.push(refresh);
    }
    return drawn;
  }

  const holds = (drawn: number[]) => drawn.slice(1).map((refresh, i) => refresh - drawn[i]);
  /** Ideal arrivals: the first refresh at or after each frame's media time. */
  const steadyArrivals = (count: number, from = 0) =>
    Array.from({ length: count }, (_, i) => Math.ceil((from + i) * 2.4 - 1e-6));

  it("shows every field at an even pace when frames arrive unevenly", () => {
    // Every fifth frame comes one refresh late, which leaves one refresh before the next.
    const arrivals = steadyArrivals(100).map((refresh, i) => (i % 5 === 3 ? refresh + 1 : refresh));
    const steps = holds(arrivals);
    expect(steps).toContain(1);
    expect(steps).toContain(4);

    const drawn = play(window as unknown as TestWindow, arrivals);

    // 50 fields in 60 refreshes: single refreshes with every fifth field held for two.
    const settled = holds(drawn).slice(20);
    expect(Math.max(...settled)).toBe(2);
    expect(settled.reduce((sum, hold) => sum + hold, 0) / settled.length).toBeCloseTo(1.2, 1);
  });

  it.each([
    { topFieldFirst: true, first: 0, second: 1 },
    { topFieldFirst: false, first: 1, second: 0 },
  ])("presents fields in source order (topFieldFirst=$topFieldFirst)", ({ topFieldFirst, first, second }) => {
    pipeline.setTopFieldFirst(topFieldFirst);
    play(window as unknown as TestWindow, steadyArrivals(12));

    const fields = filterRender.mock.calls.map((call) => {
      const params = call[2] as { keepField: number; isSecondField: boolean };
      return [params.keepField, params.isSecondField];
    });
    const expected = [
      [first, false],
      [second, true],
    ];
    // The newest frame stays in the ring as bwdif's temporal next picture;
    // once warmed up, both fields of each frame alternate in source order.
    expect(fields.length).toBeGreaterThanOrEqual(8);
    expect(fields.slice(-6)).toEqual([...expected, ...expected, ...expected]);
  });

  it("starts a new timeline after a source change", () => {
    const clock = window as unknown as TestWindow;
    play(clock, steadyArrivals(20));
    pipeline.reset();
    pipeline.setScanType("interlaced");
    // Media time moves on by 2 s while 2.5 s pass, which must not count as late frames.
    const drawn = play(clock, steadyArrivals(20), 3300, 70);
    expect(Math.max(...holds(drawn).slice(3))).toBe(2);
  });

  it("follows live-sync playback rate changes", () => {
    video.playbackRate = 1.2;
    // 60 fields per second: exactly one per refresh.
    const drawn = play(
      window as unknown as TestWindow,
      Array.from({ length: 60 }, (_, i) => i * 2),
    );
    expect(new Set(holds(drawn).slice(5))).toEqual(new Set([1]));
  });

  it("follows the canvas into another window with its own time origin, and back", () => {
    const mainWindow = window as unknown as TestWindow;
    const pipWindow = new TestWindow();
    const moveTo = (defaultView: TestWindow) => Object.assign(canvas, { ownerDocument: { defaultView } });

    // The main window opened 10 s before the Picture-in-Picture window.
    play(mainWindow, steadyArrivals(20), 10_000);

    moveTo(pipWindow);
    const inPip = play(pipWindow, steadyArrivals(20), 0, 20);
    expect(Math.max(...holds(inPip).slice(3))).toBe(2);
    const drawnInPip = present.mock.calls.length;
    mainWindow.tick(20_000);
    expect(present).toHaveBeenCalledTimes(drawnInPip);

    moveTo(mainWindow);
    const back = play(mainWindow, steadyArrivals(20), 12_000, 40);
    expect(Math.max(...holds(back).slice(3))).toBe(2);
  });
});
