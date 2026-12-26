import { BitReader, BitstreamError } from "../h264/bitstream";
import { isAndroid, isFirefox } from "../utils/browser";
import Log from "../utils/logger";
import type { AudioFrame, AudioFrameFormat, AudioTrackConfig } from "./audio-frame";

const SAMPLING_FREQUENCIES = [96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350];
const OBJECT_TYPE_LC = 2;
/** Spectral band replication (HE-AAC). */
const OBJECT_TYPE_SBR = 5;

interface AacFrame extends AudioFrame {
  objectType: number;
  samplingIndex: number;
  channelConfig: number;
}

function createFrame(objectType: number, samplingIndex: number, channelConfig: number, data: Uint8Array): AacFrame {
  return {
    objectType,
    samplingIndex,
    channelConfig,
    data,
    sampleRate: SAMPLING_FREQUENCIES[samplingIndex],
    sampleCount: 1024,
    configKey: `aac,${objectType},${samplingIndex},${channelConfig}`,
  };
}

/** Choose the AudioSpecificConfig that lets each browser follow later AAC profile changes. */
function createConfig(frame: AacFrame): AudioTrackConfig {
  const { samplingIndex, channelConfig } = frame;
  // SBR doubles the sampling frequency of low-rate streams.
  const lowRate = samplingIndex >= 6;
  const useSbr = isFirefox ? lowRate : !isAndroid && (lowRate || channelConfig !== 1);
  const objectType = useSbr ? OBJECT_TYPE_SBR : OBJECT_TYPE_LC;
  const config = [
    (objectType << 3) | (samplingIndex >>> 1),
    ((samplingIndex & 0x01) << 7) | ((channelConfig & 0x0f) << 3),
  ];
  if (useSbr) {
    const extensionIndex = lowRate ? samplingIndex - 3 : samplingIndex;
    config[1] |= extensionIndex >>> 1;
    config.push(((extensionIndex & 0x01) << 7) | (OBJECT_TYPE_LC << 2), 0);
  }
  return {
    codec: `mp4a.40.${objectType}`,
    originalCodec: `mp4a.40.${frame.objectType}`,
    audioSampleRate: frame.sampleRate,
    channelCount: channelConfig,
    config,
  };
}

export const ADTS_AAC: AudioFrameFormat<AacFrame> = {
  name: "ADTS",
  minBytes: 7,
  isSyncWord: (data, offset) => data[offset] === 0xff && data[offset + 1] >>> 4 === 0xf,
  parseFrame(data, offset) {
    const layer = (data[offset + 1] >>> 1) & 0x03;
    const headerSize = data[offset + 1] & 0x01 ? 7 : 9; // protection_absent
    const objectType = (data[offset + 2] >>> 6) + 1;
    const samplingIndex = (data[offset + 2] >>> 2) & 0x0f;
    const channelConfig = ((data[offset + 2] & 0x01) << 2) | (data[offset + 3] >>> 6);
    const size = ((data[offset + 3] & 0x03) << 11) | (data[offset + 4] << 3) | (data[offset + 5] >>> 5);

    if (size < headerSize || SAMPLING_FREQUENCIES[samplingIndex] === undefined) {
      return { size: 1 };
    }
    if (offset + size > data.byteLength) {
      return "incomplete";
    }
    if (layer !== 0) {
      return { size };
    }
    const payload = data.subarray(offset + headerSize, offset + size);
    return { frame: createFrame(objectType, samplingIndex, channelConfig, payload), size };
  },
  createConfig,
};

function readLatmValue(br: BitReader): number {
  let value = 0;
  for (let bytes = br.u(2); bytes >= 0; bytes--) {
    value = (value << 8) | br.u(8);
  }
  return value;
}

/** Read StreamMuxConfig (ISO/IEC 14496-3, table 1.42) for a single program and layer. */
function readStreamMuxConfig(br: BitReader): Pick<AacFrame, "objectType" | "samplingIndex" | "channelConfig"> | null {
  const unsupported = (reason: string) => {
    Log.e("LOAS", `Unsupported StreamMuxConfig: ${reason}`);
    return null;
  };

  const audioMuxVersion = br.u1();
  if (audioMuxVersion && br.u1()) return unsupported("audioMuxVersionA");
  if (audioMuxVersion) readLatmValue(br); // taraBufferFullness
  if (!br.u1()) return unsupported("allStreamsSameTimeFraming = 0");
  if (br.u(6)) return unsupported("multiple subframes");
  if (br.u(4)) return unsupported("multiple programs");
  if (br.u(3)) return unsupported("multiple layers");

  // AudioSpecificConfig, whose length is only given by the newer syntax
  const configBits = audioMuxVersion ? readLatmValue(br) : 0;
  const configStart = br.pos;
  const objectType = br.u(5);
  const samplingIndex = br.u(4);
  const channelConfig = br.u(4);
  if (SAMPLING_FREQUENCIES[samplingIndex] === undefined) return unsupported("sampling frequency");
  br.pos = Math.max(br.pos + 3, configStart + configBits); // GASpecificConfig

  if (br.u(3)) return unsupported("frameLengthType");
  br.u(8); // latmBufferFullness

  if (br.u1()) {
    // otherDataPresent
    if (audioMuxVersion) {
      readLatmValue(br);
    } else {
      let more: number;
      do {
        more = br.u1();
        br.u(8);
      } while (more);
    }
  }
  if (br.u1()) br.u(8); // crcCheckSum
  return { objectType, samplingIndex, channelConfig };
}

export const LOAS_AAC: AudioFrameFormat<AacFrame> = {
  name: "LOAS",
  minBytes: 1,
  isSyncWord: (data, offset) => data[offset] === 0x56 && data[offset + 1] >>> 5 === 0x7,
  parseFrame(data, offset, previous) {
    const size = 3 + (((data[offset + 1] & 0x1f) << 8) | data[offset + 2]);
    if (offset + size >= data.byteLength) {
      return "incomplete";
    }

    try {
      // AudioMuxElement(1)
      const br = new BitReader(data.subarray(offset + 3, offset + size));
      const useSameStreamMux = br.u1();
      if (useSameStreamMux && !previous) {
        Log.w("LOAS", "StreamMuxConfig missing");
        return { size };
      }
      const config = useSameStreamMux ? previous : readStreamMuxConfig(br);
      if (!config) {
        return "stop";
      }

      let length = 0;
      let part: number;
      do {
        part = br.u(8);
        length += part;
      } while (part === 0xff);
      const { objectType, samplingIndex, channelConfig } = config;
      return { frame: createFrame(objectType, samplingIndex, channelConfig, br.bytes(length)), size };
    } catch (error) {
      if (!(error instanceof BitstreamError)) throw error;
      Log.w("LOAS", "Dropping a damaged frame");
      return { size };
    }
  },
  createConfig,
};
