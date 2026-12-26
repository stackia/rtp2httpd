/**
 * H.264 reference guard: keeps a remuxed H.264 elementary stream decodable by
 * strict decoders without re-encoding anything.
 *
 * Chromium decodes interlaced and other software-path H.264 with FFmpeg in
 * AV_EF_EXPLODE mode, where every tolerated stream inconsistency becomes a
 * fatal decode error. Joining an open-GOP stream (no IDR pictures, or a stream
 * whose head was cut anywhere but at an IDR) produces exactly those
 * inconsistencies: memory management operations on pictures the decoder never
 * saw, frame_num gaps, reference list entries without a picture and leading
 * pictures that predict from the missing previous GOP.
 *
 * The guard mirrors FFmpeg's reference picture marking and rewrites slice
 * headers so the decoder only ever sees a self-consistent stream:
 * - the first random access picture of every epoch (start, discontinuity,
 *   parameter set change) becomes an IDR picture, and the pictures that lead
 *   it in presentation order are dropped;
 * - frame_num and pic_order_cnt_lsb are renumbered from that IDR, closing
 *   frame_num gaps left by dropped pictures;
 * - memory management operations and reference list modifications are
 *   re-targeted to the renumbered pictures; operations on pictures that are
 *   not in the decoder's buffer are removed and buffer overflows are resolved
 *   the way the encoder would have resolved them;
 * - pictures that still could not be decoded (missing references) are dropped;
 * - SEI is reduced to recovery point messages, the only payload browsers use.
 */

import Log from "../utils/logger";
import { unescapeRbsp } from "./bitstream";
import { type H264Pps, type H264Sps, parsePps, parseSps } from "./params";
import { buildRecoveryPointSei, filterSei, findRecoveryPoint } from "./sei";
import {
  type H264SliceHeader,
  type MmcoOp,
  NAL_IDR,
  NAL_SLICE,
  parseSliceHeader,
  type RplmOp,
  rewriteSliceHeader,
  SLICE_I,
  SLICE_SI,
  type SliceHeaderPatch,
} from "./slice-header";

const TAG = "H264RefGuard";

const NAL_SEI = 6;
const NAL_SPS = 7;
const NAL_PPS = 8;

const PICT_TOP = 1;
const PICT_BOTTOM = 2;
const PICT_FRAME = 3;

/** Escaped bytes handed to the slice header parser; headers are far shorter. */
const HEADER_PARSE_PREFIX = 1024;
/** Give up on rewriting after this many unparseable samples without a successful entry. */
const MAX_PARSE_FAILURES = 200;

export interface GuardUnit {
  data: Uint8Array;
  lengthPrefixed?: boolean;
  type?: number;
}

export interface GuardSample {
  units: GuardUnit[];
  isKeyframe: boolean;
  /** Presentation time on any clock that is consistent within an epoch. */
  pts: number;
}

export interface GuardResult {
  units: GuardUnit[];
  /** Sample size in the output (4-byte length prefix per unit). */
  length: number;
  isKeyframe: boolean;
}

/** A decoded frame (or field pair) as tracked by FFmpeg's short/long reference lists. */
interface RefPic {
  /** frame_num in the incoming stream; MMCO/RPLM targets are resolved in this numbering. */
  srcFrameNum: number;
  /** frame_num the decoder sees. */
  frameNum: number;
  /** Fields currently marked "used for reference": 1 top, 2 bottom, 3 both. */
  reference: number;
  /** LongTermFrameIdx, or -1 for short-term pictures. */
  longTermFrameIdx: number;
}

interface Dpb {
  /** Short-term references, most recently inserted first (FFmpeg short_ref order). */
  short: RefPic[];
  /** Long-term references indexed by LongTermFrameIdx. */
  long: (RefPic | null)[];
}

type ResolvedOp =
  | { op: 1; pic: RefPic; parity: number }
  | { op: 2; longTermPicNum: number }
  | { op: 3; pic: RefPic; parity: number; longTermFrameIdx: number }
  | { op: 4; maxLongTermFrameIdxPlus1: number }
  | { op: 5 }
  | { op: 6; longTermFrameIdx: number };

type Marking = { kind: "idr"; longTerm: boolean } | { kind: "sliding" } | { kind: "adaptive"; ops: ResolvedOp[] };

interface PendingField {
  structure: number;
  srcFrameNum: number;
  isRef: boolean;
  pic: RefPic;
}

interface SliceEntry {
  unitIndex: number;
  header: H264SliceHeader;
}

/** Per-picture numbering context. */
interface PicContext {
  structure: number;
  field: boolean;
  maxPicNum: number;
  curPicNumSrc: number;
  curPicNumDec: number;
}

enum MarkingError {
  None = 0,
  MissingTarget = 1,
  Overflow = 2,
  Other = 4,
}

function mod(value: number, m: number): number {
  const r = value % m;
  return r < 0 ? r + m : r;
}

function popcount2(reference: number): number {
  return (reference & 1) + ((reference >> 1) & 1);
}

function longCount(dpb: Dpb): number {
  let n = 0;
  for (const pic of dpb.long) {
    if (pic) {
      n++;
    }
  }
  return n;
}

function emptyDpb(): Dpb {
  return { short: [], long: new Array<RefPic | null>(16).fill(null) };
}

function cloneDpb(dpb: Dpb, map: Map<RefPic, RefPic>): Dpb {
  const cloneOf = (pic: RefPic): RefPic => {
    let copy = map.get(pic);
    if (!copy) {
      copy = { ...pic };
      map.set(pic, copy);
    }
    return copy;
  };
  return {
    short: dpb.short.map(cloneOf),
    long: dpb.long.map((pic) => (pic ? cloneOf(pic) : null)),
  };
}

function mapOps(ops: ResolvedOp[], map: Map<RefPic, RefPic>): ResolvedOp[] {
  return ops.map((op) => {
    if (op.op === 1 || op.op === 3) {
      return { ...op, pic: map.get(op.pic) ?? op.pic };
    }
    return op;
  });
}

function sameDpb(a: Dpb, b: Dpb): boolean {
  if (a.short.length !== b.short.length) {
    return false;
  }
  for (let i = 0; i < a.short.length; i++) {
    const x = a.short[i];
    const y = b.short[i];
    if (x.frameNum !== y.frameNum || x.reference !== y.reference) {
      return false;
    }
  }
  for (let i = 0; i < 16; i++) {
    const x = a.long[i];
    const y = b.long[i];
    if (!x !== !y || (x && y && (x.frameNum !== y.frameNum || x.reference !== y.reference))) {
      return false;
    }
  }
  return true;
}

function removeLong(dpb: Dpb, idx: number, refMask: number): void {
  const pic = dpb.long[idx];
  if (!pic) {
    return;
  }
  pic.reference &= refMask;
  if (pic.reference === 0) {
    pic.longTermFrameIdx = -1;
    dpb.long[idx] = null;
  }
}

/**
 * Execute one memory management operation as FFmpeg does. Returns the error
 * FFmpeg would report and whether the current picture was assigned.
 */
function applyOp(dpb: Dpb, cur: RefPic, ctx: PicContext, op: ResolvedOp): { error: MarkingError; assigned: boolean } {
  switch (op.op) {
    case 1: {
      const idx = dpb.short.indexOf(op.pic);
      if (idx < 0) {
        return { error: MarkingError.MissingTarget, assigned: false };
      }
      op.pic.reference &= op.parity ^ PICT_FRAME;
      if (op.pic.reference === 0) {
        dpb.short.splice(idx, 1);
      }
      break;
    }
    case 2: {
      const idx = ctx.field ? op.longTermPicNum >> 1 : op.longTermPicNum;
      const parity = ctx.field ? (op.longTermPicNum & 1 ? ctx.structure : ctx.structure ^ PICT_FRAME) : PICT_FRAME;
      if (idx < 16) {
        removeLong(dpb, idx, parity ^ PICT_FRAME);
      }
      break;
    }
    case 3: {
      const idx = dpb.short.indexOf(op.pic);
      if (idx < 0) {
        return { error: MarkingError.MissingTarget, assigned: false };
      }
      if (dpb.long[op.longTermFrameIdx] !== op.pic) {
        removeLong(dpb, op.longTermFrameIdx, 0);
      }
      dpb.short.splice(idx, 1);
      dpb.long[op.longTermFrameIdx] = op.pic;
      op.pic.longTermFrameIdx = op.longTermFrameIdx;
      break;
    }
    case 4:
      for (let j = op.maxLongTermFrameIdxPlus1; j < 16; j++) {
        removeLong(dpb, j, 0);
      }
      break;
    case 5:
      for (const pic of dpb.short) {
        pic.reference = 0;
      }
      dpb.short.length = 0;
      for (let j = 0; j < 16; j++) {
        removeLong(dpb, j, 0);
      }
      cur.frameNum = 0;
      cur.srcFrameNum = 0;
      break;
    case 6: {
      if (dpb.short[0] === cur) {
        dpb.short.splice(0, 1);
      }
      if (cur.longTermFrameIdx >= 0) {
        for (let j = 0; j < 16; j++) {
          if (dpb.long[j] === cur) {
            removeLong(dpb, j, 0);
          }
        }
      }
      if (dpb.long[op.longTermFrameIdx] !== cur) {
        removeLong(dpb, op.longTermFrameIdx, 0);
        dpb.long[op.longTermFrameIdx] = cur;
        cur.longTermFrameIdx = op.longTermFrameIdx;
      }
      cur.reference |= ctx.structure;
      return { error: MarkingError.None, assigned: true };
    }
  }
  return { error: MarkingError.None, assigned: false };
}

/** Operations FFmpeg generates for a picture, given its marking mode. */
function markingOps(
  dpb: Dpb,
  cur: RefPic,
  ctx: PicContext,
  secondField: boolean,
  marking: Marking,
  maxRefFrames: number,
): ResolvedOp[] {
  if (marking.kind === "idr") {
    return marking.longTerm ? [{ op: 6, longTermFrameIdx: 0 }] : [];
  }
  if (marking.kind === "adaptive") {
    return marking.ops;
  }
  if (
    dpb.short.length > 0 &&
    dpb.short.length + longCount(dpb) >= maxRefFrames &&
    !(ctx.field && secondField && cur.reference !== 0)
  ) {
    const oldest = dpb.short[dpb.short.length - 1];
    return ctx.field
      ? [
          { op: 1, pic: oldest, parity: ctx.structure ^ PICT_FRAME },
          { op: 1, pic: oldest, parity: ctx.structure },
        ]
      : [{ op: 1, pic: oldest, parity: PICT_FRAME }];
  }
  return [];
}

/**
 * Apply reference picture marking for the current picture the way FFmpeg's
 * ff_h264_execute_ref_pic_marking() does, returning the errors FFmpeg would
 * report (each is fatal under AV_EF_EXPLODE). With `discard` false the
 * overflow is reported but the buffer is left over-full for inspection.
 */
function executeMarking(
  dpb: Dpb,
  cur: RefPic,
  ctx: PicContext,
  secondField: boolean,
  marking: Marking,
  maxRefFrames: number,
  discard = true,
): MarkingError {
  if (marking.kind === "idr" && !secondField) {
    dpb.short.length = 0;
    dpb.long.fill(null);
  }
  let errors = MarkingError.None;
  let currentAssigned = false;
  for (const op of markingOps(dpb, cur, ctx, secondField, marking, maxRefFrames)) {
    const result = applyOp(dpb, cur, ctx, op);
    errors |= result.error;
    currentAssigned ||= result.assigned;
  }

  if (!currentAssigned) {
    if (secondField && dpb.short.length > 0 && dpb.short[0] === cur) {
      cur.reference |= ctx.structure;
    } else if (cur.longTermFrameIdx >= 0) {
      errors |= MarkingError.Other;
    } else {
      const dup = dpb.short.findIndex((pic) => pic.frameNum === cur.frameNum);
      if (dup >= 0) {
        errors |= MarkingError.Other;
        dpb.short[dup].reference = 0;
        dpb.short.splice(dup, 1);
      }
      dpb.short.unshift(cur);
      cur.reference |= ctx.structure;
    }
  }

  if (dpb.short.length + longCount(dpb) > Math.max(maxRefFrames, 1)) {
    errors |= MarkingError.Overflow;
    if (!discard) {
      return errors;
    }
    if (dpb.short.length === 0) {
      removeLong(
        dpb,
        dpb.long.findIndex((pic) => pic !== null),
        0,
      );
    } else {
      const victim = dpb.short.pop() as RefPic;
      victim.reference = 0;
    }
  }
  return errors;
}

function isIntraPicture(slices: SliceEntry[]): boolean {
  return slices.every((s) => s.header.sliceType === SLICE_I || s.header.sliceType === SLICE_SI);
}

function startsNewPicture(prev: H264SliceHeader, h: H264SliceHeader): boolean {
  return (
    h.firstMb === 0 ||
    h.frameNum !== prev.frameNum ||
    h.ppsId !== prev.ppsId ||
    h.fieldPic !== prev.fieldPic ||
    h.bottomField !== prev.bottomField ||
    (h.nalRefIdc === 0) !== (prev.nalRefIdc === 0) ||
    h.pocLsb !== prev.pocLsb ||
    h.nalType !== prev.nalType ||
    (h.nalType === NAL_IDR && h.idrPicId !== prev.idrPicId)
  );
}

function sameRplm(a: RplmOp[] | null, b: RplmOp[] | null): boolean {
  if (!a || !b) {
    return a === b;
  }
  return a.length === b.length && a.every((op, i) => op.idc === b[i].idc && op.value === b[i].value);
}

function sameMmco(a: MmcoOp[], b: MmcoOp[]): boolean {
  return (
    a.length === b.length &&
    a.every(
      (op, i) =>
        op.op === b[i].op &&
        op.diffMinus1 === b[i].diffMinus1 &&
        op.longTermPicNum === b[i].longTermPicNum &&
        op.longTermFrameIdx === b[i].longTermFrameIdx &&
        op.maxLongTermFrameIdxPlus1 === b[i].maxLongTermFrameIdxPlus1,
    )
  );
}

function spsKey(sps: H264Sps): string {
  return [
    sps.log2MaxFrameNum,
    sps.pocType,
    sps.log2MaxPocLsb,
    sps.maxNumRefFrames,
    sps.frameMbsOnly ? 1 : 0,
    sps.separateColourPlane ? 1 : 0,
  ].join(",");
}

/** Bytes a unit occupies in the mdat: the remuxer prefixes units flagged lengthPrefixed === false. */
function unitSize(unit: GuardUnit): number {
  return unit.lengthPrefixed === false ? 4 + unit.data.byteLength : unit.data.byteLength;
}

export class H264ReferenceGuard {
  private readonly spsById = new Map<number, H264Sps>();
  private readonly ppsById = new Map<number, H264Pps>();
  private readonly spsBytes = new Map<number, Uint8Array>();
  private readonly params = {
    sps: (id: number) => this.spsById.get(id),
    pps: (id: number) => this.ppsById.get(id),
  };

  private disabled = false;
  private active = false;
  private epochSpsKey = "";
  private dpb: Dpb = emptyDpb();
  private pending: PendingField | null = null;
  /** Decoder-side PrevRefFrameNum. */
  private prevRefFrameNum = 0;
  /** pic_order_cnt_lsb subtracted from every picture of the epoch. */
  private pocOffset = 0;
  private idrPicId = 0;
  /** Presentation time of the epoch's entry picture; earlier pictures lead it and are dropped. */
  private leadingCutoffPts: number | undefined;
  private parseFailures = 0;
  private droppedPictures = 0;
  private rewrittenEntries = 0;

  constructor(avcc?: Uint8Array) {
    if (avcc) {
      this.setDecoderConfig(avcc);
    }
  }

  /** Register the parameter sets of an AVCDecoderConfigurationRecord. */
  setDecoderConfig(avcc: Uint8Array): void {
    if (avcc.length < 7) {
      return;
    }
    let offset = 5;
    const numSps = avcc[offset++] & 0x1f;
    for (let i = 0; i < numSps && offset + 2 <= avcc.length; i++) {
      const len = (avcc[offset] << 8) | avcc[offset + 1];
      offset += 2;
      this.onSps(avcc.subarray(offset, offset + len));
      offset += len;
    }
    if (offset >= avcc.length) {
      return;
    }
    const numPps = avcc[offset++];
    for (let i = 0; i < numPps && offset + 2 <= avcc.length; i++) {
      const len = (avcc[offset] << 8) | avcc[offset + 1];
      offset += 2;
      this.onPps(avcc.subarray(offset, offset + len));
      offset += len;
    }
  }

  /** True while nothing can be emitted until the next random access point. */
  get awaitingRandomAccess(): boolean {
    return !this.active && !this.disabled;
  }

  /**
   * Make the next output picture a random access point (converted to IDR when
   * needed). Call after real stream discontinuities: the decoder's references
   * no longer match the pictures that follow.
   */
  requireRandomAccess(): void {
    if (this.active) {
      Log.v(TAG, "Random access required; waiting for the next intra picture");
    }
    this.active = false;
    this.pending = null;
    this.leadingCutoffPts = undefined;
  }

  process(sample: GuardSample): GuardResult | null {
    const units: GuardUnit[] = [];
    const slices: SliceEntry[] = [];
    let hasRecoveryPoint = false;
    let parseFailed = false;

    for (const unit of sample.units) {
      const nal = unit.data;
      if (unit.lengthPrefixed !== false || nal.byteLength === 0) {
        units.push(unit);
        continue;
      }
      const type = nal[0] & 0x1f;
      if (type === NAL_SPS) {
        this.onSps(nal);
        units.push(unit);
      } else if (type === NAL_PPS) {
        this.onPps(nal);
        units.push(unit);
      } else if (type === NAL_SEI) {
        const filtered = filterSei(nal);
        if (filtered) {
          if (findRecoveryPoint(filtered) === 0) {
            hasRecoveryPoint = true;
          }
          units.push(filtered === nal ? unit : { ...unit, data: filtered });
        }
      } else if (type === NAL_SLICE || type === NAL_IDR) {
        if (this.disabled) {
          units.push(unit);
          continue;
        }
        const prefix = nal.byteLength > HEADER_PARSE_PREFIX ? nal.subarray(0, HEADER_PARSE_PREFIX) : nal;
        let header = parseSliceHeader(nal, this.params, unescapeRbsp(prefix));
        if (!header && prefix !== nal) {
          header = parseSliceHeader(nal, this.params);
        }
        if (!header) {
          parseFailed = true;
          units.push(unit);
          continue;
        }
        if (header.redundantPicCnt > 0) {
          // FFmpeg skips redundant slices; never let them shape our picture grouping.
          continue;
        }
        slices.push({ unitIndex: units.length, header });
        units.push(unit);
      } else {
        units.push(unit);
      }
    }

    if (this.disabled) {
      return this.finish(units, sample.isKeyframe);
    }
    if (parseFailed) {
      return this.onParseFailure();
    }

    const pictures: SliceEntry[][] = [];
    for (const slice of slices) {
      const current = pictures[pictures.length - 1];
      if (!current || startsNewPicture(current[0].header, slice.header)) {
        pictures.push([slice]);
      } else {
        current.push(slice);
      }
    }
    if (pictures.length === 0) {
      return this.active ? this.finish(units, false) : null;
    }

    const first = pictures[0];
    const firstHeader = first[0].header;
    const randomAccess = sample.isKeyframe && isIntraPicture(first) && firstHeader.nalRefIdc !== 0;

    const sps = firstHeader.sps;
    if (sps.separateColourPlane || (sps.pocType === 1 && firstHeader.nalType !== NAL_IDR && !this.active)) {
      // Picture grouping (colour planes) or POC derivation (type 1) cannot be
      // preserved by our rewrites; leave such streams untouched.
      this.disable(sps.separateColourPlane ? "separate colour planes" : "pic_order_cnt_type 1");
      return this.finish(units, sample.isKeyframe);
    }
    if (this.active && spsKey(sps) !== this.epochSpsKey) {
      Log.v(TAG, "Sequence parameters changed; restarting from the next random access point");
      this.requireRandomAccess();
    }

    let entry = false;
    if (!this.active) {
      if (!randomAccess) {
        return null;
      }
      entry = true;
    } else if (this.leadingCutoffPts !== undefined) {
      if (randomAccess) {
        this.leadingCutoffPts = undefined;
      } else if (sample.pts < this.leadingCutoffPts) {
        return null;
      }
    }

    // Transaction: a sample is emitted whole or not at all.
    const saved = this.saveState();
    if (entry) {
      this.beginEpoch(firstHeader, sample.pts);
    }

    let keyframe = false;
    for (let p = 0; p < pictures.length; p++) {
      const convert = entry && p === 0 && firstHeader.nalType !== NAL_IDR;
      const ok = this.processPicture(pictures[p], units, convert, randomAccess && p === 0 && !entry);
      if (!ok) {
        this.restoreState(saved);
        this.droppedPictures++;
        if (this.droppedPictures <= 5 || this.droppedPictures % 100 === 0) {
          Log.w(TAG, `Dropping undecodable picture (missing references); ${this.droppedPictures} dropped so far`);
        }
        return null;
      }
      if (p === 0) {
        keyframe = firstHeader.nalType === NAL_IDR || convert || randomAccess;
      }
    }

    if (keyframe && !entry && firstHeader.nalType !== NAL_IDR && !hasRecoveryPoint) {
      // Chromium only treats non-IDR pictures as keyframes with a recovery point SEI.
      units.splice(first[0].unitIndex, 0, { data: buildRecoveryPointSei(), lengthPrefixed: false, type: NAL_SEI });
    }
    return this.finish(units, keyframe);
  }

  private finish(units: GuardUnit[], isKeyframe: boolean): GuardResult {
    let length = 0;
    for (const unit of units) {
      length += unitSize(unit);
    }
    return { units, length, isKeyframe };
  }

  private disable(reason: string): void {
    if (!this.disabled) {
      Log.w(TAG, `Reference guard disabled: ${reason}`);
    }
    this.disabled = true;
  }

  private onParseFailure(): null {
    this.parseFailures++;
    if (this.parseFailures >= MAX_PARSE_FAILURES) {
      this.disable("slice headers cannot be parsed");
    } else if (this.active) {
      Log.w(TAG, "Unparseable slice header; restarting from the next random access point");
    }
    this.requireRandomAccess();
    return null;
  }

  private onSps(nal: Uint8Array): void {
    const sps = parseSps(nal);
    if (!sps) {
      return;
    }
    const previous = this.spsBytes.get(sps.id);
    if (previous && previous.length === nal.length && previous.every((b, i) => b === nal[i])) {
      return;
    }
    this.spsById.set(sps.id, sps);
    this.spsBytes.set(sps.id, nal.slice());
  }

  private onPps(nal: Uint8Array): void {
    const pps = parsePps(nal);
    if (pps) {
      this.ppsById.set(pps.id, pps);
    }
  }

  private saveState() {
    const map = new Map<RefPic, RefPic>();
    return {
      dpb: cloneDpb(this.dpb, map),
      pending: this.pending ? { ...this.pending, pic: map.get(this.pending.pic) ?? { ...this.pending.pic } } : null,
      prevRefFrameNum: this.prevRefFrameNum,
      pocOffset: this.pocOffset,
      idrPicId: this.idrPicId,
      active: this.active,
      epochSpsKey: this.epochSpsKey,
      leadingCutoffPts: this.leadingCutoffPts,
    };
  }

  private restoreState(state: ReturnType<H264ReferenceGuard["saveState"]>): void {
    this.dpb = state.dpb;
    this.pending = state.pending;
    this.prevRefFrameNum = state.prevRefFrameNum;
    this.pocOffset = state.pocOffset;
    this.idrPicId = state.idrPicId;
    this.active = state.active;
    this.epochSpsKey = state.epochSpsKey;
    this.leadingCutoffPts = state.leadingCutoffPts;
  }

  private beginEpoch(h: H264SliceHeader, pts: number): void {
    this.active = true;
    this.parseFailures = 0;
    this.epochSpsKey = spsKey(h.sps);
    this.dpb = emptyDpb();
    this.pending = null;
    this.prevRefFrameNum = 0;
    this.pocOffset = h.nalType === NAL_IDR ? 0 : (h.pocLsb ?? 0);
    this.leadingCutoffPts = pts;
    if (h.nalType !== NAL_IDR) {
      this.rewrittenEntries++;
      Log.v(
        TAG,
        `Entering stream at a non-IDR intra picture (frame_num ${h.frameNum}); rewriting it as IDR` +
          (this.rewrittenEntries > 1 ? ` (${this.rewrittenEntries} times)` : ""),
      );
    }
  }

  /**
   * Model one picture through the decoder and rewrite its slices in `units`.
   * Returns false when the picture cannot be decoded and must be dropped.
   */
  private processPicture(slices: SliceEntry[], units: GuardUnit[], convertToIdr: boolean, steadyRap: boolean): boolean {
    const h0 = slices[0].header;
    const sps = h0.sps;
    const maxFrameNum = 2 ** sps.log2MaxFrameNum;
    const structure = h0.fieldPic ? (h0.bottomField ? PICT_BOTTOM : PICT_TOP) : PICT_FRAME;
    const field = structure !== PICT_FRAME;
    const isRef = h0.nalRefIdc !== 0;
    const isIdr = h0.nalType === NAL_IDR || convertToIdr;

    // Field pairing as in FFmpeg's h264_field_start().
    let secondField = false;
    const pending = this.pending;
    if (pending && field && structure !== pending.structure && h0.frameNum === pending.srcFrameNum) {
      if (pending.isRef !== isRef) {
        return false; // "Found reference and non-reference fields in the same frame"
      }
      secondField = true;
    }

    if (isIdr && !secondField) {
      this.dpb = emptyDpb();
      this.prevRefFrameNum = 0;
      if (h0.nalType === NAL_IDR) {
        this.pocOffset = 0;
      }
    }

    let frameNum: number;
    if (secondField && pending) {
      frameNum = pending.pic.frameNum;
    } else if (isIdr) {
      frameNum = 0;
    } else {
      frameNum = (this.prevRefFrameNum + 1) % maxFrameNum;
    }
    const cur: RefPic =
      secondField && pending ? pending.pic : { srcFrameNum: h0.frameNum, frameNum, reference: 0, longTermFrameIdx: -1 };

    const ctx: PicContext = {
      structure,
      field,
      maxPicNum: field ? 2 * maxFrameNum : maxFrameNum,
      curPicNumSrc: field ? 2 * h0.frameNum + 1 : h0.frameNum,
      curPicNumDec: field ? 2 * frameNum + 1 : frameNum,
    };

    // Reference lists: every target must exist and lists must be fillable.
    const rplmPatches: ([RplmOp[] | null, RplmOp[] | null] | undefined)[] = [];
    for (const slice of slices) {
      const h = slice.header;
      if (isIdr && !isIntraPicture([slice])) {
        return false;
      }
      const available = this.countReferences(field);
      const l0 = this.remapRplm(h.rplm[0], h.numRefIdxActive[0], available, ctx);
      const l1 = this.remapRplm(h.rplm[1], h.numRefIdxActive[1], available, ctx);
      if (l0 === undefined || l1 === undefined) {
        return false;
      }
      rplmPatches.push(sameRplm(l0, h.rplm[0]) && sameRplm(l1, h.rplm[1]) ? undefined : [l0, l1]);
    }

    // Reference marking.
    let mmcoPatch: MmcoOp[] | null | undefined;
    let mmcoReset = false;
    if (isRef) {
      let marking: Marking;
      if (isIdr) {
        marking = { kind: "idr", longTerm: !convertToIdr && h0.longTermReference };
      } else if (h0.adaptiveRefPicMarking) {
        marking = { kind: "adaptive", ops: this.resolveMmco(h0.mmco, ctx) };
      } else {
        marking = { kind: "sliding" };
      }
      const chosen = this.chooseMarking(cur, ctx, secondField, marking, sps.maxNumRefFrames, steadyRap);
      if (!chosen) {
        return false;
      }
      if (chosen.kind === "sliding" && marking.kind === "adaptive") {
        mmcoPatch = null;
      } else if (chosen.kind === "adaptive") {
        const encoded = this.encodeMmco(chosen.ops, ctx);
        if (marking.kind === "sliding" || !sameMmco(encoded, h0.mmco)) {
          mmcoPatch = encoded;
        }
      }
      mmcoReset = chosen.kind === "adaptive" && chosen.ops.some((op) => op.op === 5);
      executeMarking(this.dpb, cur, ctx, secondField, chosen, sps.maxNumRefFrames);
    }

    // Rewrite slices.
    const pocLsb =
      h0.pocLsb === undefined ? undefined : convertToIdr ? 0 : mod(h0.pocLsb - this.pocOffset, 2 ** sps.log2MaxPocLsb);
    for (let i = 0; i < slices.length; i++) {
      const { header, unitIndex } = slices[i];
      const patch: SliceHeaderPatch = {};
      if (convertToIdr) {
        patch.toIdrPicId = this.idrPicId;
      }
      if (frameNum !== header.frameNum) {
        patch.frameNum = frameNum;
      }
      if (pocLsb !== undefined && pocLsb !== header.pocLsb) {
        patch.pocLsb = pocLsb;
      }
      if (rplmPatches[i]) {
        patch.rplm = rplmPatches[i];
      }
      if (mmcoPatch !== undefined && !convertToIdr) {
        patch.mmco = mmcoPatch;
      }
      if (
        patch.toIdrPicId !== undefined ||
        patch.frameNum !== undefined ||
        patch.pocLsb !== undefined ||
        patch.rplm !== undefined ||
        patch.mmco !== undefined
      ) {
        const unit = units[unitIndex];
        units[unitIndex] = { ...unit, data: rewriteSliceHeader(unit.data, header, patch) };
      }
    }
    if (convertToIdr) {
      this.idrPicId = (this.idrPicId + 1) & 0xff;
    }

    // Bookkeeping for the next picture.
    if (isRef) {
      this.prevRefFrameNum = mmcoReset ? 0 : frameNum;
    }
    if (mmcoReset) {
      // Both encoder and decoder restart frame_num and POC after MMCO 5.
      this.pocOffset = 0;
    }
    if (field && !secondField) {
      this.pending = { structure, srcFrameNum: cur.srcFrameNum, isRef, pic: cur };
    } else {
      this.pending = null;
    }
    return true;
  }

  /** Entries FFmpeg's default list initialisation can provide for the current picture. */
  private countReferences(field: boolean): number {
    let n = 0;
    const count = (pic: RefPic | null) => {
      if (pic) {
        n += field ? popcount2(pic.reference) : pic.reference === PICT_FRAME ? 1 : 0;
      }
    };
    for (const pic of this.dpb.short) {
      count(pic);
    }
    for (const pic of this.dpb.long) {
      count(pic);
    }
    return n;
  }

  private findShortBySrc(srcFrameNum: number): RefPic | undefined {
    return this.dpb.short.find((pic) => pic.srcFrameNum === srcFrameNum);
  }

  /** Resolve a short-term picture number (incoming numbering) to a buffered picture and parity. */
  private resolveShortPicNum(picNum: number, ctx: PicContext): { pic: RefPic; parity: number } | undefined {
    const srcFrameNum = ctx.field ? picNum >> 1 : picNum;
    const parity = ctx.field ? (picNum & 1 ? ctx.structure : ctx.structure ^ PICT_FRAME) : PICT_FRAME;
    const pic = this.findShortBySrc(srcFrameNum);
    return pic ? { pic, parity } : undefined;
  }

  private decoderPicNum(pic: RefPic, parity: number, ctx: PicContext): number {
    return ctx.field ? 2 * pic.frameNum + (parity === ctx.structure ? 1 : 0) : pic.frameNum;
  }

  /**
   * Re-target a ref_pic_list_modification to decoder numbering.
   * Returns undefined when FFmpeg would reject the list: a target is not
   * available, or some of the `active` entries are left without a picture.
   */
  private remapRplm(
    ops: RplmOp[] | null,
    active: number,
    available: number,
    ctx: PicContext,
  ): RplmOp[] | null | undefined {
    if (!ops) {
      return active <= available ? null : undefined;
    }
    if (ops.length > active) {
      return undefined; // "reference count overflow"
    }
    const targets = new Set<string>();
    let predSrc = ctx.curPicNumSrc;
    let predDec = ctx.curPicNumDec;
    const out: RplmOp[] = [];
    for (const op of ops) {
      if (op.idc === 2) {
        const idx = ctx.field ? op.value >> 1 : op.value;
        const parity = ctx.field ? (op.value & 1 ? ctx.structure : ctx.structure ^ PICT_FRAME) : PICT_FRAME;
        const pic = idx < 16 ? this.dpb.long[idx] : null;
        if (!pic || (ctx.field ? (pic.reference & parity) === 0 : pic.reference !== PICT_FRAME)) {
          return undefined;
        }
        targets.add(`long ${op.value}`);
        out.push(op);
        continue;
      }
      const abs = op.value + 1;
      if (abs > ctx.maxPicNum) {
        return undefined;
      }
      predSrc = mod(op.idc === 0 ? predSrc - abs : predSrc + abs, ctx.maxPicNum);
      const target = this.resolveShortPicNum(predSrc, ctx);
      if (!target) {
        return undefined;
      }
      const marked = ctx.field ? (target.pic.reference & target.parity) !== 0 : target.pic.reference === PICT_FRAME;
      if (!marked) {
        return undefined;
      }
      const targetDec = this.decoderPicNum(target.pic, target.parity, ctx);
      const diff = op.idc === 0 ? mod(predDec - targetDec, ctx.maxPicNum) : mod(targetDec - predDec, ctx.maxPicNum);
      targets.add(`short ${targetDec}`);
      // Repeating the previous target takes a full PicNum wrap: a difference of 0 has no code.
      out.push({ idc: op.idc, value: (diff || ctx.maxPicNum) - 1 });
      predDec = targetDec;
    }
    // The default list holds each reference once. A modification moves its
    // target forward, or adds an entry when the target was already moved.
    const repeats = ops.length - targets.size;
    return active <= available + repeats ? out : undefined; // "Missing reference picture"
  }

  /** Resolve MMCO operations against the buffer, dropping those whose short-term target is gone. */
  private resolveMmco(ops: MmcoOp[], ctx: PicContext): ResolvedOp[] {
    const out: ResolvedOp[] = [];
    for (const op of ops) {
      switch (op.op) {
        case 1:
        case 3: {
          const picNum = mod(ctx.curPicNumSrc - (op.diffMinus1 ?? 0) - 1, ctx.maxPicNum);
          const target = this.resolveShortPicNum(picNum, ctx);
          if (!target) {
            break; // FFmpeg: "mmco: unref short failure"
          }
          if (op.op === 1) {
            out.push({ op: 1, pic: target.pic, parity: target.parity });
          } else if ((op.longTermFrameIdx ?? 0) < 16) {
            out.push({ op: 3, pic: target.pic, parity: target.parity, longTermFrameIdx: op.longTermFrameIdx ?? 0 });
          }
          break;
        }
        case 2:
          out.push({ op: 2, longTermPicNum: op.longTermPicNum ?? 0 });
          break;
        case 4:
          out.push({ op: 4, maxLongTermFrameIdxPlus1: Math.min(16, op.maxLongTermFrameIdxPlus1 ?? 0) });
          break;
        case 5:
          out.push({ op: 5 });
          break;
        case 6:
          if ((op.longTermFrameIdx ?? 0) < 16) {
            out.push({ op: 6, longTermFrameIdx: op.longTermFrameIdx ?? 0 });
          }
          break;
      }
    }
    return this.sanitizeOps(out, ctx);
  }

  /**
   * Drop short-term operations whose target is gone by the time they run
   * (an earlier operation removed the frame), which FFmpeg reports as errors.
   */
  private sanitizeOps(ops: ResolvedOp[], ctx: PicContext): ResolvedOp[] {
    const map = new Map<RefPic, RefPic>();
    const dpb = cloneDpb(this.dpb, map);
    const scratchCur: RefPic = { srcFrameNum: -1, frameNum: -1, reference: 0, longTermFrameIdx: -1 };
    const kept: ResolvedOp[] = [];
    for (const op of ops) {
      if (op.op === 1 || op.op === 3) {
        const target = map.get(op.pic);
        if (!target || !dpb.short.includes(target)) {
          continue;
        }
        applyOp(dpb, scratchCur, ctx, { ...op, pic: target });
      } else if (op.op !== 6) {
        applyOp(dpb, scratchCur, ctx, op);
      }
      kept.push(op);
    }
    return kept;
  }

  private encodeMmco(ops: ResolvedOp[], ctx: PicContext): MmcoOp[] {
    const diffMinus1 = (pic: RefPic, parity: number) =>
      mod(ctx.curPicNumDec - this.decoderPicNum(pic, parity, ctx), ctx.maxPicNum) - 1;
    const out: MmcoOp[] = [];
    for (const op of ops) {
      if (op.op === 1) {
        out.push({ op: 1, diffMinus1: diffMinus1(op.pic, op.parity) });
      } else if (op.op === 3) {
        out.push({ op: 3, diffMinus1: diffMinus1(op.pic, op.parity), longTermFrameIdx: op.longTermFrameIdx });
      } else if (op.op === 2) {
        out.push({ op: 2, longTermPicNum: op.longTermPicNum });
      } else if (op.op === 4) {
        out.push({ op: 4, maxLongTermFrameIdxPlus1: op.maxLongTermFrameIdxPlus1 });
      } else if (op.op === 6) {
        out.push({ op: 6, longTermFrameIdx: op.longTermFrameIdx });
      } else {
        out.push({ op: 5 });
      }
    }
    return out;
  }

  private simulate(
    cur: RefPic,
    ctx: PicContext,
    secondField: boolean,
    marking: Marking,
    maxRef: number,
    discard = true,
  ) {
    const map = new Map<RefPic, RefPic>();
    const dpb = cloneDpb(this.dpb, map);
    let curCopy = map.get(cur);
    if (!curCopy) {
      curCopy = { ...cur };
      map.set(cur, curCopy);
    }
    const mapped: Marking = marking.kind === "adaptive" ? { kind: "adaptive", ops: mapOps(marking.ops, map) } : marking;
    const errors = executeMarking(dpb, curCopy, ctx, secondField, mapped, maxRef, discard);
    const reverse = new Map<RefPic, RefPic>();
    for (const [orig, copy] of map) {
      reverse.set(copy, orig);
    }
    return { dpb, errors, cur: curCopy, reverse };
  }

  /**
   * Pick a marking that FFmpeg executes without errors and that leaves the
   * buffer the encoder intended. Returns null when no such marking exists.
   */
  private chooseMarking(
    cur: RefPic,
    ctx: PicContext,
    secondField: boolean,
    marking: Marking,
    maxRef: number,
    steadyRap: boolean,
  ): Marking | null {
    const result = this.simulate(cur, ctx, secondField, marking, maxRef);
    if (result.errors === MarkingError.None) {
      if (steadyRap && marking.kind === "adaptive") {
        // Random access points are decoded from an empty buffer after a seek
        // or decoder flush; prefer sliding window when it is equivalent so the
        // picture does not reference pictures the decoder may not have.
        const sliding = this.simulate(cur, ctx, secondField, { kind: "sliding" }, maxRef);
        if (sliding.errors === MarkingError.None && sameDpb(sliding.dpb, result.dpb)) {
          return { kind: "sliding" };
        }
      }
      return marking;
    }
    if (marking.kind === "idr" || (result.errors & ~MarkingError.Overflow) !== 0) {
      return null;
    }

    // Too many references (the encoder's removals targeted pictures we never
    // had, or sliding window cannot cope): remove the oldest short-term
    // pictures explicitly, as sliding window would.
    const ops: ResolvedOp[] = marking.kind === "adaptive" ? [...marking.ops] : [];
    for (let attempt = 0; attempt < 32; attempt++) {
      const candidate: Marking = { kind: "adaptive", ops: [...ops] };
      const trial = this.simulate(cur, ctx, secondField, candidate, maxRef, false);
      if (trial.errors === MarkingError.None) {
        return candidate;
      }
      if ((trial.errors & ~MarkingError.Overflow) !== 0) {
        return null;
      }
      let victim: RefPic | undefined;
      for (let i = trial.dpb.short.length - 1; i >= 0; i--) {
        if (trial.dpb.short[i] !== trial.cur) {
          victim = trial.dpb.short[i];
          break;
        }
      }
      const original = victim && trial.reverse.get(victim);
      if (!victim || !original) {
        return null;
      }
      if (ctx.field) {
        for (const parity of [PICT_TOP, PICT_BOTTOM]) {
          if (victim.reference & parity) {
            ops.push({ op: 1, pic: original, parity });
          }
        }
      } else {
        ops.push({ op: 1, pic: original, parity: PICT_FRAME });
      }
    }
    return null;
  }
}
