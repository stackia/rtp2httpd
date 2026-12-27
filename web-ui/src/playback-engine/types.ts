export interface PlayerSegment {
  url: string;
  duration?: number;
}

import type { PlayerErrorDetail } from "./errors";
import type { LiveSessionAnchor } from "./timeline/wall-clock";

export type { LiveSessionAnchor };

export interface PlayerError {
  category: "io" | "demux" | "media";
  detail: PlayerErrorDetail;
  info?: string;
  code?: number;
  url?: string;
  track?: "video" | "audio";
  codec?: string;
}

export type PlayerVideoScanType = "progressive" | "interlaced";
/** Which field of an interlaced frame is displayed first: top (`tff`) or bottom (`bff`). */
export type PlayerVideoFieldOrder = "tff" | "bff";
export type PlayerDynamicRange = "sdr" | "hdr10" | "hlg";

export interface PlayerRenderState {
  /** True while the WebGL canvas is the visible video output. */
  active: boolean;
  /** True only while the renderer is successfully presenting the bwdif stage. */
  deinterlacing: boolean;
}

/** How the source video was scanned; a missing field order means it is unknown. */
export interface PlayerVideoScan {
  scanType?: PlayerVideoScanType;
  fieldOrder?: PlayerVideoFieldOrder;
}

export interface PlayerMediaInfo {
  video?: PlayerVideoScan & {
    codec?: string;
    width?: number;
    height?: number;
    frameRate?: number;
    dynamicRange?: PlayerDynamicRange;
  };
  audio?: {
    codec?: string;
    channelCount?: number;
  };
  bitrate?: {
    bitsPerSecond: number;
    source: "advertised" | "measured";
  };
}

export interface PlayerEventMap {
  error: (error: PlayerError) => void;
  "seek-needed": (seconds: number) => void;
  "live-state-change": (isLive: boolean) => void;
  /** Fired when audio playback is blocked by autoplay policy and requires user interaction. */
  "audio-suspended": () => void;
  /** Fired when parsed or measured media metadata changes. */
  "media-info": (info: PlayerMediaInfo) => void;
  "playback-state-change": (state: "canplay" | "playing" | "paused" | "waiting", eventTimeStamp: number) => void;
  "volume-change": (volume: number, muted: boolean) => void;
  /** Fired with the backend-normalized playback position. */
  "time-update": (seconds: number) => void;
  /** Fired when the final configured segment has ended. */
  ended: () => void;
}

export type PlaybackBackendKind = "mse" | "native";

export interface PlaybackBackendState {
  currentTime: number;
  duration: number;
  paused: boolean;
  playbackRate: number;
  volume: number;
  muted: boolean;
}

export interface PlaybackBackend {
  readonly kind: PlaybackBackendKind;
  readonly mediaElement: HTMLVideoElement;
  loadSegments(segments: PlayerSegment[]): void;
  play(): Promise<void>;
  pause(): void;
  setVolume(volume: number): void;
  /** Extra gain above unity, 1 = 100% (up to 6). No-op on backends without a gain stage. */
  setVolumeBoost?(level: number): void;
  setMuted(muted: boolean): void;
  getState(): PlaybackBackendState;
  seek(seconds: number): void;
  /** Seek to session live edge (continuous since tune-in) minus target latency, as MSE seconds. */
  goLive(targetMseSeconds: number): void;
  /** Anchor for session live edge (continuous live playback since tune-in). */
  setLiveSessionAnchor(anchor: LiveSessionAnchor): void;
  setLiveSync(enabled: boolean): void;
  /** Stop the current stream and reset the bound video element while keeping reusable resources alive. */
  stop(): void;
  destroy(): void;
  on<K extends keyof PlayerEventMap>(event: K, handler: PlayerEventMap[K]): void;
  off<K extends keyof PlayerEventMap>(event: K, handler: PlayerEventMap[K]): void;
}

/** Private controller used by the MSE backend. */
export interface MSEPlaybackController {
  onError: ((error: PlayerError) => void) | null;
  /** Called when a seek target is not buffered, so the stream has to be loaded from there. */
  onSeekNeeded: ((seconds: number) => void) | null;
  onLiveStateChange: ((isLive: boolean) => void) | null;
  onMediaInfo: ((info: PlayerMediaInfo) => void) | null;
  loadSegments(segments: PlayerSegment[]): void;
  seek(seconds: number): void;
  goLive(targetMseSeconds: number): void;
  setVolumeBoost(level: number): void;
  setLiveSessionAnchor(anchor: LiveSessionAnchor): void;
  setLiveSync(enabled: boolean): void;
  /** Release the video element (stop feeding, detach source) but keep reusable resources (worker) alive. */
  suspend(): void;
  destroy(): void;
}
