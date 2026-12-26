import { H264ReferenceGuard } from "../h264/ref-guard";
import { type AudioTranscoder, FLAC_BLOCK_SIZE } from "../transcode/mp2-transcoder";
import { type TranscodedAudioFormat, TranscodedAudioTrack } from "../transcode/transcoded-audio-track";
import { isFirefox } from "../utils/browser";
import { IllegalStateException } from "../utils/exception";
import Log from "../utils/logger";
import {
  DEFAULT_MEDIA_SEGMENT_BATCH_DURATION_MS,
  DEFAULT_MEDIA_SEGMENT_BATCH_MAX_BYTES,
  isMediaBatchReady,
  normalizeMediaBatchLimit,
} from "./media-batch";
import MP4 from "./mp4-generator";

interface AudioSample {
  unit: Uint8Array;
  dts: number;
  pts: number;
  length: number;
  [key: string]: unknown;
}

interface VideoUnit {
  data: Uint8Array;
  /** false for H.264 AnnexB payloads that need AVC length-prefixes written at remux time. */
  lengthPrefixed?: boolean;
}

interface VideoSample {
  units: VideoUnit[];
  dts: number;
  pts: number;
  cts: number;
  length: number;
  isKeyframe: boolean;
  fileposition?: number;
  [key: string]: unknown;
}

interface DemuxTrack {
  type: string;
  id: number;
  sequenceNumber: number;
  samples: unknown[];
  length: number;
  [key: string]: unknown;
}

interface TrackMetadata {
  codec: string;
  originalCodec?: string;
  channelCount?: number;
  audioSampleRate?: number;
  refSampleDuration?: number;
  duration?: number;
  [key: string]: unknown;
}

interface InitSegment {
  type: string;
  data: ArrayBufferLike;
  codec: string;
  container: string;
  mediaDuration?: number;
}

interface MediaSegment {
  type: string;
  data: ArrayBufferLike;
  timestampOffset?: number;
}

interface MP4SampleFlags {
  isLeading: number;
  dependsOn: number;
  isDependedOn: number;
  hasRedundancy: number;
  isNonSync?: number;
}

interface MP4Sample {
  dts: number;
  pts: number;
  cts: number;
  unit?: Uint8Array;
  units?: VideoUnit[];
  size: number;
  duration: number;
  originalDts: number;
  isKeyframe?: boolean;
  flags: MP4SampleFlags;
}

interface TrackTimingState {
  lastOriginalDts: number | undefined;
  lastOriginalEndDts: number | undefined;
  lastOutputEndDts: number | undefined;
  lastOutputDuration: number | undefined;
  durationResidual: number;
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

type InitSegmentCallback = (type: string, segment: InitSegment) => void;
type MediaSegmentCallback = (type: string, segment: MediaSegment) => void;

interface DataProducer {
  onDataAvailable: (...args: unknown[]) => void;
  onTrackMetadata: (...args: unknown[]) => void;
}

export interface MP4RemuxerOptions {
  mediaSegmentBatchDurationMs?: number;
  mediaSegmentBatchMaxBytes?: number;
  /**
   * Playback cannot continue past the end of the audio track. Transcoded audio
   * that trails the video by more than this is considered missing and replaced
   * with silence.
   */
  maxAudioLagMs?: number;
}

function writeUint32(data: Uint8Array, offset: number, value: number): void {
  data[offset] = (value >>> 24) & 0xff;
  data[offset + 1] = (value >>> 16) & 0xff;
  data[offset + 2] = (value >>> 8) & 0xff;
  data[offset + 3] = value & 0xff;
}

// Fragmented mp4 remuxer
class MP4Remuxer {
  TAG: string;

  private _dtsBase: number;
  private _dtsBaseInited: boolean;
  private _dtsBaseOffset: number;
  private _audioDtsBase: number;
  private _videoDtsBase: number;
  private _audioNextDts: number | undefined;
  private _videoNextDts: number | undefined;
  private _audioStashedLastSample: AudioSample | null;
  private _videoStashedLastSample: VideoSample | null;
  private _audioTiming: TrackTimingState;
  private _videoTiming: TrackTimingState;
  private _videoPresentationOffset: number | undefined;
  /** Presentation offset in effect before the last discontinuity, reused when timestamps turn out continuous. */
  private _videoPresentationOffsetBeforeDiscontinuity: number | undefined;
  private _videoInitialOutputTime: number | undefined;
  /** Keeps open-GOP / spliced H.264 decodable by strict decoders (null for other codecs). */
  private _h264Guard: H264ReferenceGuard | null;
  private _h264GuardAvcc: Uint8Array | undefined;
  /** Set by insertDiscontinuity(); resolved against the next video sample's timestamps. */
  private _videoDiscontinuityPending: boolean;

  private _audioMeta: TrackMetadata | null;
  private _videoMeta: TrackMetadata | null;

  private _onInitSegment: InitSegmentCallback | null;
  private _onMediaSegment: MediaSegmentCallback | null;

  private _mp3UseMpegAudio: boolean;

  /** Null until the transcoder has loaded; MP2 payloads are queued meanwhile. */
  private _transcoder: AudioTranscoder | null;
  private _transcodedAudio: TranscodedAudioTrack | null;
  /** Format announced by the last FLAC initialization segment. */
  private _flacInitFormat: TranscodedAudioFormat | null;
  private _flacSequenceNumber: number;
  private _mp2Queue: Array<Mp2Payload | "discontinuity">;
  /** Source minus output presentation time (ms) of current video; undefined until video sets it. */
  private _videoTimelineShift: number | undefined;
  /** Source timestamp (ms) up to which MP2 audio has been output. */
  private _mp2SourceEndMs = Number.NEGATIVE_INFINITY;
  /** At the start of a spliced input, audio up to this source timestamp has been output before. */
  private _mp2RepeatedUntilMs = Number.NEGATIVE_INFINITY;
  private _tsSegmentContinuityNormalization: boolean;
  private readonly _mediaSegmentBatchDurationMs: number;
  private _mediaBatching = true;
  private _mediaSegmentBatchMaxBytes: number;
  private _maxAudioLagMs: number;
  private _audioMediaSegmentEmitted: boolean;
  private _videoMediaSegmentEmitted: boolean;

  constructor(options: MP4RemuxerOptions = {}) {
    this.TAG = "MP4Remuxer";

    this._dtsBase = -1;
    this._dtsBaseInited = false;
    this._dtsBaseOffset = 0;
    this._audioDtsBase = Infinity;
    this._videoDtsBase = Infinity;
    this._audioNextDts = undefined;
    this._videoNextDts = undefined;
    this._audioStashedLastSample = null;
    this._videoStashedLastSample = null;
    this._audioTiming = this._createTrackTimingState();
    this._videoTiming = this._createTrackTimingState();
    this._videoPresentationOffset = undefined;
    this._videoPresentationOffsetBeforeDiscontinuity = undefined;
    this._videoInitialOutputTime = undefined;
    this._h264Guard = null;
    this._h264GuardAvcc = undefined;
    this._videoDiscontinuityPending = false;

    this._audioMeta = null;
    this._videoMeta = null;

    this._onInitSegment = null;
    this._onMediaSegment = null;

    // While only FireFox supports 'audio/mp4, codecs="mp3"', use 'audio/mpeg' for chrome, safari, ...
    this._mp3UseMpegAudio = !isFirefox;

    this._transcoder = null;
    this._transcodedAudio = null;
    this._flacInitFormat = null;
    this._flacSequenceNumber = 0;
    // The transcoder may still hold decoder state from a previous timeline.
    this._mp2Queue = ["discontinuity"];
    this._videoTimelineShift = undefined;
    this._tsSegmentContinuityNormalization = false;
    this._mediaSegmentBatchDurationMs = normalizeMediaBatchLimit(
      options.mediaSegmentBatchDurationMs,
      DEFAULT_MEDIA_SEGMENT_BATCH_DURATION_MS,
    );
    this._mediaSegmentBatchMaxBytes = normalizeMediaBatchLimit(
      options.mediaSegmentBatchMaxBytes,
      DEFAULT_MEDIA_SEGMENT_BATCH_MAX_BYTES,
    );
    this._maxAudioLagMs = options.maxAudioLagMs ?? DEFAULT_MAX_AUDIO_LAG_MS;
    this._audioMediaSegmentEmitted = false;
    this._videoMediaSegmentEmitted = false;
  }

  destroy(): void {
    this._dtsBase = -1;
    this._dtsBaseInited = false;
    this._transcoder = null;
    this._transcodedAudio = null;
    this._flacInitFormat = null;
    this._mp2Queue = [];
    this._videoTimelineShift = undefined;
    this._tsSegmentContinuityNormalization = false;
    this._audioMediaSegmentEmitted = false;
    this._videoMediaSegmentEmitted = false;
    this._audioTiming = this._createTrackTimingState();
    this._videoTiming = this._createTrackTimingState();
    this._videoPresentationOffset = undefined;
    this._videoPresentationOffsetBeforeDiscontinuity = undefined;
    this._videoInitialOutputTime = undefined;
    this._h264Guard = null;
    this._h264GuardAvcc = undefined;
    this._videoDiscontinuityPending = false;
    this._audioMeta = null;
    this._videoMeta = null;
    this._onInitSegment = null;
    this._onMediaSegment = null;
  }

  bindDataSource(producer: DataProducer): this {
    producer.onDataAvailable = this.remux.bind(this) as (...args: unknown[]) => void;
    producer.onTrackMetadata = this._onTrackMetadataReceived.bind(this) as (...args: unknown[]) => void;
    return this;
  }

  /* prototype: function onInitSegment(type: string, initSegment: ArrayBuffer): void
       InitSegment: {
           type: string,
           data: ArrayBuffer,
           codec: string,
           container: string
       }
    */
  get onInitSegment(): InitSegmentCallback | null {
    return this._onInitSegment;
  }

  set onInitSegment(callback: InitSegmentCallback | null) {
    this._onInitSegment = callback;
  }

  /* prototype: function onMediaSegment(type: string, mediaSegment: MediaSegment): void */
  get onMediaSegment(): MediaSegmentCallback | null {
    return this._onMediaSegment;
  }

  set onMediaSegment(callback: MediaSegmentCallback | null) {
    this._onMediaSegment = callback;
  }

  insertDiscontinuity(): void {
    this._audioNextDts = this._videoNextDts = undefined;
    this._videoTimelineShift = undefined;
    this.resetTranscodedAudioInput();
    if (this._videoPresentationOffset !== undefined) {
      this._videoPresentationOffsetBeforeDiscontinuity = this._videoPresentationOffset;
    }
    this._videoPresentationOffset = undefined;
    this._videoDiscontinuityPending = true;
    // Resume quickly after a seek or stream discontinuity instead of waiting
    // for a complete steady-state batch.
    this._audioMediaSegmentEmitted = false;
    this._videoMediaSegmentEmitted = false;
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

  private _createTrackTimingState(): TrackTimingState {
    return {
      lastOriginalDts: undefined,
      lastOriginalEndDts: undefined,
      lastOutputEndDts: undefined,
      lastOutputDuration: undefined,
      durationResidual: 0,
    };
  }

  /**
   * Map upstream timestamps onto a continuous output timeline.
   * When `_nextDts` is set (continuous playback), always splice to it.
   * After a discontinuity, preserve the last timeline correction and bridge
   * forward holes so MSE stays on a continuous output timeline.
   */
  private _computeDtsCorrection(
    type: "audio" | "video",
    firstSampleOriginalDts: number,
    nextDts: number | undefined,
    timing: TrackTimingState,
  ): number {
    if (nextDts !== undefined) {
      return firstSampleOriginalDts - nextDts;
    }

    if (timing.lastOriginalEndDts === undefined || timing.lastOutputEndDts === undefined) {
      return firstSampleOriginalDts - this._dtsBaseOffset;
    }

    const distance = firstSampleOriginalDts - timing.lastOriginalEndDts;
    const bridgedDistance = distance > 0 ? 0 : distance;
    if (bridgedDistance !== distance) {
      Log.v(this.TAG, `${type}: bridging ${Math.round(distance)}ms timestamp hole after discontinuity`);
    }
    const expectedDts = timing.lastOutputEndDts + bridgedDistance;
    return firstSampleOriginalDts - expectedDts;
  }

  /**
   * A signaled discontinuity (TS discontinuity_indicator, demuxer resync) whose
   * first DTS still continues the previous track timeline is not a real
   * timeline break: keep the presentation mapping so open-GOP leading pictures
   * stay where they belong instead of overlapping the previous segment.
   */
  private _continuesTrackTimeline(firstSampleOriginalDts: number, timing: TrackTimingState): boolean {
    if (timing.lastOriginalEndDts === undefined) {
      return false;
    }
    const tolerance = Math.max(100, 2 * (timing.lastOutputDuration ?? 40));
    return Math.abs(firstSampleOriginalDts - timing.lastOriginalEndDts) <= tolerance;
  }

  private _recordTrackTiming(timing: TrackTimingState, sample: MP4Sample): void {
    timing.lastOriginalDts = sample.originalDts;
    timing.lastOriginalEndDts = sample.originalDts + sample.duration;
    timing.lastOutputEndDts = sample.dts + sample.duration;
  }

  private _dropOverlappingTrackSamples<T extends { dts: number; length: number }>(
    samples: T[],
    timing: TrackTimingState,
    mdatBytes: number,
  ): number {
    if (!this._tsSegmentContinuityNormalization) {
      return mdatBytes;
    }

    const lastOriginalDts = timing.lastOriginalDts;
    if (lastOriginalDts === undefined) {
      return mdatBytes;
    }

    while (samples.length > 0) {
      const originalDts = samples[0].dts - this._dtsBase;
      if (originalDts > lastOriginalDts) {
        break;
      }

      const sample = samples.shift() as T;
      mdatBytes -= sample.length;
    }

    return mdatBytes;
  }

  private _nextSampleDuration(timing: TrackTimingState, refSampleDuration: unknown, fallbackDuration: number): number {
    const reference =
      typeof refSampleDuration === "number" && Number.isFinite(refSampleDuration) && refSampleDuration > 0
        ? refSampleDuration
        : (timing.lastOutputDuration ?? fallbackDuration);
    const withResidual = reference + timing.durationResidual;
    const duration = Math.max(1, Math.round(withResidual));
    timing.durationResidual = withResidual - duration;
    timing.lastOutputDuration = duration;
    return duration;
  }

  /**
   * Position the output timeline: the first remuxed sample will be emitted at `offsetMs`
   * instead of 0. Must be called before any samples are remuxed.
   */
  setDtsBaseOffset(offsetMs: number): void {
    this._dtsBaseOffset = offsetMs;
  }

  remux(audioTrack: DemuxTrack | null | undefined, videoTrack: DemuxTrack | null | undefined, force = false): void {
    if (!this._onMediaSegment) {
      throw new IllegalStateException("MP4Remuxer: onMediaSegment callback must be specificed!");
    }
    if (!this._dtsBaseInited) {
      this._calculateDtsBase(audioTrack, videoTrack);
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
    if (videoTrack?.samples.length && !this._videoMediaSegmentEmitted) {
      this._remuxVideo(videoTrack);
    }
    if (audioTrack?.samples.length && !this._audioMediaSegmentEmitted) {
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
    if (this._videoNextDts !== undefined) {
      this._padTranscodedAudio(this._videoNextDts);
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
    if (!this._dtsBaseInited && ptsMs !== undefined) {
      // Audio-only stream: the first audio starts the output timeline.
      this._dtsBase = ptsMs - this._dtsBaseOffset;
      this._dtsBaseInited = true;
    }
    return this._dtsBaseInited ? this._dtsBase : undefined;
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
    return this._audioTiming.lastOutputEndDts ?? this._videoInitialOutputTime ?? this._dtsBaseOffset;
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
    const initSegment = MP4.generateInitSegment({
      type: "audio",
      id: 2,
      codec: "flac",
      // One tick per sample: block durations are exact at every sample rate.
      timescale: sampleRate,
      duration: 0,
      audioSampleRate: sampleRate,
      channelCount: channels,
      config: MP4.flacStreamInfo(sampleRate, channels, FLAC_BLOCK_SIZE),
    });
    this._onInitSegment?.("audio", {
      type: "audio",
      data: initSegment.buffer,
      codec: "flac",
      container: "audio/mp4",
    });
  }

  private _emitTranscodedAudio(force = false): void {
    const track = this._transcodedAudio;
    if (!track || track.pendingDurationMs === 0) {
      return;
    }
    if (
      !force &&
      this._mediaBatching &&
      this._audioMediaSegmentEmitted &&
      track.pendingDurationMs < this._mediaSegmentBatchDurationMs
    ) {
      return;
    }

    const { frames, startSample } = track.take();
    const samples = frames.map((unit, i) => {
      const dts = startSample + i * FLAC_BLOCK_SIZE;
      return {
        dts,
        pts: dts,
        cts: 0,
        unit,
        size: unit.byteLength,
        duration: FLAC_BLOCK_SIZE,
        originalDts: dts,
        flags: { isLeading: 0, dependsOn: 2, isDependedOn: 0, hasRedundancy: 0 },
      };
    });
    const moof = MP4.moof({ id: 2, sequenceNumber: this._flacSequenceNumber++, samples, length: 0 }, startSample);
    const segment = this._mergeBoxes(moof, MP4.box(MP4.types.mdat, ...frames));

    // Lets another codec on this track continue after the transcoded audio.
    this._audioNextDts = Math.round(track.endMs);

    this._onMediaSegment?.("audio", { type: "audio", data: segment.buffer });
    this._audioMediaSegmentEmitted = true;
  }

  private _configureH264Guard(metadata: TrackMetadata): void {
    const avcc = metadata.avcc instanceof Uint8Array ? metadata.avcc : undefined;
    if (!avcc || !metadata.codec.startsWith("avc")) {
      this._h264Guard = null;
      this._h264GuardAvcc = undefined;
      return;
    }
    const previous = this._h264GuardAvcc;
    if (
      this._h264Guard &&
      previous &&
      previous.byteLength === avcc.byteLength &&
      previous.every((b, i) => b === avcc[i])
    ) {
      return;
    }
    // New codec configuration: the decoder is reinitialised, so output must
    // restart at a random access point.
    this._h264Guard = new H264ReferenceGuard(avcc);
    this._h264GuardAvcc = avcc;
  }

  private _onTrackMetadataReceived(type: string, metadata: TrackMetadata): void {
    let metabox: Uint8Array | null = null;

    let container = "mp4";
    let codec = metadata.codec;

    if (type === "audio") {
      const wasMp2 = this._audioMeta?.codec === "mp2";
      this._audioMeta = metadata;
      if (metadata.codec === "mp2") {
        // The PES header announces the format so that the audio track is created
        // together with the video track. Later changes follow the decoded audio.
        if (!wasMp2) {
          this._audioMediaSegmentEmitted = false;
          this._emitFlacInitSegment({
            sampleRate: metadata.audioSampleRate as number,
            channels: metadata.channelCount as number,
          });
        }
        return;
      }
      if (wasMp2) {
        this.finishTranscodedAudio();
        if (this._transcodedAudio) {
          // The new codec continues here even if a discontinuity cleared the position.
          this._audioNextDts = Math.round(this._transcodedAudio.endMs);
        }
        this._transcodedAudio = null;
        this._flacInitFormat = null;
        this.resetTranscodedAudioInput();
      }
      this._audioMediaSegmentEmitted = false;
      if (metadata.codec === "mp3" && this._mp3UseMpegAudio) {
        // 'audio/mpeg' for MP3 audio track
        container = "mpeg";
        codec = "";
        metabox = new Uint8Array();
      } else {
        // 'audio/mp4, codecs="codec"'
        metabox = MP4.generateInitSegment(metadata as unknown as import("./mp4-generator").MP4Meta);
      }
    } else if (type === "video") {
      this._videoMeta = metadata;
      this._videoMediaSegmentEmitted = false;
      this._configureH264Guard(metadata);
      metabox = MP4.generateInitSegment(metadata as unknown as import("./mp4-generator").MP4Meta);
    } else {
      return;
    }

    // dispatch metabox (Initialization Segment)
    if (!this._onInitSegment) {
      throw new IllegalStateException("MP4Remuxer: onInitSegment callback must be specified!");
    }
    this._onInitSegment(type, {
      type: type,
      data: (metabox as Uint8Array).buffer,
      codec: codec,
      container: `${type}/${container}`,
      mediaDuration: metadata.duration, // in timescale 1000 (milliseconds)
    });
  }

  private _calculateDtsBase(
    audioTrack: DemuxTrack | null | undefined,
    videoTrack: DemuxTrack | null | undefined,
  ): void {
    if (this._dtsBaseInited) {
      return;
    }

    if (audioTrack?.samples?.length) {
      this._audioDtsBase = (audioTrack.samples[0] as AudioSample).dts;
    }
    if (videoTrack?.samples?.length) {
      this._videoDtsBase = (videoTrack.samples[0] as VideoSample).dts;
    }

    // With video present, the output timeline starts at the first emitted
    // keyframe. Audio before that point is discarded/compressed onto this same
    // video anchor so MSE never starts at an audio-only offset.
    if (this._videoDtsBase !== Infinity) {
      this._dtsBase = this._videoDtsBase;
    } else {
      this._dtsBase = this._audioDtsBase;
    }
    this._dtsBase -= this._dtsBaseOffset;
    this._dtsBaseInited = true;
  }

  /** End of the last emitted video sample on the upstream DTS clock (ms), if any. */
  getVideoUpstreamEndDts(): number | undefined {
    if (!this._dtsBaseInited || this._videoTiming.lastOriginalEndDts === undefined) {
      return undefined;
    }
    return this._videoTiming.lastOriginalEndDts + this._dtsBase;
  }

  flushStashedSamples(): void {
    const videoSample = this._videoStashedLastSample;
    const audioSample = this._audioStashedLastSample;

    const videoTrack: DemuxTrack = {
      type: "video",
      id: 1,
      sequenceNumber: 0,
      samples: [],
      length: 0,
    };

    if (videoSample != null) {
      videoTrack.samples.push(videoSample);
      videoTrack.length = videoSample.length;
    }

    const audioTrack: DemuxTrack = {
      type: "audio",
      id: 2,
      sequenceNumber: 0,
      samples: [],
      length: 0,
    };

    if (audioSample != null) {
      audioTrack.samples.push(audioSample);
      audioTrack.length = audioSample.length;
    }

    this._videoStashedLastSample = null;
    this._audioStashedLastSample = null;

    this._remuxVideo(videoTrack, true);
    this._remuxAudio(audioTrack, true);
    this._emitTranscodedAudio(true);
  }

  private _remuxAudio(audioTrack: DemuxTrack, force?: boolean): void {
    if (this._audioMeta == null) {
      return;
    }

    const track = audioTrack;
    const samples = track.samples as AudioSample[];
    let firstDts = -1;
    const refSampleDuration = this._audioMeta.refSampleDuration;

    const mpegRawTrack = this._audioMeta.codec === "mp3" && this._mp3UseMpegAudio;
    const firstSegmentAfterSeek = this._dtsBaseInited && this._audioNextDts === undefined;

    if (!samples || samples.length === 0) {
      return;
    }
    if (samples.length === 1 && !force) {
      // If [sample count in current batch] === 1 && (force != true)
      // Ignore and keep in demuxer's queue
      return;
    } // else if (force === true) do remux

    let offset = 0;
    let mdatbox: Uint8Array | null = null;
    let mdatBytes = 0;

    // calculate initial mdat size
    if (mpegRawTrack) {
      // for raw mpeg buffer
      offset = 0;
      mdatBytes = track.length;
    } else {
      // for fmp4 mdat box
      offset = 8; // size + type
      mdatBytes = 8 + track.length;
    }

    let lastSample: AudioSample | null = null;

    // Pop the lastSample and waiting for stash
    if (samples.length > 1 && !force) {
      lastSample = samples.pop() as AudioSample;
      mdatBytes -= lastSample.length;
    }

    // Insert [stashed lastSample in the previous batch] to the front
    if (this._audioStashedLastSample != null) {
      const sample = this._audioStashedLastSample;
      this._audioStashedLastSample = null;
      samples.unshift(sample);
      mdatBytes += sample.length;
    }

    // Stash the lastSample of current batch, waiting for next batch
    if (lastSample != null) {
      this._audioStashedLastSample = lastSample;
    }

    mdatBytes = this._dropOverlappingTrackSamples(samples, this._audioTiming, mdatBytes);
    if (samples.length === 0) {
      track.samples = [];
      track.length = 0;
      return;
    }

    const firstSampleOriginalDts = (samples[0] as AudioSample).dts - this._dtsBase;

    const dtsCorrection = this._computeDtsCorrection(
      "audio",
      firstSampleOriginalDts,
      this._audioNextDts,
      this._audioTiming,
    );

    const mp4Samples: MP4Sample[] = [];
    let nextOutputDts = firstSampleOriginalDts - dtsCorrection;

    // Correct dts for each sample, and calculate sample duration. Then output to mp4Samples
    for (let i = 0; i < samples.length; i++) {
      const sample = samples[i] as AudioSample;
      const originalDts = sample.dts - this._dtsBase;

      if (originalDts < -0.001) {
        mdatBytes -= sample.length;
        continue; //pass the first sample with the invalid dts
      }

      const dts = nextOutputDts;
      const sampleDuration = this._nextSampleDuration(this._audioTiming, refSampleDuration, 26);
      nextOutputDts += sampleDuration;

      if (firstDts === -1) {
        firstDts = dts;
      }
      mp4Samples.push({
        dts: dts,
        pts: dts,
        cts: 0,
        unit: sample.unit,
        size: sample.unit.byteLength,
        duration: sampleDuration,
        originalDts: originalDts,
        flags: {
          isLeading: 0,
          dependsOn: 1,
          isDependedOn: 0,
          hasRedundancy: 0,
        },
      });
    }

    if (mp4Samples.length === 0) {
      //no samples need to remux
      track.samples = [];
      track.length = 0;
      return;
    }

    // allocate mdatbox
    if (mpegRawTrack) {
      // allocate for raw mpeg buffer
      mdatbox = new Uint8Array(mdatBytes);
    } else {
      // allocate for fmp4 mdat box
      mdatbox = new Uint8Array(mdatBytes);
      // size field
      mdatbox[0] = (mdatBytes >>> 24) & 0xff;
      mdatbox[1] = (mdatBytes >>> 16) & 0xff;
      mdatbox[2] = (mdatBytes >>> 8) & 0xff;
      mdatbox[3] = mdatBytes & 0xff;
      // type field (fourCC)
      mdatbox.set(MP4.types.mdat, 4);
    }

    // Write samples into mdatbox
    for (let i = 0; i < mp4Samples.length; i++) {
      const unit = mp4Samples[i].unit as Uint8Array;
      mdatbox.set(unit, offset);
      offset += unit.byteLength;
    }

    track.samples = mp4Samples;
    track.sequenceNumber++;
    const latest = mp4Samples[mp4Samples.length - 1];
    this._audioNextDts = latest.dts + latest.duration;
    this._recordTrackTiming(this._audioTiming, latest);

    let moofbox: Uint8Array;

    if (mpegRawTrack) {
      // Generate empty buffer, because useless for raw mpeg
      moofbox = new Uint8Array();
    } else {
      // Generate moof for fmp4 segment
      moofbox = MP4.moof(track as unknown as import("./mp4-generator").MP4Track, firstDts);
    }

    track.samples = [];
    track.length = 0;

    const segment: MediaSegment = {
      type: "audio",
      data: this._mergeBoxes(moofbox, mdatbox).buffer,
    };

    if (mpegRawTrack && firstSegmentAfterSeek) {
      // For MPEG audio stream in MSE, if seeking occurred, before appending new buffer
      // We need explicitly set timestampOffset to the desired point in timeline for mpeg SourceBuffer.
      segment.timestampOffset = firstDts;
    }

    this._onMediaSegment?.("audio", segment);
    this._audioMediaSegmentEmitted = true;
  }

  private _remuxVideo(videoTrack: DemuxTrack, force?: boolean): void {
    if (this._videoMeta == null) {
      return;
    }

    const track = videoTrack;
    const samples = track.samples as VideoSample[];
    let firstDts = -1;

    if (!samples || samples.length === 0) {
      return;
    }
    if (samples.length === 1 && !force) {
      // If [sample count in current batch] === 1 && (force != true)
      // Ignore and keep in demuxer's queue
      return;
    } // else if (force === true) do remux

    let mdatBytes = 8 + videoTrack.length;

    let lastSample: VideoSample | null = null;

    // Pop the lastSample and waiting for stash
    if (samples.length > 1 && !force) {
      lastSample = samples.pop() as VideoSample;
      mdatBytes -= lastSample.length;
    }

    // Insert [stashed lastSample in the previous batch] to the front
    if (this._videoStashedLastSample != null) {
      const sample = this._videoStashedLastSample;
      this._videoStashedLastSample = null;
      samples.unshift(sample);
      mdatBytes += sample.length;
    }

    // Stash the lastSample of current batch, waiting for next batch
    if (lastSample != null) {
      this._videoStashedLastSample = lastSample;
    }

    mdatBytes = this._dropOverlappingTrackSamples(samples, this._videoTiming, mdatBytes);
    if (samples.length === 0) {
      track.samples = [];
      track.length = 0;
      return;
    }

    if (this._videoDiscontinuityPending) {
      this._videoDiscontinuityPending = false;
      const originalDts = (samples[0] as VideoSample).dts - this._dtsBase;
      if (!this._continuesTrackTimeline(originalDts, this._videoTiming)) {
        // Real break in the coded stream: references from before it are gone.
        this._h264Guard?.requireRandomAccess();
      }
    }
    if (this._h264Guard?.awaitingRandomAccess) {
      // Nothing before the next random access point is decodable; drop it before
      // the timeline is anchored so the random access point anchors it instead.
      while (samples.length > 0 && !(samples[0] as VideoSample).isKeyframe) {
        mdatBytes -= (samples.shift() as VideoSample).length;
      }
      if (samples.length === 0) {
        track.samples = [];
        track.length = 0;
        return;
      }
    }

    const firstSampleOriginalDts = (samples[0] as VideoSample).dts - this._dtsBase;
    const reusePresentationOffset =
      this._videoPresentationOffset === undefined &&
      this._videoNextDts === undefined &&
      this._videoPresentationOffsetBeforeDiscontinuity !== undefined &&
      this._continuesTrackTimeline(firstSampleOriginalDts, this._videoTiming);

    const dtsCorrection = this._computeDtsCorrection(
      "video",
      firstSampleOriginalDts,
      this._videoNextDts,
      this._videoTiming,
    );

    const mp4Samples: MP4Sample[] = [];
    let nextOutputDts = firstSampleOriginalDts - dtsCorrection;
    const presentationFloor = this._videoInitialOutputTime ?? this._dtsBaseOffset;

    // Correct dts for each sample, and calculate sample duration. Then output to mp4Samples
    for (let i = 0; i < samples.length; i++) {
      const sample = samples[i] as VideoSample;
      const originalDts = sample.dts - this._dtsBase;
      let isKeyframe = sample.isKeyframe;
      let units = sample.units;
      let size = sample.length;

      const dts = nextOutputDts;
      const originalPts = originalDts + sample.cts;
      const correctedPtsBase = this._tsSegmentContinuityNormalization ? originalPts - dtsCorrection : originalPts;
      if (this._videoPresentationOffset === undefined) {
        this._videoPresentationOffset =
          reusePresentationOffset && this._videoPresentationOffsetBeforeDiscontinuity !== undefined
            ? this._videoPresentationOffsetBeforeDiscontinuity
            : correctedPtsBase - dts;
      }

      const pts = correctedPtsBase - this._videoPresentationOffset;
      if (pts < presentationFloor - 0.001) {
        mdatBytes -= sample.length;
        continue;
      }

      if (this._h264Guard) {
        const guarded = this._h264Guard.process({ units, isKeyframe, pts: originalPts });
        if (!guarded) {
          mdatBytes -= sample.length;
          continue;
        }
        mdatBytes += guarded.length - sample.length;
        units = guarded.units;
        size = guarded.length;
        isKeyframe = guarded.isKeyframe;
      }

      if (firstDts === -1) {
        firstDts = dts;
      }
      if (this._videoInitialOutputTime === undefined) {
        this._videoInitialOutputTime = dts;
      }

      const sampleDuration = this._nextSampleDuration(this._videoTiming, this._videoMeta?.refSampleDuration, 40);
      nextOutputDts += sampleDuration;
      const cts = pts - dts;

      mp4Samples.push({
        dts: dts,
        pts: pts,
        cts: cts,
        units: units,
        size: size,
        isKeyframe: isKeyframe,
        duration: sampleDuration,
        originalDts: originalDts,
        flags: {
          isLeading: 0,
          dependsOn: isKeyframe ? 2 : 1,
          isDependedOn: isKeyframe ? 1 : 0,
          hasRedundancy: 0,
          isNonSync: isKeyframe ? 0 : 1,
        },
      });
    }

    if (mp4Samples.length === 0) {
      track.samples = [];
      track.length = 0;
      return;
    }

    const latest = mp4Samples[mp4Samples.length - 1];
    this._videoNextDts = latest.dts + latest.duration;
    this._recordTrackTiming(this._videoTiming, latest);

    track.samples = mp4Samples;
    track.sequenceNumber++;

    const moofbox = MP4.moof(track as unknown as import("./mp4-generator").MP4Track, firstDts);
    track.samples = [];
    track.length = 0;

    const segment = new Uint8Array(moofbox.byteLength + mdatBytes);
    segment.set(moofbox, 0);
    let offset = moofbox.byteLength;
    writeUint32(segment, offset, mdatBytes);
    segment.set(MP4.types.mdat, offset + 4);
    offset += 8;

    for (const sample of mp4Samples) {
      const units = sample.units as VideoUnit[];
      for (const unit of units) {
        const data = unit.data;
        if (unit.lengthPrefixed === false) {
          writeUint32(segment, offset, data.byteLength);
          offset += 4;
        }
        segment.set(data, offset);
        offset += data.byteLength;
      }
    }

    this._onMediaSegment?.("video", {
      type: "video",
      data: segment.buffer,
    });
    this._videoMediaSegmentEmitted = true;

    if (this._videoPresentationOffset !== undefined) {
      this._videoTimelineShift =
        this._dtsBase + this._videoPresentationOffset + (this._tsSegmentContinuityNormalization ? dtsCorrection : 0);
    }
    this._processMp2Queue();
    this._padTranscodedAudio(this._videoNextDts);
    this._emitTranscodedAudio();
  }

  private _mergeBoxes(moof: Uint8Array, mdat: Uint8Array): Uint8Array {
    const result = new Uint8Array(moof.byteLength + mdat.byteLength);
    result.set(moof, 0);
    result.set(mdat, moof.byteLength);
    return result;
  }
}

export default MP4Remuxer;
