import type { H264Sps } from "../h264/params";
import { concatBytes } from "../utils/bytes";

export enum H264NaluType {
  kSliceNonIDR = 1,
  kSliceIDR = 5,
  kSliceSEI = 6,
  kSliceSPS = 7,
  kSlicePPS = 8,
  kSliceAUD = 9,
  /** First type without a use in the streams this demuxer handles. */
  kReserved = 14,
}

/** Profiles whose configuration record ends before the chroma format and bit depths. */
const BASIC_PROFILES = [66, 77, 88];

/** AVCDecoderConfigurationRecord (ISO/IEC 14496-15, 5.3.3.1.2) */
export function createAvcConfig(spsNal: Uint8Array, ppsNal: Uint8Array, sps: H264Sps): Uint8Array {
  const [, profile, compatibility, level] = spsNal;
  const chunks = [
    // 4-byte NAL unit lengths, one SPS
    new Uint8Array([1, profile, compatibility, level, 0xff, 0xe1, spsNal.byteLength >>> 8, spsNal.byteLength]),
    spsNal,
    new Uint8Array([1, ppsNal.byteLength >>> 8, ppsNal.byteLength]),
    ppsNal,
  ];
  if (!BASIC_PROFILES.includes(profile)) {
    const { chromaFormatIdc, bitDepthLuma, bitDepthChroma } = sps;
    chunks.push(new Uint8Array([0xfc | chromaFormatIdc, 0xf8 | (bitDepthLuma - 8), 0xf8 | (bitDepthChroma - 8), 0]));
  }
  return concatBytes(chunks);
}
