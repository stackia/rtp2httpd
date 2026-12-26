/**
 * Synthetic H.264 NAL unit builders for unit tests. Slice payloads are opaque
 * filler bytes: the code under test never decodes macroblocks.
 */
import { BitWriter, escapeRbsp } from "./bitstream";
import type { MmcoOp, RplmOp } from "./slice-header";

export interface SpsOptions {
  id?: number;
  log2MaxFrameNum?: number;
  pocType?: number;
  log2MaxPocLsb?: number;
  /** offset_for_top_to_bottom_field (POC type 1). */
  offsetTopToBottom?: number;
  maxNumRefFrames?: number;
  gapsAllowed?: boolean;
  frameMbsOnly?: boolean;
}

export interface PpsOptions {
  id?: number;
  spsId?: number;
  cabac?: boolean;
  bottomFieldPicOrder?: boolean;
  l0?: number;
  l1?: number;
  weightedPred?: boolean;
  weightedBipredIdc?: number;
  deblockingControl?: boolean;
  redundantPicCnt?: boolean;
}

export interface SliceOptions {
  sps: Required<SpsOptions>;
  pps: Required<PpsOptions>;
  idr?: boolean;
  refIdc?: number;
  firstMb?: number;
  /** 0 P, 1 B, 2 I (raw values 5..9 are also accepted). */
  sliceType: number;
  frameNum: number;
  field?: "top" | "bottom";
  idrPicId?: number;
  pocLsb?: number;
  /** delta_pic_order_cnt[0] (POC type 1). */
  deltaPoc?: number;
  deltaPocBottom?: number;
  redundantPicCnt?: number;
  override?: [number, number?];
  rplm0?: RplmOp[];
  rplm1?: RplmOp[];
  noOutputOfPriorPics?: boolean;
  longTermReference?: boolean;
  /** undefined: sliding window; array: adaptive marking. */
  mmco?: MmcoOp[];
  qpDelta?: number;
  disableDeblocking?: number;
  /** Opaque slice data (default: deterministic filler with emulation-prone zeros). */
  payload?: Uint8Array;
}

export const DEFAULT_SPS: Required<SpsOptions> = {
  id: 0,
  log2MaxFrameNum: 9,
  pocType: 0,
  log2MaxPocLsb: 9,
  offsetTopToBottom: 0,
  maxNumRefFrames: 3,
  gapsAllowed: false,
  frameMbsOnly: false,
};

export const DEFAULT_PPS: Required<PpsOptions> = {
  id: 0,
  spsId: 0,
  cabac: true,
  bottomFieldPicOrder: false,
  l0: 1,
  l1: 1,
  weightedPred: false,
  weightedBipredIdc: 0,
  deblockingControl: true,
  redundantPicCnt: false,
};

export function buildSps(options: SpsOptions = {}): { nal: Uint8Array; sps: Required<SpsOptions> } {
  const sps = { ...DEFAULT_SPS, ...options };
  const w = new BitWriter();
  w.u(8, 0x67);
  w.u(8, 100); // profile_idc: High
  w.u(8, 0);
  w.u(8, 41);
  w.ue(sps.id);
  w.ue(1); // chroma_format_idc
  w.ue(0); // bit_depth_luma_minus8
  w.ue(0); // bit_depth_chroma_minus8
  w.u1(0); // qpprime_y_zero_transform_bypass_flag
  w.u1(0); // seq_scaling_matrix_present_flag
  w.ue(sps.log2MaxFrameNum - 4);
  w.ue(sps.pocType);
  if (sps.pocType === 0) {
    w.ue(sps.log2MaxPocLsb - 4);
  } else if (sps.pocType === 1) {
    w.u1(0);
    w.se(0);
    w.se(sps.offsetTopToBottom);
    w.ue(1);
    w.se(2);
  }
  w.ue(sps.maxNumRefFrames);
  w.u1(sps.gapsAllowed ? 1 : 0);
  w.ue(119); // pic_width_in_mbs_minus1: 1920
  w.ue(sps.frameMbsOnly ? 67 : 33); // 1088 lines
  w.u1(sps.frameMbsOnly ? 1 : 0);
  if (!sps.frameMbsOnly) {
    w.u1(0); // mb_adaptive_frame_field_flag
  }
  w.u1(1); // direct_8x8_inference_flag
  w.u1(1); // frame_cropping_flag
  w.ue(0);
  w.ue(0);
  w.ue(0);
  w.ue(sps.frameMbsOnly ? 4 : 2);
  w.u1(0); // vui_parameters_present_flag
  w.trailingBits();
  return { nal: escapeRbsp(w.finish()), sps };
}

export function buildPps(options: PpsOptions = {}): { nal: Uint8Array; pps: Required<PpsOptions> } {
  const pps = { ...DEFAULT_PPS, ...options };
  const w = new BitWriter();
  w.u(8, 0x68);
  w.ue(pps.id);
  w.ue(pps.spsId);
  w.u1(pps.cabac ? 1 : 0);
  w.u1(pps.bottomFieldPicOrder ? 1 : 0);
  w.ue(0); // num_slice_groups_minus1
  w.ue(pps.l0 - 1);
  w.ue(pps.l1 - 1);
  w.u1(pps.weightedPred ? 1 : 0);
  w.u(2, pps.weightedBipredIdc);
  w.se(0); // pic_init_qp_minus26
  w.se(0); // pic_init_qs_minus26
  w.se(0); // chroma_qp_index_offset
  w.u1(pps.deblockingControl ? 1 : 0);
  w.u1(0); // constrained_intra_pred_flag
  w.u1(pps.redundantPicCnt ? 1 : 0);
  w.trailingBits();
  return { nal: escapeRbsp(w.finish()), pps };
}

export function fillerPayload(length: number, seed = 1): Uint8Array {
  const out = new Uint8Array(length);
  let x = seed * 2654435761;
  for (let i = 0; i < length; i++) {
    x = (x * 1103515245 + 12345) >>> 0;
    // Plenty of zero runs so emulation prevention is exercised.
    out[i] = x % 5 === 0 ? 0 : (x >>> 16) & 0xff;
  }
  out[length - 1] |= 1;
  return out;
}

function writeRplm(w: BitWriter, ops: RplmOp[] | undefined): void {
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

export function buildSlice(o: SliceOptions): Uint8Array {
  const { sps, pps } = o;
  const sliceType = o.sliceType % 5;
  const refIdc = o.refIdc ?? (o.idr ? 3 : 2);
  const w = new BitWriter();
  w.u(8, (refIdc << 5) | (o.idr ? 5 : 1));
  w.ue(o.firstMb ?? 0);
  w.ue(o.sliceType);
  w.ue(pps.id);
  w.u(sps.log2MaxFrameNum, o.frameNum);
  if (!sps.frameMbsOnly) {
    w.u1(o.field ? 1 : 0);
    if (o.field) {
      w.u1(o.field === "bottom" ? 1 : 0);
    }
  }
  if (o.idr) {
    w.ue(o.idrPicId ?? 0);
  }
  if (sps.pocType === 0) {
    w.u(sps.log2MaxPocLsb, o.pocLsb ?? 0);
    if (pps.bottomFieldPicOrder && !o.field) {
      w.se(o.deltaPocBottom ?? 0);
    }
  }
  if (sps.pocType === 1) {
    w.se(o.deltaPoc ?? 0);
    if (pps.bottomFieldPicOrder && !o.field) {
      w.se(o.deltaPocBottom ?? 0);
    }
  }
  if (pps.redundantPicCnt) {
    w.ue(o.redundantPicCnt ?? 0);
  }
  if (sliceType === 1) {
    w.u1(1); // direct_spatial_mv_pred_flag
  }
  if (sliceType === 0 || sliceType === 1) {
    w.u1(o.override ? 1 : 0);
    if (o.override) {
      w.ue(o.override[0] - 1);
      if (sliceType === 1) {
        w.ue((o.override[1] ?? 1) - 1);
      }
    }
    writeRplm(w, o.rplm0);
    if (sliceType === 1) {
      writeRplm(w, o.rplm1);
    }
  }
  if ((pps.weightedPred && sliceType === 0) || (pps.weightedBipredIdc === 1 && sliceType === 1)) {
    const l0 = o.override?.[0] ?? pps.l0;
    const l1 = o.override?.[1] ?? pps.l1;
    w.ue(5); // luma_log2_weight_denom
    w.ue(5); // chroma_log2_weight_denom
    for (const count of sliceType === 1 ? [l0, l1] : [l0]) {
      for (let i = 0; i < count; i++) {
        w.u1(1);
        w.se(-3);
        w.se(7);
        w.u1(0);
      }
    }
  }
  if (refIdc !== 0) {
    if (o.idr) {
      w.u1(o.noOutputOfPriorPics ? 1 : 0);
      w.u1(o.longTermReference ? 1 : 0);
    } else if (o.mmco) {
      w.u1(1);
      for (const op of o.mmco) {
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
    } else {
      w.u1(0);
    }
  }
  if (pps.cabac && sliceType !== 2) {
    w.ue(0); // cabac_init_idc
  }
  w.se(o.qpDelta ?? -2);
  if (pps.deblockingControl) {
    const idc = o.disableDeblocking ?? 0;
    w.ue(idc);
    if (idc !== 1) {
      w.se(1);
      w.se(-1);
    }
  }
  const payload = o.payload ?? fillerPayload(48, o.frameNum + 7 * (o.pocLsb ?? 0));
  if (pps.cabac) {
    while (!w.isByteAligned()) {
      w.u1(1);
    }
    w.bytes(payload);
  } else {
    // CAVLC slice data is not byte aligned: append payload bits then the stop bit.
    for (const byte of payload) {
      w.u(8, byte);
    }
    w.trailingBits();
  }
  return escapeRbsp(w.finish());
}
