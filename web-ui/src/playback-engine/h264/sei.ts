import { BitReader, escapeRbsp, findRbspStopBit, unescapeRbsp } from "./bitstream";

export const SEI_RECOVERY_POINT = 6;

interface SeiMessage {
  type: number;
  /** Payload bytes in RBSP form. */
  payload: Uint8Array;
}

/**
 * Split an SEI RBSP into messages. Parsing stops at the trailing bits or at the
 * first message whose declared size overruns the NAL (such messages are dropped).
 */
function parseSeiMessages(rbsp: Uint8Array): { messages: SeiMessage[]; truncated: boolean } {
  const messages: SeiMessage[] = [];
  const stopBit = findRbspStopBit(rbsp);
  // Payload bytes must end before the byte holding rbsp_stop_one_bit, matching
  // the bit budget FFmpeg checks each message against.
  const limit = stopBit < 8 ? 1 : stopBit >> 3;
  let i = 1;
  while (stopBit - i * 8 > 16 && (rbsp[i] !== 0 || rbsp[i + 1] !== 0)) {
    let type = 0;
    while (i < limit && rbsp[i] === 0xff) {
      type += 255;
      i++;
    }
    if (i >= limit) {
      return { messages, truncated: true };
    }
    type += rbsp[i++];
    let size = 0;
    while (i < limit && rbsp[i] === 0xff) {
      size += 255;
      i++;
    }
    if (i >= limit) {
      return { messages, truncated: true };
    }
    size += rbsp[i++];
    if (i + size > limit) {
      return { messages, truncated: true };
    }
    messages.push({ type, payload: rbsp.subarray(i, i + size) });
    i += size;
  }
  return { messages, truncated: false };
}

function recoveryFrameCnt(payload: Uint8Array): number | null {
  try {
    const br = new BitReader(payload);
    const cnt = br.ue();
    br.u(4); // exact_match_flag, broken_link_flag, changing_slice_group_idc
    return cnt;
  } catch {
    return null;
  }
}

/** recovery_frame_cnt of the first well-formed recovery point message, or null. */
export function findRecoveryPoint(nal: Uint8Array): number | null {
  const { messages } = parseSeiMessages(unescapeRbsp(nal));
  for (const m of messages) {
    if (m.type === SEI_RECOVERY_POINT) {
      const cnt = recoveryFrameCnt(m.payload);
      if (cnt !== null) {
        return cnt;
      }
    }
  }
  return null;
}

/**
 * Keep only well-formed recovery point messages.
 *
 * Browser decoders ignore the other payloads, while strict ones (Chromium's
 * FFmpeg path runs with AV_EF_EXPLODE) abort on any SEI they fail to parse.
 * Returns the original array when nothing changes and null when nothing is kept.
 */
export function filterSei(nal: Uint8Array): Uint8Array | null {
  const rbsp = unescapeRbsp(nal);
  const { messages, truncated } = parseSeiMessages(rbsp);
  const kept = messages.filter((m) => m.type === SEI_RECOVERY_POINT && recoveryFrameCnt(m.payload) !== null);
  if (!truncated && kept.length === messages.length) {
    return nal;
  }
  if (kept.length === 0) {
    return null;
  }
  let size = 2;
  for (const m of kept) {
    size += 2 + m.payload.length;
  }
  const out = new Uint8Array(size + 8);
  let o = 0;
  out[o++] = nal[0];
  for (const m of kept) {
    // Recovery point payloads are a handful of bytes; single-byte type/size suffice.
    out[o++] = m.type;
    out[o++] = m.payload.length;
    out.set(m.payload, o);
    o += m.payload.length;
  }
  out[o++] = 0x80;
  return escapeRbsp(out.subarray(0, o));
}

/** SEI NAL unit carrying recovery_frame_cnt = 0 (exact_match 0, broken_link 0). */
export function buildRecoveryPointSei(): Uint8Array {
  // payload bits: ue(0)=1, exact_match=0, broken_link=0, changing_slice_group_idc=00,
  // then bit_equal_to_one + alignment zeros -> 1000 0100.
  return new Uint8Array([0x06, SEI_RECOVERY_POINT, 0x01, 0x84, 0x80]);
}
