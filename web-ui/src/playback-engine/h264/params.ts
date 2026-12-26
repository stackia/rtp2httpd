import { frameTiming, parseVuiPrefix, presentWidth, type VideoStreamInfo } from "../demux/video-info";
import { BitReader, unescapeRbsp } from "./bitstream";

export interface H264Sps {
  id: number;
  chromaFormatIdc: number;
  bitDepthLuma: number;
  bitDepthChroma: number;
  chromaArrayType: number;
  separateColourPlane: boolean;
  log2MaxFrameNum: number;
  pocType: number;
  log2MaxPocLsb: number;
  deltaPicOrderAlwaysZero: boolean;
  offsetForTopToBottomField: number;
  maxNumRefFrames: number;
  frameMbsOnly: boolean;
  video: VideoStreamInfo;
}

export interface H264Pps {
  id: number;
  spsId: number;
  entropyCodingMode: boolean;
  bottomFieldPicOrderInFramePresent: boolean;
  numSliceGroups: number;
  numRefIdxL0DefaultActive: number;
  numRefIdxL1DefaultActive: number;
  weightedPred: boolean;
  weightedBipredIdc: number;
  deblockingFilterControlPresent: boolean;
  redundantPicCntPresent: boolean;
}

const HIGH_PROFILES = new Set([100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135]);

function skipScalingList(br: BitReader, size: number): void {
  let last = 8;
  let next = 8;
  for (let i = 0; i < size; i++) {
    if (next !== 0) {
      next = (last + br.se() + 256) % 256;
    }
    last = next === 0 ? last : next;
  }
}

/** Read the VUI parameters up to the timing information. Damaged ones are ignored. */
function parseVui(br: BitReader): { sar: number; transferCharacteristics?: number; tick: number; timeScale: number } {
  const none = { sar: 1, tick: 0, timeScale: 0 };
  try {
    if (!br.u1()) return none;
    const prefix = parseVuiPrefix(br);
    // Two ticks (fields) make a frame.
    return br.u1() ? { ...prefix, tick: br.u(32) * 2, timeScale: br.u(32) } : { ...none, ...prefix };
  } catch {
    return none;
  }
}

/** Parse an SPS NAL unit (escaped, including the NAL header byte). */
export function parseSps(nal: Uint8Array): H264Sps | null {
  try {
    const br = new BitReader(unescapeRbsp(nal), 8);
    const profileIdc = br.u(8);
    br.u(8); // constraint flags + reserved
    br.u(8); // level_idc
    const id = br.ue();
    let chromaFormatIdc = 1;
    let separateColourPlane = false;
    let bitDepthLuma = 8;
    let bitDepthChroma = 8;
    if (HIGH_PROFILES.has(profileIdc)) {
      chromaFormatIdc = br.ue();
      if (chromaFormatIdc === 3) {
        separateColourPlane = br.u1() === 1;
      }
      bitDepthLuma = br.ue() + 8;
      bitDepthChroma = br.ue() + 8;
      br.u1(); // qpprime_y_zero_transform_bypass_flag
      if (br.u1()) {
        const count = chromaFormatIdc !== 3 ? 8 : 12;
        for (let i = 0; i < count; i++) {
          if (br.u1()) {
            skipScalingList(br, i < 6 ? 16 : 64);
          }
        }
      }
    }
    const log2MaxFrameNum = br.ue() + 4;
    const pocType = br.ue();
    let log2MaxPocLsb = 0;
    let deltaPicOrderAlwaysZero = false;
    let offsetForTopToBottomField = 0;
    if (pocType === 0) {
      log2MaxPocLsb = br.ue() + 4;
    } else if (pocType === 1) {
      deltaPicOrderAlwaysZero = br.u1() === 1;
      br.se(); // offset_for_non_ref_pic
      offsetForTopToBottomField = br.se();
      const cycle = br.ue();
      for (let i = 0; i < cycle; i++) {
        br.se();
      }
    }
    const maxNumRefFrames = br.ue();
    br.u1(); // gaps_in_frame_num_value_allowed_flag
    const widthInMbs = br.ue() + 1;
    const heightInMapUnits = br.ue() + 1;
    const frameMbsOnly = br.u1() === 1;
    if (id > 31 || log2MaxFrameNum > 16 || pocType > 2 || log2MaxPocLsb > 16) {
      return null;
    }
    if (!frameMbsOnly) {
      br.u1(); // mb_adaptive_frame_field_flag
    }
    br.u1(); // direct_8x8_inference_flag

    const fieldFactor = frameMbsOnly ? 1 : 2;
    let codecWidth = widthInMbs * 16;
    let codecHeight = heightInMapUnits * 16 * fieldFactor;
    if (br.u1()) {
      // Cropping counts in chroma samples.
      const cropUnitX = chromaFormatIdc === 1 || chromaFormatIdc === 2 ? 2 : 1;
      const cropUnitY = (chromaFormatIdc === 1 ? 2 : 1) * fieldFactor;
      codecWidth -= (br.ue() + br.ue()) * cropUnitX;
      codecHeight -= (br.ue() + br.ue()) * cropUnitY;
    }
    const { sar, transferCharacteristics, tick, timeScale } = parseVui(br);

    return {
      id,
      chromaFormatIdc,
      bitDepthLuma,
      bitDepthChroma,
      chromaArrayType: separateColourPlane ? 0 : chromaFormatIdc,
      separateColourPlane,
      log2MaxFrameNum,
      pocType,
      log2MaxPocLsb,
      deltaPicOrderAlwaysZero,
      offsetForTopToBottomField,
      maxNumRefFrames,
      frameMbsOnly,
      video: {
        codec: `avc1.${Array.from(nal.subarray(1, 4), (byte) => byte.toString(16).padStart(2, "0")).join("")}`,
        codecWidth,
        codecHeight,
        presentWidth: presentWidth(codecWidth, sar),
        presentHeight: codecHeight,
        ...frameTiming(tick, timeScale),
        transferCharacteristics,
        mayBeInterlaced: !frameMbsOnly,
      },
    };
  } catch {
    return null;
  }
}

/** Parse a PPS NAL unit (escaped, including the NAL header byte). */
export function parsePps(nal: Uint8Array): H264Pps | null {
  try {
    const br = new BitReader(unescapeRbsp(nal), 8);
    const id = br.ue();
    const spsId = br.ue();
    const entropyCodingMode = br.u1() === 1;
    const bottomFieldPicOrderInFramePresent = br.u1() === 1;
    const numSliceGroups = br.ue() + 1;
    if (numSliceGroups > 1) {
      // FMO (Baseline/Extended only) is not supported by the rewriter.
      return {
        id,
        spsId,
        entropyCodingMode,
        bottomFieldPicOrderInFramePresent,
        numSliceGroups,
        numRefIdxL0DefaultActive: 1,
        numRefIdxL1DefaultActive: 1,
        weightedPred: false,
        weightedBipredIdc: 0,
        deblockingFilterControlPresent: false,
        redundantPicCntPresent: false,
      };
    }
    const numRefIdxL0DefaultActive = br.ue() + 1;
    const numRefIdxL1DefaultActive = br.ue() + 1;
    const weightedPred = br.u1() === 1;
    const weightedBipredIdc = br.u(2);
    br.se(); // pic_init_qp_minus26
    br.se(); // pic_init_qs_minus26
    br.se(); // chroma_qp_index_offset
    const deblockingFilterControlPresent = br.u1() === 1;
    br.u1(); // constrained_intra_pred_flag
    const redundantPicCntPresent = br.u1() === 1;
    if (id > 255 || spsId > 31) {
      return null;
    }
    return {
      id,
      spsId,
      entropyCodingMode,
      bottomFieldPicOrderInFramePresent,
      numSliceGroups,
      numRefIdxL0DefaultActive,
      numRefIdxL1DefaultActive,
      weightedPred,
      weightedBipredIdc,
      deblockingFilterControlPresent,
      redundantPicCntPresent,
    };
  } catch {
    return null;
  }
}
