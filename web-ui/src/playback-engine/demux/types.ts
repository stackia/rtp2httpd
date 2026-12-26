import type { AudioTrackConfig } from "./audio-frame";
import type { VideoStreamInfo } from "./video-info";

export interface AudioSample {
  unit: Uint8Array;
  length: number;
  /** Timestamps of all samples are in milliseconds. */
  dts: number;
  pts: number;
}

export interface VideoUnit {
  type?: number;
  /** NAL unit without start code or length prefix. */
  data: Uint8Array;
}

export interface VideoSample {
  units: VideoUnit[];
  /** Size of all units, including a 4-byte length prefix for each. */
  length: number;
  isKeyframe: boolean;
  dts: number;
  pts: number;
  cts: number;
}

/** Demuxed samples that wait for the remuxer, which removes them. */
export interface DemuxTrack<Sample> {
  id: number;
  sequenceNumber: number;
  samples: Sample[];
  length: number;
}
export type AudioTrack = DemuxTrack<AudioSample>;
export type VideoTrack = DemuxTrack<VideoSample>;

export type VideoTrackMetadata = VideoStreamInfo & {
  type: "video";
  avcc?: Uint8Array;
  hvcc?: Uint8Array;
};
export type AudioTrackMetadata = Omit<AudioTrackConfig, "config"> & {
  type: "audio";
  config?: ArrayLike<number>;
  refSampleDuration?: number;
};
export type TrackMetadata = VideoTrackMetadata | AudioTrackMetadata;

export const VIDEO_TRACK_ID = 1;
export const AUDIO_TRACK_ID = 2;

export function createTrack<Sample>(id: number, ...samples: (Sample & { length: number })[]): DemuxTrack<Sample> {
  return { id, sequenceNumber: 0, samples, length: samples.reduce((total, sample) => total + sample.length, 0) };
}

export function clearTrack(track: DemuxTrack<unknown>): void {
  track.samples = [];
  track.length = 0;
}
