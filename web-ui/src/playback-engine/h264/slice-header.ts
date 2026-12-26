import {
  BitReader,
  BitstreamError,
  BitWriter,
  escapeRbsp,
  findRbspStopBit,
  patchEscapedFields,
  unescapeRbsp,
} from "./bitstream";
import type { H264Pps, H264Sps } from "./params";

export const SLICE_P = 0;
export const SLICE_B = 1;
export const SLICE_I = 2;
export const SLICE_SP = 3;
export const SLICE_SI = 4;

export const NAL_SLICE = 1;
export const NAL_IDR = 5;

/** modification_of_pic_nums_idc entry; idc 0/1 carry abs_diff_pic_num_minus1, idc 2 long_term_pic_num. */
export interface RplmOp {
  idc: number;
  value: number;
}

/** memory_management_control_operation entry (opcode 0 terminator is implicit). */
export interface MmcoOp {
  op: number;
  diffMinus1?: number;
  longTermPicNum?: number;
  longTermFrameIdx?: number;
  maxLongTermFrameIdxPlus1?: number;
}

export interface H264SliceHeader {
  nalType: number;
  nalRefIdc: number;
  firstMb: number;
  sliceType: number;
  ppsId: number;
  sps: H264Sps;
  pps: H264Pps;
  frameNum: number;
  fieldPic: boolean;
  bottomField: boolean;
  idrPicId: number | undefined;
  pocLsb: number | undefined;
  redundantPicCnt: number;
  numRefIdxActive: [number, number];
  rplm: [RplmOp[] | null, RplmOp[] | null];
  hasPredWeightTable: boolean;
  noOutputOfPriorPics: boolean;
  longTermReference: boolean;
  adaptiveRefPicMarking: boolean;
  mmco: MmcoOp[];
  /** RBSP bit positions used to splice rewritten headers. */
  pos: {
    frameNum: number;
    afterFieldFlags: number;
    afterIdrPicId: number;
    pocLsb: number;
    afterPoc: number;
    rplmStart: number;
    rplmEnd: number;
    drpmStart: number;
    drpmEnd: number;
    headerEnd: number;
  };
}

export type ParamLookup = {
  sps: (id: number) => H264Sps | undefined;
  pps: (id: number) => H264Pps | undefined;
};

function parseRplm(br: BitReader): RplmOp[] | null {
  if (br.u1() === 0) {
    return null;
  }
  const ops: RplmOp[] = [];
  for (let guard = 0; guard < 64; guard++) {
    const idc = br.ue();
    if (idc === 3) {
      return ops;
    }
    if (idc > 2) {
      throw new BitstreamError(`unsupported modification_of_pic_nums_idc ${idc}`);
    }
    ops.push({ idc, value: br.ue() });
  }
  throw new BitstreamError("unterminated ref_pic_list_modification");
}

function skipPredWeightTable(br: BitReader, sps: H264Sps, sliceType: number, l0: number, l1: number): void {
  br.ue(); // luma_log2_weight_denom
  if (sps.chromaArrayType !== 0) {
    br.ue(); // chroma_log2_weight_denom
  }
  const lists = sliceType === SLICE_B ? [l0, l1] : [l0];
  for (const count of lists) {
    for (let i = 0; i < count; i++) {
      if (br.u1()) {
        br.se();
        br.se();
      }
      if (sps.chromaArrayType !== 0 && br.u1()) {
        br.se();
        br.se();
        br.se();
        br.se();
      }
    }
  }
}

/**
 * Parse a coded slice header from an escaped NAL unit (type 1 or 5).
 * Returns null for slices the rewriter cannot handle (FMO, MVC, malformed).
 */
export function parseSliceHeader(
  nal: Uint8Array,
  params: ParamLookup,
  rbsp = unescapeRbsp(nal),
): H264SliceHeader | null {
  const nalType = nal[0] & 0x1f;
  if (nalType !== NAL_SLICE && nalType !== NAL_IDR) {
    return null;
  }
  try {
    const br = new BitReader(rbsp, 8);
    const firstMb = br.ue();
    const rawType = br.ue();
    if (rawType > 9) {
      return null;
    }
    const sliceType = rawType % 5;
    const ppsId = br.ue();
    const pps = params.pps(ppsId);
    if (!pps || pps.numSliceGroups > 1) {
      return null;
    }
    const sps = params.sps(pps.spsId);
    if (!sps) {
      return null;
    }
    if (sps.separateColourPlane) {
      br.u(2);
    }
    const frameNumPos = br.pos;
    const frameNum = br.u(sps.log2MaxFrameNum);
    let fieldPic = false;
    let bottomField = false;
    if (!sps.frameMbsOnly) {
      fieldPic = br.u1() === 1;
      if (fieldPic) {
        bottomField = br.u1() === 1;
      }
    }
    const afterFieldFlags = br.pos;
    let idrPicId: number | undefined;
    if (nalType === NAL_IDR) {
      idrPicId = br.ue();
    }
    const afterIdrPicId = br.pos;
    let pocLsb: number | undefined;
    const pocLsbPos = br.pos;
    if (sps.pocType === 0) {
      pocLsb = br.u(sps.log2MaxPocLsb);
    }
    const afterPoc = br.pos;
    if (sps.pocType === 0 && pps.bottomFieldPicOrderInFramePresent && !fieldPic) {
      br.se();
    }
    if (sps.pocType === 1 && !sps.deltaPicOrderAlwaysZero) {
      br.se();
      if (pps.bottomFieldPicOrderInFramePresent && !fieldPic) {
        br.se();
      }
    }
    let redundantPicCnt = 0;
    if (pps.redundantPicCntPresent) {
      redundantPicCnt = br.ue();
    }
    if (sliceType === SLICE_B) {
      br.u1(); // direct_spatial_mv_pred_flag
    }
    let l0 = pps.numRefIdxL0DefaultActive;
    let l1 = pps.numRefIdxL1DefaultActive;
    if (sliceType === SLICE_P || sliceType === SLICE_SP || sliceType === SLICE_B) {
      if (br.u1()) {
        l0 = br.ue() + 1;
        if (sliceType === SLICE_B) {
          l1 = br.ue() + 1;
        }
      }
    }
    if (sliceType !== SLICE_B) {
      l1 = 0;
    }
    if (sliceType === SLICE_I || sliceType === SLICE_SI) {
      l0 = 0;
    }
    if (l0 > 32 || l1 > 32) {
      return null;
    }
    const rplmStart = br.pos;
    let rplm0: RplmOp[] | null = null;
    let rplm1: RplmOp[] | null = null;
    if (sliceType !== SLICE_I && sliceType !== SLICE_SI) {
      rplm0 = parseRplm(br);
      if (sliceType === SLICE_B) {
        rplm1 = parseRplm(br);
      }
    }
    const rplmEnd = br.pos;
    let hasPredWeightTable = false;
    if (
      (pps.weightedPred && (sliceType === SLICE_P || sliceType === SLICE_SP)) ||
      (pps.weightedBipredIdc === 1 && sliceType === SLICE_B)
    ) {
      skipPredWeightTable(br, sps, sliceType, l0, l1);
      hasPredWeightTable = true;
    }
    const nalRefIdc = (nal[0] >> 5) & 3;
    const drpmStart = br.pos;
    let noOutputOfPriorPics = false;
    let longTermReference = false;
    let adaptiveRefPicMarking = false;
    const mmco: MmcoOp[] = [];
    if (nalRefIdc !== 0) {
      if (nalType === NAL_IDR) {
        noOutputOfPriorPics = br.u1() === 1;
        longTermReference = br.u1() === 1;
      } else {
        adaptiveRefPicMarking = br.u1() === 1;
        if (adaptiveRefPicMarking) {
          for (let guard = 0; ; guard++) {
            if (guard >= 66) {
              throw new BitstreamError("unterminated dec_ref_pic_marking");
            }
            const op = br.ue();
            if (op === 0) {
              break;
            }
            if (op > 6) {
              throw new BitstreamError(`invalid memory_management_control_operation ${op}`);
            }
            const entry: MmcoOp = { op };
            if (op === 1 || op === 3) {
              entry.diffMinus1 = br.ue();
            }
            if (op === 2) {
              entry.longTermPicNum = br.ue();
            }
            if (op === 3 || op === 6) {
              entry.longTermFrameIdx = br.ue();
            }
            if (op === 4) {
              entry.maxLongTermFrameIdxPlus1 = br.ue();
            }
            mmco.push(entry);
          }
        }
      }
    }
    const drpmEnd = br.pos;
    if (pps.entropyCodingMode && sliceType !== SLICE_I && sliceType !== SLICE_SI) {
      br.ue(); // cabac_init_idc
    }
    br.se(); // slice_qp_delta
    if (sliceType === SLICE_SP || sliceType === SLICE_SI) {
      if (sliceType === SLICE_SP) {
        br.u1();
      }
      br.se();
    }
    if (pps.deblockingFilterControlPresent) {
      if (br.ue() !== 1) {
        br.se();
        br.se();
      }
    }
    const headerEnd = br.pos;
    if (pps.entropyCodingMode) {
      // cabac_alignment_one_bit until byte aligned.
      while (br.pos & 7) {
        if (br.u1() !== 1) {
          return null;
        }
      }
    }
    return {
      nalType,
      nalRefIdc,
      firstMb,
      sliceType,
      ppsId,
      sps,
      pps,
      frameNum,
      fieldPic,
      bottomField,
      idrPicId,
      pocLsb,
      redundantPicCnt,
      numRefIdxActive: [l0, l1],
      rplm: [rplm0, rplm1],
      hasPredWeightTable,
      noOutputOfPriorPics,
      longTermReference,
      adaptiveRefPicMarking,
      mmco,
      pos: {
        frameNum: frameNumPos,
        afterFieldFlags,
        afterIdrPicId,
        pocLsb: pocLsbPos,
        afterPoc,
        rplmStart,
        rplmEnd,
        drpmStart,
        drpmEnd,
        headerEnd,
      },
    };
  } catch {
    return null;
  }
}

/** Header edits; omitted fields keep their original value. */
export interface SliceHeaderPatch {
  /** Convert a non-IDR slice into an IDR slice with this idr_pic_id. */
  toIdrPicId?: number;
  frameNum?: number;
  pocLsb?: number;
  rplm?: [RplmOp[] | null, RplmOp[] | null];
  /** For non-IDR reference slices: null selects sliding window, an array selects adaptive marking. */
  mmco?: MmcoOp[] | null;
}

function writeRplm(w: BitWriter, ops: RplmOp[] | null): void {
  if (!ops) {
    w.u1(0);
    return;
  }
  w.u1(1);
  for (const op of ops) {
    w.ue(op.idc);
    w.ue(op.value);
  }
  w.ue(3);
}

function writeMmco(w: BitWriter, ops: MmcoOp[] | null): void {
  if (!ops) {
    w.u1(0);
    return;
  }
  w.u1(1);
  for (const op of ops) {
    w.ue(op.op);
    if (op.op === 1 || op.op === 3) {
      w.ue(op.diffMinus1 ?? 0);
    }
    if (op.op === 2) {
      w.ue(op.longTermPicNum ?? 0);
    }
    if (op.op === 3 || op.op === 6) {
      w.ue(op.longTermFrameIdx ?? 0);
    }
    if (op.op === 4) {
      w.ue(op.maxLongTermFrameIdxPlus1 ?? 0);
    }
  }
  w.ue(0);
}

function needsStructuralRewrite(patch: SliceHeaderPatch): boolean {
  return patch.toIdrPicId !== undefined || patch.rplm !== undefined || patch.mmco !== undefined;
}

/**
 * Apply a header patch to an escaped slice NAL unit.
 *
 * Fixed-width edits (frame_num, pic_order_cnt_lsb) are written in place when
 * emulation prevention allows; structural edits rebuild the header and splice
 * the untouched slice data back.
 */
export function rewriteSliceHeader(nal: Uint8Array, h: H264SliceHeader, patch: SliceHeaderPatch): Uint8Array {
  if (!needsStructuralRewrite(patch)) {
    const fields: { bitPos: number; bits: number; value: number }[] = [];
    if (patch.frameNum !== undefined && patch.frameNum !== h.frameNum) {
      fields.push({ bitPos: h.pos.frameNum, bits: h.sps.log2MaxFrameNum, value: patch.frameNum });
    }
    if (patch.pocLsb !== undefined && h.pocLsb !== undefined && patch.pocLsb !== h.pocLsb) {
      fields.push({ bitPos: h.pos.pocLsb, bits: h.sps.log2MaxPocLsb, value: patch.pocLsb });
    }
    if (fields.length === 0) {
      return nal;
    }
    const copy = nal.slice();
    if (patchEscapedFields(copy, fields)) {
      return copy;
    }
  }

  const rbsp = unescapeRbsp(nal);
  const toIdr = patch.toIdrPicId !== undefined || h.nalType === NAL_IDR;
  const w = new BitWriter(rbsp.length + 16);
  const nalType = patch.toIdrPicId !== undefined ? NAL_IDR : h.nalType;
  w.u(8, (rbsp[0] & 0xe0) | nalType);
  w.copyBits(rbsp, 8, h.pos.frameNum);
  w.u(h.sps.log2MaxFrameNum, patch.frameNum ?? h.frameNum);
  w.copyBits(rbsp, h.pos.frameNum + h.sps.log2MaxFrameNum, h.pos.afterFieldFlags);
  if (toIdr) {
    w.ue(patch.toIdrPicId ?? h.idrPicId ?? 0);
  }
  if (h.pocLsb !== undefined) {
    w.u(h.sps.log2MaxPocLsb, patch.pocLsb ?? h.pocLsb);
  }
  w.copyBits(rbsp, h.pos.afterPoc, h.pos.rplmStart);
  if (patch.rplm !== undefined) {
    if (h.sliceType !== SLICE_I && h.sliceType !== SLICE_SI) {
      writeRplm(w, patch.rplm[0]);
      if (h.sliceType === SLICE_B) {
        writeRplm(w, patch.rplm[1]);
      }
    }
  } else {
    w.copyBits(rbsp, h.pos.rplmStart, h.pos.rplmEnd);
  }
  w.copyBits(rbsp, h.pos.rplmEnd, h.pos.drpmStart);
  if (h.nalRefIdc !== 0) {
    if (toIdr) {
      if (patch.toIdrPicId !== undefined) {
        w.u1(0); // no_output_of_prior_pics_flag
        w.u1(0); // long_term_reference_flag
      } else {
        w.copyBits(rbsp, h.pos.drpmStart, h.pos.drpmEnd);
      }
    } else if (patch.mmco !== undefined) {
      writeMmco(w, patch.mmco);
    } else {
      w.copyBits(rbsp, h.pos.drpmStart, h.pos.drpmEnd);
    }
  }
  w.copyBits(rbsp, h.pos.drpmEnd, h.pos.headerEnd);
  if (h.pps.entropyCodingMode) {
    while (!w.isByteAligned()) {
      w.u1(1);
    }
    w.bytes(rbsp.subarray((h.pos.headerEnd + 7) >> 3));
  } else {
    const stop = findRbspStopBit(rbsp);
    if (stop < h.pos.headerEnd) {
      throw new BitstreamError("slice without rbsp_stop_one_bit");
    }
    w.copyBits(rbsp, h.pos.headerEnd, stop);
    w.trailingBits();
  }
  return escapeRbsp(w.finish());
}

/** The slice header fields that identify which picture (frame or field) a slice belongs to. */
export interface H264PictureId {
  firstMb: number;
  frameNum: number;
  field: boolean;
  bottom: boolean;
  reference: boolean;
  /** Display order (POC) of a field, comparable only with its complementary field. */
  fieldPoc: number;
  /** `fieldPoc` counts modulo this value; 0 when it does not wrap. */
  fieldPocModulus: number;
  /** POC of a frame's bottom field minus that of its top field. */
  bottomPocOffset: number;
}

/**
 * Parse only the leading slice header fields (up to the picture order count).
 * Cheap enough to run on every slice of a stream.
 */
export function parseSlicePictureId(nal: Uint8Array, params: ParamLookup): H264PictureId | null {
  const nalType = nal[0] & 0x1f;
  if (nalType !== NAL_SLICE && nalType !== NAL_IDR) {
    return null;
  }
  try {
    const br = new BitReader(unescapeRbsp(nal.subarray(0, Math.min(nal.length, 48))), 8);
    const firstMb = br.ue();
    br.ue(); // slice_type
    const pps = params.pps(br.ue());
    const sps = pps ? params.sps(pps.spsId) : undefined;
    if (!sps) {
      return null;
    }
    if (sps.separateColourPlane) {
      br.u(2);
    }
    const frameNum = br.u(sps.log2MaxFrameNum);
    let field = false;
    let bottom = false;
    if (!sps.frameMbsOnly) {
      field = br.u1() === 1;
      if (field) {
        bottom = br.u1() === 1;
      }
    }
    if (nalType === NAL_IDR) {
      br.ue(); // idr_pic_id
    }
    const hasBottomDelta = pps?.bottomFieldPicOrderInFramePresent === true && !field;
    let fieldPoc = 0;
    let fieldPocModulus = 0;
    let bottomPocOffset = 0;
    if (sps.pocType === 0) {
      fieldPoc = br.u(sps.log2MaxPocLsb);
      fieldPocModulus = 1 << sps.log2MaxPocLsb;
      if (hasBottomDelta) {
        bottomPocOffset = br.se();
      }
    } else if (sps.pocType === 1) {
      const delta = sps.deltaPicOrderAlwaysZero ? 0 : br.se();
      fieldPoc = delta + (bottom ? sps.offsetForTopToBottomField : 0);
      bottomPocOffset = sps.offsetForTopToBottomField;
      if (hasBottomDelta && !sps.deltaPicOrderAlwaysZero) {
        bottomPocOffset += br.se();
      }
    }
    return {
      firstMb,
      frameNum,
      field,
      bottom,
      reference: ((nal[0] >> 5) & 3) !== 0,
      fieldPoc,
      fieldPocModulus,
      bottomPocOffset,
    };
  } catch {
    return null;
  }
}

/** Whether `second` is the complementary field of `first` (FFmpeg's pairing rules). */
export function isComplementaryField(first: H264PictureId, second: H264PictureId): boolean {
  return (
    first.field &&
    second.field &&
    first.bottom !== second.bottom &&
    first.frameNum === second.frameNum &&
    first.reference === second.reference
  );
}

/** Field order of a frame, or null when both of its fields have the same display time. */
export function frameFieldOrder(frame: H264PictureId): "tff" | "bff" | null {
  if (frame.bottomPocOffset === 0) {
    return null;
  }
  return frame.bottomPocOffset > 0 ? "tff" : "bff";
}

/** Field order of two complementary fields, given in decoding order (which decides when their POCs are equal). */
export function fieldPairOrder(first: H264PictureId, second: H264PictureId): "tff" | "bff" {
  let distance = second.fieldPoc - first.fieldPoc;
  const modulus = first.fieldPocModulus;
  if (modulus) {
    // Shortest way around the counter.
    distance = ((distance + modulus * 1.5) % modulus) - modulus / 2;
  }
  const earlier = distance < 0 ? second : first;
  return earlier.bottom ? "bff" : "tff";
}
