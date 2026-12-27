import { describe, expect, it, vi } from "vitest";
import { BitReader, BitWriter, escapeRbsp } from "../h264/bitstream";
import { parseSps } from "../h264/params";
import { buildPps, buildSps } from "../h264/test-helpers";
import { type ProgramMap, parseProgramMap } from "./psi";
import type { AudioTrackMetadata, TrackMetadata, VideoTrackMetadata } from "./types";

// Browser detection reads the worker global scope at import time.
vi.hoisted(() => vi.stubGlobal("self", globalThis));

const { ADTS_AAC } = await import("./aac");
const { splitAudioFrames } = await import("./audio-frame");
const { createAvcConfig } = await import("./h264");
const { parseH265Sps } = await import("./h265");
const { default: TSDemuxer } = await import("./ts-demuxer");
const { parseVuiPrefix } = await import("./video-info");

const MEDIA_PID = 257;
const PROBE = { match: true, ts_packet_size: 188, sync_offset: 0 };
const StreamType = { aac: 0x0f, h265: 0x24, ac3: 0x81 };

function section(pid: number, bytes: number[]): Uint8Array {
  const packet = new Uint8Array(188).fill(0xff);
  packet.set([0x47, 0x40 | (pid >> 8), pid & 255, 0x10, 0, ...bytes]);
  return packet;
}

let continuityCounter = 0;

function pesPackets(streamId: number, payload: Uint8Array, pts: number): Uint8Array[] {
  const timestamp = [
    0x21 | ((Math.floor(pts / 2 ** 30) & 7) << 1),
    Math.floor(pts / 2 ** 22) & 0xff,
    ((Math.floor(pts / 2 ** 15) & 0x7f) << 1) | 1,
    Math.floor(pts / 2 ** 7) & 0xff,
    ((pts & 0x7f) << 1) | 1,
  ];
  const length = payload.length + 8;
  const pes = new Uint8Array([0, 0, 1, streamId, length >> 8, length & 255, 0x80, 0x80, 5, ...timestamp, ...payload]);
  const packets: Uint8Array[] = [];
  for (let offset = 0; offset < pes.length; offset += 184) {
    const body = pes.subarray(offset, offset + 184);
    const packet = new Uint8Array(188).fill(0xff);
    const stuffing = 184 - body.length;
    packet.set([
      0x47,
      (offset ? 0 : 0x40) | (MEDIA_PID >> 8),
      MEDIA_PID & 255,
      (stuffing ? 0x30 : 0x10) | (continuityCounter++ & 15),
    ]);
    if (stuffing) packet[4] = stuffing - 1;
    if (stuffing > 1) packet[5] = 0;
    packet.set(body, 4 + stuffing);
    packets.push(packet);
  }
  return packets;
}

/** Demux inputs one after another, each with a single stream, and return the announced metadata. */
function announcedConfigs(inputs: { streamType: number; payloads: Uint8Array[] }[]): TrackMetadata[] {
  const metadata: TrackMetadata[] = [];
  const demux = new TSDemuxer(PROBE);
  demux.onTrackMetadata = (_type, meta) => metadata.push(meta);
  demux.onDataAvailable = (audio, video) => {
    for (const track of [audio, video]) if (track) Object.assign(track, { samples: [], length: 0 });
  };
  inputs.forEach(({ streamType, payloads }, i) => {
    if (i > 0) demux.resetSegmentBoundary(PROBE, { resetAudioParserState: true });
    const pmt = [2, 0xb0, 18, 0, 1, 0xc1, 0, 0, 0xe1, 1, 0xf0, 0, streamType, 0xe1, 1, 0xf0, 0, 0, 0, 0, 0];
    const packets = [
      section(0, [0, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe1, 0, 0, 0, 0, 0]),
      section(256, pmt),
      ...payloads.flatMap((payload, n) =>
        pesPackets(streamType === StreamType.h265 ? 0xe0 : 0xc0, payload, 900000 + n * 3600),
      ),
    ];
    demux.parseChunks(new Uint8Array(packets.flatMap((packet) => [...packet])), 0);
    demux.flushPendingPESPackets();
    demux.flushSegmentBoundary();
  });
  return metadata;
}

function adtsFrame(channels: number, size = 40): Uint8Array {
  const frame = new Uint8Array(Math.max(size, 7));
  // 48 kHz AAC-LC without CRC
  frame.set([0xff, 0xf1, 0x4c, (channels << 6) | (size >> 11), (size >> 3) & 255, ((size & 7) << 5) | 0x1f, 0xfc]);
  return frame;
}

function ac3Frame(): Uint8Array {
  const frame = new Uint8Array(128);
  // 48 kHz, 32 kbit/s, stereo
  frame.set([0x0b, 0x77, 0, 0, 0, 8 << 3, 2 << 5]);
  return frame;
}

describe("program map", () => {
  it("is only read from the first section", () => {
    const demux = new TSDemuxer(PROBE);
    const configs: TrackMetadata[] = [];
    demux.onTrackMetadata = (_type, meta) => configs.push(meta);
    const pmt = (sectionNumber: number, streamType: number) =>
      section(256, [
        2,
        0xb0,
        18,
        0,
        1,
        0xc1,
        sectionNumber,
        1,
        0xe1,
        1,
        0xf0,
        0,
        streamType,
        0xe1,
        1,
        0xf0,
        0,
        0,
        0,
        0,
        0,
      ]);
    const packets = [
      section(0, [0, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe1, 0, 0, 0, 0, 0]),
      pmt(0, StreamType.ac3),
      pmt(1, StreamType.aac),
      ...pesPackets(0xbd, ac3Frame(), 900000),
    ];
    demux.parseChunks(new Uint8Array(packets.flatMap((packet) => [...packet])), 0);
    expect(configs).toMatchObject([{ originalCodec: "ac-3" }]);
  });

  /** The audio stream found in a PMT with a private stream (PID 257) followed by AAC (PID 258). */
  function findAudio(descriptors: number[]) {
    const streams = [0x06, 0xe1, 1, 0xf0, descriptors.length, ...descriptors, StreamType.aac, 0xe1, 2, 0xf0, 0];
    const header = [2, 0xb0, 13 + streams.length, 0, 1, 0xc1, 0, 0, 0xe1, 1, 0xf0, 0];
    const map: ProgramMap = { pcrPid: -1 };
    parseProgramMap(new Uint8Array([...header, ...streams, 0, 0, 0, 0]), map);
    return map.audio;
  }
  const registration = (id: string) => [0x05, id.length, ...new TextEncoder().encode(id)];

  it.each([
    ["AC-3 descriptor", [0x6a, 1, 0], "ac3"],
    ["enhanced AC-3 descriptor", [0x7a, 1, 0], "eac3"],
    ["registration AC-3", registration("AC-3"), "ac3"],
    ["registration EC-3", registration("EC-3"), "eac3"],
    ["registration EAC3", registration("EAC3"), "eac3"],
    ["descriptor after a private one", [0x81, 1, 0, 0x6a, 1, 0], "ac3"],
  ])("detects Dolby audio in a private stream by its %s", (_label, descriptors, kind) => {
    expect(findAudio(descriptors)).toEqual({ pid: 257, kind });
  });

  it.each([0x81, 0x82])("does not take a private stream with user-defined descriptor %i for audio", (tag) => {
    expect(findAudio([tag, 1, 0])).toEqual({ pid: 258, kind: "adts" });
  });
});

describe("audio configuration", () => {
  it("is announced once per change of the AAC channels", () => {
    const payloads = [2, 2, 1, 1, 1, 2, 2].map((channels) => adtsFrame(channels));
    const configs = announcedConfigs([{ streamType: StreamType.aac, payloads }]) as AudioTrackMetadata[];
    expect(configs.map(({ channelCount }) => channelCount)).toEqual([2, 1, 2]);
  });

  it("is announced when the next input has another codec", () => {
    const configs = announcedConfigs([
      { streamType: StreamType.ac3, payloads: [ac3Frame(), ac3Frame()] },
      { streamType: StreamType.aac, payloads: [adtsFrame(2), adtsFrame(2)] },
    ]) as AudioTrackMetadata[];
    expect(configs.map(({ originalCodec }) => originalCodec)).toEqual(["ac-3", "mp4a.40.2"]);
  });

  it("does not come from ADTS headers with an impossible length", () => {
    const damaged = Array.from({ length: 9 }, () => adtsFrame(2, 0));
    const data = new Uint8Array([...damaged, adtsFrame(2)].flatMap((frame) => [...frame]));
    expect(splitAudioFrames(ADTS_AAC, data).frames.map((frame) => frame.data.length)).toEqual([33]);
  });
});

interface H265SpsOptions {
  /** Picture order counts of the long-term reference pictures, if they are enabled. */
  longTermPictures?: number[];
  frameRate?: number;
}

function h265Sps(width: number, height: number, { longTermPictures, frameRate }: H265SpsOptions = {}): Uint8Array {
  const w = new BitWriter();
  w.u(16, 0x4201);
  w.u(8, 0x01); // VPS id, one sub-layer, temporal id nesting
  for (const byte of [1, 0x60, 0, 0, 0, 0x90, 0, 0, 0, 0, 0, 93]) w.u(8, byte); // Main profile, level 3.1
  for (const value of [0, 1, width, height]) w.ue(value); // SPS id, 4:2:0, size
  w.u1(0); // conformance_window_flag
  for (const value of [0, 0, 4]) w.ue(value); // bit depths, POC LSB bits
  w.u1(1);
  for (const value of [4, 0, 0, 0, 3, 0, 3, 0, 0]) w.ue(value); // buffering and block sizes
  w.u(4, 0); // scaling lists, AMP, SAO, PCM
  w.ue(0); // short-term reference picture sets
  w.u1(longTermPictures ? 1 : 0);
  if (longTermPictures) {
    w.ue(longTermPictures.length);
    for (const poc of longTermPictures) w.u(9, poc << 1); // 8-bit POC LSB, used_by_curr_pic_lt_sps_flag
  }
  w.u(2, 0); // temporal MVP, intra smoothing
  w.u1(frameRate ? 1 : 0); // VUI
  if (frameRate) {
    w.u(8, 0); // aspect ratio, overscan, video signal type, chroma location, field and frame info, display window
    w.u1(1);
    w.u(32, 1);
    w.u(32, frameRate);
    w.u(3, 0); // POC timing, HRD, bitstream restrictions
  }
  w.u1(0); // extension
  w.trailingBits();
  return escapeRbsp(w.finish());
}

function h265Pps(): Uint8Array {
  const w = new BitWriter();
  w.u(16, 0x4401);
  w.ue(0);
  w.ue(0);
  w.u(7, 0);
  for (let i = 0; i < 3; i++) w.ue(0); // reference counts, initial QP
  w.u(3, 0);
  w.ue(0);
  w.ue(0);
  w.u(16, 0);
  w.trailingBits();
  return escapeRbsp(w.finish());
}

describe("video configuration", () => {
  const annexB = (...nals: Uint8Array[]) => new Uint8Array(nals.flatMap((nal) => [0, 0, 0, 1, ...nal]));
  const vps = new Uint8Array([0x40, 0x01, 0x0c, 0x01, 0xff, 0xff]);
  const idr = new Uint8Array([0x26, 0x01, 0xaf, 0x12, 0x34, 0x56]);

  it("is announced when H.265 parameter sets change, also without a new VPS", () => {
    const small = [h265Sps(640, 360), h265Pps()];
    const large = [h265Sps(1280, 720), h265Pps()];
    const payloads = [
      annexB(vps, ...small, idr),
      annexB(vps, ...small, idr),
      annexB(...large, idr),
      annexB(...large, idr),
    ];
    const configs = announcedConfigs([{ streamType: StreamType.h265, payloads }]) as VideoTrackMetadata[];
    expect(configs.map(({ codec, codecWidth, codecHeight }) => [codec, codecWidth, codecHeight])).toEqual([
      ["hvc1.1.1.L93.B0", 640, 360],
      ["hvc1.1.1.L93.B0", 1280, 720],
    ]);
    // Three parameter sets, starting with the VPS.
    expect(configs.map(({ hvcc }) => [...(hvcc as Uint8Array).subarray(22, 28 + vps.length)])).toEqual(
      configs.map(() => [3, 0xa0, 0, 1, 0, vps.length, ...vps]),
    );
  });

  it.each([
    { longTermPictures: undefined },
    { longTermPictures: [] },
    { longTermPictures: [3] },
    { longTermPictures: [0, 5, 255, 170] },
  ])("reads the H.265 frame rate after long-term reference pictures ($longTermPictures)", ({ longTermPictures }) => {
    const sps = parseH265Sps(h265Sps(1920, 1080, { longTermPictures, frameRate: 50 }));
    expect(sps?.video).toMatchObject({
      frameRate: 50,
      refSampleDuration: 20,
      codecWidth: 1920,
      mayBeInterlaced: false,
    });
  });

  it.each([
    [66, 0],
    [77, 0],
    [100, 4],
  ])("describes the chroma format only where the H.264 profile calls for it (%i)", (profile, extraBytes) => {
    const { nal } = buildSps();
    const sps = parseSps(nal);
    if (!sps) throw new Error("SPS not parsed");
    const pps = buildPps().nal;
    const spsNal = nal.slice();
    spsNal[1] = profile;
    expect(createAvcConfig(spsNal, pps, sps)).toHaveLength(11 + spsNal.length + pps.length + extraBytes);
  });

  it.each([
    [1, 1],
    [14, 4 / 3],
    [16, 2],
    [17, 1],
  ])("maps aspect_ratio_idc %i to %f", (idc, sar) => {
    const w = new BitWriter();
    w.u1(1);
    w.u(8, idc);
    w.u(3, 0);
    w.trailingBits();
    expect(parseVuiPrefix(new BitReader(w.finish())).sar).toBe(sar);
  });
});
