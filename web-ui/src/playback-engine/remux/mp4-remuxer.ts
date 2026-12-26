import {
  AUDIO_TRACK_ID,
  type AudioSample,
  type AudioTrack,
  type AudioTrackMetadata,
  clearTrack,
  createTrack,
  type DemuxTrack,
  type TrackMetadata,
  VIDEO_TRACK_ID,
  type VideoSample,
  type VideoTrack,
  type VideoTrackMetadata,
} from "../demux/types";
import { H264ReferenceGuard } from "../h264/ref-guard";
import { type AudioTranscoder, FLAC_BLOCK_SIZE } from "../transcode/mp2-transcoder";
import { type TranscodedAudioFormat, TranscodedAudioTrack } from "../transcode/transcoded-audio-track";
import { isFirefox } from "../utils/browser";
import { concatBytes } from "../utils/bytes";
import Log from "../utils/logger";
import {
  DEFAULT_MEDIA_SEGMENT_BATCH_DURATION_MS,
  DEFAULT_MEDIA_SEGMENT_BATCH_MAX_BYTES,
  isMediaBatchReady,
  normalizeMediaBatchLimit,
} from "./media-batch";
import { flacStreamInfo, generateInitSegment, generateMediaSegment, type MP4Sample } from "./mp4-generator";

type TrackType = "audio" | "video";

export interface InitSegment {
  data: ArrayBuffer;
  codec: string;
  container: string;
}

export interface MediaSegment {
  data: ArrayBuffer;
  /** Milliseconds */
  timestampOffset?: number;
}

/** Output position of one track. All times are in milliseconds. */
class TrackState<Sample> {
  /** Where the next sample goes while playback is continuous. */
  nextDts: number | undefined = undefined;
  /** Last sample of the previous batch, held back until the next one. */
  stashedSample: Sample | null = null;
  /** Whether a media segment was emitted since the start, a discontinuity or a codec change. */
  segmentEmitted = false;
  lastOriginalDts: number | undefined = undefined;
  lastOriginalEndDts: number | undefined = undefined;
  lastOutputEndDts: number | undefined = undefined;
  lastOutputDuration: number | undefined = undefined;
  durationResidual = 0;

  takeStashed(): Sample[] {
    const sample = this.stashedSample;
    this.stashedSample = null;
    return sample ? [sample] : [];
  }

  advance(originalDts: number, dts: number, duration: number): void {
    this.nextDts = dts + duration;
    this.lastOriginalDts = originalDts;
    this.lastOriginalEndDts = originalDts + duration;
    this.lastOutputEndDts = dts + duration;
  }
}

interface Mp2Payload {
  data: Uint8Array;
  /** Source timestamp (ms) of the first frame that begins in this payload. */
  ptsMs: number | undefined;
}

/**
 * Upper bound for payloads waiting for the transcoder or the video timeline:
 * over a minute of audio, as catchup input can arrive much faster than realtime.
 */
const MAX_QUEUED_MP2_PAYLOADS = 4096;
/** Default for `maxAudioLagMs`: well above the multiplexing delay of a continuous stream. */
const DEFAULT_MAX_AUDIO_LAG_MS = 3000;

interface MP4RemuxerOptions {
  mediaSegmentBatchDurationMs?: number;
  mediaSegmentBatchMaxBytes?: number;
  /**
   * Playback cannot continue past the end of the audio track. Transcoded audio
   * that trails the video by more than this is considered missing and replaced
   * with silence.
   */
  maxAudioLagMs?: number;
}

// Fragmented mp4 remuxer
class MP4Remuxer {
  private readonly TAG = "MP4Remuxer";

  onInitSegment: ((type: TrackType, segment: InitSegment) => void) | null = null;
  onMediaSegment: ((type: TrackType, segment: MediaSegment) => void) | null = null;

  /** Source time (ms) that is output at 0; undefined until the first sample arrives. */
  private _dtsBase: number | undefined = undefined;
  private _dtsBaseOffset = 0;
  private readonly _audio = new TrackState<AudioSample>();
  private readonly _video = new TrackState<VideoSample>();
  private _videoPresentationOffset: number | undefined = undefined;
  /** Presentation offset in effect before the last discontinuity, reused when timestamps turn out continuous. */
  private _videoPresentationOffsetBeforeDiscontinuity: number | undefined = undefined;
  private _videoInitialOutputTime: number | undefined = undefined;
  /** Keeps open-GOP / spliced H.264 decodable by strict decoders (null for other codecs). */
  private _h264Guard: H264ReferenceGuard | null = null;
  private _h264GuardAvcc: Uint8Array | undefined = undefined;
  /** Set by insertDiscontinuity(); resolved against the next video sample's timestamps. */
  private _videoDiscontinuityPending = false;

  private _audioMeta: AudioTrackMetadata | null = null;
  private _videoMeta: VideoTrackMetadata | null = null;

  /** Null until the transcoder has loaded; MP2 payloads are queued meanwhile. */
  private _transcoder: AudioTranscoder | null = null;
  private _transcodedAudio: TranscodedAudioTrack | null = null;
  /** Format announced by the last FLAC initialization segment. */
  private _flacInitFormat: TranscodedAudioFormat | null = null;
  private _flacSequenceNumber = 0;
  /** The transcoder may still hold decoder state from a previous timeline. */
  private _mp2Queue: Array<Mp2Payload | "discontinuity"> = ["discontinuity"];
  /** Source minus output presentation time (ms) of current video; undefined until video sets it. */
  private _videoTimelineShift: number | undefined = undefined;
  /** Source timestamp (ms) up to which MP2 audio has been output. */
  private _mp2SourceEndMs = Number.NEGATIVE_INFINITY;
  /** At the start of a spliced input, audio up to this source timestamp has been output before. */
  private _mp2RepeatedUntilMs = Number.NEGATIVE_INFINITY;
  private _tsSegmentContinuityNormalization = false;
  private _mediaBatching = true;
  private readonly _mediaSegmentBatchDurationMs: number;
  private readonly _mediaSegmentBatchMaxBytes: number;
  private readonly _maxAudioLagMs: number;

  constructor(options: MP4RemuxerOptions = {}) {
    this._mediaSegmentBatchDurationMs = normalizeMediaBatchLimit(
      options.mediaSegmentBatchDurationMs,
      DEFAULT_MEDIA_SEGMENT_BATCH_DURATION_MS,
    );
    this._mediaSegmentBatchMaxBytes = normalizeMediaBatchLimit(
      options.mediaSegmentBatchMaxBytes,
      DEFAULT_MEDIA_SEGMENT_BATCH_MAX_BYTES,
    );
    this._maxAudioLagMs = options.maxAudioLagMs ?? DEFAULT_MAX_AUDIO_LAG_MS;
  }

  destroy(): void {
    this.onInitSegment = null;
    this.onMediaSegment = null;
    this._transcoder = null;
    this._transcodedAudio = null;
    this._mp2Queue = [];
  }

  insertDiscontinuity(): void {
    this._audio.nextDts = this._video.nextDts = undefined;
    this._videoTimelineShift = undefined;
    this.resetTranscodedAudioInput();
    if (this._videoPresentationOffset !== undefined) {
      this._videoPresentationOffsetBeforeDiscontinuity = this._videoPresentationOffset;
    }
    this._videoPresentationOffset = undefined;
    this._videoDiscontinuityPending = true;
    // Resume quickly after a seek or stream discontinuity instead of waiting
    // for a complete steady-state batch.
    this._audio.segmentEmitted = false;
    this._video.segmentEmitted = false;
  }

  /**
   * The next video sample follows a gap in the coded stream (for example a
   * reconnected live input): restart H.264 output at a random access point.
   */
  requireVideoRandomAccess(): void {
    this._h264Guard?.requireRandomAccess();
  }

  setTsSegmentContinuityNormalization(enabled: boolean): void {
    this._tsSegmentContinuityNormalization = enabled;
    if (enabled) {
      // The next input is spliced to the current end of video; its mapping is not known yet.
      this._videoTimelineShift = undefined;
      this._mp2RepeatedUntilMs = this._mp2SourceEndMs;
    }
  }

  /**
   * Map upstream timestamps onto a continuous output timeline.
   * When `nextDts` is set (continuous playback), always splice to it.
   * After a discontinuity, preserve the last timeline correction and bridge
   * forward holes so MSE stays on a continuous output timeline.
   */
  private _computeDtsCorrection(
    type: "audio" | "video",
    firstSampleOriginalDts: number,
    track: TrackState<unknown>,
  ): number {
    if (track.nextDts !== undefined) {
      return firstSampleOriginalDts - track.nextDts;
    }

    if (track.lastOriginalEndDts === undefined || track.lastOutputEndDts === undefined) {
      return firstSampleOriginalDts - this._dtsBaseOffset;
    }

    const distance = firstSampleOriginalDts - track.lastOriginalEndDts;
    const bridgedDistance = distance > 0 ? 0 : distance;
    if (bridgedDistance !== distance) {
      Log.v(this.TAG, `${type}: bridging ${Math.round(distance)}ms timestamp hole after discontinuity`);
    }
    const expectedDts = track.lastOutputEndDts + bridgedDistance;
    return firstSampleOriginalDts - expectedDts;
  }

  /**
   * A signaled discontinuity (TS discontinuity_indicator, demuxer resync) whose
   * first DTS still continues the previous track timeline is not a real
   * timeline break: keep the presentation mapping so open-GOP leading pictures
   * stay where they belong instead of overlapping the previous segment.
   */
  private _continuesTrackTimeline(firstSampleOriginalDts: number, track: TrackState<unknown>): boolean {
    if (track.lastOriginalEndDts === undefined) {
      return false;
    }
    const tolerance = Math.max(100, 2 * (track.lastOutputDuration ?? 40));
    return Math.abs(firstSampleOriginalDts - track.lastOriginalEndDts) <= tolerance;
  }

  private _nextSampleDuration(
    track: TrackState<unknown>,
    refSampleDuration: number | undefined,
    fallbackDuration: number,
  ): number {
    const reference =
      refSampleDuration !== undefined && Number.isFinite(refSampleDuration) && refSampleDuration > 0
        ? refSampleDuration
        : (track.lastOutputDuration ?? fallbackDuration);
    const withResidual = reference + track.durationResidual;
    const duration = Math.max(1, Math.round(withResidual));
    track.durationResidual = withResidual - duration;
    track.lastOutputDuration = duration;
    return duration;
  }

  /**
   * Position the output timeline: the first remuxed sample will be emitted at `offsetMs`
   * instead of 0. Must be called before any samples are remuxed.
   */
  setDtsBaseOffset(offsetMs: number): void {
    this._dtsBaseOffset = offsetMs;
  }

  remux(audioTrack: AudioTrack | null, videoTrack: VideoTrack | null, force = false): void {
    // With video present, the output timeline starts at the first emitted
    // keyframe. Audio before that point is discarded/compressed onto this same
    // video anchor so MSE never starts at an audio-only offset.
    const first = videoTrack?.samples[0] ?? audioTrack?.samples[0];
    if (first) {
      this._dtsBase ??= first.dts - this._dtsBaseOffset;
    }

    const batchReady =
      force ||
      !this._mediaBatching ||
      isMediaBatchReady(audioTrack, videoTrack, this._mediaSegmentBatchDurationMs, this._mediaSegmentBatchMaxBytes);

    if (batchReady) {
      if (videoTrack) {
        this._remuxVideo(videoTrack, force);
      }
      if (audioTrack) {
        this._remuxAudio(audioTrack, force);
      }
      return;
    }

    // Preserve the existing startup behavior: each track gets its first
    // fragment as soon as enough samples exist to determine a duration.
    if (videoTrack?.samples.length && !this._video.segmentEmitted) {
      this._remuxVideo(videoTrack);
    }
    if (audioTrack?.samples.length && !this._audio.segmentEmitted) {
      this._remuxAudio(audioTrack);
    }
  }

  /** When disabled, samples are emitted as they arrive instead of in larger fragments. */
  setMediaBatching(enabled: boolean): void {
    this._mediaBatching = enabled;
  }

  /** Provide the transcoder once it has loaded, and process the MP2 audio queued until then. */
  setAudioTranscoder(transcoder: AudioTranscoder): void {
    this._transcoder = transcoder;
    this._processMp2Queue();
    if (this._video.nextDts !== undefined) {
      this._padTranscodedAudio(this._video.nextDts);
    }
    this._emitTranscodedAudio();
  }

  /** Queue an MP2 PES payload. It is emitted as FLAC on the timeline that video is mapped to. */
  pushMp2Payload(data: Uint8Array, ptsMs: number | undefined): void {
    this._mp2Queue.push({ data, ptsMs });
    if (this._mp2Queue.length > MAX_QUEUED_MP2_PAYLOADS) {
      this._mp2Queue.shift();
    }
    this._processMp2Queue();
    this._emitTranscodedAudio();
  }

  /** Audio input was interrupted while video continues: later audio realigns to its timestamps. */
  insertAudioDiscontinuity(): void {
    this._mp2Queue.push("discontinuity");
    this._processMp2Queue();
  }

  /** The input was interrupted: drop audio that has not been placed on the timeline yet. */
  resetTranscodedAudioInput(): void {
    this._mp2Queue = [];
    this.insertAudioDiscontinuity();
  }

  /** End of stream: emit the last, incomplete block of transcoded audio. */
  finishTranscodedAudio(): void {
    this._transcodedAudio?.finish();
    this._emitTranscodedAudio(true);
  }

  private _processMp2Queue(): void {
    const transcoder = this._transcoder;
    if (!transcoder) {
      return;
    }
    while (this._mp2Queue.length > 0) {
      const entry = this._mp2Queue[0];
      if (entry === "discontinuity") {
        this._mp2Queue.shift();
        transcoder.resetDecoder();
        this._transcodedAudio?.resync();
        continue;
      }

      const timelineShift = this._getMp2TimelineShift(entry.ptsMs);
      if (timelineShift === undefined) {
        return;
      }
      this._mp2Queue.shift();
      const decoded = transcoder.decode(entry.data);
      if (!decoded) {
        continue;
      }
      const { samples, sampleRate, channels, samplesBeforeInput } = decoded;
      let startMs: number | undefined;
      if (entry.ptsMs !== undefined) {
        const sourceStartMs = entry.ptsMs - (Math.min(samplesBeforeInput, samples) / sampleRate) * 1000;
        const sourceEndMs = sourceStartMs + (samples / sampleRate) * 1000;
        if (sourceEndMs <= this._mp2RepeatedUntilMs) {
          continue;
        }
        this._mp2RepeatedUntilMs = Number.NEGATIVE_INFINITY;
        this._mp2SourceEndMs = sourceEndMs;
        startMs = sourceStartMs - timelineShift;
      } else if (this._mp2RepeatedUntilMs > Number.NEGATIVE_INFINITY) {
        continue;
      }
      this._ensureTranscodedAudio({ sampleRate, channels }).append(samples, startMs);
    }
  }

  /** Source minus output time (ms) for MP2 audio, or undefined while video has not established it. */
  private _getMp2TimelineShift(ptsMs: number | undefined): number | undefined {
    if (this._videoMeta) {
      return this._videoTimelineShift;
    }
    if (ptsMs !== undefined) {
      // Audio-only stream: the first audio starts the output timeline.
      this._dtsBase ??= ptsMs - this._dtsBaseOffset;
    }
    return this._dtsBase;
  }

  private _ensureTranscodedAudio(format: TranscodedAudioFormat): TranscodedAudioTrack {
    const current = this._transcodedAudio;
    if (current?.format.sampleRate === format.sampleRate && current.format.channels === format.channels) {
      return current;
    }
    // A new format continues where the previous one ends.
    this.finishTranscodedAudio();
    const startMs = current?.endMs ?? this._getTranscodedAudioStart();
    // Silence only follows video to within the allowed lag, and resuming audio
    // may be multiplexed ahead of video by as much again.
    const maxTimestampLeadMs = 2 * this._maxAudioLagMs;
    const track = new TranscodedAudioTrack(this._transcoder as AudioTranscoder, format, startMs, maxTimestampLeadMs);
    this._transcodedAudio = track;
    this._emitFlacInitSegment(format);
    return track;
  }

  private _getTranscodedAudioStart(): number {
    // Follow audio of another codec on this track, or start together with video.
    return this._audio.lastOutputEndDts ?? this._videoInitialOutputTime ?? this._dtsBaseOffset;
  }

  private _padTranscodedAudio(videoEndMs: number): void {
    if (this._audioMeta?.codec !== "mp2" || !this._transcoder) {
      return;
    }
    const minimumEndMs = videoEndMs - this._maxAudioLagMs;
    const track = this._transcodedAudio;
    if (track) {
      const previousEndMs = track.endMs;
      track.padTo(minimumEndMs);
      // Audio for this silence would also repeat what has been output.
      this._mp2SourceEndMs += track.endMs - previousEndMs;
    } else if (this._flacInitFormat && minimumEndMs > this._getTranscodedAudioStart()) {
      this._ensureTranscodedAudio(this._flacInitFormat).padTo(minimumEndMs);
    }
  }

  private _emitFlacInitSegment(format: TranscodedAudioFormat): void {
    const { sampleRate, channels } = format;
    if (this._flacInitFormat?.sampleRate === sampleRate && this._flacInitFormat.channels === channels) {
      return;
    }
    this._flacInitFormat = format;
    this._emitInitSegment(
      {
        type: "audio",
        codec: "flac",
        originalCodec: "mp2",
        audioSampleRate: sampleRate,
        channelCount: channels,
        config: flacStreamInfo(sampleRate, channels, FLAC_BLOCK_SIZE),
      },
      // One tick per sample: block durations are exact at every sample rate.
      sampleRate,
    );
  }

  private _emitInitSegment(meta: TrackMetadata, timescale = 1000): void {
    const id = meta.type === "audio" ? AUDIO_TRACK_ID : VIDEO_TRACK_ID;
    this.onInitSegment?.(meta.type, {
      data: generateInitSegment({ ...meta, id, timescale }).buffer,
      codec: meta.codec,
      container: `${meta.type}/mp4`,
    });
  }

  private _emitMediaSegment(type: TrackType, data: Uint8Array<ArrayBuffer>, timestampOffset?: number): void {
    this.onMediaSegment?.(type, { data: data.buffer, timestampOffset });
    this[type === "audio" ? "_audio" : "_video"].segmentEmitted = true;
  }

  private _emitTranscodedAudio(force = false): void {
    const track = this._transcodedAudio;
    if (!track || track.pendingDurationMs === 0) {
      return;
    }
    if (
      !force &&
      this._mediaBatching &&
      this._audio.segmentEmitted &&
      track.pendingDurationMs < this._mediaSegmentBatchDurationMs
    ) {
      return;
    }

    const { frames, startSample } = track.take();
    const samples = frames.map(
      (frame): MP4Sample => ({
        size: frame.byteLength,
        duration: FLAC_BLOCK_SIZE,
        cts: 0,
        dependsOn: 2,
        isDependedOn: 0,
        isNonSync: 0,
      }),
    );
    const fragment = { id: AUDIO_TRACK_ID, sequenceNumber: this._flacSequenceNumber++ };

    // Lets another codec on this track continue after the transcoded audio.
    this._audio.nextDts = Math.round(track.endMs);
    this._emitMediaSegment("audio", generateMediaSegment(fragment, startSample, samples, frames));
  }

  private _configureH264Guard(avcc: Uint8Array | undefined): void {
    const previous = this._h264GuardAvcc;
    if (avcc && previous?.byteLength === avcc.byteLength && previous.every((b, i) => b === avcc[i])) {
      return;
    }
    // New codec configuration: the decoder is reinitialised, so output must
    // restart at a random access point.
    this._h264Guard = avcc ? new H264ReferenceGuard(avcc) : null;
    this._h264GuardAvcc = avcc;
  }

  /** Set the format of the samples that follow. */
  setTrackMetadata(metadata: TrackMetadata): void {
    if (metadata.type === "video") {
      this._videoMeta = metadata;
      this._video.segmentEmitted = false;
      this._configureH264Guard(metadata.avcc);
      this._emitInitSegment(metadata);
      return;
    }

    const wasMp2 = this._audioMeta?.codec === "mp2";
    this._audioMeta = metadata;
    if (metadata.codec === "mp2") {
      // The PES header announces the format so that the audio track is created
      // together with the video track. Later changes follow the decoded audio.
      if (!wasMp2) {
        this._audio.segmentEmitted = false;
        this._emitFlacInitSegment({ sampleRate: metadata.audioSampleRate, channels: metadata.channelCount });
      }
      return;
    }
    if (wasMp2) {
      this.finishTranscodedAudio();
      if (this._transcodedAudio) {
        // The new codec continues here even if a discontinuity cleared the position.
        this._audio.nextDts = Math.round(this._transcodedAudio.endMs);
      }
      this._transcodedAudio = null;
      this._flacInitFormat = null;
      this.resetTranscodedAudioInput();
    }
    this._audio.segmentEmitted = false;
    if (this._isRawMpegAudio()) {
      this.onInitSegment?.("audio", { data: new ArrayBuffer(0), codec: "", container: "audio/mpeg" });
    } else {
      this._emitInitSegment(metadata);
    }
  }

  /** Only Firefox supports MP3 in MP4. Other browsers get the plain MP3 stream. */
  private _isRawMpegAudio(): boolean {
    return this._audioMeta?.codec === "mp3" && !isFirefox;
  }

  /** End of the last emitted video sample on the upstream DTS clock (ms), if any. */
  getVideoUpstreamEndDts(): number | undefined {
    const end = this._video.lastOriginalEndDts;
    return this._dtsBase === undefined || end === undefined ? undefined : end + this._dtsBase;
  }

  flushStashedSamples(): void {
    const videoTrack = createTrack(VIDEO_TRACK_ID, ...this._video.takeStashed());
    const audioTrack = createTrack(AUDIO_TRACK_ID, ...this._audio.takeStashed());
    this._remuxVideo(videoTrack, true);
    this._remuxAudio(audioTrack, true);
    this._emitTranscodedAudio(true);
  }

  /**
   * Take the samples to output next. Unless forced, the last one stays behind,
   * so that every batch ends with a sample that has a successor.
   */
  private _takeSamples<Sample extends { dts: number; length: number }>(
    track: DemuxTrack<Sample>,
    state: TrackState<Sample>,
    dtsBase: number,
    force: boolean,
  ): Sample[] {
    const { samples } = track;
    if (samples.length < (force ? 1 : 2)) {
      return [];
    }
    clearTrack(track);
    const last = force ? null : (samples.pop() ?? null);
    samples.unshift(...state.takeStashed());
    state.stashedSample = last;

    const { lastOriginalDts } = state;
    if (this._tsSegmentContinuityNormalization && lastOriginalDts !== undefined) {
      // Drop samples that the previous input had already.
      while (samples.length > 0 && samples[0].dts - dtsBase <= lastOriginalDts) {
        samples.shift();
      }
    }
    return samples;
  }

  private _remuxAudio(track: AudioTrack, force = false): void {
    const dtsBase = this._dtsBase;
    if (!this._audioMeta || dtsBase === undefined) {
      return;
    }
    const isFirstAfterSeek = this._audio.nextDts === undefined;
    const samples = this._takeSamples(track, this._audio, dtsBase, force);
    if (samples.length === 0) {
      return;
    }

    const firstOriginalDts = samples[0].dts - dtsBase;
    const startDts = firstOriginalDts - this._computeDtsCorrection("audio", firstOriginalDts, this._audio);
    let dts = startDts;
    const mp4Samples: MP4Sample[] = [];
    const units: Uint8Array[] = [];
    for (const { unit, dts: sourceDts } of samples) {
      const originalDts = sourceDts - dtsBase;
      if (originalDts < -0.001) {
        continue; // before the start of the timeline
      }
      const duration = this._nextSampleDuration(this._audio, this._audioMeta.refSampleDuration, 26);
      units.push(unit);
      mp4Samples.push({ size: unit.byteLength, duration, cts: 0, dependsOn: 1, isDependedOn: 0, isNonSync: 0 });
      this._audio.advance(originalDts, dts, duration);
      dts += duration;
    }
    if (mp4Samples.length === 0) {
      return;
    }

    track.sequenceNumber++;
    if (this._isRawMpegAudio()) {
      // Plain MP3 has no timestamps: position it explicitly after a seek.
      this._emitMediaSegment("audio", concatBytes(units), isFirstAfterSeek ? startDts : undefined);
    } else {
      this._emitMediaSegment("audio", generateMediaSegment(track, startDts, mp4Samples, units));
    }
  }

  private _remuxVideo(track: VideoTrack, force = false): void {
    const dtsBase = this._dtsBase;
    if (!this._videoMeta || dtsBase === undefined) {
      return;
    }
    const samples = this._takeSamples(track, this._video, dtsBase, force);
    if (samples.length === 0) {
      return;
    }

    if (this._videoDiscontinuityPending) {
      this._videoDiscontinuityPending = false;
      if (!this._continuesTrackTimeline(samples[0].dts - dtsBase, this._video)) {
        // Real break in the coded stream: references from before it are gone.
        this._h264Guard?.requireRandomAccess();
      }
    }
    if (this._h264Guard?.awaitingRandomAccess) {
      // Nothing before the next random access point is decodable; drop it before
      // the timeline is anchored so the random access point anchors it instead.
      while (samples.length > 0 && !samples[0].isKeyframe) {
        samples.shift();
      }
      if (samples.length === 0) {
        return;
      }
    }

    const firstOriginalDts = samples[0].dts - dtsBase;
    const presentationOffsetToReuse =
      this._video.nextDts === undefined && this._continuesTrackTimeline(firstOriginalDts, this._video)
        ? this._videoPresentationOffsetBeforeDiscontinuity
        : undefined;
    const dtsCorrection = this._computeDtsCorrection("video", firstOriginalDts, this._video);
    const presentationFloor = this._videoInitialOutputTime ?? this._dtsBaseOffset;

    let dts = firstOriginalDts - dtsCorrection;
    let startDts: number | undefined;
    const mp4Samples: MP4Sample[] = [];
    const outputUnits: Uint8Array[] = [];
    for (const sample of samples) {
      const originalDts = sample.dts - dtsBase;
      const originalPts = originalDts + sample.cts;
      const correctedPts = this._tsSegmentContinuityNormalization ? originalPts - dtsCorrection : originalPts;
      this._videoPresentationOffset ??= presentationOffsetToReuse ?? correctedPts - dts;
      const pts = correctedPts - this._videoPresentationOffset;
      if (pts < presentationFloor - 0.001) {
        continue;
      }

      let { units, length, isKeyframe } = sample;
      if (this._h264Guard) {
        const guarded = this._h264Guard.process({ units, isKeyframe, pts: originalPts });
        if (!guarded) {
          continue;
        }
        ({ units, length, isKeyframe } = guarded);
      }

      startDts ??= dts;
      this._videoInitialOutputTime ??= dts;
      const duration = this._nextSampleDuration(this._video, this._videoMeta.refSampleDuration, 40);
      for (const unit of units) {
        outputUnits.push(unit.data);
      }
      mp4Samples.push({
        size: length,
        duration,
        cts: pts - dts,
        dependsOn: isKeyframe ? 2 : 1,
        isDependedOn: isKeyframe ? 1 : 0,
        isNonSync: isKeyframe ? 0 : 1,
      });
      this._video.advance(originalDts, dts, duration);
      dts += duration;
    }
    if (startDts === undefined) {
      return;
    }

    track.sequenceNumber++;
    this._emitMediaSegment("video", generateMediaSegment(track, startDts, mp4Samples, outputUnits, true));

    if (this._videoPresentationOffset !== undefined) {
      this._videoTimelineShift =
        dtsBase + this._videoPresentationOffset + (this._tsSegmentContinuityNormalization ? dtsCorrection : 0);
    }
    this._processMp2Queue();
    this._padTranscodedAudio(dts);
    this._emitTranscodedAudio();
  }
}

export default MP4Remuxer;
