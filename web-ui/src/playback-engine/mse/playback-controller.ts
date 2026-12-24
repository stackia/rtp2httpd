import { markPlaybackUnlocked, PCMAudioPlayer } from "../audio/pcm-audio-player";
import type { PlayerConfig } from "../config";
import { PlayerErrors } from "../errors";
import { type LiveSessionAnchor, lagBehindLiveEdge } from "../timeline/wall-clock";
import type { MSEPlaybackController, PlayerSegment } from "../types";
import Log from "../utils/logger";
import type { WorkerCommand, WorkerEvent } from "../worker/messages";
import TransmuxWorker from "../worker/transmux-worker.ts?worker&inline";
import { extraLatencyForOutputLag, setupLiveSync } from "./live-sync";
import { createMediaSourceController, type MediaSourceController } from "./media-source";

/** Check if a given time position is within any buffered range of the video element. */
export function isBuffered(video: HTMLMediaElement, seconds: number): boolean {
  const buffered = video.buffered;
  for (let i = 0; i < buffered.length; i++) {
    if (seconds >= buffered.start(i) && seconds <= buffered.end(i)) {
      return true;
    }
  }
  return false;
}

/** Forward buffer watermarks for HLS VOD/EVENT: pause fetching when far ahead of playback. */
const VOD_FORWARD_BUFFER_PAUSE = 30;
const BACKPRESSURE_RESUME_BUFFER_AHEAD = 15;
const LIVE_STATE_TOLERANCE = 3;
const TAG = "MSEPlaybackController";
/** The playhead must be frozen this long (while playing) before the gap watchdog intervenes. */
const GAP_STALL_DETECT_MS = 500;
const GAP_WATCHDOG_INTERVAL_MS = 250;
/** Browsers stop slightly before a range end (about one frame); treat that as "at the end". */
const GAP_RANGE_END_TOLERANCE = 0.25;
/** Land slightly inside the next range so the element does not stall on its boundary. */
const GAP_JUMP_OFFSET = 0.01;
const HLS_URL_RE = /\.m3u8?($|\?)/i;

type SourceMode = "continuous-live-ts" | "static-ts-list" | "hls";

export function createMSEPlaybackController(
  video: HTMLVideoElement,
  config: PlayerConfig,
  seekHandlers: Set<(s: number) => void>,
): MSEPlaybackController {
  let mse: MediaSourceController | null = null;
  let worker: Worker | null = null;
  let workerInitialized = false;
  let pendingSegments: PlayerSegment[] | null = null;
  let destroyLiveSync: (() => void) | null = null;
  let mseGeneration = 0;
  /** MSE generation whose media error has already been reported (one report per session). */
  let mseErrorReportedGen = -1;
  let liveSyncEnabled = config.liveSync;
  /** Live edge assuming continuous playback since session start. */
  let liveSessionAnchor: LiveSessionAnchor | null = null;
  let sourceMode: SourceMode = "static-ts-list";
  let hlsLive: boolean | null = null;
  let lastLiveState: boolean | null = null;

  let hlsVodThrottleEnabled = false;
  let watermarkPaused = false;
  let bufferFullPaused = false;

  // PCM audio player for software-decoded audio (MP2)
  let pcmPlayer: PCMAudioPlayer | null = null;
  let pcmPlayerInitPromise: Promise<void> | null = null;
  let startupRateControlActive = false;

  function ensurePCMPlayer(): PCMAudioPlayer {
    if (!pcmPlayer) {
      pcmPlayer = new PCMAudioPlayer(config);
      pcmPlayer.onSuspended = () => impl.onAudioSuspended?.();
      pcmPlayer.onResyncFailed = () => {
        // Post-background audio recovery failed (video clock never came back,
        // or drifted past the audio buffer) — the session must be rebuilt.
        // Route through the normal error path so the app's retry/reload logic
        // (live edge for live, current position for catchup) takes over.
        impl.onError?.({
          category: "media",
          detail: PlayerErrors.AUDIO_RESYNC_FAILED,
          info: "Audio could not re-anchor to the video clock after an interruption",
        });
      };
      pcmPlayer.onStartupSyncFailed = () => {
        impl.onError?.({
          category: "media",
          detail: PlayerErrors.AUDIO_STARTUP_SYNC_FAILED,
          info: "Software-decoded audio could not establish an initial shared timeline with video",
        });
      };
      pcmPlayer.onStartupRateControlChange = (active) => {
        startupRateControlActive = active;
      };
      pcmPlayerInitPromise = pcmPlayer.init();
      pcmPlayer.attachVideo(video);
    }
    return pcmPlayer;
  }

  function destroyPCMPlayer(): void {
    if (pcmPlayer) {
      pcmPlayer.destroy();
      pcmPlayer = null;
      pcmPlayerInitPromise = null;
    }
    startupRateControlActive = false;
  }

  // Init segments are batched and flushed together when the first non-init message
  // arrives. Each worker message is delivered in its own event-loop task; appending
  // the video init segment and yielding lets the UA finish parsing it and lock the
  // SourceBuffer set before the audio init arrives — addSourceBuffer then throws
  // QuotaExceededError ("reached the limit") and the stream plays without sound.
  // Flushing both inits in one task creates all SourceBuffers before any init
  // segment parse can complete (the append algorithm runs as a queued task).
  let pendingInits: { track: "video" | "audio"; data: ArrayBuffer; codec: string; container: string }[] = [];

  function flushPendingInits(): void {
    if (pendingInits.length === 0) return;
    const inits = pendingInits;
    pendingInits = [];
    for (const init of inits) {
      mse?.appendInit(init.track, init.data, init.codec, init.container);
    }
  }

  function handleWorkerMessage(e: MessageEvent): void {
    const msg = e.data as WorkerEvent | { type: "destroyed" };
    if (msg.type === "destroyed") return;
    // Discard stale messages from a previous load generation
    if (msg.gen !== mseGeneration) return;
    // media-info can be posted right before an init-segment; flushing on it would
    // split the batched init appends (see comment above pendingInits)
    if (msg.type !== "init-segment" && msg.type !== "media-info") {
      flushPendingInits();
    }
    switch (msg.type) {
      case "init-segment":
        pendingInits.push({ track: msg.track, data: msg.data, codec: msg.codec, container: msg.container });
        break;
      case "media-info":
        impl.onMediaInfo?.(msg.info);
        break;
      case "media-segment":
        mse?.appendMedia(msg.track, msg.data, msg.timestampOffset);
        break;
      case "error":
        impl.onError?.({
          category: msg.category === "io" ? "io" : "demux",
          detail: msg.detail,
          info: msg.info,
          code: msg.code,
          url: msg.url,
        });
        break;
      case "complete":
        mse?.endOfStream();
        break;
      case "hls-info":
        sourceMode = "hls";
        hlsLive = msg.live;
        updateLiveState();
        if (msg.live) {
          mse?.setDuration(Infinity);
        } else {
          mse?.setDuration(msg.totalDuration);
          hlsVodThrottleEnabled = true;
          updateFetchBackpressure();
        }
        break;
      case "pcm-audio-data": {
        const player = ensurePCMPlayer();
        const pcm = new Float32Array(msg.pcm);
        const gen = mseGeneration;
        pcmPlayerInitPromise?.then(() => {
          if (gen !== mseGeneration) return;
          player.feed(pcm, msg.channels, msg.sampleRate, msg.time);
        });
        break;
      }
    }
  }

  function ensureWorker(): Worker {
    if (!worker) {
      worker = new TransmuxWorker();
      worker.onmessage = handleWorkerMessage;
      workerInitialized = false;
    }
    return worker;
  }

  function getForwardBufferAhead(): number {
    const buffered = video.buffered;
    // Measure forward buffer within the range containing currentTime; after a seek
    // to an unbuffered position, stale ranges further ahead must not count.
    for (let i = 0; i < buffered.length; i++) {
      if (video.currentTime >= buffered.start(i) && video.currentTime <= buffered.end(i)) {
        return buffered.end(i) - video.currentTime;
      }
    }
    return 0;
  }

  function getLastBufferedRange(): { start: number; end: number } | null {
    const buffered = video.buffered;
    if (buffered.length === 0) {
      return null;
    }

    const lastRange = buffered.length - 1;
    return { start: buffered.start(lastRange), end: buffered.end(lastRange) };
  }

  function getOutputLagStatus() {
    return pcmPlayer?.getOutputLagStatus() ?? null;
  }

  function extraLiveLatency(): number {
    return extraLatencyForOutputLag(config, getOutputLagStatus()?.lag ?? 0);
  }

  function startLiveSync(): void {
    destroyLiveSync = setupLiveSync(
      video,
      config,
      getLiveEdgeLatency,
      () => !startupRateControlActive,
      getOutputLagStatus,
    );
  }

  function getContinuousLiveTsGoLiveTarget(): number | null {
    const range = getLastBufferedRange();
    if (!range) {
      return null;
    }

    const target = range.end - config.liveSyncTargetLatency - extraLiveLatency();

    if (target < range.start || target > range.end) {
      return null;
    }
    return target;
  }

  function isContinuousLiveTsLive(): boolean {
    const range = getLastBufferedRange();
    if (!range) {
      return true;
    }

    const target = Math.max(range.start, range.end - config.liveSyncTargetLatency - extraLiveLatency());
    return video.currentTime >= target - LIVE_STATE_TOLERANCE && video.currentTime <= range.end + LIVE_STATE_TOLERANCE;
  }

  /** Seconds behind the source-mode live edge; live-sync keeps this near the target latency. */
  function getLiveEdgeLatency(): number | null {
    if (sourceMode === "continuous-live-ts") {
      const range = getLastBufferedRange();
      return range ? range.end - video.currentTime : null;
    }
    if (sourceMode === "hls") {
      if (hlsLive === false || !liveSessionAnchor) {
        return null;
      }
      return lagBehindLiveEdge(liveSessionAnchor, video.currentTime);
    }
    return null;
  }

  function computeLiveState(): boolean {
    if (sourceMode === "continuous-live-ts") {
      return isContinuousLiveTsLive();
    }
    if (sourceMode === "hls") {
      if (hlsLive === false) {
        return false;
      }
      if (!liveSessionAnchor) {
        return true;
      }
      return lagBehindLiveEdge(liveSessionAnchor, video.currentTime) < LIVE_STATE_TOLERANCE + extraLiveLatency();
    }
    return false;
  }

  function updateLiveState(): void {
    const next = computeLiveState();
    if (next === lastLiveState) {
      return;
    }
    lastLiveState = next;
    impl.onLiveStateChange?.(next);
  }

  function pauseWorkerForBackpressure(kind: "watermark" | "buffer-full"): void {
    if (kind === "watermark") {
      watermarkPaused = true;
    } else {
      bufferFullPaused = true;
    }
    worker?.postMessage({ type: "pause" } satisfies WorkerCommand);
  }

  function resumeWorkerFromBackpressure(): void {
    watermarkPaused = false;
    bufferFullPaused = false;
    worker?.postMessage({ type: "resume" } satisfies WorkerCommand);
  }

  function updateFetchBackpressure(): void {
    const ahead = getForwardBufferAhead();

    if (watermarkPaused || bufferFullPaused) {
      if (ahead < BACKPRESSURE_RESUME_BUFFER_AHEAD) {
        resumeWorkerFromBackpressure();
      }
      return;
    }

    if (hlsVodThrottleEnabled && ahead > VOD_FORWARD_BUFFER_PAUSE) {
      pauseWorkerForBackpressure("watermark");
    }
  }

  /** Re-evaluate fetching after an in-buffer seek (worker may have paused on buffer full). */
  function resumeWorkerAfterBufferSeek(): void {
    updateFetchBackpressure();
    updateLiveState();
  }

  /** Seek within existing MSE buffer without reloading the stream. */
  function bufferSeek(seconds: number): boolean {
    if (!isBuffered(video, seconds)) {
      return false;
    }
    video.currentTime = seconds;
    resumeWorkerAfterBufferSeek();
    return true;
  }

  function seekTo(seconds: number): void {
    if (bufferSeek(seconds)) {
      return;
    }
    for (const h of seekHandlers) {
      h(seconds);
    }
  }

  function goLiveTo(targetMseSeconds: number): void {
    if (sourceMode === "continuous-live-ts") {
      const bufferedTarget = getContinuousLiveTsGoLiveTarget();
      if (bufferedTarget !== null && bufferSeek(bufferedTarget)) {
        return;
      }
      // Use the session target for the fallback so the outer handler treats it as a live-edge reload.
      for (const h of seekHandlers) {
        h(targetMseSeconds);
      }
      return;
    }

    seekTo(targetMseSeconds);
  }

  function inferSourceMode(segments: PlayerSegment[]): SourceMode {
    const firstSegment = segments[0];
    if (!firstSegment) {
      return "static-ts-list";
    }
    if (segments.length === 1 && HLS_URL_RE.test(firstSegment.url)) {
      return "hls";
    }
    if (segments.length === 1 && (firstSegment.duration ?? 0) === 0) {
      return "continuous-live-ts";
    }
    return "static-ts-list";
  }

  function resetFetchBackpressure(): void {
    hlsVodThrottleEnabled = false;
    watermarkPaused = false;
    bufferFullPaused = false;
  }

  function loadInWorker(segments: PlayerSegment[]): void {
    const w = ensureWorker();
    if (!workerInitialized) {
      const initCmd: WorkerCommand = { type: "init", segments, config, gen: mseGeneration };
      w.postMessage(initCmd);
      const startCmd: WorkerCommand = { type: "start" };
      w.postMessage(startCmd);
      workerInitialized = true;
    } else {
      const cmd: WorkerCommand = { type: "load-segments", segments, gen: mseGeneration };
      w.postMessage(cmd);
    }
  }

  /** Create (or recreate) MSE and attach to video element. */
  function initMSE(): void {
    mse = createMediaSourceController(video, config);
    if (sourceMode === "continuous-live-ts") {
      mse.setDuration(Infinity);
    }

    mse.open(() => {
      if (pendingSegments) {
        loadInWorker(pendingSegments);
        pendingSegments = null;
      }
    });

    mse.onBufferFull = () => {
      pauseWorkerForBackpressure("buffer-full");
    };

    mse.onBufferAvailable = () => {
      updateFetchBackpressure();
    };

    mse.onBufferUpdated = () => {
      updateFetchBackpressure();
      updateLiveState();
    };

    mse.onStartStreaming = () => {
      if (watermarkPaused || bufferFullPaused) {
        updateFetchBackpressure();
        return;
      }
      worker?.postMessage({ type: "resume" } satisfies WorkerCommand);
    };

    // Note: onEndStreaming intentionally does NOT pause the worker. The MSE layer
    // already defers appends while ManagedMediaSource streaming=false.

    mse.onSourceClose = () => {
      // The UA killed the media pipeline (e.g. iOS reclaiming resources in
      // background). Stop fetching — this session cannot be revived.
      const cmd: WorkerCommand = { type: "pause" };
      worker?.postMessage(cmd);
      if (document.visibilityState === "visible") {
        // Unexpected closure while visible: surface as an error so the app retries
        impl.onError?.({
          category: "media",
          detail: PlayerErrors.MEDIA_SOURCE_CLOSED,
          info: "MediaSource was closed unexpectedly",
        });
      }
      // When hidden, stay quiet: retrying in background would fail repeatedly and
      // exhaust the app's retry budget. The app reloads the stream on foreground.
    };

    mse.onError = (info) => {
      if (info.name === "NotSupportedError" && info.track) {
        impl.onError?.({
          category: "media",
          detail: PlayerErrors.CODEC_UNSUPPORTED,
          info: info.msg,
          code: info.code,
          track: info.track,
          codec: info.codec,
        });
        return;
      }
      mseErrorReportedGen = mseGeneration;
      impl.onError?.({
        category: "media",
        detail: PlayerErrors.MEDIA_MSE_ERROR,
        info: info.msg,
      });
    };
  }

  function initLiveHelpers(): void {
    if (!destroyLiveSync && liveSyncEnabled) {
      startLiveSync();
    }
  }

  const onVideoPlay = () => {
    markPlaybackUnlocked();
    updateLiveState();
  };
  const onVideoTimeUpdate = () => {
    updateFetchBackpressure();
    updateLiveState();
  };
  video.addEventListener("play", onVideoPlay);
  video.addEventListener("timeupdate", onVideoTimeUpdate);

  // A fatal decode error stops the media pipeline, but unless a later append
  // fails nothing reports it: playback would freeze with video.error set.
  const onVideoError = () => {
    const mediaError = video.error;
    if (!mse || mediaError?.code !== MediaError.MEDIA_ERR_DECODE) return;
    if (mseErrorReportedGen === mseGeneration) return;
    mseErrorReportedGen = mseGeneration;
    impl.onError?.({
      category: "media",
      detail: PlayerErrors.MEDIA_MSE_ERROR,
      info: `HTMLMediaElement.error: ${mediaError.message || `code=${mediaError.code}`}`,
      code: mediaError.code,
    });
  };
  video.addEventListener("error", onVideoError);

  // Buffer-hole watchdog: MSE never plays across a gap between buffered ranges,
  // it waits there forever without raising an error. Skip the hole once the
  // playhead has stopped at the end of a range and more media is buffered after it.
  let lastPlayheadTime = -1;
  let lastPlayheadMoveAt = 0;
  function checkBufferHole(): void {
    const now = performance.now();
    const currentTime = video.currentTime;
    if (video.paused || video.seeking || video.ended || video.playbackRate === 0 || currentTime !== lastPlayheadTime) {
      lastPlayheadTime = currentTime;
      lastPlayheadMoveAt = now;
      return;
    }
    if (now - lastPlayheadMoveAt < GAP_STALL_DETECT_MS || video.readyState >= HTMLMediaElement.HAVE_FUTURE_DATA) {
      return;
    }
    const buffered = video.buffered;
    for (let i = 0; i < buffered.length; i++) {
      const start = buffered.start(i);
      const end = buffered.end(i);
      if (currentTime >= start && currentTime < end - GAP_RANGE_END_TOLERANCE) {
        return; // stalled with media ahead in the same range: not a buffer hole
      }
      if (start > currentTime) {
        Log.w(TAG, `Skipping ${Math.round((start - currentTime) * 1000)}ms buffer hole at ${currentTime.toFixed(3)}s`);
        lastPlayheadMoveAt = now;
        video.currentTime = start + GAP_JUMP_OFFSET;
        return;
      }
    }
  }
  const bufferHoleTimer = setInterval(checkBufferHole, GAP_WATCHDOG_INTERVAL_MS);

  const impl: MSEPlaybackController = {
    onError: null,

    loadSegments(segments: PlayerSegment[]) {
      mseGeneration++;
      pendingInits = [];
      pendingSegments = segments;
      sourceMode = inferSourceMode(segments);
      hlsLive = null;
      resetFetchBackpressure();
      updateLiveState();
      if (mse) {
        mse.destroy();
        mse = null;
      }
      destroyPCMPlayer();
      initMSE();
      initLiveHelpers();
    },

    setLiveSync(enabled: boolean) {
      if (enabled && !destroyLiveSync) {
        liveSyncEnabled = true;
        startLiveSync();
      } else if (!enabled && destroyLiveSync) {
        liveSyncEnabled = false;
        destroyLiveSync();
        destroyLiveSync = null;
      }
    },

    seek(seconds: number) {
      seekTo(seconds);
    },

    goLive(targetMseSeconds: number) {
      goLiveTo(targetMseSeconds);
    },

    setLiveSessionAnchor(anchor: LiveSessionAnchor) {
      liveSessionAnchor = anchor;
      updateLiveState();
    },

    suspend() {
      mseGeneration++;
      resetFetchBackpressure();
      pendingInits = [];
      pendingSegments = null;
      sourceMode = "static-ts-list";
      hlsLive = null;
      updateLiveState();
      if (worker) {
        const cmd: WorkerCommand = { type: "reset" };
        worker.postMessage(cmd);
        workerInitialized = false;
      }
      if (mse) {
        mse.destroy();
        mse = null;
      }
      destroyPCMPlayer();
      destroyLiveSync?.();
      destroyLiveSync = null;
    },

    destroy() {
      impl.suspend();
      video.removeEventListener("play", onVideoPlay);
      video.removeEventListener("timeupdate", onVideoTimeUpdate);
      video.removeEventListener("error", onVideoError);
      clearInterval(bufferHoleTimer);
      if (worker) {
        const cmd: WorkerCommand = { type: "destroy" };
        worker.postMessage(cmd);
        worker.terminate();
        worker = null;
      }
      workerInitialized = false;
    },
  };

  return impl;
}
