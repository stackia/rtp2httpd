import Log from "../utils/logger";

/** A frame of an audio elementary stream, stripped of any transport header. */
export interface AudioFrame {
  data: Uint8Array;
  sampleRate: number;
  /** Samples per channel. */
  sampleCount: number;
  /** Differs between frames that need different decoder configurations. */
  configKey: string;
}

/** What the output track needs to know about the frames of a stream. */
export interface AudioTrackConfig {
  codec: string;
  /** Codec of the source, if `codec` is signalled differently for playback. */
  originalCodec: string;
  audioSampleRate: number;
  channelCount: number;
  config?: number[];
  bitrate?: number;
}

/**
 * `size` is the distance to where the search for the next frame starts; without a `frame`,
 * those bytes are skipped. "incomplete" keeps the rest for the next payload, "stop" drops it.
 */
type FrameParseResult<Frame> = { frame?: Frame; size: number } | "incomplete" | "stop";

/** An audio format whose frames start with a sync word. */
export interface AudioFrameFormat<Frame extends AudioFrame> {
  name: string;
  /** A sync word is only considered if more than this many bytes are left. */
  minBytes: number;
  isSyncWord(data: Uint8Array, offset: number): boolean;
  /** `previous` is the last frame of the stream, if any. */
  parseFrame(data: Uint8Array, offset: number, previous: Frame | null): FrameParseResult<Frame>;
  createConfig(frame: Frame): AudioTrackConfig;
}

export function splitAudioFrames<Frame extends AudioFrame>(
  format: AudioFrameFormat<Frame>,
  data: Uint8Array,
  previous: Frame | null = null,
): { frames: Frame[]; incomplete: Uint8Array | null } {
  const findSyncWord = (offset: number): number => {
    while (offset + format.minBytes < data.byteLength) {
      if (format.isSyncWord(data, offset)) return offset;
      offset++;
    }
    return -1;
  };

  const frames: Frame[] = [];
  let offset = findSyncWord(0);
  if (offset === -1) {
    Log.e("AudioFrame", `No ${format.name} sync word in payload`);
  }
  while (offset !== -1) {
    const result = format.parseFrame(data, offset, previous);
    if (result === "incomplete") {
      return { frames, incomplete: data.subarray(offset) };
    }
    if (result === "stop") {
      break;
    }
    if (result.frame) {
      previous = result.frame;
      frames.push(result.frame);
    }
    offset = findSyncWord(offset + result.size);
  }
  return { frames, incomplete: null };
}
