/** Playback backend configuration options. All fields are optional when passed to a backend factory. */
export interface PlayerConfig {
  /** Chase live stream latency by changing playbackRate. @default true */
  liveSync: boolean;
  /** Maximum acceptable buffer latency in seconds. Requires `liveSync: true`. @default 3 */
  liveSyncMaxLatency: number;
  /** Target latency in seconds to chase when latency exceeds `liveSyncMaxLatency`. Requires `liveSync: true`. @default 1.5 */
  liveSyncTargetLatency: number;
  /** PlaybackRate (clamped to [1, 2]) used for latency chasing. Requires `liveSync: true`. @default 1.2 */
  liveSyncPlaybackRate: number;

  /** URLs to WASM modules for audio that browsers cannot decode, keyed by codec. Omit to disable transcoding.
   *  e.g. `{ mp2: "/assets/mp2_decoder.wasm" }` */
  wasmDecoders: { mp2?: string };

  /** Max backward buffer duration in seconds. Cleanup triggers when buffer exceeds this. @default 180 */
  bufferCleanupMaxBackward: number;
  /** Min backward buffer to retain after cleanup in seconds. @default 120 */
  bufferCleanupMinBackward: number;

  /** Frontend log level: 0=none, 1=ERROR, 2=WARN, 3=INFO, 4=VERBOSE. */
  logLevel: number | undefined;
}

export const defaultConfig: PlayerConfig = {
  liveSync: true,
  liveSyncMaxLatency: 3,
  liveSyncTargetLatency: 1.5,
  liveSyncPlaybackRate: 1.2,

  wasmDecoders: {},

  bufferCleanupMaxBackward: 180,
  bufferCleanupMinBackward: 120,

  logLevel: undefined,
};
