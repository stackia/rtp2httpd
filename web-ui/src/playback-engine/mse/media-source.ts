import type { PlayerConfig } from "../config";
import Log from "../utils/logger";

type Track = "video" | "audio";
const TRACKS: Track[] = ["video", "audio"];

interface RemoveRange {
  start: number;
  end: number;
}

interface PendingSegment {
  data: ArrayBuffer;
  timestampOffset?: number;
}

export interface TrackInitSegment {
  track: Track;
  data: ArrayBuffer;
  codec: string;
  container: string;
}

interface MSEMediaSource extends EventTarget {
  readyState: string;
  duration: number;
  streaming?: boolean;
  addSourceBuffer(mimeType: string): SourceBuffer;
  removeSourceBuffer(sb: SourceBuffer): void;
  endOfStream(): void;
}

export interface MediaSourceController {
  open(onOpen: () => void): void;
  appendInit(segment: TrackInitSegment): void;
  appendMedia(track: Track, data: ArrayBuffer, timestampOffset?: number): void;
  /** Set the MediaSource duration (e.g. from an HLS VOD playlist) so seeks beyond buffered data are not clamped. */
  setDuration(seconds: number): void;
  endOfStream(): void;
  destroy(): void;
  onBufferFull: (() => void) | null;
  /** Fired when buffer space becomes available again after a previous onBufferFull. */
  onBufferAvailable: (() => void) | null;
  /** Fired after SourceBuffer updateend, when buffered ranges may have changed. */
  onBufferUpdated: (() => void) | null;
  /** ManagedMediaSource: UA wants more media data appended (streaming → true). */
  onStartStreaming: (() => void) | null;
  /** Fired when the MediaSource is closed by the UA (not by destroy), e.g. iOS reclaiming the media pipeline in background. */
  onSourceClose: (() => void) | null;
  onError: ((info: { code: number; msg: string; name?: string; track?: Track; codec?: string }) => void) | null;
}

const TAG = "MSE";

/**
 * Browsers disagree on the codec string of FLAC in MP4: older ones only know
 * "flac", Safari only "fLaC". Some Chrome versions report "fLaC" as supported
 * but cannot play it, so it comes second.
 */
const FLAC_CODEC_STRINGS = ["flac", "fLaC"];

function resolveMimeType(container: string, codec: string, isTypeSupported: (mimeType: string) => boolean): string {
  // Quoting is required when the codec list contains commas (muxed fMP4 renditions)
  const candidates = (codec === "flac" ? FLAC_CODEC_STRINGS : [codec]).map((candidate) =>
    candidate ? `${container};codecs="${candidate}"` : container,
  );
  return (
    candidates.find((mimeType, i) => i < candidates.length - 1 && isTypeSupported(mimeType)) ??
    candidates[candidates.length - 1]
  );
}

export function createMediaSourceController(video: HTMLVideoElement, config: PlayerConfig): MediaSourceController {
  // Use ManagedMediaSource only if w3c MediaSource is not available (e.g. iOS Safari)
  const selfRecord = self as unknown as Record<string, unknown>;
  const useManagedMediaSource = "ManagedMediaSource" in self && !("MediaSource" in self);
  const MSEConstructor = (useManagedMediaSource ? selfRecord.ManagedMediaSource : selfRecord.MediaSource) as {
    new (): MSEMediaSource;
    isTypeSupported(mimeType: string): boolean;
  };

  let mediaSource: MSEMediaSource | null = null;
  let objectURL: string | null = null;

  const sourceBuffers: Record<Track, SourceBuffer | null> = { video: null, audio: null };
  const pendingSegments: Record<Track, PendingSegment[]> = { video: [], audio: [] };
  const pendingRemoveRanges: Record<Track, RemoveRange[]> = { video: [], audio: [] };
  const mimeTypes: Record<Track, string | null> = { video: null, audio: null };
  const disabledTracks = new Set<Track>();

  let isBufferFull = false;
  let hasPendingEos = false;
  let pendingDuration: number | null = null;

  // Deferred init segments: queued before sourceopen fires
  let pendingSourceBufferInit: TrackInitSegment[] = [];

  /** Removes all event listeners. */
  const listeners = new AbortController();
  const { signal } = listeners;

  // Once a SourceBuffer is full, only playback frees space in it. New input may
  // be paused or finished by then, so retry as the playhead advances.
  const onTimeUpdate = () => {
    if (isBufferFull && hasPendingSegments()) {
      tryAppendPending();
    }
  };

  // --- Internal helpers ---

  function hasPendingSegments(): boolean {
    return pendingSegments.video.length > 0 || pendingSegments.audio.length > 0;
  }

  function hasPendingRemoveRanges(): boolean {
    return pendingRemoveRanges.video.length > 0 || pendingRemoveRanges.audio.length > 0;
  }

  function disableTrack(track: Track): void {
    disabledTracks.add(track);
    pendingSegments[track] = [];
    pendingRemoveRanges[track] = [];
    pendingSourceBufferInit = pendingSourceBufferInit.filter((pending) => pending.track !== track);
  }

  function doRemoveRanges(): void {
    for (const track of TRACKS) {
      const sb = sourceBuffers[track];
      if (!sb || sb.updating) {
        continue;
      }
      const ranges = pendingRemoveRanges[track];
      while (ranges.length > 0 && !sb.updating) {
        const range = ranges.shift() as RemoveRange;
        sb.remove(range.start, range.end);
      }
    }
  }

  let appendGateLogged = false;

  function canAppendToManagedSource(): boolean {
    // ManagedMediaSource only accepts appends while streaming === true.
    // When the property is absent (regular MediaSource), always allow appends.
    const allowed = !useManagedMediaSource || mediaSource?.streaming !== false;
    if (!allowed && !appendGateLogged) {
      appendGateLogged = true;
      Log.v(
        TAG,
        `Appends deferred: MMS streaming=false (pending video:${pendingSegments.video.length} audio:${pendingSegments.audio.length})`,
      );
    }
    return allowed;
  }

  function bufferedSummary(): string {
    const fmt = (sb: SourceBuffer | null): string => {
      if (!sb) return "-";
      const parts: string[] = [];
      for (let i = 0; i < sb.buffered.length; i++) {
        parts.push(`${sb.buffered.start(i).toFixed(2)}-${sb.buffered.end(i).toFixed(2)}`);
      }
      return parts.join(",") || "empty";
    };
    return `video[${fmt(sourceBuffers.video)}] audio[${fmt(sourceBuffers.audio)}]`;
  }

  function flushPendingSourceBufferInit(): void {
    if (pendingSourceBufferInit.length === 0 || mediaSource?.readyState !== "open") {
      return;
    }
    const pendings = pendingSourceBufferInit;
    pendingSourceBufferInit = [];
    for (const pending of pendings) {
      createSourceBuffer(pending);
    }
  }

  function tryAppendPending(): void {
    if (mediaSource?.readyState !== "open" || !canAppendToManagedSource()) {
      return;
    }
    if (hasPendingRemoveRanges()) {
      doRemoveRanges();
      return;
    }
    if (hasPendingSegments()) {
      doAppendSegments();
    }
  }

  function doAppendSegments(): void {
    for (const track of TRACKS) {
      const sb = sourceBuffers[track];
      if (!sb || sb.updating) {
        continue;
      }
      if (!canAppendToManagedSource()) {
        return;
      }

      if (pendingSegments[track].length > 0) {
        const entry = pendingSegments[track].shift() as PendingSegment;

        if (!entry || entry.data.byteLength === 0) {
          continue;
        }

        try {
          if (entry.timestampOffset !== undefined) {
            sb.timestampOffset = entry.timestampOffset / 1000;
          }
          sb.appendBuffer(entry.data);
          if (isBufferFull) {
            isBufferFull = false;
            mse.onBufferAvailable?.();
          }
        } catch (error: unknown) {
          pendingSegments[track].unshift(entry);
          if ((error as DOMException).code === 22) {
            // QuotaExceededError
            if (!isBufferFull) {
              mse.onBufferFull?.();
            }
            isBufferFull = true;
          } else {
            Log.e(TAG, (error as Error).message);
            mse.onError?.({
              code: (error as DOMException).code,
              msg: (error as Error).message,
            });
          }
        }
      }
    }
  }

  function needCleanupSourceBuffer(): boolean {
    const currentTime = video.currentTime;
    for (const track of TRACKS) {
      const sb = sourceBuffers[track];
      if (sb) {
        const buffered = sb.buffered;
        if (buffered.length >= 1) {
          if (currentTime - buffered.start(0) >= config.bufferCleanupMaxBackward) {
            return true;
          }
        }
      }
    }
    return false;
  }

  function doCleanupSourceBuffer(): void {
    const currentTime = video.currentTime;
    for (const track of TRACKS) {
      const sb = sourceBuffers[track];
      if (sb) {
        const buffered = sb.buffered;
        let doRemove = false;

        for (let i = 0; i < buffered.length; i++) {
          const start = buffered.start(i);
          const end = buffered.end(i);

          if (start <= currentTime && currentTime < end + 3) {
            // padding 3 seconds
            if (currentTime - start >= config.bufferCleanupMaxBackward) {
              doRemove = true;
              const removeEnd = currentTime - config.bufferCleanupMinBackward;
              pendingRemoveRanges[track].push({ start, end: removeEnd });
            }
          } else if (end < currentTime - config.bufferCleanupMaxBackward) {
            // Drop stale ranges left behind after a forward seek (e.g. Go Live), but
            // keep recent rewind history — immediate removal on end < currentTime was
            // wiping the DVR window users expect to seek back into.
            doRemove = true;
            pendingRemoveRanges[track].push({ start, end });
          }
        }

        if (doRemove && !sb.updating) {
          doRemoveRanges();
        }
      }
    }
  }

  function tryApplyDuration(): void {
    if (pendingDuration === null || mediaSource?.readyState !== "open") {
      return;
    }
    if (sourceBuffers.video?.updating || sourceBuffers.audio?.updating) {
      return; // retried on the next updateend
    }
    try {
      if (!(mediaSource.duration >= pendingDuration)) {
        mediaSource.duration = pendingDuration;
      }
      pendingDuration = null;
    } catch (error: unknown) {
      Log.w(TAG, `Failed to set duration: ${(error as Error).message}`);
    }
  }

  function onSourceBufferUpdateEnd(): void {
    mse.onBufferUpdated?.();
    tryApplyDuration();
    if (hasPendingRemoveRanges()) {
      doRemoveRanges();
    } else if (hasPendingSegments()) {
      tryAppendPending();
    } else if (hasPendingEos) {
      mse.endOfStream();
    } else if (isBufferFull) {
      // All queued segments drained and removals finished — buffer has room again
      isBufferFull = false;
      mse.onBufferAvailable?.();
    }
  }

  function reportTrackError(error: DOMException, { track, codec }: TrackInitSegment): void {
    mse.onError?.({ code: error.code, msg: error.message, name: error.name, track, codec });
  }

  function createSourceBuffer(init: TrackInitSegment): void {
    const { track, codec, container } = init;
    if (disabledTracks.has(track)) {
      return;
    }
    if (mediaSource?.readyState !== "open") {
      return;
    }

    const mimeType = resolveMimeType(container, codec, MSEConstructor.isTypeSupported);

    if (mimeType !== mimeTypes[track]) {
      const existing = sourceBuffers[track];
      if (existing) {
        // Mid-stream codec change: addSourceBuffer would throw QuotaExceededError once
        // the media engine has initialized, so switch the existing SourceBuffer's type.
        try {
          existing.changeType(mimeType);
          mimeTypes[track] = mimeType;
        } catch (error: unknown) {
          Log.e(TAG, `changeType failed: ${(error as Error).message}`);
          if ((error as DOMException).name === "NotSupportedError") {
            disableTrack(track);
          }
          reportTrackError(error as DOMException, init);
        }
        return;
      }
      try {
        const sb = mediaSource.addSourceBuffer(mimeType);
        sourceBuffers[track] = sb;

        sb.addEventListener("error", (e) => Log.e(TAG, "SourceBuffer Error:", e), { signal });
        sb.addEventListener("updateend", onSourceBufferUpdateEnd, { signal });
      } catch (error: unknown) {
        Log.e(TAG, (error as Error).message);
        // Without a SourceBuffer nothing on this track can ever be appended, and
        // segments kept for it would hold back the end of the stream.
        disableTrack(track);
        reportTrackError(error as DOMException, init);
        return;
      }
      mimeTypes[track] = mimeType;
    }
  }

  // --- The MSE object ---

  const mse: MediaSourceController = {
    onBufferFull: null,
    onBufferAvailable: null,
    onBufferUpdated: null,
    onStartStreaming: null,
    onSourceClose: null,
    onError: null,

    open(onOpen: () => void): void {
      if (mediaSource) {
        Log.e(TAG, "MediaSource has already been attached");
        return;
      }

      if (useManagedMediaSource) {
        Log.v(TAG, "Using ManagedMediaSource");
      }

      const ms = new MSEConstructor();
      mediaSource = ms;

      video.addEventListener("timeupdate", onTimeUpdate, { signal });
      ms.addEventListener(
        "sourceopen",
        () => {
          Log.v(TAG, "MediaSource onSourceOpen");
          flushPendingSourceBufferInit();
          tryAppendPending();
          onOpen();
        },
        { signal, once: true },
      );
      ms.addEventListener("sourceended", () => Log.v(TAG, "MediaSource onSourceEnded"), { signal });
      ms.addEventListener(
        "sourceclose",
        () => {
          Log.w(TAG, "MediaSource closed unexpectedly (e.g. reclaimed by the OS in background)");
          listeners.abort();
          // The SourceBuffers are detached now; accessing them (even .buffered)
          // throws InvalidStateError. Drop the refs so queued appends become no-ops.
          for (const track of TRACKS) {
            sourceBuffers[track] = null;
            mimeTypes[track] = null;
          }
          mse.onSourceClose?.();
        },
        { signal },
      );

      if (useManagedMediaSource) {
        ms.addEventListener(
          "startstreaming",
          () => {
            appendGateLogged = false;
            Log.v(
              TAG,
              `ManagedMediaSource onStartStreaming, pending video:${pendingSegments.video.length} audio:${pendingSegments.audio.length}, buffered: ${bufferedSummary()}`,
            );
            flushPendingSourceBufferInit();
            tryAppendPending();
            mse.onStartStreaming?.();
          },
          { signal },
        );
        ms.addEventListener(
          "endstreaming",
          () => Log.v(TAG, `ManagedMediaSource onEndStreaming, buffered: ${bufferedSummary()}`),
          { signal },
        );
      }

      // Attach MediaSource to video element (blob URL for both MSE and MMS per spec examples)
      if (useManagedMediaSource) {
        video.disableRemotePlayback = true;
      }
      objectURL = URL.createObjectURL(ms as unknown as MediaSource);
      video.src = objectURL;
    },

    appendInit(init: TrackInitSegment): void {
      const { track, data, codec, container } = init;
      if (disabledTracks.has(track)) {
        return;
      }
      if (mediaSource?.readyState !== "open" || mediaSource.streaming === false) {
        pendingSourceBufferInit.push(init);
        pendingSegments[track].push({ data });
        return;
      }

      Log.v(TAG, `Received Initialization Segment: ${container} ${codec}`);
      createSourceBuffer(init);
      if (disabledTracks.has(track)) {
        return;
      }
      pendingSegments[track].push({ data });
      tryAppendPending();
    },

    appendMedia(track: Track, data: ArrayBuffer, timestampOffset?: number): void {
      if (disabledTracks.has(track)) {
        return;
      }
      pendingSegments[track].push({ data, timestampOffset });

      // After the MediaSource closes (e.g. iOS background reclaim), the
      // SourceBuffers are dead — touching them throws InvalidStateError.
      if (mediaSource?.readyState !== "open") {
        return;
      }

      if (needCleanupSourceBuffer()) {
        doCleanupSourceBuffer();
      }

      tryAppendPending();
    },

    setDuration(seconds: number): void {
      pendingDuration = seconds;
      tryApplyDuration();
    },

    endOfStream(): void {
      if (mediaSource?.readyState !== "open") {
        if (mediaSource?.readyState === "closed" && hasPendingSegments()) {
          hasPendingEos = true;
        }
        return;
      }
      const sbVideo = sourceBuffers.video;
      const sbAudio = sourceBuffers.audio;
      if (sbVideo?.updating || sbAudio?.updating || hasPendingSegments()) {
        hasPendingEos = true;
      } else {
        hasPendingEos = false;
        mediaSource.endOfStream();
      }
    },

    destroy(): void {
      listeners.abort();
      const ms = mediaSource;
      if (ms) {
        for (const track of TRACKS) {
          pendingSegments[track] = [];
          pendingRemoveRanges[track] = [];
          mimeTypes[track] = null;
          const sb = sourceBuffers[track];
          sourceBuffers[track] = null;
          if (!sb || ms.readyState === "closed") continue;
          try {
            ms.removeSourceBuffer(sb);
          } catch (error: unknown) {
            Log.e(TAG, (error as Error).message);
          }
        }
        mediaSource = null;
        pendingSourceBufferInit = [];

        video.removeAttribute("src");
        video.load();
      }

      if (objectURL) {
        URL.revokeObjectURL(objectURL);
        objectURL = null;
      }

      mse.onBufferFull = null;
      mse.onBufferAvailable = null;
      mse.onBufferUpdated = null;
      mse.onStartStreaming = null;
      mse.onSourceClose = null;
      mse.onError = null;
    },
  };

  return mse;
}
