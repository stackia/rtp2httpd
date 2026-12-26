// MP4 boxes for ISO BMFF (ISO Base Media File Format, defined in ISO/IEC 14496-12)

interface TrackHeader {
  id: number;
  codec: string;
  /** Ticks per second. */
  timescale: number;
}

type InitSegmentMeta = TrackHeader &
  (
    | { type: "audio"; audioSampleRate: number; channelCount: number; config?: ArrayLike<number>; bitrate?: number }
    | {
        type: "video";
        codecWidth: number;
        codecHeight: number;
        presentWidth: number;
        presentHeight: number;
        avcc?: Uint8Array;
        hvcc?: Uint8Array;
      }
  );
type AudioMeta = Extract<InitSegmentMeta, { type: "audio" }>;
type VideoMeta = Extract<InitSegmentMeta, { type: "video" }>;

export interface MP4Sample {
  size: number;
  duration: number;
  /** Composition time offset. */
  cts: number;
  /** 1: depends on other samples, 2: does not (sample_depends_on). */
  dependsOn: 1 | 2;
  isDependedOn: 0 | 1;
  isNonSync: 0 | 1;
}

const BOX_HEADER_BYTES = 8;

function ascii(text: string): Uint8Array {
  return Uint8Array.from(text, (char) => char.charCodeAt(0));
}

/** Big-endian 32-bit words. */
function words(values: number[]): Uint8Array {
  const data = new Uint8Array(values.length * 4);
  const view = new DataView(data.buffer);
  values.forEach((value, i) => {
    view.setUint32(i * 4, value);
  });
  return data;
}

function box(type: string, ...contents: Uint8Array[]): Uint8Array<ArrayBuffer> {
  const size = contents.reduce((total, content) => total + content.byteLength, BOX_HEADER_BYTES);
  const result = new Uint8Array(size);
  result.set(words([size]), 0);
  result.set(ascii(type), 4);
  let offset = BOX_HEADER_BYTES;
  for (const content of contents) {
    result.set(content, offset);
    offset += content.byteLength;
  }
  return result;
}

const IDENTITY_MATRIX = [0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000];

/** Build ftyp and moov. */
export function generateInitSegment(meta: InitSegmentMeta): Uint8Array<ArrayBuffer> {
  const isDolby = meta.codec === "ac-3" || meta.codec === "ec-3";
  const brands = isDolby ? "iso5\0\0\x02\0iso5iso6dby1mp41" : "isom\0\0\0\x01isomavc1";
  const ftyp = box("ftyp", ascii(brands));
  const mvhd = box(
    "mvhd",
    // version and flags, creation and modification time, timescale, duration, rate 1.0, volume 1.0, reserved
    words([0, 0, 0, meta.timescale, 0, 0x00010000, 0x01000000, 0, 0, ...IDENTITY_MATRIX]),
    words([0, 0, 0, 0, 0, 0, 0xffffffff]), // pre_defined, next_track_ID
  );
  // default_sample_description_index, duration, size and flags
  const mvex = box("mvex", box("trex", words([0, meta.id, 1, 0, 0, 0x00010001])));
  const moov = box("moov", mvhd, box("trak", tkhd(meta), mdia(meta)), mvex);
  const result = new Uint8Array(ftyp.byteLength + moov.byteLength);
  result.set(ftyp, 0);
  result.set(moov, ftyp.byteLength);
  return result;
}

function tkhd(meta: InitSegmentMeta): Uint8Array {
  const [width, height] = meta.type === "video" ? [meta.presentWidth, meta.presentHeight] : [0, 0];
  return box(
    "tkhd",
    // version and flags, creation and modification time, track_ID, reserved, duration, reserved, layer, volume
    words([7, 0, 0, meta.id, 0, 0, 0, 0, 0, 0, ...IDENTITY_MATRIX, width << 16, height << 16]),
  );
}

function mdia(meta: InitSegmentMeta): Uint8Array {
  const isAudio = meta.type === "audio";
  // creation and modification time, timescale, duration, language: undetermined
  const mdhd = box("mdhd", words([0, 0, 0, meta.timescale, 0, 0x55c40000]));
  const handler = isAudio ? "sounSoundHandler" : "videVideoHandler";
  const hdlr = box("hdlr", words([0, 0]), ascii(handler.slice(0, 4)), words([0, 0, 0]), ascii(`${handler.slice(4)}\0`));
  const mediaHeader = isAudio ? box("smhd", words([0, 0])) : box("vmhd", words([1, 0, 0]));
  // A single data reference to this file
  const dinf = box("dinf", box("dref", words([0, 1]), box("url ", words([1]))));
  const stbl = box(
    "stbl",
    box("stsd", words([0, 1]), meta.type === "audio" ? audioSampleEntry(meta) : videoSampleEntry(meta)),
    // Samples are only described by fragments.
    box("stts", words([0, 0])),
    box("stsc", words([0, 0])),
    box("stsz", words([0, 0, 0])),
    box("stco", words([0, 0])),
  );
  return box("mdia", mdhd, hdlr, box("minf", mediaHeader, dinf, stbl));
}

function audioSampleEntry(meta: AudioMeta): Uint8Array {
  const config = Uint8Array.from(meta.config ?? []);
  // data_reference_index, channel count and sample size, sample rate
  const header = words([0, 1, 0, 0, (meta.channelCount << 16) | 16, 0, meta.audioSampleRate << 16]);
  switch (meta.codec) {
    case "mp3":
      return box(".mp3", header);
    case "ac-3":
      return box("ac-3", header, box("dac3", config), btrt(meta));
    case "ec-3":
      return box("ec-3", header, box("dec3", config), btrt(meta));
    case "flac":
      // https://github.com/xiph/flac/blob/master/doc/isoflac.txt
      // The only metadata block, of type STREAMINFO
      return box("fLaC", header, box("dfLa", words([0, 0x80000000 | config.byteLength]), config));
    default:
      return box("mp4a", header, esds(config));
  }
}

function btrt(meta: AudioMeta): Uint8Array {
  const bitrate = Math.round(meta.bitrate ?? 0);
  return box("btrt", words([0, bitrate, bitrate])); // buffer size, maximum and average bitrate
}

function esds(config: Uint8Array): Uint8Array {
  return box(
    "esds",
    words([0]),
    new Uint8Array([
      ...[0x03, 0x17 + config.byteLength, 0, 1, 0], // ES_Descriptor: length, ES_ID, priority
      ...[0x04, 0x0f + config.byteLength, 0x40, 0x15], // DecoderConfigDescriptor: length, MPEG-4 audio stream
      ...[0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0], // buffer size, maximum and average bitrate
      ...[0x05, config.byteLength, ...config], // DecoderSpecificInfo
      ...[0x06, 0x01, 0x02], // SLConfigDescriptor
    ]),
  );
}

function videoSampleEntry(meta: VideoMeta): Uint8Array {
  const [type, configType, config] = meta.codec.startsWith("hvc1")
    ? ["hvc1", "hvcC", meta.hvcc]
    : ["avc1", "avcC", meta.avcc];
  if (!config) {
    throw new Error(`MP4: ${configType} is required for ${type}`);
  }
  return box(
    type,
    // data_reference_index, size, resolution (72 dpi)
    words([0, 1, 0, 0, 0, 0, (meta.codecWidth << 16) | meta.codecHeight, 0x00480000, 0x00480000, 0]),
    // frame_count, compressorname (32 bytes), depth, pre_defined
    ascii(`${"\0\x01\x0axqq/flv.js".padEnd(34, "\0")}\0\x18\xff\xff`),
    box(configType, config),
  );
}

/** STREAMINFO for 16-bit audio in fixed-size blocks. Unknown fields of a live stream stay 0. */
export function flacStreamInfo(sampleRate: number, channelCount: number, blockSize: number): Uint8Array {
  const info = new Uint8Array(34);
  info[0] = info[2] = blockSize >>> 8; // minimum and maximum block size
  info[1] = info[3] = blockSize & 0xff;
  // sample rate (20 bits), channels - 1 (3 bits), bits per sample - 1 (5 bits)
  info[10] = sampleRate >>> 12;
  info[11] = (sampleRate >>> 4) & 0xff;
  info[12] = ((sampleRate & 0x0f) << 4) | ((channelCount - 1) << 1);
  info[13] = 15 << 4;
  return info;
}

function moof(trackId: number, sequenceNumber: number, baseMediaDecodeTime: number, samples: MP4Sample[]): Uint8Array {
  const mfhd = box("mfhd", words([0, sequenceNumber]));
  const tfhd = box("tfhd", words([0, trackId]));
  // The field is unsigned, but a source whose timestamps restart can lead to before the start.
  const decodeTime = Math.max(0, baseMediaDecodeTime);
  // Sample-rate timescales outgrow 32 bits after about a day.
  const decodeTimeHigh = Math.floor(decodeTime / 0x100000000);
  const tfdt = box(
    "tfdt",
    decodeTimeHigh > 0 ? words([0x01000000, decodeTimeHigh, decodeTime]) : words([0, decodeTime]),
  );
  const sdtp = box(
    "sdtp",
    words([0]),
    Uint8Array.from(samples, ({ dependsOn, isDependedOn }) => (dependsOn << 4) | (isDependedOn << 2)),
  );

  const trunSize = BOX_HEADER_BYTES + 12 + 16 * samples.length;
  const trafSize = BOX_HEADER_BYTES + tfhd.byteLength + tfdt.byteLength + trunSize + sdtp.byteLength;
  const dataOffset = BOX_HEADER_BYTES + mfhd.byteLength + trafSize + BOX_HEADER_BYTES;
  // version 1 (signed composition offsets); data offset, sample duration, size, flags and composition offset
  const fields = [0x01000f01, samples.length, dataOffset];
  for (const { duration, size, cts, dependsOn, isDependedOn, isNonSync } of samples) {
    fields.push(duration, size, (dependsOn << 24) | (isDependedOn << 22) | (isNonSync << 16), cts);
  }
  return box("moof", mfhd, box("traf", tfhd, tfdt, box("trun", words(fields)), sdtp));
}

/** Build moof and mdat for `samples`, whose data is given by `units` in the same order. */
export function generateMediaSegment(
  track: { id: number; sequenceNumber: number },
  baseMediaDecodeTime: number,
  samples: MP4Sample[],
  units: Uint8Array[],
  /** Write the length of each unit before it, as NAL units require. */
  lengthPrefixed = false,
): Uint8Array<ArrayBuffer> {
  const header = moof(track.id, track.sequenceNumber, baseMediaDecodeTime, samples);
  const mdatSize = samples.reduce((total, sample) => total + sample.size, BOX_HEADER_BYTES);
  const segment = new Uint8Array(header.byteLength + mdatSize);
  const view = new DataView(segment.buffer);
  segment.set(header, 0);
  let offset = header.byteLength;
  view.setUint32(offset, mdatSize);
  segment.set(ascii("mdat"), offset + 4);
  offset += BOX_HEADER_BYTES;
  for (const unit of units) {
    if (lengthPrefixed) {
      view.setUint32(offset, unit.byteLength);
      offset += 4;
    }
    segment.set(unit, offset);
    offset += unit.byteLength;
  }
  return segment;
}
