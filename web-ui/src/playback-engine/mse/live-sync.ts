import type { PlayerConfig } from "../config";
import Log from "../utils/logger";

const TAG = "LiveSync";

/** Each live-edge underrun raises the latency floor by this much (seconds). */
const UNDERRUN_BACKOFF_STEP = 1;
/** Upper bound for the adaptive latency increase (seconds). */
const UNDERRUN_BACKOFF_MAX = 6;
/** Live latency kept on top of the audio output lag, so PCM for the lag is always buffered. */
const OUTPUT_LAG_MARGIN = 0.5;
/** Uncompensated output lag that starts and ends the slowdown below (seconds). */
const LAG_SHORTFALL_ENTER = 0.1;
const LAG_SHORTFALL_EXIT = 0.02;
/** Rate used to build up the buffer that a long output lag needs. */
const LAG_BUFFERING_RATE = 0.9;

/** Output lag of software-decoded audio, and the part not covered by buffered PCM. */
export interface OutputLagStatus {
  lag: number;
  shortfall: number;
}

/** Latency added to the configured live target so that it covers the audio output lag. */
export function extraLatencyForOutputLag(config: PlayerConfig, lag: number): number {
  return Math.max(0, lag + OUTPUT_LAG_MARGIN - config.liveSyncTargetLatency);
}

/** Forward buffer seconds ahead of currentTime within the containing range. */
function forwardBufferAhead(video: HTMLMediaElement): number {
  const t = video.currentTime;
  const buffered = video.buffered;
  for (let i = 0; i < buffered.length; i++) {
    if (t >= buffered.start(i) && t <= buffered.end(i)) {
      return buffered.end(i) - t;
    }
  }
  return 0;
}

/** Sets up live latency synchronization by adjusting playbackRate on timeupdate events. */
export function setupLiveSync(
  video: HTMLMediaElement,
  config: PlayerConfig,
  getLiveEdgeLatency: () => number | null,
  canAdjustPlaybackRate: () => boolean = () => true,
  getOutputLagStatus: () => OutputLagStatus | null = () => null,
): () => void {
  if (config.liveSync) {
    Log.v(
      TAG,
      "Live sync enabled, target latency:",
      config.liveSyncTargetLatency,
      "max latency:",
      config.liveSyncMaxLatency,
    );
  }

  let extraLatency = 0;
  let bufferingForLag = false;

  function onTimeUpdate(): void {
    if (!config.liveSync) return;
    if (!canAdjustPlaybackRate()) return;

    const latency = getLiveEdgeLatency();
    if (latency === null) return;

    // Long output routes (AirPlay) need PCM further ahead of the video than the
    // normal live target leaves. Fall back a little instead of playing audio late.
    const outputLag = getOutputLagStatus();
    const shortfall = outputLag?.shortfall ?? 0;
    if (shortfall > LAG_SHORTFALL_ENTER || (bufferingForLag && shortfall > LAG_SHORTFALL_EXIT)) {
      if (!bufferingForLag) {
        Log.v(TAG, `Slowing video to buffer for audio output lag, shortfall ${shortfall.toFixed(2)}s`);
      }
      bufferingForLag = true;
      if (video.playbackRate !== LAG_BUFFERING_RATE) video.playbackRate = LAG_BUFFERING_RATE;
      return;
    }
    if (bufferingForLag) {
      bufferingForLag = false;
      video.playbackRate = 1;
    }

    const targetLatency = config.liveSyncTargetLatency + extraLatencyForOutputLag(config, outputLag?.lag ?? 0);
    const maxLatency = targetLatency + config.liveSyncMaxLatency - config.liveSyncTargetLatency;

    if (latency > maxLatency + extraLatency) {
      const targetRate = Math.min(2, Math.max(1, config.liveSyncPlaybackRate));
      if (targetRate !== video.playbackRate) {
        Log.v(TAG, `Video playback rate set to ${targetRate}`);
        video.playbackRate = targetRate;
      }
    } else if (latency <= targetLatency + extraLatency) {
      if (video.playbackRate !== 1 && video.playbackRate !== 0) {
        video.playbackRate = 1;
        Log.v(TAG, "Video playback rate reset to 1");
      }
      // Recovered — drop adaptive backoff
      if (extraLatency > 0 && latency <= targetLatency) {
        extraLatency = 0;
      }
    }
  }

  function onWaiting(): void {
    if (!config.liveSync) return;
    if (!canAdjustPlaybackRate()) return;

    // Seek/Go Live often fires waiting while data is still buffered ahead — not an underrun.
    if (video.seeking) return;

    const lag = getLiveEdgeLatency();
    if (lag === null) return;

    const ahead = forwardBufferAhead(video);
    // Near source-mode live edge AND playhead has caught up with its forward buffer.
    const atLiveEdge = lag < 0.5 && ahead < 0.5;
    if (!atLiveEdge) return;

    if (video.playbackRate !== 1 && video.playbackRate !== 0) {
      video.playbackRate = 1;
    }

    if (extraLatency < UNDERRUN_BACKOFF_MAX) {
      extraLatency = Math.min(extraLatency + UNDERRUN_BACKOFF_STEP, UNDERRUN_BACKOFF_MAX);
    }
    Log.w(
      TAG,
      `Live-edge underrun, raising latency tolerance: target ${(config.liveSyncTargetLatency + extraLatency).toFixed(1)}s, max ${(config.liveSyncMaxLatency + extraLatency).toFixed(1)}s`,
    );
  }

  video.addEventListener("timeupdate", onTimeUpdate);
  video.addEventListener("waiting", onWaiting);

  return () => {
    Log.v(TAG, "Video playback rate reset to 1, live sync disabled");
    video.removeEventListener("timeupdate", onTimeUpdate);
    video.removeEventListener("waiting", onWaiting);
    video.playbackRate = 1;
  };
}
