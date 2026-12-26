import "./filters/bwdif";
import type { PlayerRenderState, PlayerVideoScan } from "../types";
import Log from "../utils/logger";
import { isRenderResolutionEligible, type RenderStageName, type SourceFrame, VideoRenderer } from "./renderer";

export type { SourceFrame } from "./renderer";

const TAG = "VideoRenderPipeline";

export interface VideoRenderPipeline {
  setAutoDeinterlaceEnabled(enabled: boolean): void;
  setPictureEnhancementEnabled(enabled: boolean): void;
  /**
   * Render a new stream from `video`; call when another element takes over and before the
   * current one loads something else. The output stays as it is until the stream has a
   * frame. Pass its latest `frame` if it already has one, to show it immediately.
   */
  setSource(video: HTMLVideoElement, scan?: PlayerVideoScan, frame?: SourceFrame): void;
  /** Apply scan metadata of the current source; call when media-info updates. */
  setScan(scan?: PlayerVideoScan): void;
  /** Stop showing the previous stream's picture; call when the new stream cannot be played. */
  dropHeldPicture(): void;
  /**
   * Show the raw video and request no frame callbacks from it. Suspend before the video
   * moves to another window and resume once it is back: Chromium stops reporting frames
   * for good when the window that should have run a callback closes first.
   */
  setSuspended(suspended: boolean): void;
  /** Free the buffer of an inactive canvas; call once the page has hidden it. */
  releaseCanvas(): void;
  /** True while the WebGL canvas is the visible video output. */
  readonly active: boolean;
  destroy(): void;
}

export function isVideoRenderSupported(): boolean {
  return VideoRenderer.isSupported();
}

/**
 * Wires the WebGL renderer to the player's canvas and its current source video.
 *
 * The renderer runs only while the decoded frame size is inside the SD/HD render
 * gate AND the pipeline would do more than reproduce the raw video: either
 * picture enhancement is on, or auto deinterlacing is on and metadata declared
 * interlaced scan. Eligible interlaced frames then use bwdif in the declared field
 * order (TFF if unknown); otherwise the source frame is presented directly.
 * Larger frames, both features disabled, suspension, WebGL failures, or missing
 * rVFC support all fall back to the raw video element by reporting active = false.
 */
export function createVideoRenderPipeline(
  canvas: HTMLCanvasElement,
  onStateChange?: (state: PlayerRenderState) => void,
): VideoRenderPipeline {
  if (!VideoRenderer.isSupported()) {
    Log.i(TAG, "requestVideoFrameCallback unavailable; WebGL video rendering disabled");
    return {
      setAutoDeinterlaceEnabled() {},
      setPictureEnhancementEnabled() {},
      setSource() {},
      setScan() {},
      dropHeldPicture() {},
      setSuspended() {},
      releaseCanvas() {},
      get active() {
        return false;
      },
      destroy() {},
    };
  }

  let autoDeinterlaceEnabled = true;
  let pictureEnhancementEnabled = true;
  let source: HTMLVideoElement | null = null;
  let active = false;
  let destroyed = false;
  let suspended = false;
  let renderRunning = false;
  let scanType: PlayerVideoScan["scanType"];
  let currentStage: RenderStageName = "passthrough";
  let lastEligibility: boolean | null = null;
  let serializedState = "";

  const publishState = () => {
    const state: PlayerRenderState = {
      active,
      deinterlacing: active && currentStage === "bwdif",
    };
    const nextSerializedState = JSON.stringify(state);
    if (nextSerializedState === serializedState) return;
    serializedState = nextSerializedState;
    onStateChange?.(state);
  };

  const setActive = (nextActive: boolean) => {
    if (active === nextActive) return;
    active = nextActive;
    publishState();
  };

  const setCurrentStage = (nextStage: RenderStageName) => {
    if (currentStage === nextStage) return;
    currentStage = nextStage;
    publishState();
  };

  const desiredStage = (): RenderStageName =>
    autoDeinterlaceEnabled && scanType === "interlaced" ? "bwdif" : "passthrough";

  const renderer = new VideoRenderer(
    canvas,
    () => {
      if (destroyed) return;
      renderRunning = false;
      setCurrentStage("passthrough");
      setActive(false);
    },
    () => {
      if (destroyed) return;
      Log.i(TAG, "WebGL context restored; re-establishing video render pipeline");
      apply();
    },
  );
  renderer.setPictureEnhancementEnabled(pictureEnhancementEnabled);

  renderer.onFrameSizeChange = () => {
    if (destroyed) return;
    apply();
  };

  const applyRenderStage = () => {
    const stage = desiredStage();
    if (renderer.setStage(stage)) {
      setCurrentStage(stage);
      return;
    }

    if (stage === "bwdif") {
      Log.w(TAG, "Falling back to passthrough after bwdif stage setup failed");
      renderer.setStage("passthrough");
      setCurrentStage("passthrough");
    }
  };

  const startRenderChain = () => {
    if (renderRunning || destroyed) return;

    const stage = desiredStage();
    if (!renderer.start(stage)) {
      if (stage !== "passthrough" && renderer.start("passthrough")) {
        setCurrentStage("passthrough");
      } else {
        setCurrentStage("passthrough");
        setActive(false);
        return;
      }
    } else {
      setCurrentStage(stage);
    }

    renderRunning = true;
    setActive(true);
  };

  const stopRenderChain = () => {
    if (!renderRunning) {
      setActive(false);
      return;
    }
    renderRunning = false;
    renderer.stop();
    setCurrentStage("passthrough");
    setActive(false);
  };

  const apply = () => {
    if (suspended) {
      stopRenderChain();
      return;
    }
    const { width, height } = renderer.frameSize;
    // Nothing to decide on yet: keep showing the previous picture.
    if (!source || !width || !height) return;
    const video = source;
    const eligible =
      isRenderResolutionEligible(width, height) && isRenderResolutionEligible(video.videoWidth, video.videoHeight);
    if (eligible !== lastEligibility) {
      if (eligible) Log.i(TAG, `Render gate enabled for ${width}x${height}`);
      else {
        Log.i(
          TAG,
          `Render gate disabled for ${width}x${height} (${video.videoWidth}x${video.videoHeight} display); falling back to raw video`,
        );
      }
      lastEligibility = eligible;
    }

    // Passthrough with no enhancement only reproduces the raw video, so treat that
    // case like an ineligible resolution and fall back to the raw <video> element.
    const pipelineUseful = (autoDeinterlaceEnabled && scanType === "interlaced") || pictureEnhancementEnabled;
    if (!eligible || !pipelineUseful) {
      stopRenderChain();
      return;
    }

    if (!renderRunning) {
      startRenderChain();
      return;
    }

    applyRenderStage();
    setActive(true);
  };

  // A stream without video never delivers a frame that would replace the held picture.
  // At loadedmetadata it is too early to tell: WebKit does not know the size of a video yet.
  const handleLoadedData = () => {
    if (source?.videoWidth === 0) stopRenderChain();
  };

  return {
    setSource(video, scan, frame) {
      if (video !== source) {
        source?.removeEventListener("loadeddata", handleLoadedData);
        video.addEventListener("loadeddata", handleLoadedData);
        source = video;
      }
      scanType = scan?.scanType;
      renderer.setSource(video, scan?.fieldOrder, frame);
      if (frame) {
        apply();
        renderer.showCurrentFrame();
      } else if (video.readyState >= HTMLMediaElement.HAVE_CURRENT_DATA) {
        handleLoadedData();
      }
    },
    setAutoDeinterlaceEnabled(next: boolean) {
      if (autoDeinterlaceEnabled === next) return;
      autoDeinterlaceEnabled = next;
      apply();
      publishState();
    },
    setPictureEnhancementEnabled(next: boolean) {
      if (pictureEnhancementEnabled === next) return;
      pictureEnhancementEnabled = next;
      renderer.setPictureEnhancementEnabled(next);
      apply();
    },
    setScan(scan) {
      renderer.setFieldOrder(scan?.fieldOrder);
      const next = scan?.scanType;
      if (scanType === next) return;
      scanType = next;
      if (next === "interlaced") Log.i(TAG, "Interlaced metadata; enabling bwdif when auto deinterlace is on");
      apply();
      publishState();
    },
    dropHeldPicture() {
      if (!renderer.frameSize.width) stopRenderChain();
    },
    setSuspended(next) {
      if (suspended === next) return;
      suspended = next;
      renderer.setSuspended(next);
      apply();
    },
    releaseCanvas: () => renderer.releaseCanvas(),
    get active() {
      return active;
    },
    destroy() {
      destroyed = true;
      source?.removeEventListener("loadeddata", handleLoadedData);
      renderer.destroy();
    },
  };
}
