/*
 * PCM Audio Player
 *
 * Plays decoded PCM audio using the Web Audio API, kept in sync with the
 * video element's clock.
 *
 * Design (no AudioWorklet — must work in non-secure contexts):
 *
 *  - Continuous scheduling chain: output chunks are scheduled strictly
 *    back-to-back on the AudioContext clock (`nextStartTime` accumulates),
 *    which is sample-accurate and therefore gapless. Chunk timing is never
 *    derived from video.currentTime (whose jitter caused audible clicks).
 *
 *  - Rate matching instead of frame dropping: PCM passes through a WSOLA
 *    time stretcher (WASM) before scheduling. A low-frequency control loop
 *    measures drift between the audio chain and video.currentTime and sets
 *    ratio = playbackRate * (1 - k*drift), so audio genuinely follows
 *    live-sync playbackRate (pitch preserved) and small drift converges
 *    smoothly. Large discontinuities trigger a hard resync with short fades.
 *
 *  - Output lag compensation: scheduled audio is heard later than the context
 *    clock says (Bluetooth, AirPlay, device buffers), while video.currentTime
 *    is what is on screen. Anchors and drift include that lag, so PCM runs
 *    ahead of the video in the scheduling chain. Drift is predicted for the end
 *    of the chain. The audible position would react to a correction only after
 *    everything scheduled plus the lag, and the loop would oscillate. Lag the
 *    buffered PCM cannot cover is left uncompensated rather than underrunning.
 *
 *  - The video element decides whether sound plays. System and media-center
 *    controls, interruptions and background policies act on it, sometimes while
 *    a resume or suspend of the output is still in flight. reconcileOutput()
 *    therefore compares the output with the video's state instead of relying on
 *    each play/pause call taking effect.
 *
 *  - Stream timestamps arrive from the worker already normalized to the MSE
 *    timeline (same space as video.currentTime), using the remuxer dts base.
 */

import type { PlayerConfig } from "../config";
import Log from "../utils/logger";
import { type AudioOutput, acquireAudioOutput, releaseAudioOutput } from "./audio-output";
import { anchorPosition, chainEndDrift, lagShortfall, OutputLagTracker } from "./output-lag";
import { type Stretcher, WasmStretcher } from "./wasm-stretcher";

const TAG = "PCMAudioPlayer";

/**
 * Page-level one-shot autoplay gate for Web Audio.
 * Set when playback has started (any codec), the click-to-resume prompt was
 * already shown, or AudioContext.resume() succeeded — suppresses re-prompting
 * on later channel switches that create a new AudioContext.
 */
let playbackUnlocked = false;

/** Call when video playback has been allowed by a user gesture or successful play(). */
export function markPlaybackUnlocked(): void {
  playbackUnlocked = true;
}

/** Max seconds of audio scheduled ahead of the AudioContext clock.
 *  Also bounds how long a ratio change takes to reach the speakers, so it is
 *  kept small (rate changes during live-sync catch-up respond within this). */
const SCHEDULE_AHEAD = 0.6;
/** Schedule-ahead while the page is hidden: background timer throttling (1s on
 *  mobile, up to 1/min on Chrome) would underrun the small foreground window. */
const BACKGROUND_SCHEDULE_AHEAD = 4.0;
/** Schedule-ahead while the video is in picture-in-picture over a hidden page:
 *  timers may be throttled to 1 s, but drift correction must stay responsive. */
const PIP_SCHEDULE_AHEAD = 1.5;
/** Delay before the first chunk when (re)starting the scheduling chain. */
const CHAIN_RESTART_DELAY = 0.04;
/** Drift beyond this is treated as an emergency discontinuity and rebuilt from buffer. */
const HARD_RESYNC_THRESHOLD = 1.5;
/** Input gaps/overlaps within this are absorbed silently (PTS jitter). */
const GAP_SNAP = 0.005;
/** Fade-in length applied when the chain (re)starts, to avoid clicks. */
const FADE_SEC = 0.005;
/** Proportional gain for drift correction via stretch ratio. */
const RATIO_DRIFT_GAIN = 0.5;
/** Max stretch ratio deviation used for drift correction. WSOLA preserves
 *  pitch, so a transient 10% tempo offset is inaudible while it converges. */
const RATIO_DRIFT_MAX = 0.1;
/** At normal playback speed, let an already-synchronized chain free-run
 *  inside this deadband so WSOLA can use its ratio=1 memcpy bypass. Enter at
 *  half the limit and exit at the full limit to avoid toggling at the edge. */
const WSOLA_BYPASS_ENTER_DRIFT = 0.01;
const WSOLA_BYPASS_EXIT_DRIFT = 0.02;
/** Initial/large-drift mode: allow stronger WSOLA correction before falling back to hard resync. */
const SOFT_SYNC_WINDOW_SEC = 3.0;
const SOFT_SYNC_EXIT_DRIFT = 0.08;
const SOFT_SYNC_DRIFT_GAIN = 1.0;
const SOFT_SYNC_RATIO_DRIFT_MAX = 0.35;
/** EMA smoothing factor for drift measurements. */
const DRIFT_EMA_ALPHA = 0.4;
/** Control loop period (ms). */
const CONTROL_INTERVAL_MS = 250;
/** Upper bound for pending (not yet scheduled) chunks. */
const MAX_PENDING_CHUNKS = 600;
/** Seconds of decoded PCM to keep in the pending scheduling window after a resync. */
const PENDING_REFILL_WINDOW_SEC = 2.0;
/** Control ticks between verbose drift diagnostics (~10s). */
const DRIFT_LOG_TICKS = 40;
/** RECOVERING must anchor within this window or escalate via onResyncFailed. */
const RECOVERY_TIMEOUT_MS = 4000;
/** Interval between attempts to start an output that should be running. */
const OUTPUT_RETRY_MS = 1000;
/** A running context whose clock stands still this long has lost its device
 *  (seen on iOS after interruptions). */
const OUTPUT_FROZEN_MS = 3000;
/** Minimum clock readings within that time, so that a suspended process is not mistaken for it. */
const OUTPUT_FROZEN_READINGS = 3;
/** User gestures that may unlock a blocked output. */
const GESTURE_EVENTS = ["click", "touchend", "keydown"] as const;
/** Minimum contiguous PCM retained after the startup anchor. */
const STARTUP_MINIMUM_LEAD_SEC = 0.096;
/** Keep video nearly stationary while software-decoded PCM catches the initial video clock.
 *  Chromium rejects positive playback rates below 1/16, so use that portable lower bound. */
const STARTUP_VIDEO_PLAYBACK_RATE = 0.0625;
/** Do not leave a stream silently waiting forever when startup cannot be aligned. */
const STARTUP_SYNC_TIMEOUT_MS = 4000;
/** How long startup may keep video slowed to buffer PCM for the output lag. Covers
 *  AirPlay (~2 s); afterwards playback starts with the lag partly uncompensated. */
const STARTUP_LAG_WAIT_MS = 2500;
/** How fast uncompensated lag is taken back (seconds per second) once PCM allows it.
 *  Slow enough to ride out segment-sized swings of the buffered duration. */
const SHORTFALL_RELEASE_RATE = 0.1;

/**
 * Lifecycle-driven sync state. The drift control loop and hard resync only run
 * in ACTIVE — while the video is not visible or the media pipeline is being rebuilt,
 * video.currentTime is not a trustworthy clock and correcting against it would
 * replay/skip audio (e.g. the 1.5s hard-resync loop against a frozen video
 * clock after returning from background on iOS).
 *
 *  - ACTIVE:     video visible (page or picture-in-picture), its clock trusted;
 *                full drift control.
 *  - BACKGROUND: video not visible; audio free-runs, no drift correction.
 *  - RECOVERING: waiting for proof that the video clock is live again (first
 *    timeupdate while visible, or seeked); then one deterministic resync.
 */
type SyncState = "active" | "background" | "recovering";
type StartupSyncState = "waiting" | "slowing" | "anchoring" | "complete" | "disabled" | "failed";
type ControlTickResult = "skipped" | "updated" | "pumped";

interface AudioChunk {
  samples: Float32Array;
  channels: number;
  sampleRate: number;
  time: number; // MSE timeline (seconds)
  duration: number;
  endTime: number;
}

interface ScheduledSpan {
  source: AudioBufferSourceNode;
  ctxEnd: number;
}

export class PCMAudioPlayer {
  private config: PlayerConfig;
  private output: AudioOutput | null = null;
  private context: AudioContext | null = null;
  private gainNode: GainNode | null = null;
  private volume: number = 1.0;
  private muted: boolean = false;

  private videoElement: HTMLVideoElement | null = null;

  // Output supervision
  private outputStopRequested = false;
  private lastResumeAttempt = Number.NEGATIVE_INFINITY;
  private lastElementPlayAttempt = Number.NEGATIVE_INFINITY;
  private clockReading: { value: number; since: number; count: number } | null = null;
  private frozenRecoveries = 0;

  // Buffer management for seek support (chunk times are MSE timeline)
  private audioBuffer: AudioChunk[] = [];
  private pendingChunks: AudioChunk[] = [];

  // Time stretcher
  private stretcher: Stretcher | null = null;
  private stretcherLoading = false;
  private stretcherFailed = false;

  // Input-side state: stream time of the next sample to feed the stretcher.
  // null = not anchored (anchors at the next chunk's time).
  private inputCursor: number | null = null;
  /** Stream time corresponding to stretcher input position 0. */
  private stretcherBase = 0;
  /** Stream time of the end of all output scheduled so far. */
  private outputStreamCursor = 0;

  // Output-side scheduling chain
  private nextStartTime = 0;
  private scheduledSpans: ScheduledSpan[] = [];

  // Output lag compensation
  private lagTracker = new OutputLagTracker();
  /** Lag currently left uncompensated because the PCM is not buffered yet. */
  private shortfall = 0;
  private shortfallUpdatedAt = 0;

  // Drift control
  private driftEma = 0;
  private hasDriftEma = false;
  private softSyncUntil = 0;
  private wsolaBypassActive = false;
  private driftLogCounter = 0;
  private controlTimer: ReturnType<typeof setInterval> | null = null;

  private isBuffering: boolean = false;
  private isSeeking: boolean = false;

  // Initial MP2 PCM can arrive consistently behind an already-running video.
  // This state is independent from lifecycle recovery: only first startup may
  // temporarily slow video while PCM establishes a shared anchor.
  private startupSyncState: StartupSyncState = "waiting";
  private startupSyncWaitStartedAt: number | null = null;
  private startupWaitLogged = false;
  private startupOriginalPlaybackRate: number | null = null;

  // Lifecycle-driven sync state (see SyncState docs)
  private syncState: SyncState = "active";
  private recoveryTimer: ReturnType<typeof setTimeout> | null = null;
  private boundOnVisibilityChange: (() => void) | null = null;
  private boundOnGesture: (() => void) | null = null;

  // Bound event handlers for cleanup
  private boundOnVideoSeeking: (() => void) | null = null;
  private boundOnVideoSeeked: (() => void) | null = null;
  private boundOnVideoPlay: (() => void) | null = null;
  private boundOnVideoPause: (() => void) | null = null;
  private boundOnVolumeChange: (() => void) | null = null;
  private boundOnTimeUpdate: (() => void) | null = null;
  private boundOnRateChange: (() => void) | null = null;
  private boundOnVideoWaiting: (() => void) | null = null;
  private boundOnVideoStalled: (() => void) | null = null;
  private boundOnVideoPlaying: (() => void) | null = null;
  private boundOnVideoCanPlay: (() => void) | null = null;

  /** Called when AudioContext is blocked by autoplay policy (needs user interaction). */
  onSuspended: (() => void) | null = null;

  /** Called when a post-background/interruption resync could not be completed
   *  (video clock never came back, or the target left the audio buffer) —
   *  the stream needs to be rebuilt by the app layer. */
  onResyncFailed: (() => void) | null = null;

  /** Called when initial PCM and video cannot establish a bounded shared anchor. */
  onStartupSyncFailed: (() => void) | null = null;

  /** Prevents live-sync from competing for playbackRate during initial PCM alignment. */
  onStartupRateControlChange: ((active: boolean) => void) | null = null;

  constructor(config: PlayerConfig) {
    this.config = config;
  }

  async init(): Promise<void> {
    if (this.context) {
      return;
    }

    this.openOutput();
  }

  private openOutput(): void {
    this.output = acquireAudioOutput();
    this.context = this.output.context;
    this.gainNode = this.context.createGain();
    this.gainNode.connect(this.output.sink);
    this.outputStopRequested = false;
    this.lastResumeAttempt = Number.NEGATIVE_INFINITY;
    this.lastElementPlayAttempt = Number.NEGATIVE_INFINITY;
    this.clockReading = null;

    this.updateGain();

    this.context.onstatechange = () => {
      const state = this.context?.state as string | undefined;
      Log.v(TAG, `AudioContext state changed to: ${state}`);

      if (state === "interrupted") {
        // WebKit-only: the OS revoked the audio session (backgrounding, but
        // also e.g. an incoming call while the tab stays visible — no
        // visibilitychange in that case). Unambiguous background signal on
        // its own, independent of visibilitychange ordering.
        this.cancelChain();
        this.pendingChunks = [];
        this.inputCursor = null;
        this.resetDriftState();
        this.resetStartupSyncWait();
        this.setSyncState("background");
        return;
      }

      if (state !== "running") {
        // "suspended": either the pre-first-activation autoplay gate or our
        // own deliberate suspend() while paused — neither implies backgrounding,
        // so syncState is left untouched. Drop the chain so resume doesn't
        // burst out stale audio.
        this.cancelChain();
        this.pendingChunks = [];
        this.inputCursor = null;
        this.resetDriftState();
        this.resetStartupSyncWait();
        this.reconcileOutput();
        return;
      }

      // state === "running"
      playbackUnlocked = true;
      if (!this.videoWantsOutput()) {
        // Paused while the resume was in flight, or resumed by the system.
        this.reconcileOutput();
        return;
      }
      if (this.syncState === "background") {
        // Confirmed a real background period happened (via "interrupted"
        // above, and/or visibilitychange->hidden already set this). Only
        // anchor once the page is visible too — video.currentTime is not
        // proven yet while the media pipeline may still be rebuilding.
        this.setSyncState(this.isVideoVisible() ? "recovering" : "background");
        this.pump();
      } else if (this.canScheduleAudio()) {
        // First activation (autoplay gate lifting) or resume from our own
        // pause() — the video clock was never untrusted; anchor immediately,
        // same as before the sync state machine existed.
        if (this.startupSyncState === "waiting" || this.startupSyncState === "slowing") {
          this.tryStartInitialSync();
        } else {
          this.resyncToVideo();
        }
      }
    };
  }

  private closeOutput(reusable = true): void {
    this.gainNode?.disconnect();
    this.gainNode = null;
    this.context = null;
    if (this.output) releaseAudioOutput(this.output, reusable);
    this.output = null;
  }

  attachVideo(video: HTMLVideoElement): void {
    this.videoElement = video;

    // Sync initial volume state
    this.setVolume(video.volume);
    this.setMuted(video.muted);

    this.boundOnVideoSeeking = this.onVideoSeeking.bind(this);
    this.boundOnVideoSeeked = this.onVideoSeeked.bind(this);
    this.boundOnVideoPlay = () => this.play();
    this.boundOnVideoPause = () => this.pause();
    this.boundOnVolumeChange = () => {
      this.setVolume(video.volume);
      this.setMuted(video.muted);
    };
    this.boundOnTimeUpdate = () => {
      // timeupdate only fires when currentTime actually advanced — while
      // visible, it is the proof that the video pipeline is alive again.
      if (this.syncState === "recovering" && this.isVideoVisible()) {
        this.completeRecovery("timeupdate");
        return;
      }
      this.controlAndPump();
    };
    this.boundOnRateChange = () => {
      // Apply the new rate to the stretcher immediately instead of waiting for
      // drift to build through the already-scheduled pipeline. The remaining
      // mismatch (scheduled-ahead audio at the old rate) is absorbed by the
      // drift correction, so moderate rate changes (live sync 1 ↔ 1.2) cause
      // no audible interruption.
      if (this.syncState !== "active") this.stretcher?.setRatio(this.clampedRate());
      this.controlAndPump(false);
    };
    this.boundOnVideoWaiting = () => this.enterBuffering("waiting");
    this.boundOnVideoStalled = () => {
      if (video.readyState < HTMLMediaElement.HAVE_FUTURE_DATA) {
        this.enterBuffering("stalled");
      }
    };
    this.boundOnVideoPlaying = () => this.maybeExitBuffering();
    this.boundOnVideoCanPlay = () => this.maybeExitBuffering();

    video.addEventListener("seeking", this.boundOnVideoSeeking);
    video.addEventListener("seeked", this.boundOnVideoSeeked);
    video.addEventListener("play", this.boundOnVideoPlay);
    video.addEventListener("pause", this.boundOnVideoPause);
    video.addEventListener("volumechange", this.boundOnVolumeChange);
    video.addEventListener("timeupdate", this.boundOnTimeUpdate);
    video.addEventListener("ratechange", this.boundOnRateChange);
    video.addEventListener("waiting", this.boundOnVideoWaiting);
    video.addEventListener("stalled", this.boundOnVideoStalled);
    video.addEventListener("playing", this.boundOnVideoPlaying);
    video.addEventListener("canplay", this.boundOnVideoCanPlay);

    this.boundOnVisibilityChange = this.updateVisibility.bind(this);
    document.addEventListener("visibilitychange", this.boundOnVisibilityChange);
    video.addEventListener("enterpictureinpicture", this.boundOnVisibilityChange);
    video.addEventListener("leavepictureinpicture", this.boundOnVisibilityChange);
    this.updateVisibility();

    this.boundOnGesture = () => this.reconcileOutput(true);
    for (const type of GESTURE_EVENTS) {
      document.addEventListener(type, this.boundOnGesture, { capture: true, passive: true });
    }

    this.controlTimer = setInterval(() => {
      this.updateVisibility();
      this.reconcileOutput();
      this.checkOutputClock();
      this.controlAndPump();
    }, CONTROL_INTERVAL_MS);

    this.reconcileOutput(true);
  }

  detachVideo(): void {
    if (this.controlTimer) {
      clearInterval(this.controlTimer);
      this.controlTimer = null;
    }
    if (this.recoveryTimer) {
      clearTimeout(this.recoveryTimer);
      this.recoveryTimer = null;
    }
    if (this.boundOnVisibilityChange) {
      document.removeEventListener("visibilitychange", this.boundOnVisibilityChange);
      this.videoElement?.removeEventListener("enterpictureinpicture", this.boundOnVisibilityChange);
      this.videoElement?.removeEventListener("leavepictureinpicture", this.boundOnVisibilityChange);
      this.boundOnVisibilityChange = null;
    }
    if (this.boundOnGesture) {
      for (const type of GESTURE_EVENTS) {
        document.removeEventListener(type, this.boundOnGesture, { capture: true });
      }
      this.boundOnGesture = null;
    }
    if (this.videoElement) {
      if (this.boundOnVideoSeeking) this.videoElement.removeEventListener("seeking", this.boundOnVideoSeeking);
      if (this.boundOnVideoSeeked) this.videoElement.removeEventListener("seeked", this.boundOnVideoSeeked);
      if (this.boundOnVideoPlay) this.videoElement.removeEventListener("play", this.boundOnVideoPlay);
      if (this.boundOnVideoPause) this.videoElement.removeEventListener("pause", this.boundOnVideoPause);
      if (this.boundOnVolumeChange) this.videoElement.removeEventListener("volumechange", this.boundOnVolumeChange);
      if (this.boundOnTimeUpdate) this.videoElement.removeEventListener("timeupdate", this.boundOnTimeUpdate);
      if (this.boundOnRateChange) this.videoElement.removeEventListener("ratechange", this.boundOnRateChange);
      if (this.boundOnVideoWaiting) this.videoElement.removeEventListener("waiting", this.boundOnVideoWaiting);
      if (this.boundOnVideoStalled) this.videoElement.removeEventListener("stalled", this.boundOnVideoStalled);
      if (this.boundOnVideoPlaying) this.videoElement.removeEventListener("playing", this.boundOnVideoPlaying);
      if (this.boundOnVideoCanPlay) this.videoElement.removeEventListener("canplay", this.boundOnVideoCanPlay);
    }
    this.boundOnVideoSeeking = null;
    this.boundOnVideoSeeked = null;
    this.boundOnVideoPlay = null;
    this.boundOnVideoPause = null;
    this.boundOnVolumeChange = null;
    this.boundOnTimeUpdate = null;
    this.boundOnRateChange = null;
    this.boundOnVideoWaiting = null;
    this.boundOnVideoStalled = null;
    this.boundOnVideoPlaying = null;
    this.boundOnVideoCanPlay = null;
    this.videoElement = null;
  }

  /** `time` is normalized to the MSE timeline (same space as video.currentTime). */
  feed(samples: Float32Array, channels: number, sampleRate: number, time: number): void {
    if (!this.context || !this.gainNode) {
      Log.w(TAG, "AudioContext not initialized, dropping audio");
      return;
    }

    const samplesPerChannel = Math.floor(samples.length / channels);
    if (samplesPerChannel === 0) {
      return;
    }
    const duration = samplesPerChannel / sampleRate;
    const chunk: AudioChunk = { samples, channels, sampleRate, time, duration, endTime: time + duration };

    this.insertToBuffer(chunk);
    this.cleanupBuffer();

    if (this.canScheduleAudio()) {
      if (this.startupSyncState === "waiting" || this.startupSyncState === "slowing") {
        this.tryStartInitialSync();
      } else {
        this.pump();
      }
    }
  }

  // ==================== Stretcher ====================

  /** Returns the stretcher if ready for this chunk's format, else kicks off (re)creation. */
  private ensureStretcher(chunk: AudioChunk): Stretcher | null {
    if (this.stretcher) {
      if (this.stretcher.sampleRate === chunk.sampleRate && this.stretcher.channels === chunk.channels) {
        return this.stretcher;
      }
      // Format change: rebuild the stretcher and re-anchor
      Log.v(TAG, `Audio format change: ${chunk.sampleRate}Hz/${chunk.channels}ch, rebuilding stretcher`);
      this.stretcher.destroy();
      this.stretcher = null;
      this.cancelChain(true);
      this.inputCursor = null;
    }

    if (this.stretcherFailed) {
      return null;
    }

    if (this.stretcherLoading) {
      return null;
    }
    this.stretcherLoading = true;

    const wasmUrl = this.config.wasmDecoders.mp2;
    const promise = wasmUrl
      ? WasmStretcher.create(wasmUrl, chunk.sampleRate, chunk.channels)
      : Promise.reject(new Error("MP2 WASM URL is not configured"));

    promise
      .then((stretcher) => {
        this.stretcherLoading = false;
        if (!this.context) {
          stretcher.destroy();
          return;
        }
        this.stretcher = stretcher;
        // Video moved on while the module loaded: select the start position again.
        if (this.inputCursor === null) this.pendingChunks = [];
        this.pump();
      })
      .catch((err) => {
        this.stretcherLoading = false;
        this.stretcherFailed = true;
        this.pendingChunks = [];
        Log.e(TAG, `WASM stretcher unavailable; cannot play software-decoded audio: ${err}`);
        if (this.startupSyncState !== "complete" && this.startupSyncState !== "disabled") {
          this.failStartupSync("WSOLA stretcher initialization failed");
        }
      });

    return null;
  }

  // ==================== Input pump ====================

  /**
   * Feed pending chunks through the stretcher and schedule the output
   * back-to-back on the AudioContext clock.
   */
  private pump(): void {
    const ctx = this.context;
    if (!ctx || !this.gainNode || !this.canScheduleAudio()) {
      return;
    }

    if (this.startupSyncState === "waiting" || this.startupSyncState === "slowing") {
      this.tryStartInitialSync();
      return;
    }
    if (this.startupSyncState === "failed") {
      return;
    }

    if (ctx.state !== "running") {
      // Nothing can be scheduled on a stopped clock; onstatechange continues.
      this.reconcileOutput();
      return;
    }

    while (true) {
      if (this.pendingChunks.length === 0) {
        // RECOVERING with no running chain: the only refill anchor available
        // is video.currentTime, which is exactly the clock we do not trust
        // yet — hold off until completeRecovery() anchors deterministically.
        if (this.syncState === "recovering" && this.inputCursor === null) {
          break;
        }
        this.refillPendingFromBuffer(this.inputCursor ?? this.syncTarget());
      }
      if (this.pendingChunks.length === 0) {
        break;
      }

      // Throttle: keep at most the schedule-ahead window scheduled. Hidden
      // pages get a larger window to ride out background timer throttling.
      const scheduleAhead =
        this.syncState === "background"
          ? BACKGROUND_SCHEDULE_AHEAD
          : document.visibilityState === "hidden"
            ? PIP_SCHEDULE_AHEAD
            : SCHEDULE_AHEAD;
      if (this.nextStartTime - ctx.currentTime >= scheduleAhead) {
        break;
      }

      const chunk = this.pendingChunks[0];
      const stretcher = this.ensureStretcher(chunk);
      if (!stretcher) {
        break; // stretcher loading; chunks stay pending
      }

      if (this.inputCursor === null) {
        this.anchor(chunk.time);
      }

      const cursor = this.inputCursor as number;
      const delta = chunk.time - cursor;

      let chunkEndTime = chunk.endTime;
      if (delta > GAP_SNAP) {
        Log.w(TAG, `Unexpected PCM pending gap ${delta.toFixed(3)}s; snapping to cursor`);
        chunkEndTime = cursor + chunk.duration;
      }

      let samples = chunk.samples;
      if (delta < -GAP_SNAP) {
        // Overlap: trim the already-covered head of this chunk
        const cutFrames = Math.round((cursor - chunk.time) * chunk.sampleRate);
        const totalFrames = Math.floor(samples.length / chunk.channels);
        if (cutFrames >= totalFrames) {
          this.pendingChunks.shift();
          continue;
        }
        samples = samples.subarray(cutFrames * chunk.channels);
      }

      this.pendingChunks.shift();
      this.feedStretcher(stretcher, samples, chunk.sampleRate);
      this.inputCursor = chunkEndTime;
    }
  }

  private notifyAutoplayBlocked(): void {
    if (playbackUnlocked) return;
    playbackUnlocked = true;
    Log.w(TAG, "AudioContext blocked by autoplay policy, waiting for user interaction");
    this.onSuspended?.();
    this.videoElement?.pause();
  }

  // ==================== Sync state machine ====================

  private setSyncState(next: SyncState): void {
    if (this.syncState === next) {
      return;
    }
    Log.v(TAG, `Sync state: ${this.syncState} -> ${next}`);
    this.syncState = next;

    if (next !== "active") {
      // Drift is not measured from here on: do not keep playing at the tempo of
      // an unfinished correction.
      this.stretcher?.setRatio(this.clampedRate());
      this.resetDriftState();
    }
    this.armRecoveryTimer();
  }

  private armRecoveryTimer(): void {
    if (this.recoveryTimer) {
      clearTimeout(this.recoveryTimer);
      this.recoveryTimer = null;
    }
    if (this.syncState === "recovering") {
      // Failure exit: the anchor event never arrives when the media pipeline
      // died in background (decoder rebuild failed, buffer gone). One-shot,
      // bound to this state — cleared on any transition out.
      this.recoveryTimer = setTimeout(() => {
        this.recoveryTimer = null;
        this.onRecoveryTimeout();
      }, RECOVERY_TIMEOUT_MS);
    }
  }

  /** Whether the picture can be seen: on the page or in a picture-in-picture window. */
  private isVideoVisible(): boolean {
    const video = this.videoElement as
      | (HTMLVideoElement & { webkitPresentationMode?: "inline" | "picture-in-picture" | "fullscreen" })
      | null;
    // The video belongs to another document while it is in a document picture-in-picture window.
    if ((video?.ownerDocument ?? document).visibilityState !== "hidden") return true;
    if (!video) return false;
    return document.pictureInPictureElement === video || video.webkitPresentationMode === "picture-in-picture";
  }

  private updateVisibility(): void {
    if (!this.isVideoVisible()) {
      if (this.syncState === "background") return;
      // Video decode is about to be suspended; its clock is no longer a sync
      // reference. Audio free-runs (Control Center playback keeps it alive).
      this.resetStartupSyncWait();
      this.setSyncState("background");
    } else if (this.syncState === "background" && (this.context?.state as string) !== "interrupted") {
      // Pipeline rebuild starts now; wait for proof (timeupdate) before anchoring.
      this.setSyncState("recovering");
    }
  }

  /** Anchor point: video.currentTime is authoritative again. */
  private completeRecovery(reason: string): void {
    const video = this.videoElement;
    this.setSyncState("active");
    if (!video) {
      return;
    }

    // Startup alignment is deliberately separate from recovery. Once video
    // progress proves the clock is trustworthy again, resume startup range
    // evaluation without applying recovery's stale-buffer failure policy.
    if (this.startupSyncState !== "complete" && this.startupSyncState !== "disabled") {
      if (this.startupSyncState !== "failed") {
        this.startupSyncState = "waiting";
        this.startupSyncWaitStartedAt = null;
        Log.v(TAG, `Recovery (${reason}): resuming initial startup synchronization`);
        this.tryStartInitialSync();
      }
      return;
    }

    // Chain survived (e.g. Android: AudioContext keeps running in background)
    // and is already close — keep it and let drift control absorb the rest,
    // instead of an audible rebuild on every tab switch.
    const drift = this.chainDrift();
    if (drift !== null && Math.abs(drift) < HARD_RESYNC_THRESHOLD) {
      Log.v(TAG, `Recovery (${reason}): chain intact, drift ${drift.toFixed(3)}s`);
      this.resetDriftState();
      this.softSyncUntil = (this.context?.currentTime ?? 0) + SOFT_SYNC_WINDOW_SEC;
      return;
    }

    Log.v(TAG, `Recovery anchor (${reason}) at ${video.currentTime.toFixed(3)}s`);
    // Re-enter soft-sync so residual drift converges fast (±35%) instead of
    // lingering at the steady-state ±10% cap for many seconds.
    this.softSyncUntil = (this.context?.currentTime ?? 0) + SOFT_SYNC_WINDOW_SEC;
    const anchored = this.resyncToVideo();
    if (!anchored && this.audioBuffer.length > 0) {
      // Buffer exists but no longer covers the video position: the two sides
      // diverged past repair (e.g. long background stay). Rebuild the stream.
      Log.w(TAG, "Recovery target left the audio buffer; escalating");
      this.onResyncFailed?.();
    }
    // Empty buffer: stream data simply hasn't arrived yet — pump will anchor
    // on the first fed chunk; not a failure.
  }

  private onRecoveryTimeout(): void {
    const video = this.videoElement;
    // Only escalate when playback is genuinely expected to progress: a paused
    // or seeking video legitimately produces no timeupdate — keep waiting for
    // its play/seeked to anchor instead.
    if (!video || video.paused || video.seeking || this.isSeeking || !this.isVideoVisible()) {
      return;
    }
    Log.w(TAG, `No video progress within ${RECOVERY_TIMEOUT_MS}ms of recovery; escalating`);
    this.onResyncFailed?.();
  }

  // ==================== Media readiness ====================

  private hasPlayableVideoData(): boolean {
    const video = this.videoElement;
    return (
      !!video &&
      !video.paused &&
      !video.seeking &&
      !this.isSeeking &&
      video.readyState >= HTMLMediaElement.HAVE_FUTURE_DATA
    );
  }

  private canScheduleAudio(): boolean {
    return !this.isBuffering && this.hasPlayableVideoData();
  }

  private getLatestContiguousAudioRange(): { start: number; end: number } | null {
    if (this.audioBuffer.length === 0) return null;

    const newestChunkIndex = this.audioBuffer.length - 1;
    let rangeStart = this.audioBuffer[newestChunkIndex].time;
    const rangeEnd = this.audioBuffer[newestChunkIndex].endTime;

    for (let chunkIndex = newestChunkIndex - 1; chunkIndex >= 0; chunkIndex--) {
      const previousChunk = this.audioBuffer[chunkIndex];
      if (rangeStart - previousChunk.endTime > GAP_SNAP) break;
      rangeStart = previousChunk.time;
    }

    return { start: rangeStart, end: rangeEnd };
  }

  /**
   * Establish the first shared video/PCM anchor. Unlike seek and recovery,
   * startup may temporarily slow video because its clock can begin advancing
   * before software-decoded PCM reaches the main thread.
   */
  private tryStartInitialSync(): void {
    if (this.startupSyncState !== "waiting" && this.startupSyncState !== "slowing") return;

    const video = this.videoElement;
    if (!video || this.syncState === "recovering" || !this.canScheduleAudio()) {
      return;
    }

    const audioRange = this.getLatestContiguousAudioRange();
    if (!audioRange) return;

    if (this.syncState === "background") {
      // Channel changed from the media center: there is no picture to align with,
      // so play what has arrived. Recovery aligns it once the video is visible.
      if (audioRange.end - audioRange.start < STARTUP_MINIMUM_LEAD_SEC - GAP_SNAP) return;
      this.startupSyncState = "anchoring";
      if (!this.resyncFromBuffer(Math.max(audioRange.start, this.syncTarget()))) {
        this.startupSyncState = "waiting";
      }
      return;
    }

    const now = performance.now();
    this.startupSyncWaitStartedAt ??= now;

    const videoTime = video.currentTime;
    // Video runs at its normal rate again once anchored, so aim with that rate.
    const rate = this.clampedRate(this.startupOriginalPlaybackRate ?? video.playbackRate);
    const target = anchorPosition(videoTime, rate, CHAIN_RESTART_DELAY, this.outputLag());
    const waitedMs = now - this.startupSyncWaitStartedAt;
    const audioStartsAfterVideo = audioRange.start > target + GAP_SNAP;
    const futureAudioHasLead = audioRange.end - audioRange.start >= STARTUP_MINIMUM_LEAD_SEC - GAP_SNAP;
    const targetHasLead =
      target >= audioRange.start - GAP_SNAP && target + STARTUP_MINIMUM_LEAD_SEC <= audioRange.end + GAP_SNAP;
    const videoHasLead =
      videoTime >= audioRange.start - GAP_SNAP && videoTime + STARTUP_MINIMUM_LEAD_SEC <= audioRange.end + GAP_SNAP;

    if (audioStartsAfterVideo && futureAudioHasLead) {
      this.startupSyncState = "anchoring";
      this.restoreStartupPlaybackRate();
      Log.i(
        TAG,
        `Startup PCM begins after video: audio=${audioRange.start.toFixed(3)}s, video=${videoTime.toFixed(3)}s`,
      );
      if (!this.resyncFromBuffer(audioRange.start)) {
        this.startupSyncState = "waiting";
      }
      return;
    }

    if (targetHasLead || (videoHasLead && waitedMs >= STARTUP_LAG_WAIT_MS)) {
      this.startupSyncState = "anchoring";
      this.restoreStartupPlaybackRate();
      Log.i(
        TAG,
        `Startup PCM caught video: target=${target.toFixed(3)}s, video=${videoTime.toFixed(3)}s, ` +
          `buffer=${audioRange.start.toFixed(3)}-${audioRange.end.toFixed(3)}s`,
      );
      if (!this.resyncToVideo()) {
        this.startupSyncState = this.startupOriginalPlaybackRate === null ? "waiting" : "slowing";
      }
      return;
    }

    const contiguousDuration = audioRange.end - audioRange.start;
    const lagBehindVideo = videoTime - audioRange.end;

    if (!audioStartsAfterVideo && !this.startupWaitLogged && lagBehindVideo > GAP_SNAP) {
      Log.i(
        TAG,
        `Startup PCM trails video by ${(lagBehindVideo * 1000).toFixed(1)}ms; ` +
          `slowing video to ${STARTUP_VIDEO_PLAYBACK_RATE}x until PCM has ` +
          `${Math.round(STARTUP_MINIMUM_LEAD_SEC * 1000)}ms lead`,
      );
      this.startupWaitLogged = true;
    }

    if (audioStartsAfterVideo) {
      if (this.startupSyncState === "slowing") {
        this.restoreStartupPlaybackRate();
        this.startupSyncState = "waiting";
      }
    } else if (this.startupSyncState === "waiting") {
      this.beginStartupRateControl();
    } else if (video.playbackRate !== STARTUP_VIDEO_PLAYBACK_RATE) {
      video.playbackRate = STARTUP_VIDEO_PLAYBACK_RATE;
    }

    if (waitedMs < STARTUP_SYNC_TIMEOUT_MS) return;

    this.failStartupSync(
      `Startup sync failed: videoTime=${videoTime.toFixed(3)}s, ` +
        `pcmRange=${audioRange.start.toFixed(3)}-${audioRange.end.toFixed(3)}s, ` +
        `contiguous=${contiguousDuration.toFixed(3)}s, lag=${lagBehindVideo.toFixed(3)}s`,
    );
  }

  private beginStartupRateControl(): void {
    const video = this.videoElement;
    if (!video || this.startupOriginalPlaybackRate !== null) return;

    this.startupOriginalPlaybackRate = video.playbackRate > 0 ? video.playbackRate : 1;
    this.startupSyncState = "slowing";
    this.onStartupRateControlChange?.(true);
    video.playbackRate = STARTUP_VIDEO_PLAYBACK_RATE;
  }

  private restoreStartupPlaybackRate(): void {
    const originalPlaybackRate = this.startupOriginalPlaybackRate;
    if (originalPlaybackRate === null) return;

    this.startupOriginalPlaybackRate = null;
    if (this.videoElement) {
      this.videoElement.playbackRate = originalPlaybackRate;
    }
    this.onStartupRateControlChange?.(false);
  }

  private failStartupSync(reason: string): void {
    if (this.startupSyncState === "failed") return;

    this.restoreStartupPlaybackRate();
    this.startupSyncState = "failed";
    this.startupSyncWaitStartedAt = null;
    Log.e(TAG, reason);
    this.onStartupSyncFailed?.();
  }

  private resetStartupSyncWait(): void {
    if (["complete", "disabled", "failed"].includes(this.startupSyncState)) return;

    this.restoreStartupPlaybackRate();
    this.startupSyncState = "waiting";
    this.startupSyncWaitStartedAt = null;
  }

  private resetDriftState(): void {
    this.driftEma = 0;
    this.hasDriftEma = false;
    this.wsolaBypassActive = false;
  }

  private enterBuffering(reason: "waiting" | "stalled"): void {
    const video = this.videoElement;
    if (!video || video.paused || video.seeking || this.isSeeking) {
      return;
    }

    if (!this.isBuffering) {
      Log.v(TAG, `Video ${reason}; pausing PCM audio scheduling`);
    }
    this.isBuffering = true;
    this.cancelChain(true);
    this.pendingChunks = [];
    this.inputCursor = null;
    this.resetDriftState();
    this.resetStartupSyncWait();
  }

  private maybeExitBuffering(): void {
    const video = this.videoElement;
    if (!video || !this.hasPlayableVideoData()) {
      return;
    }

    if (!this.isBuffering) {
      return;
    }

    this.isBuffering = false;
    if (this.syncState !== "active") {
      // Video clock not trusted yet; the state machine anchors on its own
      // events (recovery timeupdate / background free-run via pump).
      this.pump();
      return;
    }
    if (this.startupSyncState === "waiting") {
      this.tryStartInitialSync();
      return;
    }
    Log.v(TAG, "Video playback resumed; resyncing PCM audio");
    this.resyncToVideo();
  }

  // ==================== Output lag ====================

  private clampedRate(rate = this.videoElement?.playbackRate): number {
    return Math.min(2, Math.max(0.5, rate || 1));
  }

  /** Seconds between the context clock and what the listener hears. */
  private outputLag(): number {
    return this.context ? this.lagTracker.read(this.context, performance.now()) : 0;
  }

  /**
   * The part of the output lag that can be compensated with the PCM received
   * so far. `restart` drops the slow release: a new chain can start anywhere.
   */
  private compensatedLag(restart = false): number {
    const lag = this.outputLag();
    const now = performance.now();
    const newest = this.audioBuffer[this.audioBuffer.length - 1];
    const bufferedAhead = newest && this.videoElement ? newest.endTime - this.videoElement.currentTime : 0;
    const missing = lagShortfall(lag, bufferedAhead, this.clampedRate(), CHAIN_RESTART_DELAY, STARTUP_MINIMUM_LEAD_SEC);
    const released = this.shortfall - (SHORTFALL_RELEASE_RATE * (now - this.shortfallUpdatedAt)) / 1000;
    this.shortfall = restart ? missing : Math.min(lag, Math.max(missing, released));
    this.shortfallUpdatedAt = now;
    return lag - this.shortfall;
  }

  /** Output lag, and the part of it that needs more buffered PCM to be compensated. */
  getOutputLagStatus(): { lag: number; shortfall: number } {
    // Without a running chain there is no PCM to wait for, only missing audio.
    const running = this.syncState === "active" && this.nextStartTime > (this.context?.currentTime ?? 0);
    return { lag: this.outputLag(), shortfall: running ? this.shortfall : 0 };
  }

  /** Stream position a chain started now has to begin with to be heard in sync. */
  private syncTarget(): number {
    const videoTime = this.videoElement?.currentTime ?? 0;
    const newest = this.audioBuffer[this.audioBuffer.length - 1];
    if (this.syncState !== "active") {
      // No picture to align with: rather play what has arrived than wait for a
      // position that PCM trailing the video never reaches.
      return newest ? Math.min(videoTime, newest.endTime - STARTUP_MINIMUM_LEAD_SEC) : videoTime;
    }
    const target = anchorPosition(videoTime, this.clampedRate(), CHAIN_RESTART_DELAY, this.compensatedLag(true));
    // Never aim past PCM that covers the video position itself.
    return newest ? Math.max(videoTime, Math.min(target, newest.endTime - STARTUP_MINIMUM_LEAD_SEC)) : target;
  }

  /** Drift at the end of the scheduled audio (positive = audio ahead), or null without a running chain. */
  private chainDrift(): number | null {
    const ctx = this.context;
    const video = this.videoElement;
    if (!ctx || !video || this.nextStartTime <= ctx.currentTime) return null;
    return chainEndDrift(
      { streamTime: this.outputStreamCursor, contextTime: this.nextStartTime },
      ctx.currentTime,
      video.currentTime,
      this.clampedRate(),
      this.compensatedLag(),
    );
  }

  private anchor(time: number): void {
    this.stretcher?.reset();
    // Feedforward the current playback rate immediately: waiting for the next
    // control tick would let drift build up through the scheduling pipeline
    // and re-trigger a hard resync when the video is in catch-up mode.
    this.stretcher?.setRatio(this.clampedRate());
    this.inputCursor = time;
    this.stretcherBase = time;
    this.outputStreamCursor = time;
    this.softSyncUntil = (this.context?.currentTime ?? 0) + SOFT_SYNC_WINDOW_SEC;
  }

  private feedStretcher(stretcher: Stretcher, samples: Float32Array, sampleRate: number): void {
    const out = stretcher.process(samples);
    if (out.length === 0) {
      return;
    }
    const streamEnd = this.stretcherBase + stretcher.position / sampleRate;
    this.scheduleOutput(out, stretcher.channels, sampleRate, streamEnd);
  }

  // ==================== Output scheduling chain ====================

  private scheduleOutput(out: Float32Array, channels: number, sampleRate: number, streamEnd: number): void {
    const ctx = this.context;
    if (!ctx || !this.gainNode) {
      return;
    }

    const frames = Math.floor(out.length / channels);
    const ctxNow = ctx.currentTime;

    let chainRestart = false;
    if (this.nextStartTime < ctxNow + 0.005) {
      // Chain (re)start: if the audio about to play is ahead of the video
      // clock, delay the chain start so it is heard in line instead of drifting.
      // Outside ACTIVE the video clock is not a reference — start immediately
      // and let the recovery anchor fix alignment.
      const delay =
        this.syncState === "active" && this.videoElement
          ? (this.outputStreamCursor - this.videoElement.currentTime) / this.clampedRate() - this.compensatedLag()
          : 0;
      this.nextStartTime = ctxNow + Math.max(CHAIN_RESTART_DELAY, delay);
      chainRestart = true;
    }

    const buffer = ctx.createBuffer(channels, frames, sampleRate);
    for (let ch = 0; ch < channels; ch++) {
      const channelData = buffer.getChannelData(ch);
      for (let i = 0; i < frames; i++) {
        channelData[i] = out[i * channels + ch];
      }
    }
    if (chainRestart) {
      this.applyFadeIn(buffer);
    }

    const source = ctx.createBufferSource();
    source.buffer = buffer;
    source.connect(this.gainNode);
    source.start(this.nextStartTime);

    this.scheduledSpans.push({
      source,
      ctxEnd: this.nextStartTime + buffer.duration,
    });
    this.nextStartTime += buffer.duration;
    this.outputStreamCursor = streamEnd;

    if (this.startupSyncState === "anchoring") {
      this.startupSyncState = "complete";
      this.startupSyncWaitStartedAt = null;
      this.restoreStartupPlaybackRate();
      Log.i(
        TAG,
        `Startup sync complete: audio=${this.outputStreamCursor.toFixed(3)}s, ` +
          `video=${this.videoElement?.currentTime.toFixed(3) ?? "none"}s`,
      );
    }

    this.pruneSpans();
  }

  private applyFadeIn(buffer: AudioBuffer): void {
    const fadeFrames = Math.min(Math.floor(FADE_SEC * buffer.sampleRate), buffer.length);
    for (let ch = 0; ch < buffer.numberOfChannels; ch++) {
      const data = buffer.getChannelData(ch);
      for (let i = 0; i < fadeFrames; i++) {
        data[i] *= (i + 1) / fadeFrames;
      }
    }
  }

  private pruneSpans(): void {
    const ctx = this.context;
    if (!ctx) return;
    const ctxNow = ctx.currentTime;
    while (this.scheduledSpans.length > 0 && this.scheduledSpans[0].ctxEnd < ctxNow - 0.5) {
      try {
        this.scheduledSpans[0].source.disconnect();
      } catch (_e) {}
      this.scheduledSpans.shift();
    }
  }

  private cancelChain(smooth = false): void {
    const ctx = this.context;
    if (smooth && ctx && this.gainNode && this.scheduledSpans.length > 0 && ctx.state === "running") {
      // Quick gain dip so already-playing audio doesn't click when stopped
      const now = ctx.currentTime;
      const target = this.muted ? 0 : this.volume;
      const g = this.gainNode.gain;
      g.cancelScheduledValues(now);
      g.setValueAtTime(target, now);
      g.linearRampToValueAtTime(0, now + FADE_SEC);
      g.setValueAtTime(target, now + 0.03);
      for (const span of this.scheduledSpans) {
        try {
          span.source.stop(now + FADE_SEC + 0.001);
        } catch (_e) {}
      }
    } else {
      for (const span of this.scheduledSpans) {
        try {
          span.source.stop();
          span.source.disconnect();
        } catch (_e) {}
      }
    }
    this.scheduledSpans = [];
    this.nextStartTime = 0;
  }

  // ==================== Drift control ====================

  /** Run drift control and then keep the scheduling window filled exactly
   *  once. A successful resync pumps internally, so do not repeat it.
   *  Ratechange passes false to preserve its old no-op behavior when drift
   *  control is not currently applicable. */
  private controlAndPump(pumpWhenSkipped = true): void {
    const result = this.controlTick();
    if (result === "updated" || (result === "skipped" && pumpWhenSkipped)) {
      this.pump();
    }
  }

  private controlTick(): ControlTickResult {
    const ctx = this.context;
    const video = this.videoElement;
    if (!ctx || !video || ctx.state !== "running" || !this.stretcher) {
      return "skipped";
    }
    // Drift control and hard resync are meaningful only when the video clock
    // is trusted. BACKGROUND/RECOVERING free-run: correcting against a frozen
    // or rebuilding video clock replays audio (the "broken record" loop).
    if (this.syncState !== "active" || !this.canScheduleAudio()) {
      return "skipped";
    }

    const drift = this.chainDrift();
    if (drift === null) {
      // Not started or drained: pump continues at the input cursor, or anchors
      // at the video position when there is none.
      return "skipped";
    }

    if (this.hasDriftEma) {
      this.driftEma = this.driftEma + DRIFT_EMA_ALPHA * (drift - this.driftEma);
    } else {
      this.driftEma = drift;
      this.hasDriftEma = true;
    }

    if (Math.abs(drift) > HARD_RESYNC_THRESHOLD) {
      Log.v(TAG, `Emergency hard resync: drift=${drift.toFixed(3)}s`);
      return this.resyncToVideo() ? "pumped" : "skipped";
    }

    // Rate matching: follow video.playbackRate, correct residual drift.
    // Positive drift = audio ahead → slow down (smaller ratio).
    const rate = this.clampedRate();
    const softSyncActive = ctx.currentTime < this.softSyncUntil || Math.abs(this.driftEma) > SOFT_SYNC_EXIT_DRIFT;
    const correctionDrift = softSyncActive ? drift : this.driftEma;
    const correctionMax = softSyncActive ? SOFT_SYNC_RATIO_DRIFT_MAX : RATIO_DRIFT_MAX;
    const correctionGain = softSyncActive ? SOFT_SYNC_DRIFT_GAIN : RATIO_DRIFT_GAIN;
    const correction = Math.min(correctionMax, Math.max(-correctionMax, correctionDrift * correctionGain));
    const bypassDriftLimit = this.wsolaBypassActive ? WSOLA_BYPASS_EXIT_DRIFT : WSOLA_BYPASS_ENTER_DRIFT;
    this.wsolaBypassActive =
      video.playbackRate === 1 &&
      !softSyncActive &&
      Math.abs(drift) <= bypassDriftLimit &&
      Math.abs(this.driftEma) <= bypassDriftLimit;
    const ratio = this.wsolaBypassActive ? 1 : Math.min(2, Math.max(0.5, rate * (1 - correction)));
    this.stretcher.setRatio(ratio);

    if (++this.driftLogCounter >= DRIFT_LOG_TICKS) {
      this.driftLogCounter = 0;
      Log.v(
        TAG,
        `A/V drift=${(this.driftEma * 1000).toFixed(1)}ms, output lag=${(this.outputLag() * 1000).toFixed(1)}ms` +
          `${this.shortfall > 0 ? ` (${(this.shortfall * 1000).toFixed(1)}ms uncompensated)` : ""}, rate=${rate}, stretch ratio=${ratio.toFixed(4)}, mode=${this.wsolaBypassActive ? "bypass" : softSyncActive ? "soft" : "steady"}`,
      );
    }
    return "updated";
  }

  // ==================== Buffer Management ====================

  private trimChunkStart(chunk: AudioChunk, targetTime: number): AudioChunk | null {
    if (targetTime <= chunk.time + GAP_SNAP) {
      return chunk;
    }

    const cutFrames = Math.round((targetTime - chunk.time) * chunk.sampleRate);
    const totalFrames = Math.floor(chunk.samples.length / chunk.channels);
    if (cutFrames >= totalFrames) {
      return null;
    }

    const time = chunk.time + cutFrames / chunk.sampleRate;
    return {
      samples: chunk.samples.subarray(cutFrames * chunk.channels),
      channels: chunk.channels,
      sampleRate: chunk.sampleRate,
      time,
      duration: chunk.endTime - time,
      endTime: chunk.endTime,
    };
  }

  private refillPendingFromBuffer(startTime: number): void {
    if (this.pendingChunks.length >= MAX_PENDING_CHUNKS) return;

    const startIndex = this.findChunkIndexByTime(startTime);
    if (startIndex < 0) return;

    const endTime = startTime + PENDING_REFILL_WINDOW_SEC;
    for (let i = startIndex; i < this.audioBuffer.length && this.pendingChunks.length < MAX_PENDING_CHUNKS; i++) {
      const source = this.audioBuffer[i];
      if (source.endTime <= startTime + GAP_SNAP) {
        continue;
      }
      if (source.time >= endTime) {
        break;
      }

      const chunk = this.trimChunkStart(source, startTime);
      if (!chunk) {
        continue;
      }
      this.pendingChunks.push(chunk);
      startTime = chunk.endTime;
    }
  }

  private insertToBuffer(chunk: AudioChunk): void {
    let low = 0;
    let high = this.audioBuffer.length;
    while (low < high) {
      const mid = (low + high) >>> 1;
      if (this.audioBuffer[mid].time < chunk.time) {
        low = mid + 1;
      } else {
        high = mid;
      }
    }

    let normalized = chunk;
    if (low > 0) {
      const prev = this.audioBuffer[low - 1];
      if (normalized.time > prev.endTime) {
        normalized = { ...normalized, time: prev.endTime, endTime: prev.endTime + normalized.duration };
      } else if (normalized.time < prev.endTime) {
        const trimmed = this.trimChunkStart(normalized, prev.endTime);
        if (!trimmed) {
          return;
        }
        normalized = trimmed;
      }
    }

    if (low < this.audioBuffer.length && Math.abs(this.audioBuffer[low].time - normalized.time) < 0.001) {
      this.audioBuffer[low] = normalized;
    } else if (low < this.audioBuffer.length && normalized.endTime > this.audioBuffer[low].time) {
      const next = this.audioBuffer[low];
      const keepFrames = Math.max(0, Math.round((next.time - normalized.time) * normalized.sampleRate));
      if (keepFrames === 0) {
        return;
      }
      const totalFrames = Math.floor(normalized.samples.length / normalized.channels);
      const frames = Math.min(keepFrames, totalFrames);
      const endTime = normalized.time + frames / normalized.sampleRate;
      this.audioBuffer.splice(low, 0, {
        samples: normalized.samples.subarray(0, frames * normalized.channels),
        channels: normalized.channels,
        sampleRate: normalized.sampleRate,
        time: normalized.time,
        duration: endTime - normalized.time,
        endTime,
      });
    } else {
      this.audioBuffer.splice(low, 0, normalized);
    }
  }

  /** Remove buffered audio that is too far behind the current playback position.
   *  Same strategy as MSE SourceBuffer cleanup: relative to currentTime.
   *  Outside ACTIVE, video.currentTime may be frozen (background free-run —
   *  exactly the case motivating this state), so it must not be the fallback
   *  reference: that would stop advancing and let the buffer grow unbounded.
   *  Prefer the end of the scheduled audio, then the newest buffered timestamp —
   *  both keep advancing as data arrives even if every clock is stalled. */
  private cleanupBuffer(): void {
    if (this.audioBuffer.length === 0 || !this.videoElement) return;

    const referenceTime =
      this.syncState === "active"
        ? this.videoElement.currentTime
        : this.nextStartTime > (this.context?.currentTime ?? 0)
          ? this.outputStreamCursor
          : this.audioBuffer[this.audioBuffer.length - 1].endTime;

    if (referenceTime - this.audioBuffer[0].time < this.config.bufferCleanupMaxBackward) return;

    const cutoff = referenceTime - this.config.bufferCleanupMinBackward;
    let removeCount = 0;
    for (let i = 0; i < this.audioBuffer.length; i++) {
      if (this.audioBuffer[i].endTime < cutoff) {
        removeCount++;
      } else {
        break;
      }
    }
    if (removeCount > 0) {
      this.audioBuffer.splice(0, removeCount);
    }
  }

  private findChunkIndexByTime(targetTime: number): number {
    if (this.audioBuffer.length === 0) return -1;

    let low = 0;
    let high = this.audioBuffer.length - 1;
    while (low <= high) {
      const mid = (low + high) >>> 1;
      const chunk = this.audioBuffer[mid];
      if (targetTime >= chunk.time && targetTime < chunk.endTime) {
        return mid;
      } else if (targetTime < chunk.time) {
        high = mid - 1;
      } else {
        low = mid + 1;
      }
    }

    if (low > 0) return low - 1;
    return low < this.audioBuffer.length ? low : -1;
  }

  // ==================== Resync / Seek ====================

  /**
   * Rebuild the scheduling chain from the seek buffer at a target position
   * (used for seeks, resume after pause/suspend, and hard resyncs).
   * Returns false when the target is not covered by the buffer.
   */
  private resyncFromBuffer(targetTime: number): boolean {
    this.cancelChain(true);
    this.pendingChunks = [];
    this.inputCursor = null;
    this.resetDriftState();

    const startIndex = this.findChunkIndexByTime(targetTime);
    if (startIndex < 0) {
      Log.v(TAG, "Resync target not in buffer, waiting for new data");
      return false;
    }

    this.refillPendingFromBuffer(targetTime);
    if (this.pendingChunks.length === 0) {
      // findChunkIndexByTime clamps to the nearest chunk instead of returning
      // -1 for a target before/after all buffered data (e.g. the video clock
      // moved outside the retained window during a long background stay), so
      // startIndex >= 0 above does not guarantee targetTime is covered. Treat
      // "nothing to schedule" the same as "not in buffer" so callers (notably
      // completeRecovery) escalate instead of silently leaving audio muted.
      Log.v(TAG, "Resync target not covered by buffer, waiting for new data");
      return false;
    }
    Log.v(TAG, `Resync at ${targetTime.toFixed(3)}s, refilled ${this.pendingChunks.length} chunks`);
    this.pump();
    return true;
  }

  /** Rebuild the chain so that it is heard at the current video position. */
  private resyncToVideo(): boolean {
    return this.resyncFromBuffer(this.syncTarget());
  }

  private onVideoSeeking(): void {
    this.isBuffering = false;
    this.cancelChain();
    this.pendingChunks = [];
    this.isSeeking = true;

    if (this.startupSyncState !== "complete") {
      // User/media seeks remain exact and cancel startup rate control.
      this.restoreStartupPlaybackRate();
      this.startupSyncState = "disabled";
      this.startupSyncWaitStartedAt = null;
    }
  }

  private onVideoSeeked(): void {
    if (!this.videoElement) return;

    Log.v(TAG, `Video seeked to ${this.videoElement.currentTime.toFixed(3)}, resyncing audio`);
    this.isSeeking = false;
    // A completed seek makes video.currentTime authoritative in any state.
    if (this.syncState === "recovering") {
      this.setSyncState(this.isVideoVisible() ? "active" : "background");
    }
    this.resyncToVideo();
  }

  // ==================== Playback Control ====================

  /** The video is playing as far as the user is concerned; it may still be buffering. */
  private videoWantsOutput(): boolean {
    return !!this.videoElement && !this.videoElement.paused && !this.videoElement.error;
  }

  /**
   * Make the output follow the video: running while it plays, stopped otherwise.
   * Safe to call at any time. `immediate` skips the retry interval, for calls
   * that can change the outcome (play, user gesture).
   */
  private reconcileOutput(immediate = false): void {
    const output = this.output;
    if (!output || !this.videoElement) return;
    const { context, element } = output;

    if (!this.videoWantsOutput()) {
      // Also while suspended or interrupted: a pending resume, or the system
      // ending an interruption, would otherwise start it later.
      if (context.state === "running" || !this.outputStopRequested) {
        this.outputStopRequested = true;
        this.lastResumeAttempt = Number.NEGATIVE_INFINITY;
        context.suspend().catch(() => {});
      }
      if (element && !element.paused) element.pause();
      return;
    }

    this.outputStopRequested = false;
    const now = performance.now();
    // The element first: it must still be within the gesture.
    if (element?.paused && (immediate || now - this.lastElementPlayAttempt >= OUTPUT_RETRY_MS)) {
      this.lastElementPlayAttempt = now;
      element.play().catch(() => {
        Log.w(TAG, "Failed to play audio element");
      });
    }
    // If a suspend() is still in flight, onstatechange gets here again.
    if (context.state !== "running" && (immediate || now - this.lastResumeAttempt >= OUTPUT_RETRY_MS)) {
      this.lastResumeAttempt = now;
      // onstatechange drives the rest. The promise stays pending while blocked.
      context.resume().catch(() => {
        if (this.context === context && (context.state as string) !== "interrupted") this.notifyAutoplayBlocked();
      });
    }
  }

  /** Restart the output, then replace it, when its clock stops although it claims to run. */
  private checkOutputClock(): void {
    const ctx = this.context;
    if (ctx?.state !== "running" || !this.videoWantsOutput()) {
      this.clockReading = null;
      return;
    }

    const now = performance.now();
    const reading = this.clockReading;
    if (!reading || reading.value !== ctx.currentTime) {
      if (reading) this.frozenRecoveries = 0;
      this.clockReading = { value: ctx.currentTime, since: now, count: 1 };
      return;
    }
    reading.count++;
    if (now - reading.since < OUTPUT_FROZEN_MS || reading.count < OUTPUT_FROZEN_READINGS) return;

    this.clockReading = null;
    this.frozenRecoveries++;
    if (this.frozenRecoveries === 1) {
      Log.w(TAG, "Audio output clock stopped; restarting the output");
      // onstatechange("suspended") resumes it.
      this.lastResumeAttempt = Number.NEGATIVE_INFINITY;
      ctx.suspend().catch(() => {});
    } else if (this.frozenRecoveries === 2) {
      Log.w(TAG, "Audio output clock still stopped; replacing the output");
      this.cancelChain();
      this.pendingChunks = [];
      this.inputCursor = null;
      this.resetDriftState();
      this.closeOutput(false);
      this.openOutput();
      this.reconcileOutput(true);
      this.pump();
    }
  }

  private play(): void {
    this.reconcileOutput(true);
    // A recovery timeout that expired during the pause did not count.
    this.armRecoveryTimer();
    // Otherwise onstatechange anchors once the context runs.
    if (this.context?.state !== "running" || this.syncState !== "active" || !this.canScheduleAudio()) return;
    if (this.startupSyncState === "waiting" || this.startupSyncState === "slowing") {
      this.tryStartInitialSync();
    } else {
      this.resyncToVideo();
    }
  }

  private pause(): void {
    this.isBuffering = false;
    this.cancelChain();
    this.pendingChunks = [];
    this.inputCursor = null;
    this.resetStartupSyncWait();
    this.reconcileOutput();
  }

  stop(): void {
    this.cancelChain();
    this.restoreStartupPlaybackRate();

    this.pendingChunks = [];
    this.audioBuffer = [];
    this.startupSyncState = "waiting";
    this.startupSyncWaitStartedAt = null;
    this.startupWaitLogged = false;

    this.isBuffering = false;
    this.isSeeking = false;
    this.inputCursor = null;
    this.stretcher?.reset();
    this.stretcherFailed = false;
    this.softSyncUntil = 0;
    this.resetDriftState();
    this.setSyncState(this.isVideoVisible() ? "active" : "background");
  }

  setVolume(volume: number): void {
    this.volume = Math.max(0, Math.min(1, volume));
    this.updateGain();
  }

  setMuted(muted: boolean): void {
    this.muted = muted;
    this.updateGain();
  }

  private updateGain(): void {
    if (this.gainNode && this.context) {
      const g = this.gainNode.gain;
      g.cancelScheduledValues(this.context.currentTime);
      g.value = this.muted ? 0 : this.volume;
    }
    if (this.output?.element) {
      this.output.element.volume = this.muted ? 0 : this.volume;
    }
  }

  destroy(): void {
    this.stop();
    this.detachVideo();

    if (this.stretcher) {
      this.stretcher.destroy();
      this.stretcher = null;
    }

    // An output with a stopped clock must not be handed to the next player.
    this.closeOutput(this.frozenRecoveries === 0);
  }
}
