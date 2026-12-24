import { beforeEach, describe, expect, it } from "vitest";
import {
  anchorPosition,
  chainEndDrift,
  lagShortfall,
  measureOutputLag,
  type OutputClock,
  OutputLagTracker,
  resetLastKnownLagForTesting,
} from "./output-lag";

const NOW = 60_000;

function clock(fields: Partial<OutputClock>, timestamp?: AudioTimestamp): OutputClock {
  return { currentTime: 10, ...fields, ...(timestamp && { getOutputTimestamp: () => timestamp }) };
}

describe("measureOutputLag", () => {
  it("uses a timestamp that describes the speaker position (Chromium)", () => {
    // 9.7 s was audible 20 ms ago, so 9.72 s is audible now.
    const ctx = clock({ outputLatency: 0.264 }, { contextTime: 9.7, performanceTime: NOW - 20 });
    expect(measureOutputLag(ctx, NOW)).toBeCloseTo(0.28);
  });

  it("ignores a timestamp whose fields are both shifted by the latency (Gecko)", () => {
    const ctx = clock({ outputLatency: 0.2 }, { contextTime: 9.8, performanceTime: NOW - 200 });
    expect(measureOutputLag(ctx, NOW)).toBe(0.2);
  });

  it("ignores a timestamp that describes the render position (WebKit)", () => {
    const ctx = clock({ outputLatency: 2 }, { contextTime: 9.995, performanceTime: NOW - 3 });
    expect(measureOutputLag(ctx, NOW)).toBe(2);
  });

  it.each([
    ["zero", { contextTime: 0, performanceTime: 0 }],
    ["stale", { contextTime: 4.8, performanceTime: NOW - 5000 }],
    ["in the future", { contextTime: 12, performanceTime: NOW + 2300 }],
    ["far from outputLatency", { contextTime: 7.5, performanceTime: NOW }],
  ])("falls back to outputLatency when the timestamp is %s", (_name, timestamp) => {
    expect(measureOutputLag(clock({ outputLatency: 0.05 }, timestamp), NOW)).toBe(0.05);
  });

  it("treats zero and out-of-range outputLatency as unknown", () => {
    const timestamp = { contextTime: 9.99, performanceTime: NOW };
    for (const outputLatency of [0, -1, 3.5, Number.NaN, Number.POSITIVE_INFINITY]) {
      expect(measureOutputLag(clock({ outputLatency }, timestamp), NOW)).toBeNull();
    }
  });

  it("works without outputLatency", () => {
    expect(measureOutputLag(clock({}, { contextTime: 9.8, performanceTime: NOW }), NOW)).toBeCloseTo(0.2);
    expect(measureOutputLag(clock({ baseLatency: 0.01 }, { contextTime: 0, performanceTime: 0 }), NOW)).toBe(0.01);
    expect(measureOutputLag(clock({ baseLatency: 0.01 }), NOW)).toBe(0.01);
    expect(measureOutputLag(clock({}), NOW)).toBeNull();
  });
});

describe("OutputLagTracker", () => {
  beforeEach(resetLastKnownLagForTesting);

  it("keeps the last value while unknown, including in a new instance", () => {
    expect(new OutputLagTracker().read(clock({ outputLatency: 0 }), NOW)).toBe(0);
    expect(new OutputLagTracker().read(clock({ outputLatency: 0.2 }), NOW)).toBe(0.2);
    expect(new OutputLagTracker().read(clock({ outputLatency: 0 }), NOW)).toBe(0.2);
  });

  it("rejects outliers and adopts a step once it persists", () => {
    const tracker = new OutputLagTracker();
    const read = (outputLatency: number, at: number) => tracker.read(clock({ outputLatency }), NOW + at);
    expect(read(0.03, 0)).toBe(0.03);
    expect(read(0.25, 250)).toBe(0.03);
    expect(read(0.03, 500)).toBe(0.03);
    expect(read(0.25, 750)).toBe(0.03);
    expect(read(0.25, 1000)).toBe(0.03);
    expect(read(0.25, 1250)).toBe(0.25);
  });
});

describe("anchor math", () => {
  it("anchors ahead by the start delay and lag at the playback rate", () => {
    expect(anchorPosition(100, 1, 0.04, 0.25)).toBeCloseTo(100.29);
    expect(anchorPosition(100, 1.2, 0.04, 0.25)).toBeCloseTo(100.348);
  });

  it("sees no drift right after anchoring, and the lag error after a route change", () => {
    const start = { streamTime: anchorPosition(100, 1.2, 0.04, 0.25), contextTime: 5.04 };
    expect(chainEndDrift(start, 5, 100, 1.2, 0.25)).toBeCloseTo(0);
    expect(chainEndDrift(start, 5, 100, 1.2, 0.75)).toBeCloseTo(-0.6);
  });

  it("limits compensation to buffered PCM", () => {
    expect(lagShortfall(0.25, 1.5, 1, 0.04, 0.1)).toBe(0);
    expect(lagShortfall(2, 1.5, 1, 0.04, 0.1)).toBeCloseTo(0.64);
    expect(lagShortfall(2, 0, 1, 0.04, 0.1)).toBe(2);
    expect(lagShortfall(2, -5, 1, 0.04, 0.1)).toBe(2);
  });
});
