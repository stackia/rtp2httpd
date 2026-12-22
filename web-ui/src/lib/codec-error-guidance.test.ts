import { describe, expect, it } from "vitest";
import { getCodecErrorGuidance, HEVC_VIDEO_EXTENSION_URL, isHevcCodec } from "./codec-error-guidance";

describe("isHevcCodec", () => {
  it("detects hvc1/hev1 codec strings, including muxed lists", () => {
    expect(isHevcCodec("hvc1.1.1.L180.B0")).toBe(true);
    expect(isHevcCodec("hev1.1.6.L93.B0")).toBe(true);
    expect(isHevcCodec("mp4a.40.2, hvc1.1.1.L120.90")).toBe(true);
    expect(isHevcCodec("HVC1")).toBe(true);
  });

  it("rejects other codecs", () => {
    expect(isHevcCodec(undefined)).toBe(false);
    expect(isHevcCodec("")).toBe(false);
    expect(isHevcCodec("avc1.640028")).toBe(false);
    expect(isHevcCodec("av01.0.08M.08")).toBe(false);
    expect(isHevcCodec("xhvc1.1")).toBe(false);
  });
});

describe("getCodecErrorGuidance", () => {
  it("points Windows users at the HEVC Video Extensions", () => {
    expect(getCodecErrorGuidance("hvc1.1.1.L180.B0", "windows")).toEqual({
      messageKey: "hevcCodecError",
      suggestionKey: "hevcWindowsSuggestion",
      link: { href: HEVC_VIDEO_EXTENSION_URL, labelKey: "hevcExtensionLink" },
    });
  });

  it("gives macOS-specific HEVC advice", () => {
    expect(getCodecErrorGuidance("hev1.1.6.L93.B0", "macos")).toEqual({
      messageKey: "hevcCodecError",
      suggestionKey: "hevcMacSuggestion",
    });
  });

  it("falls back to generic HEVC advice on other platforms", () => {
    expect(getCodecErrorGuidance("hvc1.1.1.L180.B0", null)).toEqual({
      messageKey: "hevcCodecError",
      suggestionKey: "hevcSuggestion",
    });
  });

  it("uses generic codec advice for non-HEVC codecs", () => {
    expect(getCodecErrorGuidance("av01.0.08M.08", "windows")).toEqual({
      messageKey: "codecError",
      suggestionKey: "codecSuggestion",
    });
  });
});
