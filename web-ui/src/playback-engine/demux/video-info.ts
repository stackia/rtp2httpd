import type { BitReader } from "../h264/bitstream";

/** Properties of a video stream that are declared by its sequence parameter set. */
export interface VideoStreamInfo {
  codec: string;
  codecWidth: number;
  codecHeight: number;
  presentWidth: number;
  presentHeight: number;
  /** 0 if unknown. */
  frameRate: number;
  /** Frame duration in milliseconds. */
  refSampleDuration?: number;
  transferCharacteristics?: number;
  mayBeInterlaced: boolean;
}

/** Sample aspect ratios by aspect_ratio_idc, from 1 on. */
const SAMPLE_ASPECT_RATIOS = [
  1,
  12 / 11,
  10 / 11,
  16 / 11,
  40 / 33,
  24 / 11,
  20 / 11,
  32 / 11,
  80 / 33,
  18 / 11,
  15 / 11,
  64 / 33,
  160 / 99,
  4 / 3,
  3 / 2,
  2,
];
const EXTENDED_SAR = 255;

/** Read the VUI parameters that H.264 and H.265 have in common, which come first. */
export function parseVuiPrefix(br: BitReader): { sar: number; transferCharacteristics?: number } {
  let sar = 1;
  let transferCharacteristics: number | undefined;
  if (br.u1()) {
    const idc = br.u(8);
    sar = (idc === EXTENDED_SAR ? br.u(16) / br.u(16) : SAMPLE_ASPECT_RATIOS[idc - 1]) || 1;
  }
  if (br.u1()) {
    br.u1(); // overscan_appropriate_flag
  }
  if (br.u1()) {
    br.u(4); // video_format, video_full_range_flag
    if (br.u1()) {
      br.u(8); // colour_primaries
      transferCharacteristics = br.u(8);
      br.u(8); // matrix_coefficients
    }
  }
  if (br.u1()) {
    br.ue(); // chroma_sample_loc_type_top_field
    br.ue(); // chroma_sample_loc_type_bottom_field
  }
  return { sar, transferCharacteristics };
}

export function presentWidth(codecWidth: number, sar: number): number {
  return Number.isFinite(sar) ? Math.ceil(codecWidth * sar) : codecWidth;
}

export function frameTiming(tick: number, timeScale: number): Pick<VideoStreamInfo, "frameRate" | "refSampleDuration"> {
  return tick > 0 && timeScale > 0
    ? { frameRate: timeScale / tick, refSampleDuration: 1000 * (tick / timeScale) }
    : { frameRate: 0 };
}
