import Log from "../utils/logger";

/**
 * Find the next Annex-B start code at or after `startOffset`.
 *
 * A three-byte start code must have a following NAL header byte, while a
 * four-byte start code may end the buffer.
 */
function findAnnexBStartCodeOffset(data: Uint8Array, startOffset: number): number {
  const length = data.byteLength;
  let oneOffset = Math.max(2, startOffset + 2);

  while (oneOffset < length) {
    oneOffset = data.indexOf(1, oneOffset);
    if (oneOffset === -1) {
      break;
    }

    if (data[oneOffset - 1] !== 0 || data[oneOffset - 2] !== 0) {
      oneOffset++;
      continue;
    }

    const fourByteOffset = oneOffset - 3;
    const startCodeOffset =
      fourByteOffset >= startOffset && data[fourByteOffset] === 0 ? fourByteOffset : oneOffset - 2;

    if (startCodeOffset >= startOffset && startCodeOffset + 3 < length) {
      return startCodeOffset;
    }

    oneOffset++;
  }

  return length;
}

/** Iterate over the valid NAL units of an Annex-B byte stream, without their start codes. */
export function* annexBNalUnits(data: Uint8Array): Generator<Uint8Array> {
  let startCode = findAnnexBStartCodeOffset(data, 0);
  if (startCode === data.byteLength) {
    Log.e("AnnexB", "No start code in payload");
  }
  while (startCode < data.byteLength) {
    const start = startCode + (data[startCode + 2] === 1 ? 3 : 4);
    startCode = findAnnexBStartCodeOffset(data, start);
    const forbiddenBit = data[start] & 0x80;
    if (startCode > start && !forbiddenBit) {
      yield data.subarray(start, startCode);
    }
  }
}
