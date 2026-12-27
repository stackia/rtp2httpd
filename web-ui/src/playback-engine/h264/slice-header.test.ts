import { describe, expect, it } from "vitest";
import { unescapeRbsp } from "./bitstream";
import { type H264Pps, type H264Sps, parsePps, parseSps } from "./params";
import {
  fieldPairOrder,
  frameFieldOrder,
  type H264PictureId,
  type H264SliceHeader,
  isComplementaryField,
  parseSliceHeader,
  parseSlicePictureId,
  rewriteSliceHeader,
} from "./slice-header";
import { buildPps, buildSlice, buildSps, fillerPayload, type SliceOptions } from "./test-helpers";

function setup(spsOptions = {}, ppsOptions = {}) {
  const spsNal = buildSps(spsOptions);
  const ppsNal = buildPps(ppsOptions);
  const sps = parseSps(spsNal.nal) as H264Sps;
  const pps = parsePps(ppsNal.nal) as H264Pps;
  const params = {
    sps: (id: number) => (id === sps.id ? sps : undefined),
    pps: (id: number) => (id === pps.id ? pps : undefined),
  };
  const slice = (o: Omit<SliceOptions, "sps" | "pps">) => buildSlice({ sps: spsNal.sps, pps: ppsNal.pps, ...o });
  return { sps, pps, params, slice };
}

/** Slice data bits after the header (CABAC: after alignment), for comparing rewrites. */
function sliceDataBits(nal: Uint8Array, h: H264SliceHeader): string {
  const rbsp = unescapeRbsp(nal);
  const start = h.pps.entropyCodingMode ? ((h.pos.headerEnd + 7) >> 3) * 8 : h.pos.headerEnd;
  let bits = "";
  for (let p = start; p < rbsp.length * 8; p++) {
    bits += (rbsp[p >> 3] >> (7 - (p & 7))) & 1;
  }
  return bits.replace(/0+$/, "");
}

describe("parameter sets", () => {
  it("parses the fields the guard depends on", () => {
    const { sps, pps } = setup({ log2MaxFrameNum: 6, log2MaxPocLsb: 8, maxNumRefFrames: 4 }, { l0: 2, l1: 3 });
    expect(sps).toMatchObject({
      log2MaxFrameNum: 6,
      pocType: 0,
      log2MaxPocLsb: 8,
      maxNumRefFrames: 4,
      frameMbsOnly: false,
    });
    expect(pps).toMatchObject({ entropyCodingMode: true, numRefIdxL0DefaultActive: 2, numRefIdxL1DefaultActive: 3 });
  });
});

describe("parseSliceHeader", () => {
  it("reads field, reference list and marking syntax", () => {
    const { params, slice } = setup();
    const nal = slice({
      sliceType: 0,
      frameNum: 103,
      field: "top",
      pocLsb: 416,
      override: [2],
      rplm0: [
        { idc: 0, value: 3 },
        { idc: 0, value: 0 },
      ],
      mmco: [
        { op: 1, diffMinus1: 8 },
        { op: 1, diffMinus1: 7 },
      ],
    });
    const h = parseSliceHeader(nal, params) as H264SliceHeader;
    expect(h).toMatchObject({
      nalType: 1,
      sliceType: 0,
      frameNum: 103,
      fieldPic: true,
      bottomField: false,
      pocLsb: 416,
      numRefIdxActive: [2, 0],
      adaptiveRefPicMarking: true,
    });
    expect(h.rplm[0]).toEqual([
      { idc: 0, value: 3 },
      { idc: 0, value: 0 },
    ]);
    expect(h.mmco).toEqual([
      { op: 1, diffMinus1: 8 },
      { op: 1, diffMinus1: 7 },
    ]);
  });

  it("skips prediction weight tables", () => {
    const { params, slice } = setup({}, { weightedPred: true, weightedBipredIdc: 1, l0: 2, l1: 2 });
    for (const sliceType of [0, 1]) {
      const h = parseSliceHeader(
        slice({ sliceType, frameNum: 5, pocLsb: 10, mmco: [{ op: 1, diffMinus1: 2 }] }),
        params,
      );
      expect(h?.mmco).toEqual([{ op: 1, diffMinus1: 2 }]);
    }
  });

  it("rejects slices whose parameter sets are unknown", () => {
    const { slice } = setup();
    expect(parseSliceHeader(slice({ sliceType: 2, frameNum: 1 }), { sps: () => undefined, pps: () => undefined })).toBe(
      null,
    );
  });

  it("identifies pictures and complementary fields cheaply", () => {
    const { params, slice } = setup();
    const id = (options: Omit<SliceOptions, "sps" | "pps">) =>
      parseSlicePictureId(slice(options), params) as H264PictureId;
    const top = id({ sliceType: 2, frameNum: 9, field: "top" });
    const bottom = id({ sliceType: 0, frameNum: 9, field: "bottom" });
    const nextTop = id({ sliceType: 0, frameNum: 10, field: "top" });
    const nonRefBottom = id({ sliceType: 1, frameNum: 9, field: "bottom", refIdc: 0 });
    expect(top).toMatchObject({ firstMb: 0, frameNum: 9, field: true, bottom: false, reference: true, intra: true });
    expect(bottom.intra).toBe(false);
    expect(nonRefBottom.intra).toBe(false);
    expect(id({ sliceType: 7, frameNum: 9 }).intra).toBe(true);
    expect(id({ sliceType: 9, frameNum: 9 }).intra).toBe(true);
    expect(isComplementaryField(top, bottom)).toBe(true);
    expect(isComplementaryField(top, nextTop)).toBe(false);
    expect(isComplementaryField(top, nonRefBottom)).toBe(false);
  });

  it("derives the order of a field pair from its picture order counts", () => {
    const pair = (pocType: number, first: "top" | "bottom", firstPoc: number, secondPoc: number) => {
      const { params, slice } = setup({ pocType });
      const id = (field: "top" | "bottom", pocLsb: number, idr: boolean) =>
        parseSlicePictureId(
          slice({ sliceType: 2, frameNum: 0, field, pocLsb, idr, idrPicId: 300 }),
          params,
        ) as H264PictureId;
      return fieldPairOrder(id(first, firstPoc, true), id(first === "top" ? "bottom" : "top", secondPoc, false));
    };
    expect(pair(0, "top", 0, 1)).toBe("tff");
    expect(pair(0, "bottom", 0, 1)).toBe("bff");
    // Decoded first but displayed second.
    expect(pair(0, "top", 1, 0)).toBe("bff");
    // The 9-bit counter wraps between the fields.
    expect(pair(0, "top", 511, 0)).toBe("tff");
    expect(pair(0, "bottom", 511, 0)).toBe("bff");
    // Without distinct counts, decoding order decides.
    expect(pair(2, "top", 0, 0)).toBe("tff");
    expect(pair(2, "bottom", 0, 0)).toBe("bff");
  });

  it("derives the field order of a frame from its bottom field offset", () => {
    const order = (deltaPocBottom: number, bottomFieldPicOrder = true) => {
      const { params, slice } = setup({}, { bottomFieldPicOrder });
      return frameFieldOrder(
        parseSlicePictureId(slice({ sliceType: 2, frameNum: 3, pocLsb: 6, deltaPocBottom }), params) as H264PictureId,
      );
    };
    expect(order(1)).toBe("tff");
    expect(order(-1)).toBe("bff");
    expect(order(0)).toBe(null);
    expect(order(0, false)).toBe(null);
  });

  it("applies the SPS bottom field offset of POC type 1", () => {
    const order = (options: { offsetTopToBottom: number; deltaPoc?: number; deltaPocBottom?: number }) => {
      const { offsetTopToBottom, ...delta } = options;
      const { params, slice } = setup({ pocType: 1, offsetTopToBottom }, { bottomFieldPicOrder: true });
      const id = (field?: "top" | "bottom") =>
        parseSlicePictureId(slice({ sliceType: 2, frameNum: 3, field, ...delta }), params) as H264PictureId;
      return [frameFieldOrder(id()), fieldPairOrder(id("top"), id("bottom"))];
    };
    expect(order({ offsetTopToBottom: 1 })).toEqual(["tff", "tff"]);
    expect(order({ offsetTopToBottom: -1, deltaPoc: 4 })).toEqual(["bff", "bff"]);
    expect(order({ offsetTopToBottom: 1, deltaPocBottom: -2 })).toEqual(["bff", "tff"]);
  });
});

describe("rewriteSliceHeader", () => {
  for (const cabac of [true, false]) {
    describe(cabac ? "CABAC" : "CAVLC", () => {
      it("returns the original NAL for an empty patch", () => {
        const { params, slice } = setup({}, { cabac });
        const nal = slice({ sliceType: 1, frameNum: 7, field: "bottom", pocLsb: 33, override: [2, 2] });
        const h = parseSliceHeader(nal, params) as H264SliceHeader;
        expect(rewriteSliceHeader(nal, h, {})).toBe(nal);
      });

      it("renumbers frame_num and pic_order_cnt_lsb without touching slice data", () => {
        const { params, slice } = setup({}, { cabac });
        for (let seed = 0; seed < 40; seed++) {
          const nal = slice({
            sliceType: seed % 3,
            frameNum: (seed * 37) % 512,
            field: seed % 2 ? "top" : undefined,
            pocLsb: (seed * 91) % 512,
            payload: fillerPayload(64, seed),
          });
          const h = parseSliceHeader(nal, params) as H264SliceHeader;
          const out = rewriteSliceHeader(nal, h, { frameNum: (seed * 5) % 512, pocLsb: (seed * 3) % 512 });
          const back = parseSliceHeader(out, params) as H264SliceHeader;
          expect(back.frameNum).toBe((seed * 5) % 512);
          expect(back.pocLsb).toBe((seed * 3) % 512);
          expect(back.sliceType).toBe(h.sliceType);
          expect(sliceDataBits(out, back)).toBe(sliceDataBits(nal, h));
        }
      });

      it("converts a non-IDR intra slice into an IDR slice", () => {
        const { params, slice } = setup({}, { cabac });
        const nal = slice({
          sliceType: 7,
          frameNum: 101,
          field: "top",
          pocLsb: 408,
          mmco: [
            { op: 1, diffMinus1: 8 },
            { op: 1, diffMinus1: 7 },
          ],
        });
        const h = parseSliceHeader(nal, params) as H264SliceHeader;
        const out = rewriteSliceHeader(nal, h, { toIdrPicId: 3, frameNum: 0, pocLsb: 0 });
        const back = parseSliceHeader(out, params) as H264SliceHeader;
        expect(back).toMatchObject({
          nalType: 5,
          nalRefIdc: h.nalRefIdc,
          sliceType: 2,
          frameNum: 0,
          fieldPic: true,
          bottomField: false,
          idrPicId: 3,
          pocLsb: 0,
          longTermReference: false,
          mmco: [],
        });
        expect(sliceDataBits(out, back)).toBe(sliceDataBits(nal, h));
      });

      it("rewrites reference list modifications and marking", () => {
        const { params, slice } = setup({}, { cabac });
        const nal = slice({
          sliceType: 1,
          frameNum: 50,
          pocLsb: 100,
          override: [2, 1],
          rplm0: [{ idc: 0, value: 3 }],
          rplm1: [{ idc: 1, value: 0 }],
          mmco: [{ op: 1, diffMinus1: 4 }],
        });
        const h = parseSliceHeader(nal, params) as H264SliceHeader;
        const out = rewriteSliceHeader(nal, h, {
          frameNum: 2,
          rplm: [[{ idc: 0, value: 1 }], null],
          mmco: null,
        });
        const back = parseSliceHeader(out, params) as H264SliceHeader;
        expect(back.frameNum).toBe(2);
        expect(back.rplm).toEqual([[{ idc: 0, value: 1 }], null]);
        expect(back.adaptiveRefPicMarking).toBe(false);
        expect(back.numRefIdxActive).toEqual([2, 1]);
        expect(sliceDataBits(out, back)).toBe(sliceDataBits(nal, h));

        const again = rewriteSliceHeader(out, back, { mmco: [{ op: 1, diffMinus1: 0 }, { op: 5 }] });
        expect(parseSliceHeader(again, params)?.mmco).toEqual([{ op: 1, diffMinus1: 0 }, { op: 5 }]);
      });
    });
  }
});
