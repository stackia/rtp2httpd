import type { PlayerSegment } from "./types";

export type SourceMode = "continuous-live-ts" | "static-ts-list" | "hls";

const HLS_URL_RE = /\.m3u8?($|\?)/i;

/** Tell the kind of source by its segments. HLS at other URLs is only detected by its content type. */
export function inferSourceMode(segments: PlayerSegment[]): SourceMode {
  if (segments.length !== 1) return "static-ts-list";
  const [{ url, duration }] = segments;
  if (HLS_URL_RE.test(url)) return "hls";
  return duration ? "static-ts-list" : "continuous-live-ts";
}
