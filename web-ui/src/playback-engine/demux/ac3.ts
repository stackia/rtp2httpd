import type { AudioFrame, AudioFrameFormat } from "./audio-frame";

const SAMPLING_FREQUENCIES = [48000, 44100, 32000];
const HALF_SAMPLING_FREQUENCIES = [24000, 22050, 16000];
const EAC3_BLOCKS_PER_FRAME = [1, 2, 3, 6];
const SAMPLES_PER_BLOCK = 256;
/** Full-bandwidth channels by channel mode (acmod). */
const CHANNEL_COUNTS = [2, 1, 2, 3, 3, 4, 4, 5];

/** Frame sizes in 16-bit words by sampling rate code and frame size code. */
const FRAME_SIZE_WORDS = [
  [
    64, 64, 80, 80, 96, 96, 112, 112, 128, 128, 160, 160, 192, 192, 224, 224, 256, 256, 320, 320, 384, 384, 448, 448,
    512, 512, 640, 640, 768, 768, 896, 896, 1024, 1024, 1152, 1152, 1280, 1280,
  ],
  [
    69, 70, 87, 88, 104, 105, 121, 122, 139, 140, 174, 175, 208, 209, 243, 244, 278, 279, 348, 349, 417, 418, 487, 488,
    557, 558, 696, 697, 835, 836, 975, 976, 1114, 1115, 1253, 1254, 1393, 1394,
  ],
  [
    96, 96, 120, 120, 144, 144, 168, 168, 192, 192, 240, 240, 288, 288, 336, 336, 384, 384, 480, 480, 576, 576, 672,
    672, 768, 768, 960, 960, 1152, 1152, 1344, 1344, 1536, 1536, 1728, 1728, 1920, 1920,
  ],
];

interface DolbyFrame extends AudioFrame {
  channelCount: number;
  bitrate: number;
  /** Payload of the dac3 / dec3 box. */
  config: number[];
}

const isSyncWord = (data: Uint8Array, offset: number) => data[offset] === 0x0b && data[offset + 1] === 0x77;

function createConfig(codec: string) {
  return ({ sampleRate, channelCount, config, bitrate }: DolbyFrame) => ({
    codec,
    originalCodec: codec,
    audioSampleRate: sampleRate,
    channelCount,
    config,
    bitrate,
  });
}

export const AC3: AudioFrameFormat<DolbyFrame> = {
  name: "AC-3",
  minBytes: 7,
  isSyncWord,
  parseFrame(data, offset) {
    const rateCode = data[offset + 4] >> 6;
    const sizeCode = data[offset + 4] & 0x3f;
    const sizeWords = FRAME_SIZE_WORDS[rateCode]?.[sizeCode];
    if (sizeWords === undefined) {
      return { size: 2 };
    }
    const size = sizeWords * 2;
    if (offset + size > data.byteLength) {
      return "incomplete";
    }

    const sampleRate = SAMPLING_FREQUENCIES[rateCode];
    const sampleCount = 6 * SAMPLES_PER_BLOCK;
    const streamId = data[offset + 5] >> 3;
    const streamMode = data[offset + 5] & 0x07;
    const channelMode = data[offset + 6] >> 5;
    // The LFE flag follows optional 2-bit mix levels.
    let mixLevelBits = 0;
    if (channelMode & 0x01 && channelMode !== 1) mixLevelBits += 2;
    if (channelMode & 0x04) mixLevelBits += 2;
    if (channelMode === 2) mixLevelBits += 2;
    const lfe = (((data[offset + 6] << 8) | data[offset + 7]) >> (12 - mixLevelBits)) & 0x01;

    return {
      size,
      frame: {
        data: data.subarray(offset, offset + size),
        sampleRate,
        sampleCount,
        configKey: `ac-3,${rateCode},${streamId},${streamMode},${channelMode},${lfe}`,
        channelCount: CHANNEL_COUNTS[channelMode] + lfe,
        bitrate: Math.round((size * 8 * sampleRate) / sampleCount),
        config: [
          (rateCode << 6) | (streamId << 1) | (streamMode >> 2),
          ((streamMode & 0x03) << 6) | (channelMode << 3) | (lfe << 2) | (sizeCode >> 4),
          (sizeCode << 4) & 0xe0,
        ],
      },
    };
  },
  createConfig: createConfig("ac-3"),
};

export const EAC3: AudioFrameFormat<DolbyFrame> = {
  name: "E-AC-3",
  minBytes: 7,
  isSyncWord,
  parseFrame(data, offset) {
    const size = ((((data[offset + 2] & 0x07) << 8) | data[offset + 3]) + 1) * 2;
    const rateCode = data[offset + 4] >> 6;
    // Half sampling rates use the field of the block count, which is then 6.
    const secondCode = (data[offset + 4] >> 4) & 0x03;
    const halfRate = rateCode === 3;
    const sampleRate = halfRate ? HALF_SAMPLING_FREQUENCIES[secondCode] : SAMPLING_FREQUENCIES[rateCode];
    if (sampleRate === undefined) {
      return { size: 2 };
    }
    if (offset + size > data.byteLength) {
      return "incomplete";
    }

    const blocks = halfRate ? 6 : EAC3_BLOCKS_PER_FRAME[secondCode];
    const sampleCount = blocks * SAMPLES_PER_BLOCK;
    const channelMode = (data[offset + 4] >> 1) & 0x07;
    const lfe = data[offset + 4] & 0x01;
    const streamId = data[offset + 5] >> 3;
    const dataRate = Math.min(0x1fff, Math.ceil((size * 8 * sampleRate) / (sampleCount * 1000)));

    return {
      size,
      frame: {
        data: data.subarray(offset, offset + size),
        sampleRate,
        sampleCount,
        configKey: `ec-3,${sampleRate},${streamId},${blocks},${channelMode},${lfe}`,
        channelCount: CHANNEL_COUNTS[channelMode] + lfe,
        bitrate: Math.round((size * 8 * sampleRate) / sampleCount),
        // One independent substream without dependent ones
        config: [dataRate >> 5, (dataRate & 0x1f) << 3, (rateCode << 6) | (streamId << 1), (channelMode << 1) | lfe, 0],
      },
    };
  },
  createConfig: createConfig("ec-3"),
};
