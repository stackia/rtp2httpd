import { describe, expect, it } from "vitest";
import { findMpegAudioFrame, parseMpegAudioFrame } from "./mp3";

describe("MPEG audio frame header", () => {
  it.each([
    ["MPEG-1 Layer I", [0xff, 0xff, 0xc4, 0x00], 384, 32, 48000, 2],
    ["MPEG-1 Layer II", [0xff, 0xfd, 0xc4, 0x00], 768, 33, 48000, 2],
    ["padded MPEG-1 Layer II", [0xff, 0xfd, 0xa2, 0x00], 627, 33, 44100, 2],
    ["the longest Layer II frame", [0xff, 0xfd, 0xea, 0x00], 1729, 33, 32000, 2],
    ["MPEG-2 Layer II", [0xff, 0xf5, 0x84, 0xc0], 384, 33, 24000, 1],
    ["MPEG-1 Layer III", [0xff, 0xfb, 0x90, 0x00], 417, 34, 44100, 2],
    ["MPEG-2 Layer III", [0xff, 0xf3, 0x80, 0x00], 208, 34, 22050, 2],
    ["MPEG-2.5 Layer III", [0xff, 0xe3, 0x48, 0xc0], 288, 34, 8000, 1],
    ["free format", [0xff, 0xfb, 0x04, 0x00], 0, 34, 48000, 2],
  ])("parses %s", (_label, header, size, object_type, sample_rate, channel_count) => {
    const expected = { offset: 1, size, object_type, sample_rate, channel_count };
    expect(parseMpegAudioFrame(new Uint8Array([0, ...header]), 1)).toEqual(expected);
  });

  it.each([
    ["a reserved version", [0xff, 0xed, 0xc4, 0x00]],
    ["a reserved layer", [0xff, 0xf9, 0xc4, 0x00]],
    ["an invalid bitrate", [0xff, 0xfd, 0xf4, 0x00]],
    ["a reserved sample rate", [0xff, 0xfd, 0xcc, 0x00]],
    ["a truncated header", [0xff, 0xfd, 0xc4]],
  ])("rejects %s", (_label, header) => {
    expect(parseMpegAudioFrame(new Uint8Array(header), 0)).toBeNull();
  });

  it("finds a frame only where the next header confirms it", () => {
    const data = new Uint8Array(1000);
    data.set([0xff, 0xfd, 0xc4, 0x00], 10);
    data.set([0xff, 0xfd, 0xc4, 0x00], 200);
    expect(findMpegAudioFrame(data)).toBeNull();
    data.set([0xff, 0xfd, 0xc4, 0x00], 968);
    expect(findMpegAudioFrame(data)?.offset).toBe(200);
  });
});
