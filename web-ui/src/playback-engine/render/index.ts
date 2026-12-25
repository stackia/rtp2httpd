import "./filters/bwdif";
import type { PlayerRenderState, PlayerVideoScanType } from "../types";
import Log from "../utils/logger";
import { isRenderResolutionEligible, type RenderStageName, VideoRenderer } from "./renderer";

const TAG = "VideoRenderPipeline";

export interface VideoRenderPipeline {
  setAutoDeinterlaceEnabled(enabled: boolean): void;
  setPictureEnhancementEnabled(enabled: boolean): void;
  /** Apply codec/container scan-type metadata; call when media-info updates. */
  setScanType(scanType?: PlayerVideoScanType): void;
  /** Apply field order (BFF when false; unknown defaults to TFF). */
  setTopFieldFirst(topFieldFirst?: boolean): void;
  /** Forget source-specific state; call on channel/source switch. */
  reset(): void;
  /** True while the WebGL canvas is the visible video output. */
  readonly active: boolean;
  destroy(): void;
}

export function isVideoRenderSupported(): boolean {
  return VideoRenderer.isSupported();
}

/**
 * Wires the WebGL renderer to one video/canvas pair.
 *
 * The renderer runs only while the decoded frame size is inside the SD/HD render
 * gate AND the pipeline would do more than reproduce the raw video: either
 * picture enhancement is on, or auto deinterlacing is on and metadata declared
 * interlaced scan. Eligible interlaced frames then use bwdif with the reported
 * field order (TFF when unknown); otherwise the source frame is presented directly.
 * Larger frames, both features disabled, WebGL failures, or missing rVFC support
 * all fall back to the raw video element by reporting active = false.
 */
export function createVideoRenderPipeline(
  video: HTMLVideoElement,
  canvas: HTMLCanvasElement,
  onStateChange?: (state: PlayerRenderState) => void,
): VideoRenderPipeline {
  if (!VideoRenderer.isSupported()) {
    Log.i(TAG, "requestVideoFrameCallback unavailable; WebGL video rendering disabled");
    return {
      setAutoDeinterlaceEnabled() {},
      setPictureEnhancementEnabled() {},
      setScanType() {},
      setTopFieldFirst() {},
      reset() {},
      get active() {
        return false;
      },
      destroy() {},
    };
  }

  let autoDeinterlaceEnabled = true;
  let pictureEnhancementEnabled = true;
  let active = false;
  let destroyed = false;
  let renderRunning = false;
  let scanType: PlayerVideoScanType | undefined;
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
    video,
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
    const { width, height } = renderer.frameSize;
    const eligible =
      isRenderResolutionEligible(width, height) && isRenderResolutionEligible(video.videoWidth, video.videoHeight);
    if (eligible !== lastEligibility) {
      if (eligible) Log.i(TAG, `Render gate enabled for ${width}x${height}`);
      else if (width > 0 && height > 0) {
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

  apply();

  return {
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
    setScanType(next?: PlayerVideoScanType) {
      if (scanType === next) return;
      scanType = next;
      if (next === "interlaced") Log.i(TAG, "Interlaced metadata; enabling bwdif when auto deinterlace is on");
      apply();
      publishState();
    },
    setTopFieldFirst(next?: boolean) {
      renderer.setTopFieldFirst(next ?? true);
    },
    reset() {
      scanType = undefined;
      renderer.setTopFieldFirst(true);
      setCurrentStage("passthrough");
      renderer.resetStream();
      renderer.clearCanvas();
      apply();
      publishState();
    },
    get active() {
      return active;
    },
    destroy() {
      destroyed = true;
      renderer.destroy();
    },
  };
}
