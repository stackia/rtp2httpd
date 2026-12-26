import { describe, expect, it } from "vitest";
import { parseInitSegment } from "./fmp4";

function box(type: string, ...parts: (number[] | Uint8Array)[]): Uint8Array {
  const body = parts.flatMap((part) => [...part]);
  const size = body.length + 8;
  return new Uint8Array([0, 0, size >> 8, size & 0xff, ...[...type].map((c) => c.charCodeAt(0)), ...body]);
}

/** Init segment with one video track whose sample entry has the given `fiel` payload. */
function videoInit(fiel?: number[]): Uint8Array {
  const sampleEntry = box("avc1", new Array(78).fill(0), fiel ? box("fiel", fiel) : []);
  const stsd = box("stsd", [0, 0, 0, 0, 0, 0, 0, 1], sampleEntry);
  return box("moov", box("trak", box("mdia", box("minf", box("stbl", stsd)))));
}

describe("fMP4 scan metadata", () => {
  it.each([
    [[1, 0], "progressive", undefined],
    [[2, 1], "interlaced", "tff"],
    [[2, 14], "interlaced", "tff"],
    [[2, 6], "interlaced", "bff"],
    [[2, 9], "interlaced", "bff"],
    [[2, 0], "interlaced", undefined],
    [undefined, undefined, undefined],
  ])("reads fiel %j as %s %s", (fiel, scanType, fieldOrder) => {
    const [track] = parseInitSegment(videoInit(fiel)).tracks;
    expect([track.scanType, track.fieldOrder]).toEqual([scanType, fieldOrder]);
  });
});
