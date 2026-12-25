import Log from "../utils/logger";
import { TemporalDenoiser } from "./denoise";
import { createFilter, type RenderParams, type VideoFilter } from "./filters/types";
import { FrameTimeline } from "./frame-timeline";
import { FsrPresenter } from "./fsr";
import { PassthroughPresenter, type Presenter } from "./presenters";

const TAG = "VideoRenderer";

/** WebGL video rendering targets SD/HD broadcast frames; larger frames are gated out. */
const GATE_MAX_WIDTH = 1920;
const GATE_MAX_HEIGHT = 1088;

/** `"passthrough"` means no GL source stage: the uploaded frame texture is presented directly. */
export type RenderStageName = "passthrough" | "bwdif";

/** Whether a frame size falls within the SD/HD WebGL render gate. */
export function isRenderResolutionEligible(width: number, height: number): boolean {
  return width > 0 && width <= GATE_MAX_WIDTH && height > 0 && height <= GATE_MAX_HEIGHT;
}

/**
 * Safety ceiling for the enhanced canvas backing store, so a very large
 * display rect (or a stray devicePixelRatio) cannot push the per-frame
 * EASU+RCAS cost past what a 4K display already asks for.
 */
const MAX_UPSCALE_WIDTH = 3840;
const MAX_UPSCALE_HEIGHT = 2160;

/** A frame that stays unreported for this long means that frame callbacks no longer arrive. */
const LOST_CALLBACK_MS = 100;

/** What a source's latest frame callback reported. */
export type SourceFrame = Pick<VideoFrameCallbackMetadata, "width" | "height" | "mediaTime">;

interface RenderTarget {
  fbo: WebGLFramebuffer;
  texture: WebGLTexture;
  width: number;
  height: number;
}

interface PendingField {
  /** `frameSerial` of the frame this field belongs to. */
  frame: number;
  field: 0 | 1;
  /** Time of the animation frame that should draw it. */
  presentAt: DOMHighResTimeStamp;
}

/**
 * WebGL2 render loop. It pulls decoded frames from its source <video> via
 * requestVideoFrameCallback, uploads them into a history ring, runs the active
 * source stage (`bwdif`, or nothing when `passthrough` — the uploaded frame
 * texture is used as-is) and temporal denoising, then presents to the canvas
 * (FSR 1 EASU+RCAS upscale when enhancement sized the canvas to the display,
 * plain blit otherwise).
 *
 * Passthrough frames are drawn as they arrive. In the bwdif stage arrival and
 * presentation are decoupled: a frame queues its two fields (top field first) at
 * evenly spaced times on a smoothed timeline, and a requestAnimationFrame clock
 * draws each on the vsync nearest its time. Drawing on arrival instead would pass
 * the browser's uneven frame delivery on to the screen, and a frame that comes
 * early would replace the previous frame's second field before it was shown.
 *
 * The source can change at any time (`setSource`). Until the new source has a
 * frame, the canvas keeps the last picture, and GL storage is kept for reuse; it is
 * reallocated only when a size changes and released by `stop`.
 */
export class VideoRenderer {
  private video: HTMLVideoElement | null = null;
  private readonly canvas: HTMLCanvasElement;
  private gl: WebGL2RenderingContext | null = null;
  private maxTextureSize = MAX_UPSCALE_WIDTH;
  /** Active source-stage filter; compiled filters remain cached while inactive. */
  private stageFilter: VideoFilter | null = null;
  /** Context-bound source-stage programs, compiled at most once per context. */
  private readonly stageFilterCache = new Map<RenderStageName, VideoFilter>();
  /** Stage programs that failed to initialise are not retried until context restoration. */
  private readonly stageFilterInitFailures = new Set<RenderStageName>();
  private stageTarget: RenderTarget | null = null;
  /** Ring of frame textures: [0] = newest, [1..] = history (most recent first). */
  private textures: WebGLTexture[] = [];
  /** Leading ring textures that hold frames of the current picture sequence; the rest is spare storage. */
  private validFrames = 0;
  private rvfcHandle = 0;
  /** Animation frame that checks for frames without a callback; see `handleWindowChange`. */
  private pollHandle = 0;
  private pollWindow: Window | null = null;
  /** `VideoFrame` timestamp of the last frame seen by the check. */
  private polledTimestamp: number | null = null;
  private unreportedSince = -1;
  private callbacksLost = false;
  private running = false;
  private destroyed = false;
  /**
   * Decoded media pixels, before the sample aspect ratio is applied for display.
   * Zero until the current source reports a frame.
   */
  private frameWidth = 0;
  private frameHeight = 0;
  /** The source's display size at its latest frame. */
  private displayWidth = 0;
  private displayHeight = 0;
  private contextLost = false;
  private stageName: RenderStageName = "passthrough";
  private readonly onContextLost?: () => void;
  private readonly onContextRestored?: () => void;

  private passthroughPresenter: PassthroughPresenter | null = null;
  private passthroughInitFailed = false;
  private denoiser: TemporalDenoiser | null = null;
  /** FSR (EASU+RCAS) upscale presenter for the enhancement path. */
  private upscalePresenter: Presenter | null = null;
  private pictureEnhancementEnabled = true;
  private enhancementInitFailed = false;
  /** Last uploaded frame size; enables texSubImage2D on subsequent uploads. */
  private uploadedWidth = 0;
  private uploadedHeight = 0;

  /** Counts uploaded frames; a pending field finds its textures by its frame's age. */
  private frameSerial = 0;
  /** Fields awaiting presentation, oldest first. */
  private pendingFields: PendingField[] = [];
  private readonly timeline = new FrameTimeline();
  private presentClockHandle = 0;
  /** Window whose requestAnimationFrame drives the presentation clock. */
  private presentClockWindow: Window | null = null;
  private lastPresentClockTs = -1;
  /** Recent deltas between presentation clock ticks, for refresh estimation. */
  private refreshDeltasMs: number[] = [];
  private refreshIntervalMs = 1000 / 60;

  private resizeObserver: ResizeObserver | null = null;
  private observedSizeEl: HTMLElement | null = null;
  /**
   * Document the current observer was constructed in. Used to detect cross-document
   * re-parenting (Document Picture-in-Picture moves the whole player surface into a
   * floating window) — the observed element and the canvas move together, so they can't
   * detect the change between themselves; the observer's own document can.
   */
  private observerDoc: Document | null = null;
  /**
   * Latest **device-pixel** content size of the sized container; null until first
   * measured. Stored in device pixels so the per-frame path needs no DPR read.
   */
  private cachedDisplaySize: { width: number; height: number } | null = null;
  /**
   * Whether the current `resizeObserver` is actually observing `device-pixel-content-box`.
   * Safari doesn't recognize that box option as a valid enum value and throws a TypeError
   * from `observe()` instead of ignoring it, so `ensureSizeObserved` falls back to
   * `content-box` there and `handleResize` must convert CSS px to device px itself.
   */
  private usesDevicePixelBox = true;

  /** Re-evaluate the render gate when decoded dimensions become known or change. */
  onFrameSizeChange: (() => void) | null = null;

  private readonly handleContextLost = (event: Event) => {
    event.preventDefault();
    this.contextLost = true;
    this.cancelFrameCallbacks();
    this.running = false;
    this.forgetGlResources();
    Log.w(TAG, "WebGL context lost");
    this.onContextLost?.();
  };

  private readonly handleContextRestored = () => {
    Log.i(TAG, "WebGL context restored");
    this.contextLost = false;
    this.forgetGlResources();
    this.onContextRestored?.();
    this.scheduleFrame();
  };

  /** Forget earlier frames, and the pace they set, but keep their storage. */
  private readonly handleDiscontinuity = () => {
    this.clearPendingFields();
    this.timeline.reset();
    this.validFrames = 0;
    this.denoiser?.reset();
    this.lastMediaTime = -1;
  };

  private readonly handleSeeked = () => this.primeCanvas();

  /** The next frame may have another size. Its callback decides; until then the output stays as it is. */
  private readonly handleEmptied = () => {
    this.setFrameSize(0, 0);
    this.handleDiscontinuity();
    this.scheduleFrame();
  };

  private readonly handleVideoResize = () => {
    const video = this.video;
    // The event can arrive after the first frame of the new size.
    if (video && video.videoWidth === this.displayWidth && video.videoHeight === this.displayHeight) return;
    this.handleEmptied();
  };

  constructor(canvas: HTMLCanvasElement, onContextLost?: () => void, onContextRestored?: () => void) {
    this.canvas = canvas;
    this.onContextLost = onContextLost;
    this.onContextRestored = onContextRestored;
    canvas.addEventListener("webglcontextlost", this.handleContextLost);
    canvas.addEventListener("webglcontextrestored", this.handleContextRestored);
  }

  /**
   * Render a new stream, from another element or from the same one. `frame` is the
   * element's latest frame, when it already has one.
   */
  setSource(video: HTMLVideoElement, frame?: SourceFrame): void {
    this.cancelFrameCallbacks();
    // Loading media makes the element's frame callbacks work again.
    this.stopFramePolling();
    if (video !== this.video) {
      this.detachSource();
      this.video = video;
      video.addEventListener("seeking", this.handleDiscontinuity);
      video.addEventListener("emptied", this.handleEmptied);
      video.addEventListener("resize", this.handleVideoResize);
      video.addEventListener("seeked", this.handleSeeked);
    }
    this.handleDiscontinuity();
    this.frameDurationEstimateMs = 40;
    this.setFrameSize(frame?.width ?? 0, frame?.height ?? 0);
    if (frame) this.lastMediaTime = frame.mediaTime;
    // Learn the raster even while processing is disabled. A later paused
    // toggle can then upload it without guessing from videoWidth/videoHeight,
    // which include sample-aspect-ratio scaling on anamorphic broadcasts.
    this.scheduleFrame();
  }

  /**
   * Call after the player has moved to another window. Chromium runs frame callbacks in
   * the animation frame of the document that held the video when the frame came. If that
   * is a Picture-in-Picture window that closes first, the element never reports a frame
   * again until it loads new media. So check that callbacks still arrive, and take
   * frames from the animation clock if they do not.
   */
  handleWindowChange(): void {
    this.stopFramePolling();
    if (typeof VideoFrame === "undefined" || !this.video) return;
    this.pollWindow = this.canvas.ownerDocument.defaultView ?? window;
    this.pollHandle = this.pollWindow.requestAnimationFrame(this.pollFrame);
  }

  private stopFramePolling(): void {
    this.pollWindow?.cancelAnimationFrame(this.pollHandle);
    this.pollWindow = null;
    this.polledTimestamp = null;
    this.unreportedSince = -1;
    this.callbacksLost = false;
  }

  private readonly pollFrame = (now: DOMHighResTimeStamp) => {
    const video = this.video;
    if (!video || !this.pollWindow) return;
    this.pollHandle = this.pollWindow.requestAnimationFrame(this.pollFrame);
    if (video.readyState < HTMLMediaElement.HAVE_CURRENT_DATA) return;

    const frame = new VideoFrame(video);
    const { timestamp, visibleRect } = frame;
    frame.close();
    this.polledTimestamp ??= timestamp;
    if (timestamp === this.polledTimestamp || !visibleRect) return;
    if (!this.callbacksLost) {
      if (this.unreportedSince < 0) this.unreportedSince = now;
      if (now - this.unreportedSince < LOST_CALLBACK_MS) return;
      this.callbacksLost = true;
      Log.w(TAG, "Video frame callbacks stopped after a window change; following the animation clock");
    }
    this.polledTimestamp = timestamp;
    // Chromium slows down an invisible video that nobody has requested frames of for a second.
    if (this.rvfcHandle) video.cancelVideoFrameCallback(this.rvfcHandle);
    this.rvfcHandle = 0;
    this.scheduleFrame();
    this.handleFrame(now, { width: visibleRect.width, height: visibleRect.height, mediaTime: timestamp / 1e6 });
  };

  private detachSource(): void {
    const video = this.video;
    if (!video) return;
    video.removeEventListener("seeking", this.handleDiscontinuity);
    video.removeEventListener("emptied", this.handleEmptied);
    video.removeEventListener("resize", this.handleVideoResize);
    video.removeEventListener("seeked", this.handleSeeked);
    this.video = null;
  }

  private setFrameSize(width: number, height: number): void {
    this.frameWidth = width;
    this.frameHeight = height;
    this.displayWidth = width ? (this.video?.videoWidth ?? 0) : 0;
    this.displayHeight = height ? (this.video?.videoHeight ?? 0) : 0;
  }

  /** Size of the source's latest frame; zero until it has one. */
  get frameSize(): { width: number; height: number } {
    return { width: this.frameWidth, height: this.frameHeight };
  }

  /** Whether this environment can run the renderer at all. */
  static isSupported(): boolean {
    return typeof HTMLVideoElement !== "undefined" && "requestVideoFrameCallback" in HTMLVideoElement.prototype;
  }

  /** Toggle post-stage picture enhancement without rebuilding the media pipeline. */
  setPictureEnhancementEnabled(enabled: boolean): void {
    if (this.pictureEnhancementEnabled === enabled) return;
    this.pictureEnhancementEnabled = enabled;
    this.clearPendingFields();
    this.denoiser?.reset();
    if (!enabled) this.releaseEnhancementTargets();
    this.primeCanvas();
  }

  /** Switch the source stage while keeping the frame loop running. */
  setStage(stageName: RenderStageName): boolean {
    const stageFilterReady =
      stageName === "passthrough" ? this.stageFilter === null : this.stageFilter?.name === stageName;
    if (this.stageName === stageName && (!this.running || stageFilterReady)) return true;

    const previousStageName = this.stageName;
    this.stageName = stageName;
    if (!this.running) return true;

    if (!this.ensureStageFilter(stageName)) {
      this.stageName = previousStageName;
      return false;
    }
    this.handleDiscontinuity();
    this.primeCanvas();
    Log.i(TAG, `Render stage switched to '${stageName}'`);
    return true;
  }

  /** Start the frame loop with the given source stage. Safe to call repeatedly. */
  start(stageName: RenderStageName = this.stageName): boolean {
    if (this.running) {
      if (!this.setStage(stageName)) return false;
      this.primeCanvas();
      return true;
    }

    this.stageName = stageName;

    const gl = this.ensureContext();
    if (!gl) return false;

    if (!this.ensurePassthroughPresenter() || !this.ensureStageFilter(stageName)) {
      this.releaseStreamResources();
      return false;
    }

    this.running = true;
    this.primeCanvas();
    this.scheduleFrame();
    Log.i(TAG, `Frame loop started (stage '${stageName}')`);
    return true;
  }

  /** Stop the loop and release per-run GL resources. The canvas keeps its last frame. */
  stop(): void {
    if (!this.running) return;
    this.running = false;
    this.cancelFrameCallbacks();
    this.releaseStreamResources();
    // Retain one metadata callback for raw playback; only an active renderer
    // keeps a continuous frame loop. Source resize/emptied events re-arm it.
    this.scheduleFrame();
    Log.i(TAG, "Stopped");
  }

  /** Draw the source's current frame now unless it has been drawn already. */
  showCurrentFrame(): void {
    if (this.validFrames === 0) this.primeCanvas();
  }

  /** Drop the canvas's picture and its buffer, unless the loop is drawing to it. */
  releaseCanvas(): void {
    if (!this.running) this.resizeCanvas(1, 1);
  }

  destroy(): void {
    this.destroyed = true;
    if (this.running) {
      this.stop();
    } else {
      this.cancelFrameCallbacks();
      this.releaseStreamResources();
    }
    this.destroyContextResources();
    this.canvas.removeEventListener("webglcontextlost", this.handleContextLost);
    this.canvas.removeEventListener("webglcontextrestored", this.handleContextRestored);
    this.stopFramePolling();
    this.detachSource();
    this.resizeObserver?.disconnect();
    this.resizeObserver = null;
    this.observedSizeEl = null;
    this.observerDoc = null;
    this.cachedDisplaySize = null;
    this.gl = null;
  }

  private ensureContext(): WebGL2RenderingContext | null {
    if (this.gl && !this.contextLost) return this.gl;
    if (this.contextLost) return null;
    const gl = this.canvas.getContext("webgl2", {
      alpha: false,
      antialias: false,
      depth: false,
      stencil: false,
      preserveDrawingBuffer: false,
      powerPreference: "low-power",
    });
    if (!gl) {
      Log.e(TAG, "WebGL2 not available");
      return null;
    }
    this.gl = gl;
    this.maxTextureSize = gl.getParameter(gl.MAX_TEXTURE_SIZE) as number;
    return gl;
  }

  private ensurePassthroughPresenter(): boolean {
    if (this.passthroughPresenter) return true;
    if (this.passthroughInitFailed) return false;
    const gl = this.ensureContext();
    if (!gl) return false;
    const presenter = new PassthroughPresenter();
    try {
      presenter.init(gl);
    } catch (err) {
      Log.e(TAG, "Failed to init canvas presenter:", err);
      presenter.destroy(gl);
      this.passthroughInitFailed = true;
      return false;
    }
    this.passthroughPresenter = presenter;
    return true;
  }

  private ensureStageFilter(name: RenderStageName): boolean {
    if (name === "passthrough") {
      // No GL source stage needed: the uploaded frame texture is presented directly.
      this.stageFilter = null;
      return true;
    }
    if (this.stageFilter?.name === name) return true;
    const cached = this.stageFilterCache.get(name);
    if (cached) {
      this.stageFilter = cached;
      return true;
    }
    if (this.stageFilterInitFailures.has(name)) return false;
    const gl = this.ensureContext();
    if (!gl) return false;

    const filter = createFilter(name);
    if (!filter) {
      Log.e(TAG, `Unknown render filter '${name}'`);
      return false;
    }

    try {
      filter.init(gl);
    } catch (err) {
      Log.e(TAG, `Failed to init render filter '${name}':`, err);
      filter.destroy(gl);
      this.stageFilterInitFailures.add(name);
      return false;
    }

    this.stageFilterCache.set(name, filter);
    this.stageFilter = filter;
    return true;
  }

  /**
   * Lazily build the temporal denoiser and the upscale presenter. All
   * succeed or none are kept: a partial chain would silently change the look.
   *
   * The upscale presenter is FSR 1 (EASU+RCAS); if it fails to compile
   * (unsupported driver quirk, etc.) enhancement is disabled and the raw
   * passthrough presenter is used instead.
   */
  private ensureEnhancementResources(): boolean {
    if (this.enhancementInitFailed) return false;
    if (this.upscalePresenter) return true;
    const gl = this.ensureContext();
    if (!gl) return false;

    const denoiser = new TemporalDenoiser();
    const presenter: Presenter = new FsrPresenter();
    try {
      denoiser.init(gl);
      presenter.init(gl);

      this.denoiser = denoiser;
      this.upscalePresenter = presenter;
      Log.i(TAG, `Picture enhancement enabled (${presenter.name} upscale presenter active)`);
      return true;
    } catch (err) {
      Log.w(TAG, "Failed to init picture enhancement; using passthrough presenter:", err);
      denoiser.destroy(gl);
      presenter.destroy(gl);
      this.enhancementInitFailed = true;
      return false;
    }
  }

  /** Release large enhancement targets while retaining filters and presenter programs. */
  private releaseEnhancementTargets(): void {
    const gl = this.gl;
    if (gl && !this.contextLost) {
      this.denoiser?.releaseTransientResources(gl);
      this.upscalePresenter?.releaseTransientResources(gl);
    }
  }

  /** Release all textures/FBOs that depend on the picture size while keeping context-bound programs alive. */
  private releaseStreamResources(): void {
    this.stopPresentClock();
    this.pendingFields = [];

    this.releaseStageTarget();
    this.releaseEnhancementTargets();
    this.clearTextureRing();
    this.lastMediaTime = -1;
    this.frameDurationEstimateMs = 40;
    this.lastPresentClockTs = -1;
    this.refreshDeltasMs = [];
    this.refreshIntervalMs = 1000 / 60;
  }

  /** Permanently release every GL object owned by this renderer. Called only by destroy(). */
  private destroyContextResources(): void {
    const gl = this.gl;
    if (gl && !this.contextLost) {
      for (const filter of this.stageFilterCache.values()) filter.destroy(gl);
      this.passthroughPresenter?.destroy(gl);
      this.denoiser?.destroy(gl);
      this.upscalePresenter?.destroy(gl);
    }
    this.stageFilterCache.clear();
    this.stageFilterInitFailures.clear();
    this.stageFilter = null;
    this.passthroughPresenter = null;
    this.passthroughInitFailed = false;
    this.denoiser = null;
    this.upscalePresenter = null;
    this.enhancementInitFailed = false;
  }

  /** Drop all references to GL objects without deleting them (context is gone). */
  private forgetGlResources(): void {
    this.textures = [];
    this.validFrames = 0;
    this.timeline.reset();
    this.uploadedWidth = 0;
    this.uploadedHeight = 0;
    this.stageTarget = null;
    this.pendingFields = [];
    this.stageFilter = null;
    this.stageFilterCache.clear();
    this.stageFilterInitFailures.clear();
    this.passthroughPresenter = null;
    this.passthroughInitFailed = false;
    this.denoiser = null;
    this.upscalePresenter = null;
    this.enhancementInitFailed = false;
    this.lastMediaTime = -1;
    this.frameDurationEstimateMs = 40;
    this.lastPresentClockTs = -1;
    this.refreshDeltasMs = [];
    this.refreshIntervalMs = 1000 / 60;
  }

  private releaseStageTarget(): void {
    this.deleteRenderTarget(this.stageTarget);
    this.stageTarget = null;
  }

  private clearTextureRing(): void {
    // Without earlier pictures there is no pace to keep.
    this.timeline.reset();
    this.trimTextureRing(0);
    this.uploadedWidth = 0;
    this.uploadedHeight = 0;
  }

  private trimTextureRing(size: number): void {
    for (const texture of this.textures.splice(size)) {
      if (!this.contextLost) this.gl?.deleteTexture(texture);
    }
    this.validFrames = Math.min(this.validFrames, size);
  }

  private cancelFrameCallbacks(): void {
    if (this.rvfcHandle) {
      this.video?.cancelVideoFrameCallback(this.rvfcHandle);
      this.rvfcHandle = 0;
    }
    this.stopPresentClock();
    this.pendingFields = [];
  }

  private clearPendingFields(): void {
    this.pendingFields = [];
  }

  /**
   * Presentation clock: one requestAnimationFrame per display refresh while
   * playing. In the bwdif stage each tick draws the field whose time falls
   * nearest this vsync, so field flips always land on the vsync grid instead of
   * a timer's completion point.
   *
   * The clock runs in the window that currently holds the canvas. Document
   * Picture-in-Picture moves the player into another window with its own time origin,
   * and rVFC timestamps follow the video there; ticks from the original window would
   * make every second field look overdue and collapse 50i to 25p.
   */
  private startPresentClock(): void {
    const clockWindow = this.canvas.ownerDocument.defaultView ?? window;
    if (clockWindow !== this.presentClockWindow) {
      // Timestamps and refresh intervals of the previous window do not carry over.
      this.stopPresentClock();
      this.refreshDeltasMs = [];
      this.presentClockWindow = clockWindow;
    }
    if (this.presentClockHandle) return;
    this.presentClockHandle = clockWindow.requestAnimationFrame(this.presentClockTick);
  }

  private stopPresentClock(): void {
    if (!this.presentClockHandle) return;
    this.presentClockWindow?.cancelAnimationFrame(this.presentClockHandle);
    this.presentClockHandle = 0;
    this.lastPresentClockTs = -1;
  }

  private readonly presentClockTick = (now: DOMHighResTimeStamp) => {
    this.presentClockHandle = 0;
    if (!this.running || this.stageName !== "bwdif") {
      this.lastPresentClockTs = -1;
      return;
    }

    this.updateRefreshEstimate(now);

    // More than one field can be due on a slow display or after a stall: show the newest.
    const dueCount = this.pendingFields.filter(({ presentAt }) => presentAt <= now + this.refreshIntervalMs / 2).length;
    if (dueCount > 0) {
      const due = this.pendingFields.splice(0, dueCount)[dueCount - 1];
      this.drawField(due.field, this.frameSerial - due.frame);
    }

    // Keep ticking through playback even with no field queued: updateRefreshEstimate
    // needs a continuous stream of consecutive vsync deltas to hold a stable median
    // refresh interval, and that estimate is what aligns field flips to vsync. Only
    // present short bursts per frame would never accumulate enough clean samples.
    // Stop when idle so a paused/stalled video does not keep a rAF loop alive.
    if (this.pendingFields.length > 0 || !this.video?.paused) this.startPresentClock();
    else this.lastPresentClockTs = -1;
  };

  private updateRefreshEstimate(now: DOMHighResTimeStamp): void {
    if (this.lastPresentClockTs >= 0) {
      const delta = now - this.lastPresentClockTs;
      // Ignore gaps from throttling or a stalled queue; keep clean vsync deltas.
      if (delta > 2 && delta < 60) {
        this.refreshDeltasMs.push(delta);
        if (this.refreshDeltasMs.length > 30) this.refreshDeltasMs.shift();
        if (this.refreshDeltasMs.length >= 10) {
          const sorted = [...this.refreshDeltasMs].sort((a, b) => a - b);
          this.refreshIntervalMs = sorted[sorted.length >> 1];
        }
      }
    }
    this.lastPresentClockTs = now;
  }

  private primeCanvas(): void {
    if (!this.running || !this.video) return;
    if (this.video.readyState < HTMLMediaElement.HAVE_CURRENT_DATA) return;
    const gl = this.gl;
    const width = this.frameWidth;
    const height = this.frameHeight;
    if (!gl || this.contextLost || !isRenderResolutionEligible(width, height)) return;
    this.clearPendingFields();
    // Toggling a setting while paused must not push the same decoded frame
    // into bwdif's ring again or recursively denoise it as fresh evidence.
    this.denoiser?.reset();
    if (
      (this.validFrames === 0 || this.uploadedWidth !== width || this.uploadedHeight !== height) &&
      !this.uploadFrame(gl, width, height)
    )
      return;
    this.drawField(0);
  }

  private scheduleFrame(): void {
    if (this.destroyed || this.rvfcHandle || !this.video) return;
    this.rvfcHandle = this.video.requestVideoFrameCallback(this.handleFrameCallback);
  }

  private readonly handleFrameCallback: VideoFrameRequestCallback = (now, metadata) => {
    this.rvfcHandle = 0;
    this.stopFramePolling();
    this.handleFrame(now, metadata);
  };

  private readonly handleFrame = (now: DOMHighResTimeStamp, metadata: SourceFrame) => {
    // A frame presented just before its media was unloaded says nothing about the next stream.
    if (!this.video?.videoWidth) {
      this.scheduleFrame();
      return;
    }
    const sizeChanged = this.frameWidth !== metadata.width || this.frameHeight !== metadata.height;
    this.setFrameSize(metadata.width, metadata.height);
    if (sizeChanged) {
      this.handleDiscontinuity();
      this.onFrameSizeChange?.();
    }
    if (!this.running) return;
    // The size notification may have primed this frame, but rVFC can arrive
    // before HAVE_CURRENT_DATA and make primeCanvas skip it. Render that decoded
    // frame now instead of waiting for the next callback; do not upload/filter a
    // successfully primed frame twice.
    if (!sizeChanged || this.validFrames === 0) this.processFrame(now, metadata);
    this.scheduleFrame();
  };

  private processFrame(now: DOMHighResTimeStamp, metadata: SourceFrame): void {
    const gl = this.gl;
    if (!gl || !this.video || this.contextLost) return;

    const width = metadata.width;
    const height = metadata.height;
    if (!isRenderResolutionEligible(width, height)) return;

    if (this.lastMediaTime >= 0) {
      const deltaMs = (metadata.mediaTime - this.lastMediaTime) * 1000;
      if (deltaMs <= 0 || deltaMs > Math.max(100, this.frameDurationEstimateMs * 3)) {
        this.handleDiscontinuity();
      }
    }
    const frameDurationMs = this.frameDurationMs(metadata);

    const isFirstPicture = this.validFrames === 0;
    if (!this.uploadFrame(gl, width, height)) return;

    if (this.stageName !== "bwdif") {
      this.drawField(0);
      return;
    }

    const { paused, playbackRate } = this.video;
    const fieldDurationMs = frameDurationMs / 2 / (playbackRate || 1);
    // One field of delay leaves room for frames that arrive late.
    const presentAt = this.timeline.advance(now, metadata.mediaTime * 1000, playbackRate) + fieldDurationMs;
    if (isFirstPicture || paused) {
      this.clearPendingFields();
      this.drawField(0);
    } else {
      this.pendingFields.push({ frame: this.frameSerial, field: 0, presentAt });
    }
    if (!paused && frameDurationMs > 10) {
      this.pendingFields.push({ frame: this.frameSerial, field: 1, presentAt: presentAt + fieldDurationMs });
    }
    if (this.pendingFields.length > 0) this.startPresentClock();
  }

  private lastMediaTime = -1;
  private frameDurationEstimateMs = 40;

  /** Estimate the source frame duration from consecutive rVFC mediaTime values. */
  private frameDurationMs(metadata: SourceFrame): number {
    if (this.lastMediaTime >= 0) {
      const delta = (metadata.mediaTime - this.lastMediaTime) * 1000;
      if (delta > 10 && delta < 100) this.frameDurationEstimateMs = delta;
    }
    this.lastMediaTime = metadata.mediaTime;
    return this.frameDurationEstimateMs;
  }

  private createFrameTexture(gl: WebGL2RenderingContext, width: number, height: number): WebGLTexture | null {
    const texture = gl.createTexture();
    if (!texture) return null;
    gl.bindTexture(gl.TEXTURE_2D, texture);
    // Own the storage before importing video pixels. A texImage2D(video)
    // texture can alias a decoder surface that rejects texSubImage2D when
    // the next decoded frame arrives (Chromium/ANGLE Metal).
    gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGB8, width, height);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    return texture;
  }

  /** Upload the current video frame into the texture ring. Returns false on failure. */
  private uploadFrame(gl: WebGL2RenderingContext, width: number, height: number): boolean {
    if (!width || !height || !this.video) return false;

    if (this.uploadedWidth && (this.uploadedWidth !== width || this.uploadedHeight !== height)) {
      this.clearTextureRing();
      this.clearPendingFields();
      this.denoiser?.reset();
    }

    // One more than the filter reads, because the previous frame's fields can still be pending.
    const ringSize = this.stageFilter ? this.stageFilter.historyFrames + 2 : 1;
    // Release what only a previous stage needed.
    this.trimTextureRing(ringSize);
    if (!this.stageFilter) this.releaseStageTarget();
    const isNew = this.textures.length < ringSize;
    const target = isNew ? this.createFrameTexture(gl, width, height) : this.textures[this.textures.length - 1];
    if (!target) return false;

    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, target);
    try {
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, gl.RGB, gl.UNSIGNED_BYTE, this.video);
      this.uploadedWidth = width;
      this.uploadedHeight = height;
    } catch (err) {
      Log.w(TAG, "Frame texture upload failed:", err);
      if (isNew) gl.deleteTexture(target);
      return false;
    }
    if (!isNew) this.textures.pop();
    this.textures.unshift(target);
    this.validFrames = Math.min(this.validFrames + 1, ringSize);
    this.frameSerial++;
    // Fields of older frames have lost their history to this upload.
    this.pendingFields = this.pendingFields.filter(({ frame }) => frame >= this.frameSerial - 1);
    return true;
  }

  /** Render `field` of the frame uploaded `age` frames ago through the full chain and present it. */
  private drawField(field: 0 | 1, age = 0): void {
    const gl = this.gl;
    const stageFilter = this.stageFilter;
    const passthroughPresenter = this.passthroughPresenter;
    if (!gl || !this.video || !passthroughPresenter || this.contextLost) return;
    const end = Math.min(this.validFrames, age + (stageFilter?.historyFrames ?? 0) + 1);
    const textures = this.textures.slice(age, end);
    if (textures.length === 0) return;

    const width = this.uploadedWidth;
    const height = this.uploadedHeight;
    if (!width || !height) return;

    const displayWidth = this.video.videoWidth;
    const displayHeight = this.video.videoHeight;
    const enhancementReady = this.pictureEnhancementEnabled && this.ensureEnhancementResources();
    const desiredSize = enhancementReady
      ? this.desiredEnhancedCanvasSize(Math.max(width, displayWidth), Math.max(height, displayHeight))
      : { width: displayWidth, height: displayHeight };
    this.resizeCanvas(desiredSize.width, desiredSize.height);

    const spatialOnly = textures.length <= (stageFilter?.historyFrames ?? 0);
    // A framebuffer-rendered stage output is already in native orientation; the raw
    // video upload sampled directly (no stage filter) needs a Y-flip.
    const sourceFlipY = !stageFilter;
    const params: RenderParams = {
      width,
      height,
      keepField: field,
      isSecondField: field === 1,
      spatialOnly,
      flipY: sourceFlipY,
    };

    // No stage filter (plain passthrough) means the uploaded frame texture is already the
    // source: sampling it directly skips a redundant copy into an intermediate target.
    let sourceTexture: WebGLTexture;
    if (stageFilter) {
      const target = this.ensureStageTarget(gl, width, height);
      if (!target) return;
      gl.bindFramebuffer(gl.FRAMEBUFFER, target.fbo);
      gl.viewport(0, 0, width, height);
      stageFilter.render(gl, textures, params);
      sourceTexture = target.texture;
    } else {
      sourceTexture = textures[0];
    }

    if (enhancementReady && this.upscalePresenter && this.denoiser) {
      try {
        const enhanced = this.denoiser.render(gl, sourceTexture, width, height, sourceFlipY);
        gl.bindFramebuffer(gl.FRAMEBUFFER, null);
        gl.viewport(0, 0, desiredSize.width, desiredSize.height);
        this.upscalePresenter.present(gl, enhanced, width, height, desiredSize.width, desiredSize.height, false);
        return;
      } catch (err) {
        Log.w(TAG, "Picture enhancement render failed; falling back to canvas presenter:", err);
        this.enhancementInitFailed = true;
        this.denoiser.reset();
      }
    }

    this.resizeCanvas(displayWidth, displayHeight);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.viewport(0, 0, displayWidth, displayHeight);
    passthroughPresenter.present(gl, sourceTexture, width, height, displayWidth, displayHeight, sourceFlipY);
  }

  private resizeCanvas(width: number, height: number): void {
    if (this.canvas.width === width && this.canvas.height === height) return;
    this.canvas.width = width;
    this.canvas.height = height;
  }

  private desiredEnhancedCanvasSize(sourceWidth: number, sourceHeight: number): { width: number; height: number } {
    // Re-resolve when we have no cached size yet, the observed element detached, or the
    // player surface moved to a different document (Document Picture-in-Picture re-parents
    // it into a floating window) — detected by the observer's document diverging from the
    // canvas's current one. All checks are layout-free, so the steady-state per-frame path
    // never forces a layout.
    if (
      !this.cachedDisplaySize ||
      !this.observedSizeEl?.isConnected ||
      this.observerDoc !== this.canvas.ownerDocument
    ) {
      this.ensureSizeObserved();
    }
    const size = this.cachedDisplaySize; // already in device pixels
    if (!size) return { width: sourceWidth, height: sourceHeight };

    const width = Math.max(sourceWidth, Math.min(Math.round(size.width), MAX_UPSCALE_WIDTH, this.maxTextureSize));
    const height = Math.max(sourceHeight, Math.min(Math.round(size.height), MAX_UPSCALE_HEIGHT, this.maxTextureSize));
    return { width, height };
  }

  private readonly handleResize = (entries: ResizeObserverEntry[]) => {
    const entry = entries[entries.length - 1];
    if (!entry) return;

    let inlineSize: number;
    let blockSize: number;
    if (this.usesDevicePixelBox) {
      // `device-pixel-content-box` reports exact device pixels and tracks DPR automatically,
      // so no CSS-pixel × devicePixelRatio conversion is needed.
      const box = entry.devicePixelContentBoxSize?.[0];
      if (!box) return;
      inlineSize = box.inlineSize;
      blockSize = box.blockSize;
    } else {
      // Fallback for browsers without device-pixel-content-box support (e.g. Safari < 16.4):
      // `content-box` is reported in CSS pixels, so scale by DPR to match device pixels.
      const box = entry.contentBoxSize?.[0];
      if (!box) return;
      const dpr = this.observerDoc?.defaultView?.devicePixelRatio || 1;
      inlineSize = box.inlineSize * dpr;
      blockSize = box.blockSize * dpr;
    }

    // Keep the last nonzero size; ignore transient 0×0 (e.g. ancestor briefly hidden).
    if (inlineSize > 0 && blockSize > 0) {
      const prev = this.cachedDisplaySize;
      if (!prev || prev.width !== inlineSize || prev.height !== blockSize) {
        Log.i(TAG, `Display size changed to ${inlineSize}x${blockSize} (device px)`);
      }
      this.cachedDisplaySize = { width: inlineSize, height: blockSize };
      if (this.video?.paused && (!prev || prev.width !== inlineSize || prev.height !== blockSize)) {
        this.primeCanvas();
      }
    }
  };

  /**
   * Nearest ancestor that generates a sized box. Starts at the canvas's parent because
   * the canvas itself is display:none while the raw video is shown.
   */
  private resolveSizedAncestor(): HTMLElement | null {
    let el: HTMLElement | null = this.canvas.parentElement;
    while (el) {
      const rect = el.getBoundingClientRect();
      if (rect.width > 0 && rect.height > 0) return el;
      el = el.parentElement;
    }
    return null;
  }

  /**
   * Attach the observer to the sized container and seed the cache synchronously.
   * Does DOM work only until successfully attached (RO delivers updates thereafter),
   * so the per-frame path pays no layout cost in steady state.
   */
  private ensureSizeObserved(): void {
    const target = this.resolveSizedAncestor();
    if (!target) return;

    const targetDoc = target.ownerDocument;
    const targetWindow = targetDoc.defaultView;
    if (!targetWindow) return;

    // (Re)create the observer in the target's own window whenever it doesn't exist yet or
    // the target moved to a different document. ResizeObserver delivery is driven by the
    // rendering steps of the document its global belongs to, so an observer left behind in
    // the original document goes stale once the surface is re-parented into a Document
    // Picture-in-Picture window (or restored back out of one).
    if (!this.resizeObserver || this.observerDoc !== targetDoc) {
      this.resizeObserver?.disconnect();
      this.resizeObserver = new targetWindow.ResizeObserver(this.handleResize);
      this.observerDoc = targetDoc;
      this.observedSizeEl = null;
    }

    if (target !== this.observedSizeEl) {
      if (this.observedSizeEl) this.resizeObserver.unobserve(this.observedSizeEl);
      this.observedSizeEl = target;
      try {
        this.resizeObserver.observe(target, { box: "device-pixel-content-box" });
        this.usesDevicePixelBox = true;
      } catch {
        // Safari throws a TypeError for the "device-pixel-content-box" box option instead
        // of ignoring it — fall back to content-box (CSS px, converted in handleResize).
        Log.w(TAG, "device-pixel-content-box unsupported, falling back to content-box");
        this.usesDevicePixelBox = false;
        this.resizeObserver.observe(target, { box: "content-box" });
      }
    }

    // Seed synchronously so the current frame is correct before RO fires. getBoundingClientRect
    // is CSS px, so scale by DPR to match the device pixels the observer will report.
    const rect = target.getBoundingClientRect();
    if (rect.width > 0 && rect.height > 0) {
      const dpr = targetWindow.devicePixelRatio || 1;
      this.cachedDisplaySize = { width: rect.width * dpr, height: rect.height * dpr };
    }
  }

  private ensureStageTarget(gl: WebGL2RenderingContext, width: number, height: number): RenderTarget | null {
    if (this.stageTarget?.width === width && this.stageTarget.height === height) return this.stageTarget;
    this.deleteRenderTarget(this.stageTarget);
    this.stageTarget = this.createRenderTarget(gl, width, height);
    return this.stageTarget;
  }

  private createRenderTarget(gl: WebGL2RenderingContext, width: number, height: number): RenderTarget | null {
    const texture = gl.createTexture();
    if (!texture) return null;
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, width, height, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);

    const fbo = gl.createFramebuffer();
    if (!fbo) {
      gl.deleteTexture(texture);
      return null;
    }
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, texture, 0);
    const status = gl.checkFramebufferStatus(gl.FRAMEBUFFER);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    if (status !== gl.FRAMEBUFFER_COMPLETE) {
      gl.deleteFramebuffer(fbo);
      gl.deleteTexture(texture);
      return null;
    }

    return { fbo, texture, width, height };
  }

  private deleteRenderTarget(target: RenderTarget | null): void {
    if (!target || !this.gl || this.contextLost) return;
    this.gl.deleteFramebuffer(target.fbo);
    this.gl.deleteTexture(target.texture);
  }
}
