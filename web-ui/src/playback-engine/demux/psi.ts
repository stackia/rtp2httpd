export enum StreamType {
  kMPEG1Audio = 0x03,
  kMPEG2Audio = 0x04,
  kPESPrivateData = 0x06,
  kADTSAAC = 0x0f,
  kLOASAAC = 0x11,
  kH264 = 0x1b,
  kH265 = 0x24,
  kAC3 = 0x81,
  kEAC3 = 0x87,
}

type VideoStreamKind = "h264" | "h265";
export type AudioStreamKind = "adts" | "loas" | "ac3" | "eac3" | "mpeg";

const VIDEO_KINDS: Partial<Record<StreamType, VideoStreamKind>> = {
  [StreamType.kH264]: "h264",
  [StreamType.kH265]: "h265",
};
const AUDIO_KINDS: Partial<Record<StreamType, AudioStreamKind>> = {
  [StreamType.kMPEG1Audio]: "mpeg",
  [StreamType.kMPEG2Audio]: "mpeg",
  [StreamType.kADTSAAC]: "adts",
  [StreamType.kLOASAAC]: "loas",
  [StreamType.kAC3]: "ac3",
  [StreamType.kEAC3]: "eac3",
};

/** A program map table, reduced to the first video and audio stream. */
export interface ProgramMap {
  pcrPid: number;
  video?: { pid: number; kind: VideoStreamKind };
  audio?: { pid: number; kind: AudioStreamKind };
}

/**
 * Detect AC-3 and E-AC-3 in a private stream by its descriptors, as used in DVB.
 * DVB leaves tags from 0x80 to private use, so the ATSC AC-3 descriptor (0x81) means nothing here.
 */
function privateAudioKind(descriptors: Uint8Array): AudioStreamKind | undefined {
  for (let offset = 0; offset + 2 <= descriptors.byteLength; ) {
    const tag = descriptors[offset];
    const end = offset + 2 + descriptors[offset + 1];
    if (tag === 0x05) {
      const registration = String.fromCharCode(...descriptors.subarray(offset + 2, end));
      if (registration === "AC-3") return "ac3";
      if (registration === "EC-3" || registration === "EAC3") return "eac3";
    } else if (tag === 0x6a) {
      return "ac3";
    } else if (tag === 0x7a) {
      return "eac3";
    }
    offset = end;
  }
  return undefined;
}

/** Add the streams of a PMT section to `map`. */
export function parseProgramMap(section: Uint8Array, map: ProgramMap): void {
  const sectionLength = ((section[1] & 0x0f) << 8) | section[2];
  map.pcrPid = ((section[8] & 0x1f) << 8) | section[9];
  const end = 3 + sectionLength - 4; // CRC
  for (let offset = 12 + (((section[10] & 0x0f) << 8) | section[11]); offset < end; ) {
    const streamType = section[offset] as StreamType;
    const pid = ((section[offset + 1] & 0x1f) << 8) | section[offset + 2];
    const next = offset + 5 + (((section[offset + 3] & 0x0f) << 8) | section[offset + 4]);

    const video = VIDEO_KINDS[streamType];
    const audio =
      streamType === StreamType.kPESPrivateData
        ? privateAudioKind(section.subarray(offset + 5, next))
        : AUDIO_KINDS[streamType];
    if (video) map.video ??= { pid, kind: video };
    if (audio) map.audio ??= { pid, kind: audio };
    offset = next;
  }
}

/** Find the first program of a PAT section. */
export function parseFirstProgram(section: Uint8Array): { program: number; pmtPid: number } | null {
  const sectionLength = ((section[1] & 0x0f) << 8) | section[2];
  const end = 3 + sectionLength - 4; // CRC
  for (let offset = 8; offset + 4 <= end; offset += 4) {
    const program = (section[offset] << 8) | section[offset + 1];
    if (program !== 0) {
      return { program, pmtPid: ((section[offset + 2] & 0x1f) << 8) | section[offset + 3] };
    }
  }
  return null;
}
