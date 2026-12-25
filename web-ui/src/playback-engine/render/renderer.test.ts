import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { createVideoRenderPipeline, type VideoRenderPipeline } from ".";

const { present, upload, filterRender, initProgram, allocate, release } = vi.hoisted(() => ({
  present: vi.fn(),
  upload: vi.fn(),
  /** Textures the bwdif stage reads, newest first. */
  filterRender: vi.fn((_gl: unknown, _textures: unknown[], _params: { spatialOnly: boolean }) => {}),
  initProgram: vi.fn(),
  allocate: vi.fn(),
  release: vi.fn(),
}));

// Exercise the real pipeline and frame scheduling; GPU output is checked in a browser.
vi.mock("./presenters", () => ({
  PassthroughPresenter: class {
    init = initProgram;
    present = present;
    destroy() {}
  },
}));
vi.mock("./fsr", () => ({
  FsrPresenter: class {
    init = initProgram;
    present = present;
    releaseTransientResources() {}
    destroy() {}
  },
}));
vi.mock("./denoise", () => ({
  TemporalDenoiser: class {
    init = initProgram;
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
  createFilter: (name: string) => ({ name, historyFrames: 2, init: initProgram, render: filterRender, destroy() {} }),
}));

class TestVideo extends EventTarget {
  videoWidth = 768;
  videoHeight = 576;
  readyState = 1;
  paused = true;
  playbackRate = 1;
  /** Raster size reported with each frame. */
  frameWidth = 720;
  frameHeight = 576;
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
        width: this.frameWidth,
        height: this.frameHeight,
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
    texStorage2D: allocate,
    texImage2D: allocate,
    texParameteri() {},
    activeTexture() {},
    bindFramebuffer() {},
    framebufferTexture2D() {},
    viewport() {},
    clearColor() {},
    clear() {},
    deleteTexture: release,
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

function createPipeline(video: TestVideo, canvas = createCanvas()): VideoRenderPipeline {
  const pipeline = createVideoRenderPipeline(canvas);
  pipeline.setSource(video as unknown as HTMLVideoElement);
  return pipeline;
}

describe("first decoded video frame", () => {
  let pipeline: VideoRenderPipeline;

  beforeEach(() => {
    vi.clearAllMocks();
    vi.stubGlobal("HTMLVideoElement", TestVideo);
    vi.stubGlobal("HTMLMediaElement", { HAVE_METADATA: 1, HAVE_CURRENT_DATA: 2 });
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
    pipeline = createPipeline(video, canvas);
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
    pipeline = createPipeline(video);

    video.deliverFrame();

    expect(upload).toHaveBeenCalledTimes(1);
    expect(present).toHaveBeenCalledTimes(1);

    video.deliverFrame(0.04);

    expect(upload).toHaveBeenCalledTimes(2);
    expect(present).toHaveBeenCalledTimes(2);
  });

  it("keeps raw video when both processing features are disabled", () => {
    const video = new TestVideo();
    pipeline = createPipeline(video);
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
    vi.stubGlobal("HTMLMediaElement", { HAVE_METADATA: 1, HAVE_CURRENT_DATA: 2 });
    vi.stubGlobal("window", new TestWindow());
    video = new TestVideo();
    video.paused = false;
    canvas = createCanvas();
    pipeline = createPipeline(video, canvas);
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

  it("starts a new timeline after a source change", () => {
    const clock = window as unknown as TestWindow;
    play(clock, steadyArrivals(20));
    pipeline.setSource(video as unknown as HTMLVideoElement, "interlaced");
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

describe("source changes", () => {
  const asElement = (video: TestVideo) => video as unknown as HTMLVideoElement;
  const frameOf = (video: TestVideo, mediaTime: number) => ({
    width: video.frameWidth,
    height: video.frameHeight,
    mediaTime,
  });
  let pipeline: VideoRenderPipeline;
  let oldVideo: TestVideo;
  let newVideo: TestVideo;
  let canvas: HTMLCanvasElement;
  let clock: TestWindow;

  function createPlayingVideo(): TestVideo {
    const video = new TestVideo();
    video.paused = false;
    video.readyState = 4;
    return video;
  }

  function play(video: TestVideo, frames: number, firstFrame = 0): void {
    for (let i = firstFrame; i < firstFrame + frames; i++) {
      video.deliverFrame(i * 0.04);
      clock.tick(i * 40 + 20);
      clock.tick(i * 40 + 39);
    }
  }

  /** Unload the element's media like a reload does. */
  function unload(video: TestVideo): void {
    video.readyState = 0;
    video.videoWidth = video.videoHeight = 0;
    video.dispatchEvent(new Event("emptied"));
  }

  beforeEach(() => {
    vi.clearAllMocks();
    vi.stubGlobal("HTMLVideoElement", TestVideo);
    vi.stubGlobal("HTMLMediaElement", { HAVE_METADATA: 1, HAVE_CURRENT_DATA: 2 });
    clock = new TestWindow();
    vi.stubGlobal("window", clock);
    oldVideo = createPlayingVideo();
    newVideo = createPlayingVideo();
    canvas = createCanvas();
    pipeline = createPipeline(oldVideo, canvas);
    pipeline.setScanType("interlaced");
    play(oldVideo, 10);
    vi.clearAllMocks();
  });

  afterEach(() => {
    pipeline?.destroy();
    vi.unstubAllGlobals();
  });

  it("shows the new source at once when it already has a frame", () => {
    pipeline.setSource(asElement(newVideo), "interlaced", frameOf(newVideo, 0.2));

    expect(pipeline.active).toBe(true);
    expect(upload).toHaveBeenCalledTimes(1);
    expect(upload.mock.calls[0].at(-1)).toBe(newVideo);
    expect(present).toHaveBeenCalledTimes(1);
  });

  it("keeps the last picture until the new source has a frame", () => {
    pipeline.setSource(asElement(newVideo), "interlaced");
    play(oldVideo, 2, 10);

    expect(pipeline.active).toBe(true);
    expect(upload).not.toHaveBeenCalled();
    expect(present).not.toHaveBeenCalled();

    newVideo.deliverFrame(0);

    expect(upload.mock.calls.map((call) => call.at(-1))).toEqual([newVideo]);
    expect(present).toHaveBeenCalledTimes(1);
  });

  it("never draws a field or history of the old source after the change", () => {
    // Leaves two fields queued.
    oldVideo.deliverFrame(0.4);
    const oldTextures = new Set(upload.mock.calls);
    expect(oldTextures.size).toBe(1);
    vi.clearAllMocks();

    pipeline.setSource(asElement(newVideo), "interlaced");
    clock.tick(500);
    clock.tick(520);
    expect(present).not.toHaveBeenCalled();

    play(newVideo, 5);
    const historyLengths = filterRender.mock.calls.map(([, textures]) => textures.length);
    expect(historyLengths.slice(0, 2)).toEqual([1, 1]);
    expect(Math.max(...historyLengths)).toBe(3);
    for (const [, textures, { spatialOnly }] of filterRender.mock.calls) {
      expect(spatialOnly).toBe(textures.length < 3);
    }
  });

  it("applies the scan type of the new source without waiting for media info", () => {
    pipeline.setSource(asElement(newVideo), "progressive", frameOf(newVideo, 0));
    play(newVideo, 3, 1);
    expect(filterRender).not.toHaveBeenCalled();

    pipeline.setSource(asElement(oldVideo), "interlaced", frameOf(oldVideo, 0.4));
    expect(filterRender).toHaveBeenCalledTimes(1);
  });

  it("redraws the paused new source when a setting changes", () => {
    pipeline.setSource(asElement(newVideo), "interlaced", frameOf(newVideo, 0));
    newVideo.paused = true;
    vi.clearAllMocks();

    pipeline.setPictureEnhancementEnabled(false);
    expect(present).toHaveBeenCalledTimes(1);
    expect(upload).not.toHaveBeenCalled();

    pipeline.setAutoDeinterlaceEnabled(false);
    expect(pipeline.active).toBe(false);
    pipeline.setPictureEnhancementEnabled(true);
    expect(pipeline.active).toBe(true);
    expect(upload.mock.calls.map((call) => call.at(-1))).toEqual([newVideo]);
  });

  it("does not carry the scan type over to a source without one", () => {
    pipeline.setSource(asElement(newVideo));
    play(newVideo, 3);
    expect(filterRender).not.toHaveBeenCalled();
  });

  it("reuses programs and storage across same-size switches, reloads and seeks", () => {
    pipeline.setSource(asElement(newVideo), "interlaced", frameOf(newVideo, 0));
    play(newVideo, 5, 1);

    pipeline.setSource(asElement(newVideo));
    unload(newVideo);
    pipeline.setScanType("interlaced");
    Object.assign(newVideo, { readyState: 4, videoWidth: 768, videoHeight: 576 });
    newVideo.dispatchEvent(new Event("resize"));
    play(newVideo, 5);

    newVideo.dispatchEvent(new Event("seeking"));
    newVideo.dispatchEvent(new Event("seeked"));
    play(newVideo, 5, 100);

    expect(initProgram).not.toHaveBeenCalled();
    expect(allocate).not.toHaveBeenCalled();
    expect(release).not.toHaveBeenCalled();
  });

  it("reallocates when the raster changes", () => {
    newVideo.frameWidth = 1920;
    newVideo.frameHeight = 1080;
    pipeline.setSource(asElement(newVideo), "interlaced", frameOf(newVideo, 0));
    play(newVideo, 5, 1);

    // Four ring textures and the stage target.
    expect(allocate).toHaveBeenCalledTimes(5);
    expect(release).toHaveBeenCalledTimes(5);
  });

  it("keeps the picture through a reload and ignores a frame of the unloaded media", () => {
    pipeline.setSource(asElement(oldVideo));
    unload(oldVideo);
    oldVideo.deliverFrame(0.44);

    expect(pipeline.active).toBe(true);
    expect(present).not.toHaveBeenCalled();
  });

  it("drops the held picture when the new stream has no video or fails", () => {
    pipeline.setSource(asElement(oldVideo));
    unload(oldVideo);
    // WebKit reports no size yet when a stream with video reaches this event.
    oldVideo.readyState = 1;
    oldVideo.dispatchEvent(new Event("loadedmetadata"));
    expect(pipeline.active).toBe(true);
    oldVideo.readyState = 2;
    oldVideo.dispatchEvent(new Event("loadeddata"));
    expect(pipeline.active).toBe(false);

    pipeline.setSource(asElement(newVideo), "progressive", frameOf(newVideo, 0));
    expect(pipeline.active).toBe(true);
    pipeline.dropHeldPicture();
    expect(pipeline.active).toBe(true);
    pipeline.setSource(asElement(newVideo));
    pipeline.dropHeldPicture();
    expect(pipeline.active).toBe(false);
  });

  it("hands over to raw video above the render gate and releases storage", () => {
    pipeline.releaseCanvas();
    expect(canvas.width).toBe(768);
    Object.assign(newVideo, { frameWidth: 3840, frameHeight: 2160, videoWidth: 3840, videoHeight: 2160 });
    pipeline.setSource(asElement(newVideo));
    expect(pipeline.active).toBe(true);

    newVideo.deliverFrame(0);

    expect(pipeline.active).toBe(false);
    expect(release).toHaveBeenCalled();
    expect(upload).not.toHaveBeenCalled();
    pipeline.releaseCanvas();
    expect(canvas.width).toBe(1);

    pipeline.setSource(asElement(oldVideo), "interlaced", frameOf(oldVideo, 0.4));
    expect(pipeline.active).toBe(true);
    expect(canvas.width).toBe(768);
    expect(present).toHaveBeenCalledTimes(1);
  });
});

describe("frame callbacks after a window change", () => {
  let pipeline: VideoRenderPipeline;
  let video: TestVideo;
  let clock: TestWindow;
  /** Media time of the frame on screen, in seconds. */
  let shown = 0;

  beforeEach(() => {
    vi.clearAllMocks();
    clock = new TestWindow();
    vi.stubGlobal("HTMLVideoElement", TestVideo);
    vi.stubGlobal("HTMLMediaElement", { HAVE_METADATA: 1, HAVE_CURRENT_DATA: 2 });
    vi.stubGlobal("window", clock);
    vi.stubGlobal(
      "VideoFrame",
      class {
        timestamp = Math.round(shown * 1e6);
        visibleRect = { width: 720, height: 576 };
        close() {}
      },
    );
    video = new TestVideo();
    video.paused = false;
    video.readyState = 4;
    pipeline = createPipeline(video);
    pipeline.setScanType("progressive");
    shown = 0;
    video.deliverFrame(0, 0);
    vi.clearAllMocks();
  });

  afterEach(() => {
    pipeline.destroy();
    vi.unstubAllGlobals();
  });

  /** Show 25 fps video for `frames` frames, with or without frame callbacks. */
  function play(frames: number, callbacks: boolean): void {
    for (let i = 0; i < frames; i++) {
      shown += 0.04;
      if (callbacks) video.deliverFrame(shown);
      clock.tick(shown * 1000);
      clock.tick(shown * 1000 + 20);
    }
  }

  it("draws every frame once when callbacks have stopped", () => {
    pipeline.handleWindowChange();
    clock.tick(1);
    play(5, false);
    vi.clearAllMocks();

    play(10, false);
    expect(upload).toHaveBeenCalledTimes(10);
    expect(present).toHaveBeenCalledTimes(10);
  });

  it("does not draw frames twice while callbacks arrive", () => {
    pipeline.handleWindowChange();
    clock.tick(1);
    play(10, true);
    expect(upload).toHaveBeenCalledTimes(10);
  });

  it("returns to callbacks when new media is loaded", () => {
    pipeline.handleWindowChange();
    clock.tick(1);
    play(5, false);
    pipeline.setSource(video as unknown as HTMLVideoElement, "progressive");
    vi.clearAllMocks();

    play(5, false);
    expect(upload).not.toHaveBeenCalled();
    play(5, true);
    expect(upload).toHaveBeenCalledTimes(5);
  });
});
