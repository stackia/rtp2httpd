import type { PlayerConfig } from "../config";
import type { PlayerSegment } from "../types";
import Log from "../utils/logger";
import type { WorkerCommand, WorkerEvent } from "./messages";
import Pipeline from "./pipeline";

let pipeline: Pipeline | null = null;
let gen = 0;

type WithoutGen<Event> = Event extends unknown ? Omit<Event, "gen"> : never;

function post(event: WithoutGen<WorkerEvent>, transfer: Transferable[] = []): void {
  (self as unknown as Worker).postMessage({ ...event, gen }, transfer);
}

function createPipeline(segments: PlayerSegment[], config: PlayerConfig): Pipeline {
  return new Pipeline(segments, config, {
    onInitSegment: (track, segment) => post({ type: "init-segment", track, ...segment }, [segment.data]),
    onMediaSegment: (track, segment) => post({ type: "media-segment", track, ...segment }, [segment.data]),
    onLoadingComplete: () => post({ type: "complete" }),
    onIOError: (detail, { msg, code, url }) => post({ type: "error", category: "io", detail, info: msg, code, url }),
    onDemuxError: (detail, info, track) => post({ type: "error", category: "demux", detail, info, ...track }),
    onHlsInfo: ({ live, totalDuration }) => post({ type: "hls-info", live, totalDuration }),
    onMediaInfo: (info) => post({ type: "media-info", info }),
  });
}

self.addEventListener("message", (e: MessageEvent<WorkerCommand>) => {
  const cmd = e.data;

  switch (cmd.type) {
    case "init":
      gen = cmd.gen;
      Log.setLogLevel(cmd.config.logLevel);
      pipeline = createPipeline(cmd.segments, cmd.config);
      pipeline.start();
      break;
    case "load-segments":
      gen = cmd.gen;
      pipeline?.loadSegments(cmd.segments);
      break;
    case "pause":
      pipeline?.pause();
      break;
    case "resume":
      pipeline?.resume();
      break;
    case "set-media-batching":
      pipeline?.setMediaBatching(cmd.enabled);
      break;
    case "reset":
      pipeline?.destroy();
      pipeline = null;
      break;
  }
});
