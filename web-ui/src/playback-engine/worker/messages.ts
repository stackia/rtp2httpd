import type { PlayerConfig } from "../config";
import type { DemuxErrorDetail, LoaderErrorDetail } from "../errors";
import type { InitSegment, MediaSegment } from "../remux/mp4-remuxer";
import type { PlayerMediaInfo, PlayerSegment } from "../types";

export type WorkerCommand =
  | { type: "init"; segments: PlayerSegment[]; config: PlayerConfig; gen: number }
  | { type: "load-segments"; segments: PlayerSegment[]; gen: number }
  | { type: "pause" }
  | { type: "resume" }
  | { type: "set-media-batching"; enabled: boolean }
  | { type: "reset" };

export type WorkerEvent =
  | ({ type: "init-segment"; track: "video" | "audio"; gen: number } & InitSegment)
  | { type: "media-info"; info: PlayerMediaInfo; gen: number }
  | ({ type: "media-segment"; track: "video" | "audio"; gen: number } & MediaSegment)
  | { type: "complete"; gen: number }
  | {
      type: "error";
      category: "io" | "demux";
      detail: LoaderErrorDetail | DemuxErrorDetail;
      info?: string;
      code?: number;
      url?: string;
      track?: "video" | "audio";
      codec?: string;
      gen: number;
    }
  | { type: "hls-info"; live: boolean; totalDuration: number; gen: number };
