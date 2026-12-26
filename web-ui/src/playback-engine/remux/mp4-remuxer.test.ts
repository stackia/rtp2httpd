import { expect, it, vi } from "vitest";
import { AUDIO_TRACK_ID, type AudioSample, createTrack } from "../demux/types";

// Browser detection reads the worker global scope at import time.
vi.hoisted(() => vi.stubGlobal("self", globalThis));

const { default: MP4Remuxer } = await import("./mp4-remuxer");

function decodeTime(segment: ArrayBuffer): number {
  const position = String.fromCharCode(...new Uint8Array(segment)).indexOf("tfdt");
  return new DataView(segment).getUint32(position + 8);
}

function audioTrack(...timestamps: number[]) {
  const samples = timestamps.map((dts): AudioSample => ({ unit: new Uint8Array(8), length: 8, dts, pts: dts }));
  return createTrack<AudioSample>(AUDIO_TRACK_ID, ...samples);
}

it("does not output media before zero when the source timestamps restart", () => {
  const remuxer = new MP4Remuxer();
  const decodeTimes: number[] = [];
  remuxer.onMediaSegment = (_type, { data }) => decodeTimes.push(decodeTime(data));
  remuxer.setTrackMetadata({
    type: "audio",
    codec: "mp4a.40.2",
    originalCodec: "mp4a.40.2",
    audioSampleRate: 48000,
    channelCount: 2,
    config: [0x11, 0x90],
    refSampleDuration: 21,
  });
  // The second timestamp puts the source one millisecond ahead of the output.
  remuxer.remux(audioTrack(1000, 1022), null, true);
  remuxer.insertDiscontinuity();
  remuxer.remux(audioTrack(1000, 1021, 1042), null, true);
  expect(decodeTimes).toEqual([0, 0]);
});
