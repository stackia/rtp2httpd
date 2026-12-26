import { describe, expect, it } from "vitest";
import { type H264Pps, type H264Sps, parsePps, parseSps } from "./params";
import { type GuardResult, type GuardUnit, H264ReferenceGuard } from "./ref-guard";
import { findRecoveryPoint } from "./sei";
import { type H264SliceHeader, parseSliceHeader, type RplmOp } from "./slice-header";
import { buildPps, buildSlice, buildSps, type SliceOptions } from "./test-helpers";

type SliceSpec = Omit<SliceOptions, "sps" | "pps">;

function stream(spsOptions = {}, ppsOptions = {}) {
  const sps = buildSps(spsOptions);
  const pps = buildPps(ppsOptions);
  const parsedSps = parseSps(sps.nal) as H264Sps;
  const parsedPps = parsePps(pps.nal) as H264Pps;
  const params = { sps: () => parsedSps, pps: () => parsedPps };
  const unit = (data: Uint8Array): GuardUnit => ({ data, lengthPrefixed: false });
  const aud = unit(new Uint8Array([0x09, 0xf0]));
  return {
    paramUnits: [unit(sps.nal), unit(pps.nal)],
    sample(slices: SliceSpec[], options: { pts: number; keyframe?: boolean; extra?: GuardUnit[] }) {
      return {
        units: [
          aud,
          ...(options.extra ?? []),
          ...slices.map((s) => unit(buildSlice({ sps: sps.sps, pps: pps.pps, ...s }))),
        ],
        isKeyframe: options.keyframe ?? false,
        pts: options.pts,
      };
    },
    headers(result: GuardResult | null): H264SliceHeader[] {
      expect(result).not.toBeNull();
      return (result as GuardResult).units
        .filter((u) => (u.data[0] & 0x1f) === 1 || (u.data[0] & 0x1f) === 5)
        .map((u) => parseSliceHeader(u.data, params) as H264SliceHeader);
    },
  };
}

/** A field pair; `poc` is the top field's pic_order_cnt_lsb. */
function pair(
  type: number,
  frameNum: number,
  poc: number,
  top: Partial<SliceSpec> = {},
  bottom: Partial<SliceSpec> = {},
) {
  return [
    { sliceType: type, frameNum, field: "top" as const, pocLsb: poc, ...top },
    { sliceType: type === 2 ? 0 : type, frameNum, field: "bottom" as const, pocLsb: poc + 1, ...bottom },
  ];
}

// Huawei PLTV-style 1080i: PAFF field pairs, M=4 B-pyramid, MMCO-managed references.
const anchorP = (fn: number, poc: number) =>
  pair(
    0,
    fn,
    poc,
    {
      override: [2],
      rplm0: [
        { idc: 0, value: 3 },
        { idc: 0, value: 0 },
      ],
      mmco: [
        { op: 1, diffMinus1: 8 },
        { op: 1, diffMinus1: 7 },
      ],
    },
    {
      override: [2],
      rplm0: [
        { idc: 0, value: 3 },
        { idc: 1, value: 2 },
      ],
    },
  );
const refB = (fn: number, poc: number) =>
  pair(
    1,
    fn,
    poc,
    {
      override: [2, 2],
      mmco: [
        { op: 1, diffMinus1: 4 },
        { op: 1, diffMinus1: 3 },
      ],
    },
    { override: [2, 2] },
  );
const nonRefB = (fn: number, poc: number) =>
  pair(1, fn, poc, { override: [2, 2], refIdc: 0 }, { override: [2, 2], refIdc: 0 });
const intraRap = (fn: number, poc: number) =>
  pair(
    2,
    fn,
    poc,
    {
      mmco: [
        { op: 1, diffMinus1: 8 },
        { op: 1, diffMinus1: 7 },
      ],
    },
    { rplm0: [{ idc: 0, value: 0 }] },
  );

describe("H264ReferenceGuard: open-GOP field stream", () => {
  const s = stream();
  const pts = (poc: number) => poc * 20;
  const guard = new H264ReferenceGuard();
  const results: (GuardResult | null)[] = [];
  const feed = (slices: SliceSpec[], poc: number, keyframe = false, extra: GuardUnit[] = []) => {
    const out = guard.process(s.sample(slices, { pts: pts(poc), keyframe, extra }));
    results.push(out);
    return out;
  };
  // Join at a non-IDR random access point (frame_num 101).
  feed(intraRap(101, 408), 408, true, s.paramUnits);
  feed(refB(102, 404), 404); // leading
  feed(nonRefB(103, 402), 402); // leading
  feed(nonRefB(103, 406), 406); // leading
  feed(anchorP(103, 416), 416);
  feed(refB(104, 412), 412);
  feed(nonRefB(105, 410), 410);
  feed(nonRefB(105, 414), 414);
  feed(anchorP(105, 424), 424);
  feed(refB(106, 420), 420);
  feed(nonRefB(107, 418), 418);
  feed(nonRefB(107, 422), 422);
  // Next GOP: a steady-state random access point.
  feed(intraRap(107, 432), 432, true);
  feed(refB(108, 428), 428);
  feed(nonRefB(109, 426), 426);

  it("rewrites the entry picture as an IDR frame", () => {
    const [top, bottom] = s.headers(results[0]);
    expect(results[0]?.isKeyframe).toBe(true);
    expect(top).toMatchObject({ nalType: 5, frameNum: 0, pocLsb: 0, idrPicId: 0, mmco: [] });
    expect(bottom).toMatchObject({ nalType: 1, frameNum: 0, pocLsb: 1, rplm: [[{ idc: 0, value: 0 }], null] });
  });

  it("drops the pictures that lead the entry picture", () => {
    expect(results.slice(1, 4)).toEqual([null, null, null]);
  });

  it("closes the frame_num gap and re-targets references", () => {
    const [top, bottom] = s.headers(results[4]);
    expect(top).toMatchObject({ frameNum: 1, pocLsb: 8, adaptiveRefPicMarking: true, mmco: [] });
    // frame 101 (now 0) is two picture numbers closer once frame 102 is gone.
    expect(top.rplm[0]).toEqual([
      { idc: 0, value: 1 },
      { idc: 0, value: 0 },
    ]);
    expect(bottom.rplm[0]).toEqual([
      { idc: 0, value: 1 },
      { idc: 1, value: 0 },
    ]);
    // Removal of frame 102 (dropped) is gone; the buffer still fits.
    expect(s.headers(results[5])[0]).toMatchObject({ frameNum: 2, pocLsb: 4, mmco: [] });
  });

  it("keeps the encoder's removals once they target decoded pictures", () => {
    const [top] = s.headers(results[8]);
    // Removes frame 101 (now 0): picture numbers 0 and 1 from CurrPicNum 7.
    expect(top).toMatchObject({ frameNum: 3, pocLsb: 16 });
    expect(top.mmco).toEqual([
      { op: 1, diffMinus1: 6 },
      { op: 1, diffMinus1: 5 },
    ]);
    expect(top.rplm[0]).toEqual([
      { idc: 0, value: 3 },
      { idc: 0, value: 0 },
    ]);
    expect(s.headers(results[9])[0].mmco).toEqual([
      { op: 1, diffMinus1: 4 },
      { op: 1, diffMinus1: 3 },
    ]);
  });

  it("emits trailing non-reference pictures with continuous numbering", () => {
    expect(s.headers(results[6]).map((h) => [h.frameNum, h.pocLsb])).toEqual([
      [3, 2],
      [3, 3],
    ]);
    expect(results.slice(4, 12).every((r) => r !== null && !r.isKeyframe)).toBe(true);
  });

  it("marks steady-state random access points as keyframes decodable after a flush", () => {
    const rap = results[12] as GuardResult;
    expect(rap.isKeyframe).toBe(true);
    const [top] = s.headers(rap);
    expect(top).toMatchObject({ nalType: 1, frameNum: 5, pocLsb: 24 });
    // MMCO removing the oldest frame equals sliding window, which survives a decoder flush.
    expect(top.adaptiveRefPicMarking).toBe(false);
    const sei = rap.units.find((u) => (u.data[0] & 0x1f) === 6);
    expect(sei && findRecoveryPoint(sei.data)).toBe(0);
    // Its leading pictures decode from the previous GOP and are kept.
    expect(s.headers(results[13])[0]).toMatchObject({ frameNum: 6, pocLsb: 20 });
    expect(results[14]).not.toBeNull();
  });

  it("reports output sizes with length prefixes", () => {
    for (const r of results) {
      if (r) {
        expect(r.length).toBe(r.units.reduce((n, u) => n + 4 + u.data.byteLength, 0));
      }
    }
  });
});

describe("H264ReferenceGuard: progressive streams", () => {
  const SPS = { frameMbsOnly: true, log2MaxFrameNum: 4, log2MaxPocLsb: 6, maxNumRefFrames: 2 };

  it("passes closed-GOP streams through unchanged apart from SEI", () => {
    const s = stream(SPS);
    const guard = new H264ReferenceGuard();
    const picTiming = { data: new Uint8Array([0x06, 0x01, 0x02, 0x12, 0x34, 0x80]), lengthPrefixed: false };
    const input = [
      s.sample([{ sliceType: 7, idr: true, frameNum: 0, pocLsb: 0 }], {
        pts: 0,
        keyframe: true,
        extra: [...s.paramUnits, picTiming],
      }),
      s.sample([{ sliceType: 5, frameNum: 1, pocLsb: 6 }], { pts: 120 }),
      s.sample([{ sliceType: 6, frameNum: 2, pocLsb: 2, refIdc: 0 }], { pts: 40 }),
      s.sample([{ sliceType: 6, frameNum: 2, pocLsb: 4, refIdc: 0 }], { pts: 80 }),
      s.sample([{ sliceType: 5, frameNum: 2, pocLsb: 12 }], { pts: 240 }),
    ];
    const outputs = input.map((sample) => guard.process(sample));
    outputs.forEach((out, i) => {
      const expected = input[i].units.filter((u) => u !== picTiming);
      expect(out?.units.map((u) => u.data)).toEqual(expected.map((u) => u.data));
    });
    expect(outputs.map((o) => o?.isKeyframe)).toEqual([true, false, false, false, false]);
  });

  it("restarts at the next intra picture after a discontinuity", () => {
    const s = stream(SPS);
    const guard = new H264ReferenceGuard();
    guard.process(
      s.sample([{ sliceType: 7, idr: true, frameNum: 0, pocLsb: 0 }], { pts: 0, keyframe: true, extra: s.paramUnits }),
    );
    guard.process(s.sample([{ sliceType: 5, frameNum: 1, pocLsb: 2 }], { pts: 40 }));
    guard.requireRandomAccess();
    expect(guard.process(s.sample([{ sliceType: 5, frameNum: 9, pocLsb: 20 }], { pts: 400 }))).toBeNull();
    const rap = guard.process(s.sample([{ sliceType: 7, frameNum: 10, pocLsb: 30 }], { pts: 600, keyframe: true }));
    expect(s.headers(rap)[0]).toMatchObject({ nalType: 5, frameNum: 0, pocLsb: 0, idrPicId: 0 });
    const after = guard.process(s.sample([{ sliceType: 5, frameNum: 11, pocLsb: 32 }], { pts: 640 }));
    expect(s.headers(after)[0]).toMatchObject({ frameNum: 1, pocLsb: 2 });
    guard.requireRandomAccess();
    const next = guard.process(s.sample([{ sliceType: 7, frameNum: 14, pocLsb: 40 }], { pts: 800, keyframe: true }));
    expect(s.headers(next)[0]).toMatchObject({ nalType: 5, idrPicId: 1 });
  });

  it("drops pictures whose references the decoder does not have", () => {
    const s = stream(SPS);
    const guard = new H264ReferenceGuard();
    guard.process(
      s.sample([{ sliceType: 7, frameNum: 3, pocLsb: 8 }], { pts: 0, keyframe: true, extra: s.paramUnits }),
    );
    // Two active references while only the entry picture is buffered.
    expect(guard.process(s.sample([{ sliceType: 5, frameNum: 4, pocLsb: 10, override: [2] }], { pts: 40 }))).toBeNull();
    // Explicit reference to frame 1, which was never decoded.
    expect(
      guard.process(s.sample([{ sliceType: 5, frameNum: 4, pocLsb: 10, rplm0: [{ idc: 0, value: 2 }] }], { pts: 40 })),
    ).toBeNull();
    // The next decodable picture takes over the dropped picture's frame_num.
    const ok = guard.process(s.sample([{ sliceType: 5, frameNum: 5, pocLsb: 12 }], { pts: 80 }));
    expect(s.headers(ok)[0]).toMatchObject({ frameNum: 1, pocLsb: 4 });
  });

  it("frees buffer space when the encoder's removals target missing pictures", () => {
    const s = stream(SPS);
    const guard = new H264ReferenceGuard();
    guard.process(
      s.sample([{ sliceType: 7, frameNum: 6, pocLsb: 0 }], { pts: 0, keyframe: true, extra: s.paramUnits }),
    );
    guard.process(s.sample([{ sliceType: 5, frameNum: 7, pocLsb: 2 }], { pts: 40 }));
    // Removes frame 5 (never decoded) instead of letting sliding window drop frame 6.
    const out = guard.process(
      s.sample([{ sliceType: 5, frameNum: 8, pocLsb: 4, mmco: [{ op: 1, diffMinus1: 2 }] }], { pts: 80 }),
    );
    const [h] = s.headers(out);
    expect(h.frameNum).toBe(2);
    // Explicitly removes the oldest picture (frame 6, now 0): CurrPicNum 2 - 0 - 1.
    expect(h.mmco).toEqual([{ op: 1, diffMinus1: 1 }]);
  });

  describe("reference lists with repeated entries", () => {
    /** Buffers frames 0 to 2, then returns the output for a P picture with frame_num 3. */
    const decode = (active: number, rplm0?: RplmOp[], longTermReference = false) => {
      const s = stream({ ...SPS, maxNumRefFrames: 4 });
      const guard = new H264ReferenceGuard();
      guard.process(
        s.sample([{ sliceType: 7, idr: true, frameNum: 0, pocLsb: 0, longTermReference }], {
          pts: 0,
          keyframe: true,
          extra: s.paramUnits,
        }),
      );
      guard.process(s.sample([{ sliceType: 5, frameNum: 1, pocLsb: 2 }], { pts: 40 }));
      guard.process(s.sample([{ sliceType: 5, frameNum: 2, pocLsb: 4 }], { pts: 80 }));
      const input = s.sample([{ sliceType: 5, frameNum: 3, pocLsb: 6, override: [active], rplm0 }], { pts: 120 });
      return { input, output: guard.process(input) };
    };
    // Each modification is relative to the previous target, starting at frame 3.
    const frame1 = { idc: 0, value: 1 };
    const sameAgain = { idc: 0, value: 15 };
    const next = { idc: 1, value: 0 };
    const previous = { idc: 0, value: 0 };
    const long0 = { idc: 2, value: 0 };

    it.each([
      ["modifications cover every entry", 4, [frame1, sameAgain, next, frame1]],
      ["default entries follow the modifications", 4, [frame1, sameAgain]],
      ["the repeat is not consecutive", 4, [frame1, next, previous]],
      ["one picture is repeated several times", 5, [frame1, sameAgain, sameAgain]],
    ])("passes the picture through when %s", (_, active, rplm0) => {
      const { input, output } = decode(active, rplm0);
      expect(output?.units).toEqual(input.units);
    });

    it("counts repeated long-term references", () => {
      const { input, output } = decode(4, [long0, long0], true);
      expect(output?.units).toEqual(input.units);
      expect(decode(4, [long0], true).output).toBeNull();
    });

    it.each([
      ["the list is not modified", 4, undefined],
      ["modifications only reorder", 4, [frame1, next]],
      ["repeats leave an entry empty", 5, [frame1, sameAgain]],
      ["there are more modifications than entries", 1, [frame1, sameAgain]],
    ])("drops the picture when %s", (_, active, rplm0) => {
      expect(decode(active, rplm0).output).toBeNull();
    });

    it("re-targets repeats to renumbered pictures", () => {
      const s = stream({ ...SPS, maxNumRefFrames: 4 });
      const guard = new H264ReferenceGuard();
      guard.process(
        s.sample([{ sliceType: 7, frameNum: 3, pocLsb: 8 }], { pts: 0, keyframe: true, extra: s.paramUnits }),
      );
      // Frame 4 is dropped, so frames 3, 5 and 6 become 0, 1 and 2.
      expect(
        guard.process(s.sample([{ sliceType: 5, frameNum: 4, pocLsb: 10, override: [2] }], { pts: 40 })),
      ).toBeNull();
      guard.process(s.sample([{ sliceType: 5, frameNum: 5, pocLsb: 12 }], { pts: 80 }));
      guard.process(s.sample([{ sliceType: 5, frameNum: 6, pocLsb: 14 }], { pts: 120 }));
      // Frames 5, 3, 3 and 6.
      const rplm0 = [
        { idc: 0, value: 1 },
        { idc: 0, value: 1 },
        { idc: 0, value: 15 },
        { idc: 1, value: 2 },
      ];
      const out = guard.process(
        s.sample([{ sliceType: 5, frameNum: 7, pocLsb: 16, override: [4], rplm0 }], { pts: 160 }),
      );
      expect(s.headers(out)[0]).toMatchObject({ frameNum: 3, numRefIdxActive: [4, 0] });
      expect(s.headers(out)[0].rplm[0]).toEqual([
        { idc: 0, value: 1 },
        { idc: 0, value: 0 },
        { idc: 0, value: 15 },
        { idc: 1, value: 1 },
      ]);
    });
  });

  it("rejects field pairs that mix reference and non-reference fields", () => {
    const s = stream();
    const guard = new H264ReferenceGuard();
    guard.process(s.sample(pair(2, 1, 0), { pts: 0, keyframe: true, extra: s.paramUnits }));
    const mixed = s.sample(pair(0, 2, 4, {}, { refIdc: 0 }), { pts: 40 });
    expect(guard.process(mixed)).toBeNull();
  });
});
