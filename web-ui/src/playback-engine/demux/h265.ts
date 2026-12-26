import { BitReader, unescapeRbsp } from "../h264/bitstream";
import { concatBytes } from "../utils/bytes";
import { frameTiming, parseVuiPrefix, presentWidth, type VideoStreamInfo } from "./video-info";

export enum H265NaluType {
  kSliceIDR_W_RADL = 19,
  kSliceIDR_N_LP = 20,
  kSliceCRA_NUT = 21,
  kSliceVPS = 32,
  kSliceSPS = 33,
  kSlicePPS = 34,
}

const NAL_HEADER_BITS = 16;
/** Profile space, tier, profile, compatibility flags, constraint flags and level. */
const PROFILE_TIER_LEVEL_BYTES = 12;

export interface H265Sps {
  /** General part of profile_tier_level(), as stored in the configuration record. */
  profileTierLevel: Uint8Array;
  chromaFormatIdc: number;
  bitDepthLumaMinus8: number;
  bitDepthChromaMinus8: number;
  minSpatialSegmentationIdc: number;
  video: VideoStreamInfo;
}

function skipSubLayers(br: BitReader, maxSubLayersMinus1: number): void {
  const present: number[] = [];
  for (let i = 0; i < maxSubLayersMinus1; i++) {
    present.push(br.u(2)); // sub_layer_profile_present_flag, sub_layer_level_present_flag
  }
  if (maxSubLayersMinus1 > 0) {
    br.pos += 2 * (8 - maxSubLayersMinus1);
  }
  for (const flags of present) {
    br.pos += (flags & 2 ? 88 : 0) + (flags & 1 ? 8 : 0);
  }
}

function skipScalingListData(br: BitReader): void {
  for (let sizeId = 0; sizeId < 4; sizeId++) {
    for (let matrixId = 0; matrixId < (sizeId === 3 ? 2 : 6); matrixId++) {
      if (!br.u1()) {
        br.ue(); // scaling_list_pred_matrix_id_delta
        continue;
      }
      const coefficients = Math.min(64, 1 << (4 + (sizeId << 1))) + (sizeId > 1 ? 1 : 0);
      for (let i = 0; i < coefficients; i++) {
        br.se();
      }
    }
  }
}

function skipShortTermRefPicSets(br: BitReader): void {
  const count = br.ue();
  let numDeltaPocs = 0;
  for (let i = 0; i < count; i++) {
    if (i !== 0 && br.u1()) {
      // Predicted from the previous set
      br.u1(); // delta_rps_sign
      br.ue(); // abs_delta_rps_minus1
      let used = 0;
      for (let j = 0; j <= numDeltaPocs; j++) {
        if (br.u1() || br.u1()) used++; // used_by_curr_pic_flag, use_delta_flag
      }
      numDeltaPocs = used;
    } else {
      numDeltaPocs = br.ue() + br.ue();
      for (let j = 0; j < numDeltaPocs; j++) {
        br.ue(); // delta_poc_minus1
        br.u1(); // used_by_curr_pic_flag
      }
    }
  }
}

function skipHrdParameters(br: BitReader, maxSubLayersMinus1: number): void {
  const nalHrd = br.u1();
  const vclHrd = br.u1();
  let subPicParams = 0;
  if (nalHrd || vclHrd) {
    subPicParams = br.u1();
    br.pos += (subPicParams ? 19 : 0) + 8 + (subPicParams ? 4 : 0) + 15;
  }
  for (let i = 0; i <= maxSubLayersMinus1; i++) {
    const fixedRateWithinCvs = br.u1() || br.u1();
    let lowDelay = 0;
    if (fixedRateWithinCvs) {
      br.ue(); // elemental_duration_in_tc_minus1
    } else {
      lowDelay = br.u1();
    }
    const cpbCount = lowDelay ? 1 : br.ue() + 1;
    for (let hrd = nalHrd + vclHrd; hrd > 0; hrd--) {
      for (let j = 0; j < cpbCount; j++) {
        for (let k = subPicParams ? 4 : 2; k > 0; k--) {
          br.ue(); // bit rates and buffer sizes
        }
        br.u1(); // cbr_flag
      }
    }
  }
}

/** Parse an SPS NAL unit (escaped, including the NAL header), or return null if it is damaged. */
export function parseH265Sps(nal: Uint8Array): H265Sps | null {
  try {
    const br = new BitReader(unescapeRbsp(nal), NAL_HEADER_BITS);
    br.u(4); // sps_video_parameter_set_id
    const maxSubLayersMinus1 = br.u(3);
    br.u1(); // sps_temporal_id_nesting_flag
    const profileTierLevel = br.bytes(PROFILE_TIER_LEVEL_BYTES);
    skipSubLayers(br, maxSubLayersMinus1);

    br.ue(); // sps_seq_parameter_set_id
    const chromaFormatIdc = br.ue();
    if (chromaFormatIdc === 3) {
      br.u1(); // separate_colour_plane_flag
    }
    let codecWidth = br.ue();
    let codecHeight = br.ue();
    if (br.u1()) {
      // The conformance window counts in chroma samples.
      codecWidth -= (br.ue() + br.ue()) * (chromaFormatIdc === 1 || chromaFormatIdc === 2 ? 2 : 1);
      codecHeight -= (br.ue() + br.ue()) * (chromaFormatIdc === 1 ? 2 : 1);
    }
    const bitDepthLumaMinus8 = br.ue();
    const bitDepthChromaMinus8 = br.ue();
    const log2MaxPocLsb = br.ue() + 4;
    for (let i = br.u1() ? 0 : maxSubLayersMinus1; i <= maxSubLayersMinus1; i++) {
      br.ue(); // sps_max_dec_pic_buffering_minus1
      br.ue(); // sps_max_num_reorder_pics
      br.ue(); // sps_max_latency_increase_plus1
    }
    for (let i = 0; i < 6; i++) {
      br.ue(); // block sizes and transform hierarchy depths
    }
    if (br.u1() && br.u1()) {
      skipScalingListData(br);
    }
    br.u(2); // amp_enabled_flag, sample_adaptive_offset_enabled_flag
    if (br.u1()) {
      br.u(8); // PCM sample bit depths
      br.ue();
      br.ue();
      br.u1(); // pcm_loop_filter_disabled_flag
    }
    skipShortTermRefPicSets(br);
    if (br.u1()) {
      const longTermPictures = br.ue();
      br.pos += longTermPictures * (log2MaxPocLsb + 1);
    }
    br.u(2); // sps_temporal_mvp_enabled_flag, strong_intra_smoothing_enabled_flag

    let sar = 1;
    let transferCharacteristics: number | undefined;
    let fieldSequence = false;
    let tick = 0;
    let timeScale = 0;
    let minSpatialSegmentationIdc = 0;
    if (br.u1()) {
      ({ sar, transferCharacteristics } = parseVuiPrefix(br));
      br.u1(); // neutral_chroma_indication_flag
      fieldSequence = br.u1() === 1;
      br.u1(); // frame_field_info_present_flag
      if (br.u1()) {
        for (let i = 0; i < 4; i++) {
          br.ue(); // default display window
        }
      }
      if (br.u1()) {
        tick = br.u(32);
        timeScale = br.u(32);
        if (br.u1()) {
          br.ue(); // vui_num_ticks_poc_diff_one_minus1
        }
        if (br.u1()) {
          skipHrdParameters(br, maxSubLayersMinus1);
        }
      }
      if (br.u1()) {
        br.u(3); // tile, motion vector and reference list restrictions
        minSpatialSegmentationIdc = br.ue();
      }
    }

    const profileIdc = profileTierLevel[0] & 0x1f;
    const interlacedSource = (profileTierLevel[5] & 0x40) !== 0;
    const levelIdc = profileTierLevel[PROFILE_TIER_LEVEL_BYTES - 1];
    return {
      profileTierLevel,
      chromaFormatIdc,
      bitDepthLumaMinus8,
      bitDepthChromaMinus8,
      minSpatialSegmentationIdc,
      video: {
        codec: `hvc1.${profileIdc}.1.L${levelIdc}.B0`,
        codecWidth,
        codecHeight,
        presentWidth: presentWidth(codecWidth, sar),
        presentHeight: codecHeight,
        ...frameTiming(tick, timeScale),
        transferCharacteristics,
        mayBeInterlaced: fieldSequence || interlacedSource,
      },
    };
  } catch {
    return null;
  }
}

/** parallelismType of the configuration record: 0 mixed, 1 slices, 2 tiles, 3 wavefronts. */
function parseParallelismType(ppsNal: Uint8Array): number {
  const br = new BitReader(unescapeRbsp(ppsNal), NAL_HEADER_BITS);
  br.ue(); // pps_pic_parameter_set_id
  br.ue(); // pps_seq_parameter_set_id
  br.u(7); // dependent slices, output flag, extra slice header bits, sign data hiding, CABAC init
  br.ue(); // num_ref_idx_l0_default_active_minus1
  br.ue(); // num_ref_idx_l1_default_active_minus1
  br.se(); // init_qp_minus26
  br.u(2); // constrained_intra_pred_flag, transform_skip_enabled_flag
  if (br.u1()) {
    br.ue(); // diff_cu_qp_delta_depth
  }
  br.se(); // pps_cb_qp_offset
  br.se(); // pps_cr_qp_offset
  br.u(4); // chroma QP offsets, weighted prediction, transquant bypass
  const tiles = br.u1();
  const wavefronts = br.u1();
  if (tiles && wavefronts) return 0;
  return wavefronts ? 3 : tiles ? 2 : 1;
}

/** HEVCDecoderConfigurationRecord (ISO/IEC 14496-15, 8.3.3.1.2), or null if a parameter set is damaged. */
export function createHevcConfig(
  vpsNal: Uint8Array,
  spsNal: Uint8Array,
  ppsNal: Uint8Array,
  sps: H265Sps,
): Uint8Array | null {
  let parallelismType: number;
  try {
    parallelismType = parseParallelismType(ppsNal);
  } catch {
    return null;
  }
  const temporalLayers = ((vpsNal[3] >> 1) & 0x07) + 1;
  const temporalIdNested = vpsNal[3] & 0x01;
  const parameterSets = [
    [H265NaluType.kSliceVPS, vpsNal],
    [H265NaluType.kSliceSPS, spsNal],
    [H265NaluType.kSlicePPS, ppsNal],
  ] as const;
  return concatBytes([
    new Uint8Array([1]),
    sps.profileTierLevel,
    new Uint8Array([
      0xf0 | ((sps.minSpatialSegmentationIdc >> 8) & 0x0f),
      sps.minSpatialSegmentationIdc,
      0xfc | parallelismType,
      0xfc | sps.chromaFormatIdc,
      0xf8 | sps.bitDepthLumaMinus8,
      0xf8 | sps.bitDepthChromaMinus8,
      0, // average frame rate: unspecified
      0,
      ((temporalLayers & 0x07) << 3) | (temporalIdNested << 2) | 3, // 4-byte NAL unit lengths
      parameterSets.length,
    ]),
    ...parameterSets.flatMap(([type, nal]) => [
      new Uint8Array([0x80 | type, 0, 1, nal.byteLength >>> 8, nal.byteLength]),
      nal,
    ]),
  ]);
}
