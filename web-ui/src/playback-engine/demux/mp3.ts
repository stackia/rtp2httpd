/** MPEG-4 audio object type of MPEG audio Layer II. */
export const OBJECT_TYPE_LAYER_2 = 33;

const HEADER_BYTES = 4;
/** Longest Layer II frame: 384 kbps at 32 kHz, padded. */
const MAX_FRAME_BYTES = 1729;
/** Enough trailing data to hold a whole frame and the next header, wherever the frame starts. */
export const MAX_FRAME_SEARCH_BYTES = 2 * MAX_FRAME_BYTES + HEADER_BYTES;

/** By version field: MPEG-2.5, reserved, MPEG-2, MPEG-1. */
const SAMPLE_RATES = [[11025, 12000, 8000], [], [22050, 24000, 16000], [44100, 48000, 32000]];
// kbps by layer field (Layer III, II, I) and bitrate index; index 0 is free format.
const MPEG1_BITRATES = [
  [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320],
  [0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384],
  [0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448],
];
const MPEG2_BITRATES = [
  [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160],
  [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160],
  [0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256],
];

export interface MpegAudioFrame {
  offset: number;
  /** Frame length, or 0 for free format, whose length the header does not tell. */
  size: number;
  /** MPEG-4 audio object type: 32, 33 and 34 for Layer I, II and III. */
  object_type: number;
  sample_rate: number;
  channel_count: number;
}

/** Parse the MPEG audio frame header at `offset`, or return null if there is none. */
export function parseMpegAudioFrame(data: Uint8Array, offset: number): MpegAudioFrame | null {
  if (offset + HEADER_BYTES > data.length || data[offset] !== 0xff || (data[offset + 1] & 0xe0) !== 0xe0) {
    return null;
  }
  const version = (data[offset + 1] >>> 3) & 3;
  const layer = (data[offset + 1] >>> 1) & 3;
  const isMpeg1 = version === 3;
  const sampleRate = SAMPLE_RATES[version][(data[offset + 2] >>> 2) & 3];
  const bitrate = (isMpeg1 ? MPEG1_BITRATES : MPEG2_BITRATES)[layer - 1]?.[data[offset + 2] >>> 4];
  if (sampleRate === undefined || bitrate === undefined) {
    return null;
  }

  // Layer I counts in 4-byte slots of 384-sample frames. Other frames hold 1152
  // samples, except for 576 in Layer III at the lower sample rates.
  const slotBytes = layer === 3 ? 4 : 1;
  const samples = layer === 3 ? 384 : layer === 1 && !isMpeg1 ? 576 : 1152;
  const padding = (data[offset + 2] >>> 1) & 1;
  const slots = Math.floor((samples * bitrate * 1000) / (8 * slotBytes * sampleRate)) + padding;
  return {
    offset,
    size: bitrate === 0 ? 0 : slots * slotBytes,
    object_type: 35 - layer,
    sample_rate: sampleRate,
    channel_count: data[offset + 3] >>> 6 === 3 ? 1 : 2,
  };
}

/** Find the first frame that is confirmed by a matching header right behind it. */
export function findMpegAudioFrame(data: Uint8Array): MpegAudioFrame | null {
  for (let offset = data.indexOf(0xff); offset !== -1; offset = data.indexOf(0xff, offset + 1)) {
    const frame = parseMpegAudioFrame(data, offset);
    if (!frame?.size) {
      continue;
    }
    const next = parseMpegAudioFrame(data, offset + frame.size);
    if (next?.object_type === frame.object_type && next.sample_rate === frame.sample_rate) {
      return frame;
    }
  }
  return null;
}
