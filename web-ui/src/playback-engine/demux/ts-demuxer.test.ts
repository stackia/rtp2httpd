import { describe, expect, it, vi } from "vitest";
import TSDemuxer from "./ts-demuxer";

function section(pid: number, bytes: number[]): Uint8Array {
  const packet = new Uint8Array(188).fill(0xff);
  packet.set([0x47, 0x40 | (pid >> 8), pid & 255, 0x10, 0, ...bytes]);
  return packet;
}
function pcrPacket(base: number, discontinuity = false): Uint8Array {
  const packet = new Uint8Array(188).fill(0xff);
  packet.set([0x47, 1, 1, 0x20, 183, discontinuity ? 0x90 : 0x10]);
  packet.set(
    [
      Math.floor(base / 2 ** 25),
      Math.floor(base / 2 ** 17) & 255,
      Math.floor(base / 2 ** 9) & 255,
      Math.floor(base / 2) & 255,
      ((base % 2) << 7) | 0x7e,
      0,
    ],
    6,
  );
  return packet;
}
function transport(packets: Uint8Array[], stride: number): Uint8Array {
  const output = new Uint8Array(packets.length * stride);
  packets.forEach((packet, i) => {
    output.set(packet, i * stride + (stride === 192 ? 4 : 0));
  });
  return output;
}

describe("TS packet offsets", () => {
  it.each([188, 192, 204])("reads PCR and discontinuity flags with %i-byte packets", (stride) => {
    // A single-program PAT/PMT declares PID 257 as the PCR/video PID.
    const pat = section(0, [0, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe1, 0, 0, 0, 0, 0]);
    const pmt = section(256, [2, 0xb0, 18, 0, 1, 0xc1, 0, 0, 0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0, 0, 0, 0, 0]);
    const packets = [pat, pmt, pcrPacket(2 ** 33 - 90000), pcrPacket(0, true), pcrPacket(90000)];
    const bytes = transport(packets, stride);
    const demux = new TSDemuxer({ match: true, ts_packet_size: stride, sync_offset: 0 });
    demux.onTrackMetadata = vi.fn();
    demux.onDataAvailable = vi.fn();
    const pcr = vi.fn();
    demux.onPcr = pcr;
    // The second call starts at a nonzero byteOffset in the same allocation.
    expect(demux.parseChunks(bytes.subarray(0, stride * 3), 1000)).toBe(stride * 3);
    expect(demux.parseChunks(bytes.subarray(stride * 3), 1000 + stride * 3)).toBe(stride * 2);
    expect(pcr.mock.calls).toEqual([
      [2 ** 33 - 90000, 1000 + stride * 2, false],
      [2 ** 33, 1000 + stride * 3, true],
      [2 ** 33 + 90000, 1000 + stride * 4, false],
    ]);
  });
});

describe("H.264 field-coded video", () => {
  const VIDEO_PID = 257;
  let cc = 0;

  /** Split a PES into TS packets on the video PID (adaptation-field stuffing on the last one). */
  function pesPackets(payload: Uint8Array, pts?: number, dts?: number, rai = false): Uint8Array[] {
    const header: number[] = [0, 0, 1, 0xe0, 0, 0, 0x80];
    const timestamp = (prefix: number, value: number) => [
      (prefix << 4) | ((Math.floor(value / 2 ** 30) & 7) << 1) | 1,
      Math.floor(value / 2 ** 22) & 0xff,
      ((Math.floor(value / 2 ** 15) & 0x7f) << 1) | 1,
      Math.floor(value / 2 ** 7) & 0xff,
      ((value & 0x7f) << 1) | 1,
    ];
    if (pts !== undefined && dts !== undefined) {
      header.push(0xc0, 10, ...timestamp(3, pts), ...timestamp(1, dts));
    } else if (pts !== undefined) {
      header.push(0x80, 5, ...timestamp(2, pts));
    } else {
      header.push(0, 0);
    }
    const pes = new Uint8Array([...header, ...payload]);
    const packets: Uint8Array[] = [];
    for (let offset = 0, first = true; offset < pes.length; first = false) {
      const flags = first && rai;
      let adaptationBytes = flags ? 2 : 0;
      const take = Math.min(pes.length - offset, 184 - adaptationBytes);
      if (take < 184 - adaptationBytes) {
        adaptationBytes = 184 - take;
      }
      const packet = new Uint8Array(188);
      packet.set([
        0x47,
        (first ? 0x40 : 0) | (VIDEO_PID >> 8),
        VIDEO_PID & 0xff,
        (adaptationBytes ? 0x30 : 0x10) | (cc++ & 15),
      ]);
      let p = 4;
      if (adaptationBytes) {
        packet[p++] = adaptationBytes - 1;
        if (adaptationBytes >= 2) {
          packet[p++] = flags ? 0x40 : 0;
          packet.fill(0xff, p, 4 + adaptationBytes);
          p = 4 + adaptationBytes;
        }
      }
      packet.set(pes.subarray(offset, offset + take), p);
      packets.push(packet);
      offset += take;
    }
    return packets;
  }

  function annexB(...nals: Uint8Array[]): Uint8Array {
    const out: number[] = [];
    for (const nal of nals) {
      out.push(0, 0, 0, 1, ...nal);
    }
    return new Uint8Array(out);
  }

  it("emits complementary fields as one frame sample and honours recovery point SEI", async () => {
    const { buildPps, buildSlice, buildSps } = await import("../h264/test-helpers");
    const sps = buildSps();
    const pps = buildPps();
    const slice = (o: {
      sliceType: number;
      frameNum: number;
      field: "top" | "bottom";
      pocLsb: number;
      refIdc?: number;
    }) => buildSlice({ sps: sps.sps, pps: pps.pps, ...o });
    const aud = new Uint8Array([0x09, 0xf0]);
    const recovery = new Uint8Array([0x06, 0x06, 0x01, 0xc4, 0x80]);
    const pat = section(0, [0, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe1, 0, 0, 0, 0, 0]);
    const pmt = section(256, [2, 0xb0, 18, 0, 1, 0xc1, 0, 0, 0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0, 0, 0, 0, 0]);
    const t0 = 900000;
    const packets = [
      pat,
      pmt,
      // No random_access_indicator: the recovery point SEI marks the entry picture.
      ...pesPackets(
        annexB(aud, sps.nal, pps.nal, recovery, slice({ sliceType: 7, frameNum: 5, field: "top", pocLsb: 20 })),
        t0 + 7200,
        t0,
      ),
      ...pesPackets(
        annexB(aud, slice({ sliceType: 5, frameNum: 5, field: "bottom", pocLsb: 21 })),
        t0 + 9000,
        t0 + 1800,
      ),
      ...pesPackets(
        annexB(aud, slice({ sliceType: 6, frameNum: 6, field: "top", pocLsb: 18, refIdc: 0 })),
        t0 + 3600,
        t0 + 3600,
      ),
      // A second field may come without PES timestamps.
      ...pesPackets(annexB(aud, slice({ sliceType: 6, frameNum: 6, field: "bottom", pocLsb: 19, refIdc: 0 }))),
      ...pesPackets(annexB(aud, slice({ sliceType: 5, frameNum: 6, field: "top", pocLsb: 28 })), t0 + 14400, t0 + 7200),
      ...pesPackets(
        annexB(aud, slice({ sliceType: 5, frameNum: 6, field: "bottom", pocLsb: 29 })),
        t0 + 16200,
        t0 + 9000,
      ),
    ];
    const bytes = transport(packets, 188);
    const demux = new TSDemuxer({ match: true, ts_packet_size: 188, sync_offset: 0 });
    demux.onTrackMetadata = vi.fn();
    const samples: {
      units: { type: number; data: Uint8Array }[];
      isKeyframe: boolean;
      dts: number;
      pts: number;
      length: number;
    }[] = [];
    demux.onDataAvailable = (_audio, video) => {
      const track = video as unknown as { samples: typeof samples; length: number };
      samples.push(...track.samples);
      track.samples = [];
      track.length = 0;
    };
    demux.parseChunks(bytes, 0);
    demux.flushPendingPESPackets();
    demux.flushSegmentBoundary();

    expect(samples.map((s) => [s.isKeyframe, s.dts, s.pts])).toEqual([
      [true, 10000, 10080],
      [false, 10040, 10040],
      [false, 10080, 10160],
    ]);
    // Units before the init segment (AUD, SPS) are not part of the first sample;
    // the second field's access unit delimiter is dropped.
    expect(samples.map((s) => s.units.map((u) => u.type))).toEqual([
      [8, 6, 1, 1],
      [9, 1, 1],
      [9, 1, 1],
    ]);
    for (const sample of samples) {
      expect(sample.length).toBe(sample.units.reduce((n, u) => n + 4 + u.data.byteLength, 0));
    }
  });

  it("treats non-IDR reference intra pictures with an SPS as keyframes without RAI or recovery SEI", async () => {
    const { buildPps, buildSlice, buildSps } = await import("../h264/test-helpers");
    const sps = buildSps({ log2MaxFrameNum: 4, log2MaxPocLsb: 6, maxNumRefFrames: 2 });
    const pps = buildPps({ cabac: false, bottomFieldPicOrder: true, l0: 2, l1: 2 });
    const slice = (o: {
      sliceType: number;
      frameNum: number;
      field?: "top" | "bottom";
      pocLsb: number;
      refIdc?: number;
      firstMb?: number;
    }) => buildSlice({ sps: sps.sps, pps: pps.pps, ...o });
    const aud = new Uint8Array([0x09, 0x10]);
    const pat = section(0, [0, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe1, 0, 0, 0, 0, 0]);
    const pmt = section(256, [2, 0xb0, 18, 0, 1, 0xc1, 0, 0, 0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0, 0, 0, 0, 0]);
    const t0 = 900000;
    const packets = [
      pat,
      pmt,
      // Pre-keyframe P-frame and non-reference / mixed-slice pictures must not start output.
      ...pesPackets(annexB(aud, sps.nal, pps.nal, slice({ sliceType: 7, frameNum: 7, pocLsb: 10, refIdc: 0 })), t0, t0),
      ...pesPackets(
        annexB(
          aud,
          slice({ sliceType: 2, frameNum: 7, pocLsb: 12, firstMb: 0 }),
          slice({ sliceType: 0, frameNum: 7, pocLsb: 12, firstMb: 60 }),
        ),
        t0 + 3600,
        t0 + 3600,
      ),
      // Neither must a reference intra picture without an SPS (mid-GOP scene cut).
      ...pesPackets(annexB(aud, slice({ sliceType: 7, frameNum: 7, pocLsb: 14 })), t0 + 5400, t0 + 5400),
      // Open-GOP entry: single-PES BFF field pair (I bottom + P top), no RAI, no recovery SEI.
      ...pesPackets(
        annexB(
          aud,
          sps.nal,
          pps.nal,
          slice({ sliceType: 7, frameNum: 8, field: "bottom", pocLsb: 16 }),
          aud,
          slice({ sliceType: 5, frameNum: 8, field: "top", pocLsb: 17 }),
        ),
        t0 + 18000,
        t0 + 7200,
      ),
      // Leading B-frame (single-PES field pair with AUD before the second field).
      ...pesPackets(
        annexB(
          aud,
          slice({ sliceType: 6, frameNum: 9, field: "bottom", pocLsb: 12, refIdc: 0 }),
          aud,
          slice({ sliceType: 6, frameNum: 9, field: "top", pocLsb: 13, refIdc: 0 }),
        ),
        t0 + 10800,
        t0 + 10800,
      ),
      // Following P-frame.
      ...pesPackets(
        annexB(
          aud,
          slice({ sliceType: 5, frameNum: 9, field: "bottom", pocLsb: 22 }),
          aud,
          slice({ sliceType: 5, frameNum: 9, field: "top", pocLsb: 23 }),
        ),
        t0 + 25200,
        t0 + 14400,
      ),
    ];

    const demux = new TSDemuxer({ match: true, ts_packet_size: 188, sync_offset: 0 });
    demux.onTrackMetadata = vi.fn();
    const orders: string[] = [];
    demux.onFieldOrder = (order) => orders.push(order);
    const samples: { units: { type: number; data: Uint8Array }[]; isKeyframe: boolean; dts: number; pts: number }[] =
      [];
    demux.onDataAvailable = (_audio, video) => {
      const track = video as unknown as { samples: typeof samples; length: number };
      samples.push(...track.samples);
      track.samples = [];
      track.length = 0;
    };
    demux.parseChunks(transport(packets, 188), 0);
    demux.flushPendingPESPackets();
    demux.flushSegmentBoundary();

    expect(samples.map((s) => [s.isKeyframe, s.dts, s.pts])).toEqual([
      [true, 10080, 10200],
      [false, 10120, 10120],
      [false, 10160, 10280],
    ]);
    // Mid-sample AUD before the second field is stripped.
    expect(samples.map((s) => s.units.map((u) => u.type))).toEqual([
      [9, 7, 8, 1, 1],
      [9, 1, 1],
      [9, 1, 1],
    ]);
    expect(orders).toEqual(["bff"]);
  });

  describe("field order", () => {
    type Picture = { field?: "top" | "bottom"; frameNum: number; pocLsb: number; deltaPocBottom?: number };

    /** Demux PES packets made of the given pictures and return the reported field orders. */
    async function fieldOrders(pesPictures: Picture[][]): Promise<string[]> {
      const { buildPps, buildSlice, buildSps } = await import("../h264/test-helpers");
      const sps = buildSps();
      const pps = buildPps({ bottomFieldPicOrder: true });
      const demux = new TSDemuxer({ match: true, ts_packet_size: 188, sync_offset: 0 });
      demux.onTrackMetadata = vi.fn();
      demux.onDataAvailable = vi.fn();
      const orders: string[] = [];
      demux.onFieldOrder = (order) => orders.push(order);
      const packets = [
        section(0, [0, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe1, 0, 0, 0, 0, 0]),
        section(256, [2, 0xb0, 18, 0, 1, 0xc1, 0, 0, 0xe1, 1, 0xf0, 0, 0x1b, 0xe1, 1, 0xf0, 0, 0, 0, 0, 0]),
        ...pesPictures.flatMap((pictures, i) => {
          const slices = pictures.map((picture) =>
            buildSlice({ sps: sps.sps, pps: pps.pps, sliceType: 7, ...picture }),
          );
          const headers = i === 0 ? [sps.nal, pps.nal] : [];
          return pesPackets(annexB(...headers, ...slices), 900000 + i * 3600, 900000 + i * 3600, i === 0);
        }),
      ];
      demux.parseChunks(transport(packets, 188), 0);
      demux.flushPendingPESPackets();
      return orders;
    }

    const pair = (first: "top" | "bottom", frameNum: number): Picture[] => [
      { field: first, frameNum, pocLsb: frameNum * 2 },
      { field: first === "top" ? "bottom" : "top", frameNum, pocLsb: frameNum * 2 + 1 },
    ];
    const frames = (count: number, deltaPocBottom: number, from = 0): Picture[][] =>
      Array.from({ length: count }, (_, i) => [{ frameNum: from + i, pocLsb: (from + i) * 2, deltaPocBottom }]);

    it.each([
      ["top", "tff"],
      ["bottom", "bff"],
    ] as const)("reports %s field first pairs once as %s", async (first, order) => {
      expect(await fieldOrders([pair(first, 0), pair(first, 1)])).toEqual([order]);
      // Each field in its own PES.
      expect(await fieldOrders([...pair(first, 0), ...pair(first, 1)].map((field) => [field]))).toEqual([order]);
    });

    it("reports the order of frame-coded pictures", async () => {
      expect(await fieldOrders(frames(3, 1))).toEqual(["tff"]);
      expect(await fieldOrders(frames(3, -1))).toEqual(["bff"]);
    });

    it("reports nothing for frames whose fields have the same display time", async () => {
      expect(await fieldOrders(frames(3, 0))).toEqual([]);
      expect(await fieldOrders([...frames(1, -1), ...frames(20, 0, 1)])).toEqual(["bff"]);
    });

    it("follows a lasting change but not short or alternating ones", async () => {
      expect(await fieldOrders([...frames(3, 1), ...frames(10, -1, 3)])).toEqual(["tff", "bff"]);
      expect(await fieldOrders([...frames(3, 1), ...frames(3, -1, 3), ...frames(10, 1, 6)])).toEqual(["tff"]);
      const alternating = Array.from({ length: 10 }, (_, i) => frames(2, i % 2 ? -1 : 1, i * 2)).flat();
      expect(await fieldOrders(alternating)).toEqual(["tff"]);
    });
  });
});

describe("MPEG audio PES", () => {
  const AUDIO_PID = 257;
  let cc = 0;

  function audioPackets(payload: Uint8Array, pts: number): Uint8Array[] {
    const timestamp = (value: number) => [
      (2 << 4) | ((Math.floor(value / 2 ** 30) & 7) << 1) | 1,
      Math.floor(value / 2 ** 22) & 0xff,
      ((Math.floor(value / 2 ** 15) & 0x7f) << 1) | 1,
      Math.floor(value / 2 ** 7) & 0xff,
      ((value & 0x7f) << 1) | 1,
    ];
    const pes = new Uint8Array([0, 0, 1, 0xc0, 0, 0, 0x80, 0x80, 5, ...timestamp(pts), ...payload]);
    const length = pes.length - 6;
    pes[4] = (length >> 8) & 0xff;
    pes[5] = length & 0xff;
    const packets: Uint8Array[] = [];
    for (let offset = 0; offset < pes.length; ) {
      const body = Math.min(pes.length - offset, 184);
      const adaptationBytes = 184 - body;
      const packet = new Uint8Array(188);
      packet.set([
        0x47,
        (offset === 0 ? 0x40 : 0) | (AUDIO_PID >> 8),
        AUDIO_PID & 0xff,
        (adaptationBytes ? 0x30 : 0x10) | (cc++ & 15),
      ]);
      let at = 4;
      if (adaptationBytes) {
        packet[at++] = adaptationBytes - 1;
        if (adaptationBytes >= 2) {
          packet[at++] = 0;
          packet.fill(0xff, at, 4 + adaptationBytes);
          at = 4 + adaptationBytes;
        }
      }
      packet.set(pes.subarray(offset, offset + body), at);
      packets.push(packet);
      offset += body;
    }
    return packets;
  }

  /** Demux `payloads` as consecutive audio PES packets. */
  function demuxAudio(payloads: Uint8Array[]) {
    const pat = section(0, [0, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe1, 0, 0, 0, 0, 0]);
    const pmt = section(256, [2, 0xb0, 18, 0, 1, 0xc1, 0, 0, 0xe1, 1, 0xf0, 0, 0x03, 0xe1, 1, 0xf0, 0, 0, 0, 0, 0]);
    const demux = new TSDemuxer({ match: true, ts_packet_size: 188, sync_offset: 0 });
    const metadata: unknown[] = [];
    const raw: { data: Uint8Array; pts: number | undefined }[] = [];
    let passedThrough = 0;
    demux.onTrackMetadata = (_type, meta) => metadata.push(meta);
    demux.onRawAudioData = ({ data, pts }) => raw.push({ data: data.slice(), pts });
    demux.onDataAvailable = (track) => {
      const audio = track as { samples: unknown[]; length: number };
      passedThrough += audio.length;
      audio.samples = [];
      audio.length = 0;
    };
    const packets = [pat, pmt, ...payloads.flatMap((payload, i) => audioPackets(payload, 900000 + i * 9000))];
    demux.parseChunks(transport(packets, 188), 0);
    demux.flushPendingPESPackets();
    demux.flushSegmentBoundary();
    return { metadata, raw, passedThrough };
  }

  /** `count` payloads of `size` bytes, cut from a run of frames starting at `offset`. */
  function cutPayloads(header: number[], frameBytes: number, size: number, offset: number, count: number) {
    const stream = new Uint8Array(offset + size * count);
    for (let at = 0; at < stream.length; at += frameBytes) {
      stream.set(header.slice(0, stream.length - at), at);
    }
    return Array.from({ length: count }, (_, i) => stream.slice(offset + i * size, offset + (i + 1) * size));
  }

  // 256 kbps, 48 kHz, stereo
  const LAYER_2 = [0xff, 0xfd, 0xc4, 0x00];
  const LAYER_2_BYTES = 768;
  const MP2_METADATA = { codec: "mp2", audioSampleRate: 48000, channelCount: 2 };
  // 128 kbps, 48 kHz, stereo
  const LAYER_3 = [0xff, 0xfb, 0x94, 0x00];
  const LAYER_3_BYTES = 384;

  it.each([
    ["several frames", 2304, 0],
    ["several frames, starting mid-frame", 9552, 200],
    ["a single frame", 768, 0],
    ["less than two frames", 1152, 0],
  ])("identifies MP2 in the first payload with %s", (_label, size, offset) => {
    const payloads = cutPayloads(LAYER_2, LAYER_2_BYTES, size, offset, 4);
    const { metadata, raw, passedThrough } = demuxAudio(payloads);
    expect(metadata).toEqual([expect.objectContaining(MP2_METADATA)]);
    expect(raw).toEqual(payloads.map((data, i) => ({ data, pts: 10000 + i * 100 })));
    expect(passedThrough).toBe(0);
  });

  it.each([
    [768, 200, 1],
    // The second header is cut by the end of the payload.
    [768, 2, 2],
    [300, 200, 4],
  ])("identifies MP2 across %i-byte payloads starting %i bytes into a frame", (size, offset, first) => {
    const payloads = cutPayloads(LAYER_2, LAYER_2_BYTES, size, offset, 12);
    const { metadata, raw } = demuxAudio(payloads);
    expect(metadata).toEqual([expect.objectContaining(MP2_METADATA)]);
    expect(raw.map(({ data }) => data)).toEqual(payloads.slice(first));
  });

  it("does not take the format from frame data that looks like a header", () => {
    const payloads = cutPayloads(LAYER_2, LAYER_2_BYTES, 1536, 200, 3);
    const short = cutPayloads(LAYER_2, LAYER_2_BYTES, 768, 200, 1)[0];
    // 32 kHz mono Layer II
    for (const payload of [...payloads, short]) payload.set([0xff, 0xfd, 0xc8, 0xc0]);
    const { metadata, raw } = demuxAudio([...payloads, short]);
    expect(metadata).toEqual([expect.objectContaining(MP2_METADATA)]);
    expect(raw).toHaveLength(4);
  });

  it("announces a change of the MP2 format", () => {
    // 192 kbps, 48 kHz, mono
    const mono = cutPayloads([0xff, 0xfd, 0xa4, 0xc0], 576, 576, 0, 2);
    const { metadata } = demuxAudio([...cutPayloads(LAYER_2, LAYER_2_BYTES, 768, 0, 2), ...mono]);
    expect(metadata).toEqual([
      expect.objectContaining(MP2_METADATA),
      expect.objectContaining({ ...MP2_METADATA, channelCount: 1 }),
    ]);
  });

  it.each([384, 1152])("passes MP3 through from the first %i-byte payload that starts with a frame", (size) => {
    const aligned = cutPayloads(LAYER_3, LAYER_3_BYTES, size, 0, 3);
    const { metadata, raw, passedThrough } = demuxAudio([aligned[0].slice(100), ...aligned]);
    expect(metadata).toEqual([expect.objectContaining({ codec: "mp3", audioSampleRate: 48000, channelCount: 2 })]);
    expect(raw).toHaveLength(0);
    expect(passedThrough).toBe(3 * size);
  });
});
