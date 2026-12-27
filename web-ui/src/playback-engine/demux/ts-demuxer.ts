import { type H264Pps, type H264Sps, parsePps, parseSps } from "../h264/params";
import { findRecoveryPoint } from "../h264/sei";
import {
  fieldPairOrder,
  frameFieldOrder,
  type H264PictureId,
  isComplementaryField,
  parseSlicePictureId,
} from "../h264/slice-header";
import type { PlayerVideoFieldOrder } from "../types";
import { concatBytes } from "../utils/bytes";
import Log from "../utils/logger";
import { ADTS_AAC, LOAS_AAC } from "./aac";
import { AC3, EAC3 } from "./ac3";
import { annexBNalUnits } from "./annexb";
import { type AudioFrame, type AudioFrameFormat, type AudioTrackConfig, splitAudioFrames } from "./audio-frame";
import { createAvcConfig, H264NaluType } from "./h264";
import { createHevcConfig, H265NaluType, type H265Sps, parseH265Sps } from "./h265";
import {
  findMpegAudioFrame,
  MAX_FRAME_SEARCH_BYTES,
  type MpegAudioFrame,
  OBJECT_TYPE_LAYER_2,
  parseMpegAudioFrame,
} from "./mp3";
import { type AudioStreamKind, type ProgramMap, parseFirstProgram, parseProgramMap, StreamType } from "./psi";
import {
  AUDIO_TRACK_ID,
  type AudioSample,
  type AudioTrack,
  clearTrack,
  createTrack,
  type TrackMetadata,
  VIDEO_TRACK_ID,
  type VideoSample,
  type VideoTrack,
  type VideoUnit,
} from "./types";
import type { VideoStreamInfo } from "./video-info";

export interface TSProbeResult {
  match: boolean;
  needMoreData?: boolean;
  ts_packet_size?: number;
  sync_offset?: number;
}

type TSDemuxerOptions = {
  waitForInitialVideoKeyframe?: boolean;
};
type TSSegmentBoundaryOptions = {
  resetAudioParserState?: boolean;
};

type OnTrackMetadataCallback = (type: "audio" | "video", metadata: TrackMetadata) => void;
type OnDataAvailableCallback = (audioTrack: AudioTrack | null, videoTrack: VideoTrack | null, force?: boolean) => void;
type OnTrackDiscontinuityCallback = (track: "audio" | "video") => void;
/** Reports the 90 kHz PCR base and byte position from the PMT-declared PCR PID. */
type OnPcrCallback = (pcrBase: number, bytePosition: number, discontinuity: boolean) => void;

/**
 * Pictures in a row that must contradict the known field order before it changes, so that a
 * mispaired field after packet loss or alternating pulldown flags do not flip it back and forth.
 */
const FIELD_ORDER_CHANGE_PICTURES = 8;
const TS_PACKET_BYTES = 188;
const PTS_TICKS_PER_MS = 90;
const NAL_LENGTH_BYTES = 4;
/** Distance (ms) from the expected timestamp at which a continued audio frame keeps the expected one. */
const AUDIO_PTS_TOLERANCE_MS = 1;

/** Stream ids of PES packets without the optional header, which carry no media. */
const NON_MEDIA_STREAM_IDS = [0xbc, 0xbe, 0xbf, 0xf0, 0xf1, 0xf2, 0xf8, 0xff];

const AUDIO_FORMATS: Record<Exclude<AudioStreamKind, "mpeg">, AudioFrameFormat<AudioFrame>> = {
  adts: ADTS_AAC as AudioFrameFormat<AudioFrame>,
  loas: LOAS_AAC as AudioFrameFormat<AudioFrame>,
  ac3: AC3 as AudioFrameFormat<AudioFrame>,
  eac3: EAC3 as AudioFrameFormat<AudioFrame>,
};

/** Collects the parts of a section or PES packet from consecutive TS packets. */
class SliceQueue {
  private slices: Uint8Array[] = [];
  length = 0;

  /** `expectedLength` is 0 if unknown. */
  constructor(
    public expectedLength: number,
    readonly randomAccess = false,
  ) {}

  get isComplete(): boolean {
    return this.expectedLength === this.length;
  }

  push(slice: Uint8Array): void {
    this.slices.push(slice);
    this.length += slice.byteLength;
  }

  take(): Uint8Array {
    const data = concatBytes(this.slices);
    this.clear();
    return data;
  }

  /** Drop the content, and ignore anything that follows. */
  clear(): void {
    this.slices = [];
    this.length = 0;
    this.expectedLength = -1;
  }
}

/** Read a 33-bit PTS or DTS. */
function readTimestamp(data: Uint8Array, pos: number): number {
  return (
    (data[pos] & 0x0e) * 536870912 + // 1 << 29
    data[pos + 1] * 4194304 + // 1 << 22
    (data[pos + 2] & 0xfe) * 16384 + // 1 << 14
    data[pos + 3] * 128 + // 1 << 7
    (data[pos + 4] & 0xfe) / 2
  );
}

function needsNewVideoConfig(current: VideoStreamInfo, next: VideoStreamInfo): boolean {
  return (
    next.codec !== current.codec ||
    next.codecWidth !== current.codecWidth ||
    next.codecHeight !== current.codecHeight ||
    next.presentWidth !== current.presentWidth
  );
}

class TSDemuxer {
  private readonly TAG: string = "TSDemuxer";

  public onTrackMetadata: OnTrackMetadataCallback | null = null;
  public onDataAvailable: OnDataAvailableCallback | null = null;
  public onTrackDiscontinuity: OnTrackDiscontinuityCallback | null = null;
  public onPcr: OnPcrCallback | null = null;
  /** Receives the field order of interlaced H.264 once it is known and whenever it changes. */
  public onFieldOrder: ((fieldOrder: PlayerVideoFieldOrder) => void) | null = null;
  /** Receives audio that browsers cannot decode (MP2) for transcoding */
  public onRawAudioData: ((frame: { codec: "mp2"; data: Uint8Array; pts: number | undefined }) => void) | null = null;

  private ts_packet_size_: number;
  private sync_offset_: number;
  private first_parse_: boolean = true;

  private current_program_ = -1;
  private current_pmt_pid_ = -1;
  private pmt_: ProgramMap | undefined;

  private pes_slice_queues_: Record<number, SliceQueue | undefined> = {};
  private section_slice_queues_: Record<number, SliceQueue | undefined> = {};
  private continuity_counters_: Record<number, number | undefined> = {};

  private last_pcr_base_: number = NaN;
  private timestamp_offset_: number = 0;

  private has_video_ = false;
  private has_audio_ = false;

  /** Stream info of the last announced video configuration. */
  private video_info_: VideoStreamInfo | null = null;
  /** A new or changed SPS that is announced once its PPS arrives. */
  private pending_sps_: { nal: Uint8Array; h264?: H264Sps; h265?: H265Sps } | null = null;
  private h265_vps_: Uint8Array | null = null;
  private video_output_started_ = false;
  private video_discontinuity_pending_ = false;
  private drop_video_until_keyframe_ = true;

  /** Configuration key of the last announced audio configuration. */
  private audio_config_key_: string | null = null;
  private audio_format_: AudioFrameFormat<AudioFrame> | null = null;
  private audio_previous_frame_: AudioFrame | null = null;
  private audio_incomplete_data_: Uint8Array | null = null;
  /** Where the next audio frame starts if the stream is continuous, in ms. */
  private audio_next_pts_: number | undefined = undefined;
  private transcoded_audio_codec_: "mp2" | null = null;
  /** End of the MPEG audio received so far in which no frame could be identified. */
  private mpeg_audio_unidentified_: Uint8Array | null = null;

  /** H.264 parameter sets by id, for reading slice headers. */
  private h264_sps_ = new Map<number, H264Sps>();
  private h264_pps_ = new Map<number, H264Pps>();
  private readonly h264_params_ = {
    sps: (id: number) => this.h264_sps_.get(id),
    pps: (id: number) => this.h264_pps_.get(id),
  };
  /** First field of a field-coded H.264 frame, held until its complementary field arrives. */
  private pending_video_field_: { sample: VideoSample; field: H264PictureId } | null = null;
  private field_order_: PlayerVideoFieldOrder | null = null;
  /** Consecutive pictures that contradict `field_order_`. */
  private field_order_mismatches_ = 0;

  private video_track_: VideoTrack = createTrack<VideoSample>(VIDEO_TRACK_ID);
  private audio_track_: AudioTrack = createTrack<AudioSample>(AUDIO_TRACK_ID);

  public constructor(probe_data: TSProbeResult, options: TSDemuxerOptions = {}) {
    this.ts_packet_size_ = probe_data.ts_packet_size as number;
    this.sync_offset_ = probe_data.sync_offset as number;
    if (options.waitForInitialVideoKeyframe === false) {
      this.drop_video_until_keyframe_ = false;
      this.video_output_started_ = true;
    }
  }

  public destroy() {
    this.onTrackMetadata = null;
    this.onDataAvailable = null;
    this.onTrackDiscontinuity = null;
    this.onPcr = null;
    this.onFieldOrder = null;
    this.onRawAudioData = null;
  }

  public resetSegmentBoundary(probe_data: TSProbeResult, options: TSSegmentBoundaryOptions = {}): void {
    this.ts_packet_size_ = probe_data.ts_packet_size as number;
    this.sync_offset_ = probe_data.sync_offset as number;
    this.first_parse_ = true;
    this.pes_slice_queues_ = {};
    this.section_slice_queues_ = {};
    this.continuity_counters_ = {};
    if (options.resetAudioParserState === true) {
      this.resetAudioParserState();
    }
  }

  /**
   * Parse media PES packets still queued at the end of a well-formed input
   * segment. Unbounded (length 0) video PES are normally completed by the next
   * payload_unit_start_indicator, which never arrives for a segment's last PES;
   * without this the final frame of every HLS segment is lost.
   */
  public flushPendingPESPackets(): void {
    for (const key of Object.keys(this.pes_slice_queues_)) {
      const pid = Number(key);
      if (this.isMediaPid(pid)) {
        this.finishPES(pid);
      }
    }
  }

  /** Hand all samples to the remuxer, unless playback cannot start with them. */
  public flushSegmentBoundary(): void {
    this.dispatchMediaSegment(this.audio_track_, this.video_track_, true);
  }

  /**
   * Read the DTS (ms, modulo the 33-bit wrap) of the first video PES in a TS
   * chunk without touching demuxer state. Returns undefined when the chunk does
   * not contain PAT, PMT and a video PES header.
   */
  public static peekFirstVideoDts(data: Uint8Array, probe: TSProbeResult): number | undefined {
    const packetSize = probe.ts_packet_size as number;
    let pmtPid = -1;
    let videoPid = -1;
    for (let offset = (probe.sync_offset as number) + (packetSize === 192 ? 4 : 0); offset + 188 <= data.byteLength; ) {
      const packet = data.subarray(offset, offset + 188);
      offset += packetSize;
      if (packet[0] !== 0x47 || (packet[1] & 0x40) === 0) {
        continue;
      }
      const pid = ((packet[1] & 0x1f) << 8) | packet[2];
      const afc = (packet[3] & 0x30) >>> 4;
      if (afc === 0x02) {
        continue;
      }
      let p = afc === 0x03 ? 5 + packet[4] : 4;
      if (pid === 0 || pid === pmtPid) {
        p += 1 + packet[p]; // pointer_field
        const sectionLength = ((packet[p + 1] & 0x0f) << 8) | packet[p + 2];
        const end = Math.min(188, p + 3 + sectionLength - 4);
        if (pid === 0) {
          for (let i = p + 8; i + 4 <= end; i += 4) {
            if (((packet[i] << 8) | packet[i + 1]) !== 0) {
              pmtPid = ((packet[i + 2] & 0x1f) << 8) | packet[i + 3];
              break;
            }
          }
        } else {
          for (let i = p + 12 + (((packet[p + 10] & 0x0f) << 8) | packet[p + 11]); i + 5 <= end; ) {
            const streamType = packet[i];
            if (streamType === StreamType.kH264 || streamType === StreamType.kH265) {
              videoPid = ((packet[i + 1] & 0x1f) << 8) | packet[i + 2];
              break;
            }
            i += 5 + (((packet[i + 3] & 0x0f) << 8) | packet[i + 4]);
          }
        }
        continue;
      }
      if (pid !== videoPid || packet[p] !== 0 || packet[p + 1] !== 0 || packet[p + 2] !== 1) {
        continue;
      }
      const ptsDtsFlags = (packet[p + 7] & 0xc0) >>> 6;
      if (ptsDtsFlags !== 0x02 && ptsDtsFlags !== 0x03) {
        return undefined;
      }
      const t = p + (ptsDtsFlags === 0x03 ? 14 : 9);
      return Math.floor(readTimestamp(packet, t) / PTS_TICKS_PER_MS);
    }
    return undefined;
  }

  public static probe(data: Uint8Array): TSProbeResult {
    let sync_offset = -1;
    let ts_packet_size = 188;

    if (data.byteLength <= 3 * ts_packet_size) {
      return { match: false, needMoreData: true };
    }

    while (sync_offset === -1) {
      const scan_window = Math.min(1000, data.byteLength - 3 * ts_packet_size);

      for (let i = 0; i < scan_window; ) {
        // sync_byte should all be 0x47
        if (data[i] === 0x47 && data[i + ts_packet_size] === 0x47 && data[i + 2 * ts_packet_size] === 0x47) {
          sync_offset = i;
          break;
        } else {
          i++;
        }
      }

      // find sync_offset failed in previous ts_packet_size
      if (sync_offset === -1) {
        if (ts_packet_size === 188) {
          // try 192 packet size (BDAV, etc.)
          ts_packet_size = 192;
        } else if (ts_packet_size === 192) {
          // try 204 packet size (European DVB, etc.)
          ts_packet_size = 204;
        } else {
          // 192, 204 also failed, exit
          break;
        }
      }
    }

    if (sync_offset === -1) {
      // both 188, 192, 204 failed, Non MPEG-TS
      return { match: false };
    }

    if (ts_packet_size === 192 && sync_offset >= 4) {
      Log.v("TSDemuxer", `ts_packet_size = 192, m2ts mode`);
      sync_offset -= 4;
    } else if (ts_packet_size === 204) {
      Log.v("TSDemuxer", `ts_packet_size = 204, RS encoded MPEG2-TS stream`);
    }

    return {
      match: true,
      ts_packet_size,
      sync_offset,
    };
  }

  private isVideoPid(pid: number): boolean {
    return this.pmt_?.video?.pid === pid;
  }

  private isAudioPid(pid: number): boolean {
    return this.pmt_?.audio?.pid === pid;
  }

  private isMediaPid(pid: number): boolean {
    return this.isVideoPid(pid) || this.isAudioPid(pid);
  }

  private resetAudioParserState(): void {
    this.audio_next_pts_ = undefined;
    this.audio_incomplete_data_ = null;
    this.audio_previous_frame_ = null;
    this.mpeg_audio_unidentified_ = null;
  }

  private shouldWaitForVideoKeyframe(): boolean {
    return this.has_video_ && !this.video_output_started_;
  }

  private resumeVideoOutputFromKeyframe(): void {
    const reason = this.video_discontinuity_pending_ ? "after TS discontinuity; resuming" : "at stream start; starting";
    this.drop_video_until_keyframe_ = false;
    this.video_output_started_ = true;
    this.video_discontinuity_pending_ = false;
    clearTrack(this.audio_track_);
    this.resetAudioParserState();
    Log.v(this.TAG, `Video keyframe found ${reason} video output timeline`);
  }

  private handleTrackDiscontinuity(pid: number, reason: string): void {
    delete this.pes_slice_queues_[pid];

    if (this.isVideoPid(pid)) {
      this.flushPendingVideoField();
      this.flushSegmentBoundary();
      clearTrack(this.video_track_);
      this.drop_video_until_keyframe_ = true;
      this.video_output_started_ = false;
      this.video_discontinuity_pending_ = true;
      clearTrack(this.audio_track_);
      if (this.pmt_?.audio) {
        delete this.pes_slice_queues_[this.pmt_.audio.pid];
      }
      this.resetAudioParserState();
      Log.w(this.TAG, `Video TS discontinuity on pid ${pid}: ${reason}; dropping until keyframe`);
      this.onTrackDiscontinuity?.("video");
      return;
    }

    if (this.isAudioPid(pid)) {
      this.flushSegmentBoundary();
      this.resetAudioParserState();
      Log.w(this.TAG, `Audio TS discontinuity on pid ${pid}: ${reason}; resetting audio parser state`);
      this.onTrackDiscontinuity?.("audio");
    }
  }

  private shouldProcessPayload(pid: number, continuityCounter: number, discontinuity: boolean): boolean {
    if (discontinuity) {
      this.continuity_counters_[pid] = continuityCounter;
      this.handleTrackDiscontinuity(pid, "discontinuity indicator");
      return true;
    }

    const lastCounter = this.continuity_counters_[pid];
    if (lastCounter === undefined) {
      this.continuity_counters_[pid] = continuityCounter;
      return true;
    }

    if (continuityCounter === lastCounter) {
      Log.w(this.TAG, `Duplicate TS packet on pid ${pid} with continuity counter ${continuityCounter}; skipping`);
      return false;
    }

    const expected = (lastCounter + 1) & 0x0f;
    if (continuityCounter !== expected) {
      this.handleTrackDiscontinuity(pid, `expected continuity counter ${expected}, got ${continuityCounter}`);
    }

    this.continuity_counters_[pid] = continuityCounter;
    return true;
  }

  public parseChunks(chunk: Uint8Array, byte_start: number): number {
    let offset = 0;

    if (this.first_parse_) {
      this.first_parse_ = false;
      offset = this.sync_offset_;
    }

    // Packets of 192 bytes start with a timestamp (m2ts), those of 204 bytes end with parity data.
    const header_offset = this.ts_packet_size_ === 192 ? 4 : 0;
    for (; offset + this.ts_packet_size_ <= chunk.byteLength; offset += this.ts_packet_size_) {
      const start = offset + header_offset;
      if (chunk[start] !== 0x47) {
        Log.e(this.TAG, `sync_byte = ${chunk[start]}, not 0x47`);
        break;
      }
      this.parsePacket(chunk.subarray(start, start + TS_PACKET_BYTES), byte_start + offset);
    }

    // dispatch parsed frames to the remuxer (consumer)
    this.dispatchMediaSegment(this.audio_track_, this.video_track_);

    return offset; // consumed bytes
  }

  private parsePacket(packet: Uint8Array, file_position: number): void {
    const is_start = (packet[1] & 0x40) !== 0; // payload_unit_start_indicator
    const pid = ((packet[1] & 0x1f) << 8) | packet[2];
    const has_adaptation_field = (packet[3] & 0x20) !== 0;
    const has_payload = (packet[3] & 0x10) !== 0;
    const continuity_counter = packet[3] & 0x0f;
    const is_pcr_pid = this.pmt_?.pcrPid === pid;

    let discontinuity = false;
    let random_access = false;
    let payload_start = 4;
    if (has_adaptation_field) {
      const adaptation_field_length = packet[4];
      payload_start = 5 + adaptation_field_length;
      if (adaptation_field_length > 0 && (is_pcr_pid || has_payload)) {
        discontinuity = (packet[5] & 0x80) !== 0;
        random_access = (packet[5] & 0x40) !== 0;
        if (packet[5] & 0x10) {
          // track PCR base for pts/dts wraparound detection
          const pcr_base = this.getPcrBase(packet);
          if (is_pcr_pid) {
            this.onPcr?.(pcr_base, file_position, discontinuity);
          }
        }
      }
    }
    if (!has_payload || payload_start >= TS_PACKET_BYTES) {
      return;
    }

    const payload = packet.subarray(payload_start);
    if (pid === 0 || pid === this.current_pmt_pid_) {
      this.handleSectionSlice(pid, payload, is_start);
    } else if (this.isMediaPid(pid) && this.shouldProcessPayload(pid, continuity_counter, discontinuity)) {
      this.handlePESSlice(pid, payload, is_start, random_access);
    }
  }

  private handleSectionSlice(pid: number, payload: Uint8Array, is_start: boolean): void {
    let offset = 0;
    if (is_start) {
      const pointer_field = payload[0];
      offset = 1 + pointer_field;
      // End of a section that started in an earlier packet
      this.continueSection(pid, payload.subarray(1, offset));
      // Sections do not continue past the start of another one.
      this.section_slice_queues_[pid]?.clear();
    } else {
      this.continueSection(pid, payload);
      return;
    }

    while (offset + 3 <= payload.byteLength && payload[offset] !== 0xff) {
      const section_length = 3 + (((payload[offset + 1] & 0x0f) << 8) | payload[offset + 2]);
      this.section_slice_queues_[pid] = new SliceQueue(section_length);
      this.continueSection(pid, payload.subarray(offset));
      offset += section_length;
    }
  }

  private continueSection(pid: number, data: Uint8Array): void {
    const queue = this.section_slice_queues_[pid];
    if (!queue || queue.expectedLength <= 0) {
      return;
    }
    queue.push(data.subarray(0, queue.expectedLength - queue.length));
    if (queue.isComplete) {
      const section = queue.take();
      if (pid === 0) {
        this.parsePAT(section);
      } else if (pid === this.current_pmt_pid_) {
        this.parsePMT(section);
      }
    }
  }

  private handlePESSlice(pid: number, payload: Uint8Array, is_start: boolean, random_access: boolean): void {
    if (is_start) {
      const start_code_prefix = (payload[0] << 16) | (payload[1] << 8) | payload[2];
      if (start_code_prefix !== 1) {
        Log.e(this.TAG, `PES packet starts with ${start_code_prefix} instead of 1`);
        return;
      }
      this.finishPES(pid);
      const pes_length = (payload[4] << 8) | payload[5];
      this.pes_slice_queues_[pid] = new SliceQueue(pes_length === 0 ? 0 : pes_length + 6, random_access);
    }

    const queue = this.pes_slice_queues_[pid];
    if (!queue || queue.expectedLength < 0) {
      return;
    }
    queue.push(payload);
    if (queue.isComplete) {
      this.parsePES(pid, queue.take(), queue.randomAccess);
    } else if (queue.expectedLength > 0 && queue.expectedLength < queue.length) {
      queue.clear();
    }
  }

  /** Parse a queued PES packet of unknown length, or drop an unfinished one. */
  private finishPES(pid: number): void {
    const queue = this.pes_slice_queues_[pid];
    if (!queue) {
      return;
    }
    if (queue.expectedLength === 0 && queue.length > 0) {
      this.parsePES(pid, queue.take(), queue.randomAccess);
    } else {
      queue.clear();
    }
  }

  private parsePES(pid: number, data: Uint8Array, random_access: boolean): void {
    if (NON_MEDIA_STREAM_IDS.includes(data[3])) {
      return;
    }

    let pts: number | undefined;
    let dts: number | undefined;
    const pts_dts_flags = data[7] >>> 6;
    if (pts_dts_flags === 0x02 || pts_dts_flags === 0x03) {
      pts = this.getTimestamp(data, 9);
      dts = pts_dts_flags === 0x03 ? this.getTimestamp(data, 14) : pts;
    }

    // Packets of known length are complete, so the payload always ends with the data.
    const payload_start = 9 + data[8];
    if (payload_start > data.byteLength) {
      Log.v(this.TAG, "Malformed PES: header exceeds the packet");
      return;
    }
    const payload = data.subarray(payload_start);

    const video = this.pmt_?.video;
    if (video?.pid === pid) {
      if (video.kind === "h264") {
        this.parseH264Payload(payload, pts, dts, random_access);
      } else {
        this.parseH265Payload(payload, pts, dts, random_access);
      }
      return;
    }

    const audio = this.pmt_?.audio;
    // Audio before the first video keyframe is not played.
    if (audio?.pid !== pid || (this.has_video_ && !this.video_info_) || this.shouldWaitForVideoKeyframe()) {
      return;
    }
    if (audio.kind === "mpeg") {
      this.parseMpegAudioPayload(payload, pts);
    } else {
      this.parseAudioPayload(AUDIO_FORMATS[audio.kind], payload, pts);
    }
  }

  private parsePAT(section: Uint8Array): void {
    const is_current = (section[5] & 0x01) !== 0;
    const section_number = section[6];
    if (section[0] !== 0x00 || !is_current || section_number !== 0) {
      return;
    }
    // Only the first program is played.
    const first = parseFirstProgram(section);
    this.current_program_ = first?.program ?? -1;
    this.current_pmt_pid_ = first?.pmtPid ?? -1;
  }

  private parsePMT(section: Uint8Array): void {
    const program = (section[3] << 8) | section[4];
    const is_current = (section[5] & 0x01) !== 0;
    const section_number = section[6];
    if (section[0] !== 0x02 || !is_current || section_number !== 0 || program !== this.current_program_) {
      return;
    }
    const pmt: ProgramMap = { pcrPid: -1 };
    parseProgramMap(section, pmt);
    if (!this.pmt_) {
      Log.v(this.TAG, `Parsed first PMT: ${JSON.stringify(pmt)}`);
    }
    this.pmt_ = pmt;
    this.has_video_ ||= pmt.video !== undefined;
    this.has_audio_ ||= pmt.audio !== undefined;
  }

  private parseH264Payload(
    data: Uint8Array,
    pts: number | undefined,
    dts: number | undefined,
    random_access: boolean,
  ): void {
    const units: VideoUnit[] = [];
    let keyframe = false;
    let has_non_idr_slice = false;
    let recovery_point = false;
    let has_sps = false;
    let first_picture: H264PictureId | null = null;
    let first_picture_intra = false;
    let in_first_picture = false;
    let unpaired_field: H264PictureId | null = null;

    for (const nal of annexBNalUnits(data)) {
      const type: H264NaluType = nal[0] & 0x1f;
      if (type >= H264NaluType.kReserved) {
        continue;
      }
      if (type === H264NaluType.kSliceSPS) {
        has_sps = true;
        const h264 = parseSps(nal);
        if (h264) {
          this.h264_sps_.set(h264.id, h264);
          this.updateSps(h264.video, { nal, h264 });
        }
      } else if (type === H264NaluType.kSlicePPS) {
        const pps = parsePps(nal);
        if (pps) {
          this.h264_pps_.set(pps.id, pps);
        }
        this.updatePps(nal);
      } else if (type === H264NaluType.kSliceSEI) {
        recovery_point ||= findRecoveryPoint(nal) === 0;
      } else if (type === H264NaluType.kSliceIDR || type === H264NaluType.kSliceNonIDR) {
        if (type === H264NaluType.kSliceIDR) {
          keyframe = true;
        } else {
          has_non_idr_slice = true;
        }
        // Track field structure so field-coded frames can be emitted as one sample.
        const picture = parseSlicePictureId(nal, this.h264_params_);
        if (picture && picture.firstMb === 0) {
          if (!first_picture) {
            first_picture = picture;
            in_first_picture = true;
            first_picture_intra = picture.intra && picture.reference;
          } else {
            in_first_picture = false;
          }
          if (!picture.field) {
            unpaired_field = null;
            this.updateFieldOrder(frameFieldOrder(picture));
          } else if (unpaired_field && isComplementaryField(unpaired_field, picture)) {
            this.updateFieldOrder(fieldPairOrder(unpaired_field, picture));
            unpaired_field = null;
          } else {
            unpaired_field = picture;
          }
        } else if (in_first_picture) {
          first_picture_intra &&= Boolean(picture?.intra && picture.reference);
        }
      }

      // Push samples to remuxer only if initialization metadata has been dispatched.
      // Drop access unit delimiters before a second field in the same PES.
      if (this.video_info_ && !(type === H264NaluType.kSliceAUD && first_picture !== null)) {
        units.push({ type, data: nal });
      }
    }

    // Open-GOP streams use non-IDR intra pictures instead of IDR pictures, and
    // some omit both the TS random_access_indicator and recovery point SEI. Those
    // still repeat the SPS at each GOP start; an intra picture without one may be a
    // mid-GOP scene cut, and pictures after it can reference pictures before it.
    if (has_non_idr_slice && (random_access || recovery_point || (has_sps && first_picture_intra))) {
      keyframe = true;
    }

    // Second field of a field-coded frame: append it to the held first field.
    // Its PES may legitimately carry no timestamps.
    const pending = this.pending_video_field_;
    if (pending) {
      this.pending_video_field_ = null;
      if (first_picture && units.length && isComplementaryField(pending.field, first_picture)) {
        this.updateFieldOrder(fieldPairOrder(pending.field, first_picture));
        for (const unit of units) {
          if (unit.type !== H264NaluType.kSliceAUD) {
            pending.sample.units.push(unit);
            pending.sample.length += NAL_LENGTH_BYTES + unit.data.byteLength;
          }
        }
        this.pushVideoSample(pending.sample);
        return;
      }
      this.pushVideoSample(pending.sample);
    }

    const sample = this.createVideoSample(units, keyframe, pts, dts);
    if (sample && unpaired_field) {
      // MP4 samples are frames: wait for the complementary field.
      this.pending_video_field_ = { sample, field: unpaired_field };
    } else if (sample) {
      this.pushVideoSample(sample);
    }
  }

  private updateFieldOrder(order: PlayerVideoFieldOrder | null): void {
    if (order === null) {
      return;
    }
    if (order === this.field_order_) {
      this.field_order_mismatches_ = 0;
      return;
    }
    if (this.field_order_ !== null && ++this.field_order_mismatches_ < FIELD_ORDER_CHANGE_PICTURES) {
      return;
    }
    this.field_order_ = order;
    this.field_order_mismatches_ = 0;
    this.onFieldOrder?.(order);
  }

  private pushVideoSample(sample: VideoSample): void {
    this.video_track_.samples.push(sample);
    this.video_track_.length += sample.length;
  }

  /**
   * Emit a held first field on its own (its pair is not coming), e.g. before a
   * separate TS input whose fields must not be paired with this one's.
   */
  public flushPendingVideoField(): void {
    const pending = this.pending_video_field_;
    if (pending) {
      this.pending_video_field_ = null;
      this.pushVideoSample(pending.sample);
    }
  }

  private parseH265Payload(
    data: Uint8Array,
    pts: number | undefined,
    dts: number | undefined,
    random_access: boolean,
  ): void {
    const units: VideoUnit[] = [];
    let keyframe = false;

    for (const nal of annexBNalUnits(data)) {
      const type: H265NaluType = (nal[0] >> 1) & 0x3f;
      if (type === H265NaluType.kSliceVPS) {
        this.h265_vps_ = nal;
      } else if (type === H265NaluType.kSliceSPS) {
        const h265 = parseH265Sps(nal);
        if (h265) {
          this.updateSps(h265.video, { nal, h265 });
        }
      } else if (type === H265NaluType.kSlicePPS) {
        this.updatePps(nal);
      } else if (
        random_access ||
        type === H265NaluType.kSliceIDR_W_RADL ||
        type === H265NaluType.kSliceIDR_N_LP ||
        type === H265NaluType.kSliceCRA_NUT
      ) {
        keyframe = true;
      }

      // Push samples to remuxer only if initialization metadata has been dispatched
      if (this.video_info_) {
        units.push({ type, data: nal });
      }
    }

    const sample = this.createVideoSample(units, keyframe, pts, dts);
    if (sample) {
      this.pushVideoSample(sample);
    }
  }

  /** Build a sample from an access unit, or return null if it cannot be played. */
  private createVideoSample(
    units: VideoUnit[],
    keyframe: boolean,
    pts: number | undefined,
    dts: number | undefined,
  ): VideoSample | null {
    if (pts === undefined || dts === undefined || units.length === 0) {
      return null;
    }
    if (this.drop_video_until_keyframe_ || !this.video_output_started_) {
      if (!keyframe) {
        return null;
      }
      this.resumeVideoOutputFromKeyframe();
    }
    const pts_ms = Math.floor(pts / PTS_TICKS_PER_MS);
    const dts_ms = Math.floor(dts / PTS_TICKS_PER_MS);
    return {
      units,
      length: units.reduce((total, unit) => total + NAL_LENGTH_BYTES + unit.data.byteLength, 0),
      isKeyframe: keyframe,
      dts: dts_ms,
      pts: pts_ms,
      cts: pts_ms - dts_ms,
    };
  }

  private updateSps(info: VideoStreamInfo, sps: NonNullable<typeof this.pending_sps_>): void {
    if (this.pending_sps_ || !this.video_info_ || needsNewVideoConfig(this.video_info_, info)) {
      this.pending_sps_ = sps;
    }
  }

  /** Announce the pending SPS, which is complete with this PPS. */
  private updatePps(pps: Uint8Array): void {
    const pending = this.pending_sps_;
    if (!pending) {
      return;
    }
    const { nal, h264, h265 } = pending;
    let info: VideoStreamInfo;
    let config: { avcc: Uint8Array } | { hvcc: Uint8Array };
    if (h264) {
      info = h264.video;
      config = { avcc: createAvcConfig(nal, pps, h264) };
    } else {
      const hvcc = h265 && this.h265_vps_ && createHevcConfig(this.h265_vps_, nal, pps, h265);
      if (!hvcc) {
        return;
      }
      info = h265.video;
      config = { hvcc };
    }
    this.pending_sps_ = null;

    if (this.video_info_) {
      // flush stashed frames before changing codec metadata
      this.flushPendingVideoField();
      this.dispatchMediaSegment(null, this.video_track_, true);
    }
    Log.v(this.TAG, `Video configuration: ${info.codec} ${info.codecWidth}x${info.codecHeight}`);
    this.onTrackMetadata?.("video", { type: "video", ...info, ...config });
    this.video_info_ = info;
  }

  private isInitSegmentDispatched(): boolean {
    return (
      (this.has_video_ || this.has_audio_) &&
      (!this.has_video_ || this.video_info_ !== null) &&
      (!this.has_audio_ || this.audio_config_key_ !== null)
    );
  }

  private dispatchMediaSegment(audio: AudioTrack | null, video: VideoTrack | null, force = false): void {
    if (this.shouldWaitForVideoKeyframe() || !this.isInitSegmentDispatched()) {
      return;
    }
    if (audio?.length || video?.length) {
      this.onDataAvailable?.(audio, video, force);
    }
  }

  private pushAudioSample(unit: Uint8Array, pts: number): void {
    this.audio_track_.samples.push({ unit, length: unit.byteLength, pts, dts: pts });
    this.audio_track_.length += unit.byteLength;
  }

  private parseAudioPayload(format: AudioFrameFormat<AudioFrame>, data: Uint8Array, pts: number | undefined): void {
    if (format !== this.audio_format_) {
      this.audio_format_ = format;
      this.resetAudioParserState();
    }

    const expected_pts_ms = this.audio_next_pts_;
    let pts_ms = pts === undefined ? expected_pts_ms : pts / PTS_TICKS_PER_MS;
    if (pts_ms === undefined) {
      Log.w(this.TAG, `${format.name}: Unknown pts`);
      return;
    }
    if (this.audio_incomplete_data_) {
      data = concatBytes([this.audio_incomplete_data_, data]);
      // The timestamp belongs to the first frame that starts in this payload, not to the continued one.
      if (expected_pts_ms !== undefined && Math.abs(expected_pts_ms - pts_ms) > AUDIO_PTS_TOLERANCE_MS) {
        pts_ms = expected_pts_ms;
      }
    }

    const { frames, incomplete } = splitAudioFrames(format, data, this.audio_previous_frame_);
    this.audio_incomplete_data_ = incomplete;
    for (const frame of frames) {
      const duration_ms = (frame.sampleCount / frame.sampleRate) * 1000;
      this.updateAudioConfig(frame.configKey, () => format.createConfig(frame), duration_ms);
      this.pushAudioSample(frame.data, Math.floor(pts_ms));
      pts_ms += duration_ms;
      this.audio_next_pts_ = pts_ms;
      this.audio_previous_frame_ = frame;
    }
  }

  /** Announce the audio configuration if it is new. */
  private updateAudioConfig(key: string, createConfig: () => AudioTrackConfig, refSampleDuration?: number): void {
    if (key === this.audio_config_key_) {
      return;
    }
    // flush stashed frames before notify new config
    this.dispatchMediaSegment(this.audio_track_, null, true);
    const config = createConfig();
    Log.v(this.TAG, `Audio configuration: ${config.codec} ${config.audioSampleRate} Hz, ${config.channelCount} ch`);
    this.onTrackMetadata?.("audio", { type: "audio", ...config, refSampleDuration });
    this.audio_config_key_ = key;
  }

  private parseMpegAudioPayload(data: Uint8Array, pts: number | undefined) {
    // A payload may start mid-frame. A confirmed frame anywhere in it is more
    // reliable than a header at its start, which can be a chance match.
    const confirmed = findMpegAudioFrame(data);
    const frame = confirmed ?? parseMpegAudioFrame(data, 0);
    const identified = frame ?? this.findMpegAudioFrameAcrossPayloads(data);

    // MP2 is transcoded: divert the raw payload via callback. The WASM decoder
    // finds the first frame itself and carries partial frames across payloads.
    if (this.onRawAudioData && (this.transcoded_audio_codec_ || identified?.object_type === OBJECT_TYPE_LAYER_2)) {
      // Once the format is known, a chance match must not change it.
      const reliable = !this.transcoded_audio_codec_ || confirmed || frame?.size === data.length;
      if (!this.transcoded_audio_codec_) {
        this.transcoded_audio_codec_ = "mp2";
        Log.i(this.TAG, `MP2 audio detected, enabling transcoding`);
      }
      if (reliable && identified?.object_type === OBJECT_TYPE_LAYER_2) {
        this.updateMpegAudioMetadata(identified);
      }
      this.onRawAudioData({ codec: "mp2", data, pts: pts === undefined ? undefined : pts / PTS_TICKS_PER_MS });
      return;
    }

    // Other layers are passed through as whole payloads, which must start with a frame.
    if (frame?.offset !== 0) {
      return;
    }
    this.updateMpegAudioMetadata(frame);

    this.pushAudioSample(data, (pts ?? 0) / PTS_TICKS_PER_MS);
  }

  /** Identify audio whose payloads are too short to hold a whole frame and the next header. */
  private findMpegAudioFrameAcrossPayloads(data: Uint8Array): MpegAudioFrame | null {
    if (this.transcoded_audio_codec_) {
      return null;
    }
    const previous = this.mpeg_audio_unidentified_;
    const joined = previous ? concatBytes([previous, data]) : data;
    const frame = previous && findMpegAudioFrame(joined);
    this.mpeg_audio_unidentified_ = frame ? null : joined.slice(-MAX_FRAME_SEARCH_BYTES);
    return frame;
  }

  private updateMpegAudioMetadata({ object_type, sample_rate, channel_count }: MpegAudioFrame): void {
    const codec = this.transcoded_audio_codec_ ?? "mp3";
    this.updateAudioConfig(`mpeg,${object_type},${sample_rate},${channel_count}`, () => ({
      codec,
      originalCodec: codec,
      audioSampleRate: sample_rate,
      channelCount: channel_count,
    }));
  }

  private getPcrBase(data: Uint8Array): number {
    let pcr_base =
      data[6] * 33554432 + // 1 << 25
      data[7] * 131072 + // 1 << 17
      data[8] * 512 + // 1 << 9
      data[9] * 2 + // 1 << 1
      (data[10] & 0x80) / 128 + // 1 >> 7
      this.timestamp_offset_;
    if (pcr_base + 0x100000000 < this.last_pcr_base_) {
      pcr_base += 0x200000000; // pcr_base wraparound
      this.timestamp_offset_ += 0x200000000;
    }
    this.last_pcr_base_ = pcr_base;
    return pcr_base;
  }

  private getTimestamp(data: Uint8Array, pos: number): number {
    const timestamp = readTimestamp(data, pos) + this.timestamp_offset_;
    // pts/dts wraparound
    return timestamp + 0x100000000 < this.last_pcr_base_ ? timestamp + 0x200000000 : timestamp;
  }
}

export default TSDemuxer;
