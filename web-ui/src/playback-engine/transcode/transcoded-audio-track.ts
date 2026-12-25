/*
 * Output timeline of transcoded audio.
 *
 * FLAC frames form one gapless, sample-accurate run. Source timestamps decide
 * where decoded audio belongs on it: missing audio becomes silence and
 * overlapping audio is trimmed, so a loss never shifts later audio against the
 * video, and sample counting cannot drift away from the source clock.
 */

import Log from "../utils/logger";
import { type AudioTranscoder, FLAC_BLOCK_SIZE } from "./mp2-transcoder";

const TAG = "TranscodedAudioTrack";

/**
 * Deviation from the source timestamps that is tolerated in continuous audio.
 * Above the timestamp error of muxers that round to whole frames (24-26ms).
 */
const DRIFT_TOLERANCE_MS = 50;
/** Tighter limit after an interruption, still above millisecond rounding of the video timeline. */
const RESYNC_TOLERANCE_MS = 10;
/** Audio further behind the track than this does not share the video clock; it is played back to back instead. */
const MAX_TIMESTAMP_LAG_MS = 5000;

export interface TranscodedAudioFormat {
  sampleRate: number;
  channels: number;
}

export interface TranscodedAudioFrames {
  frames: Uint8Array[];
  /** Output position of the first frame, in samples. */
  startSample: number;
}

export class TranscodedAudioTrack {
  /** Output position after the last sample handed to the encoder. */
  private nextSample: number;
  /** Output position of the first frame in `frames`. */
  private framesStart: number;
  private frames: Uint8Array[] = [];
  /** Constant offset of audio timestamps that do not share the video clock. */
  private clockOffset = 0;
  private started = false;
  private resyncing = false;

  constructor(
    private readonly transcoder: AudioTranscoder,
    readonly format: TranscodedAudioFormat,
    startMs: number,
    /** Audio further ahead of the track than this does not share the video clock either. */
    private readonly maxTimestampLeadMs: number,
  ) {
    this.nextSample = this.toSamples(startMs);
    this.framesStart = this.nextSample;
    transcoder.startEncoder(format.sampleRate, format.channels);
  }

  /** End of the audio handed to the encoder so far, on the output timeline. */
  get endMs(): number {
    return (this.nextSample * 1000) / this.format.sampleRate;
  }

  get pendingDurationMs(): number {
    return (this.frames.length * FLAC_BLOCK_SIZE * 1000) / this.format.sampleRate;
  }

  /** Timestamps after an interruption are authoritative: realign on the next audio. */
  resync(): void {
    this.resyncing = true;
    this.clockOffset = 0;
  }

  /** Append the transcoder's last decoded payload at `startMs`, or back to back when it has no timestamp. */
  append(samples: number, startMs: number | undefined): void {
    let skip = 0;
    if (startMs !== undefined) {
      const deviation = this.toSamples(startMs) - this.clockOffset - this.nextSample;
      const deviationMs = (deviation * 1000) / this.format.sampleRate;
      const tolerance = !this.started ? 0 : this.resyncing ? RESYNC_TOLERANCE_MS : DRIFT_TOLERANCE_MS;
      if (deviationMs > this.maxTimestampLeadMs || deviationMs < -MAX_TIMESTAMP_LAG_MS) {
        Log.w(TAG, `Audio timestamps are ${Math.round(deviationMs)}ms off the video timeline; ignoring the offset`);
        this.clockOffset += deviation;
      } else if (deviationMs > tolerance) {
        Log.v(TAG, `Filling ${Math.round(deviationMs)}ms of missing audio with silence`);
        this.appendSilence(deviation);
      } else if (deviationMs < -tolerance) {
        skip = -deviation;
        if (skip >= samples) return;
        Log.v(TAG, `Trimming ${Math.round(-deviationMs)}ms of overlapping audio`);
      }
    }
    this.frames.push(...this.transcoder.encodeDecoded(skip));
    this.nextSample += samples - skip;
    this.started = true;
    this.resyncing = false;
  }

  /** Extend the track with silence so that it reaches at least `endMs`. */
  padTo(endMs: number): void {
    const missing = this.toSamples(endMs) - this.nextSample;
    if (missing > 0) this.appendSilence(missing);
  }

  /** Complete the last block with silence. */
  finish(): void {
    const partial = (this.nextSample - this.framesStart) % FLAC_BLOCK_SIZE;
    if (partial > 0) this.appendSilence(FLAC_BLOCK_SIZE - partial);
  }

  take(): TranscodedAudioFrames {
    const result = { frames: this.frames, startSample: this.framesStart };
    this.framesStart += this.frames.length * FLAC_BLOCK_SIZE;
    this.frames = [];
    return result;
  }

  private appendSilence(samples: number): void {
    this.frames.push(...this.transcoder.encodeSilence(samples));
    this.nextSample += samples;
    this.started = true;
  }

  private toSamples(ms: number): number {
    return Math.round((ms * this.format.sampleRate) / 1000);
  }
}
