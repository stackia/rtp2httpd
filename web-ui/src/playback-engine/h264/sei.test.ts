import { describe, expect, it } from "vitest";
import { escapeRbsp } from "./bitstream";
import { buildRecoveryPointSei, filterSei, findRecoveryPoint } from "./sei";

function sei(messages: { type: number; payload: number[]; declaredSize?: number }[], trailing = true): Uint8Array {
  const bytes = [0x06];
  for (const m of messages) {
    bytes.push(m.type, m.declaredSize ?? m.payload.length, ...m.payload);
  }
  if (trailing) {
    bytes.push(0x80);
  }
  return escapeRbsp(new Uint8Array(bytes));
}

// recovery_frame_cnt=0, exact_match=1, broken_link=0, changing_slice_group_idc=0 + alignment
const RECOVERY = [0b1100_0100];
const PIC_TIMING = [0x12, 0x34, 0x56];

describe("SEI filtering", () => {
  it("keeps a NAL that only carries recovery points", () => {
    const nal = sei([{ type: 6, payload: RECOVERY }]);
    expect(filterSei(nal)).toBe(nal);
    expect(findRecoveryPoint(nal)).toBe(0);
  });

  it("drops other payloads and truncated messages", () => {
    // Huawei-style: buffering period, pic timing, recovery point, then a
    // registered user data message whose declared size overruns the NAL.
    const nal = sei([
      { type: 0, payload: [0x80, 0x01] },
      { type: 1, payload: PIC_TIMING },
      { type: 6, payload: RECOVERY },
      { type: 4, payload: [0xb5, 0x00, 0x31], declaredSize: 14 },
    ]);
    const filtered = filterSei(nal) as Uint8Array;
    expect([...filtered]).toEqual([...sei([{ type: 6, payload: RECOVERY }])]);
    expect(findRecoveryPoint(filtered)).toBe(0);
  });

  it("removes SEI NAL units with nothing worth keeping", () => {
    expect(filterSei(sei([{ type: 5, payload: new Array(16).fill(0x11) }]))).toBe(null);
    expect(filterSei(sei([{ type: 1, payload: PIC_TIMING, declaredSize: 9 }]))).toBe(null);
  });

  it("reports gradual decoding refresh counts", () => {
    // recovery_frame_cnt = 3 -> ue(3) = 00100
    expect(findRecoveryPoint(sei([{ type: 6, payload: [0b0010_0100, 0b0100_0000] }]))).toBe(3);
    expect(findRecoveryPoint(sei([{ type: 1, payload: PIC_TIMING }]))).toBe(null);
  });

  it("builds a parseable recovery point SEI", () => {
    const nal = buildRecoveryPointSei();
    expect(findRecoveryPoint(nal)).toBe(0);
    expect(filterSei(nal)).toBe(nal);
  });
});
