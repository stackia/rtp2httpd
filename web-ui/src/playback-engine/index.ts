import { isLGWebOS } from "../lib/platform";
import { createMSEPlaybackBackend } from "./backends/mse-playback-backend";
import { createNativePlaybackBackend } from "./backends/native-playback-backend";
import type { PlayerConfig } from "./config";
import type { PlaybackBackend } from "./types";

export { isMSEPlaybackSupported } from "./backends/mse-playback-backend";
export { defaultConfig } from "./config";
export { PlayerErrors } from "./errors";
export {
  createVideoRenderPipeline,
  isVideoRenderSupported,
  type SourceFrame,
  type VideoRenderPipeline,
} from "./render";
export type {
  PlaybackBackend,
  PlayerError,
  PlayerMediaInfo,
  PlayerRenderState,
  PlayerSegment,
  PlayerVideoScan,
  PlayerVideoScanType,
} from "./types";

export function getPlaybackBackendKind(): "mse" | "native" {
  return isLGWebOS() ? "native" : "mse";
}

export function createPlaybackBackend(video: HTMLVideoElement, config?: Partial<PlayerConfig>): PlaybackBackend {
  return getPlaybackBackendKind() === "native"
    ? createNativePlaybackBackend(video, config)
    : createMSEPlaybackBackend(video, config);
}
