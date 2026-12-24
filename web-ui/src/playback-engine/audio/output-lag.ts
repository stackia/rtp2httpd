/*
 * Audio output lag
 *
 * `AudioContext.currentTime` is the render position; the listener hears it
 * later, by the device buffer plus the route (about 10-40 ms wired, 150-300 ms
 * Bluetooth, about 2 s AirPlay). `video.currentTime` is the position being
 * presented, so PCM has to be scheduled ahead of it by this lag.
 */

/** Longer readings are treated as bogus. AirPlay buffers about 2 s. */
export const MAX_OUTPUT_LAG = 3;
/** An output timestamp older than this no longer describes the device. */
const TIMESTAMP_MAX_AGE_MS = 1000;
/** The render position can be this far ahead of `outputLatency`: it advances
 *  one device callback at a time, while `outputLatency` excludes that block. */
const RENDER_BLOCK_MAX = 0.15;
/** Readings within this of the current value are followed immediately. */
const LAG_STEP = 0.08;
/** A larger step (route change) must persist this long before it is adopted. */
const LAG_STEP_CONFIRM_MS = 500;

export interface OutputClock {
  readonly currentTime: number;
  readonly baseLatency?: number;
  readonly outputLatency?: number;
  getOutputTimestamp?: () => AudioTimestamp;
}

function inRange(lag: number): boolean {
  return Number.isFinite(lag) && lag >= 0 && lag <= MAX_OUTPUT_LAG;
}

/** Lag implied by the output timestamp, or null when it is unset, stale or implausible. */
function timestampLag(clock: OutputClock, nowMs: number): number | null {
  const timestamp = clock.getOutputTimestamp?.();
  const contextTime = timestamp?.contextTime ?? 0;
  const performanceTime = timestamp?.performanceTime ?? 0;
  if (contextTime <= 0 || performanceTime <= 0) return null;

  const ageMs = nowMs - performanceTime;
  if (Math.abs(ageMs) > TIMESTAMP_MAX_AGE_MS) return null;

  const lag = clock.currentTime - (contextTime + ageMs / 1000);
  return inRange(lag) ? lag : null;
}

/**
 * Seconds by which `currentTime` leads what is heard, or null when unknown.
 *
 * Browsers disagree on `getOutputTimestamp()`. Chromium describes the frame at
 * the speaker. WebKit describes the frame being rendered, and Gecko shifts both
 * fields by the latency, so in those two the implied lag omits the device.
 * `outputLatency` is therefore the reference, and the timestamp only refines it
 * when consistent, which removes the block-sized steps of `currentTime`.
 */
export function measureOutputLag(clock: OutputClock, nowMs: number): number | null {
  const fromTimestamp = timestampLag(clock, nowMs);
  const reported = clock.outputLatency;
  if (reported === undefined) {
    const base = clock.baseLatency ?? 0;
    return fromTimestamp ?? (base > 0 && inRange(base) ? base : null);
  }
  // Zero means "not measured yet": not running, or no device callback so far.
  if (reported <= 0 || !inRange(reported)) return null;
  if (fromTimestamp !== null && fromTimestamp >= reported && fromTimestamp <= reported + RENDER_BLOCK_MAX) {
    return fromTimestamp;
  }
  return reported;
}

/** Survives player instances: a channel switch creates a new context on the same output. */
let lastKnownLag: number | null = null;

/** Output lag with isolated outliers rejected and gaps bridged by the last known value. */
export class OutputLagTracker {
  private stepSince: number | null = null;
  private stepValue = 0;

  read(clock: OutputClock, nowMs: number): number {
    const lag = measureOutputLag(clock, nowMs);
    if (lag === null) {
      this.stepSince = null;
      return lastKnownLag ?? 0;
    }
    if (lastKnownLag === null || Math.abs(lag - lastKnownLag) <= LAG_STEP) {
      this.stepSince = null;
      lastKnownLag = lag;
      return lag;
    }
    if (this.stepSince === null || Math.abs(lag - this.stepValue) > LAG_STEP) {
      this.stepSince = nowMs;
      this.stepValue = lag;
    } else if (nowMs - this.stepSince >= LAG_STEP_CONFIRM_MS) {
      this.stepSince = null;
      lastKnownLag = lag;
    }
    return lastKnownLag;
  }
}

export function resetLastKnownLagForTesting(): void {
  lastKnownLag = null;
}

/** Stream position to start a chain from so that it is heard in sync with the video. */
export function anchorPosition(videoTime: number, rate: number, startDelay: number, lag: number): number {
  return videoTime + (startDelay + lag) * rate;
}

/** Portion of `lag` that cannot be compensated because the PCM is not buffered yet. */
export function lagShortfall(lag: number, bufferedAhead: number, rate: number, startDelay: number, minLead: number) {
  const achievable = (bufferedAhead - minLead) / rate - startDelay;
  return Math.min(lag, Math.max(0, lag - achievable));
}

/**
 * A/V drift the end of the scheduled audio will have when it is heard
 * (positive = audio ahead). Measuring at the end rather than at the audible
 * position keeps the control loop free of dead time: a ratio change shows up in
 * the next reading instead of after the scheduled audio and the output lag.
 */
export function chainEndDrift(
  chainEnd: { streamTime: number; contextTime: number },
  contextNow: number,
  videoTime: number,
  rate: number,
  lag: number,
): number {
  return chainEnd.streamTime - (videoTime + (chainEnd.contextTime + lag - contextNow) * rate);
}
