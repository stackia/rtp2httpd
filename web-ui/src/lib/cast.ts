import type { TranslationKey } from "../i18n/player";
import type { Channel } from "../types/player";
import { CATCHUP_LIVE_SPLIT_OFFSET_MS, CATCHUP_MAX_SEGMENT_MS } from "./catchup-windows";
import { stripPlaylistUrlLabel } from "./media-direct-link";
import { buildStatusPath, getAppPathPrefix } from "./url";

export type CastState =
  | "idle"
  | "connecting"
  | "buffering"
  | "playing"
  | "paused"
  | "stopping"
  /** Playback ended at the device. */
  | "stopped"
  | "error";

export interface CastSelection {
  /** Decoded live service path, even when casting a catch-up programme. */
  source: string;
  /** Unix seconds "start-end", or the empty string for live TV. */
  catchup: string;
}

export function sameCast(a: CastSelection | null, b: CastSelection | null): boolean {
  return a?.source === b?.source && a?.catchup === b?.catchup;
}

/** One TV request covers the rest of the selected programme. Without a
 * completed programme, stop short of live as the local player does. */
export function castRange(start: Date, end?: Date, now = Date.now()): string {
  const begin = Math.floor(start.getTime() / 1000);
  const until =
    end && end.getTime() <= now
      ? end.getTime()
      : Math.min(start.getTime() + CATCHUP_MAX_SEGMENT_MS, now - CATCHUP_LIVE_SPLIT_OFFSET_MS);
  return `${begin}-${Math.max(begin + 1, Math.floor(until / 1000))}`;
}

/** The renderer reports time relative to its current URI. Keep the full
 * programme seekable after a handoff or seek partway through it. */
export function castTimeline(range: string, elapsedMs: number, programStart?: Date) {
  const [origin, end] = range.split("-").map(Number);
  if (!(origin > 0 && end > origin)) return null;
  const start = programStart ? Math.min(origin, Math.floor(programStart.getTime() / 1000)) : origin;
  const position = Math.min(end, origin + Math.max(0, Math.floor(elapsedMs / 1000)));
  return { start, end, position };
}

export function seekCastRange(start: number, end: number, position: number): string {
  return `${Math.max(start, Math.min(end - 1, Math.floor(position)))}-${end}`;
}

export interface CastDevice extends CastSelection {
  elapsedMs: number;
  id: string;
  name: string;
  model: string;
  state: CastState;
  title: string;
  error: string;
  upnpError: number;
}

export interface CastStatus {
  searching: boolean;
  devices: CastDevice[];
}

/** Request to the cast API that failed; `code` is the server's error code, or "network". */
export class CastError extends Error {
  constructor(readonly code: string) {
    super(code);
  }
}

export function getCastErrorCode(error: unknown): string {
  return error instanceof CastError ? error.code : "network";
}

async function request(path: string, init?: RequestInit): Promise<unknown> {
  let response: Response;
  try {
    response = await fetch(buildStatusPath(`/api/cast${path}`), init);
  } catch {
    throw new CastError("network");
  }
  const data = await response.json().catch(() => undefined);
  if (!response.ok) {
    throw new CastError(typeof data?.error === "string" ? data.error : "network");
  }
  return data;
}

function command(name: string, params: Record<string, string> = {}): Promise<unknown> {
  return request(`/${name}`, {
    method: "POST",
    headers: { "Content-Type": "application/x-www-form-urlencoded", "X-R2H-Cast": "1" },
    // Not URLSearchParams: the server does not decode "+" as a space.
    body: Object.entries(params)
      .map(([key, value]) => `${key}=${encodeURIComponent(value)}`)
      .join("&"),
  });
}

export const castApi = {
  status: () => request("") as Promise<CastStatus>,
  search: () => command("search"),
  play: (device: string, { source, catchup }: CastSelection) =>
    command("play", catchup ? { device, source, catchup } : { device, source }),
  stop: (device: string) => command("stop", { device }),
};

/** The device is, or is about to be, playing a channel cast from this server. */
export function isCastActive(state: CastState): boolean {
  return isCastBusy(state) || state === "playing" || state === "paused";
}

/** A command is under way at the device. */
export function isCastBusy(state: CastState): boolean {
  return state === "connecting" || state === "buffering" || state === "stopping";
}

/**
 * Name under which the server knows a playlist URL: the decoded path below the
 * app prefix, without query and `$label`.
 */
export function getCastSourcePath(url: string, appPathPrefix = getAppPathPrefix()): string | null {
  let path = stripPlaylistUrlLabel(url).split(/[?#]/, 1)[0];
  if (!path.startsWith(`${appPathPrefix}/`)) return null;
  path = path.slice(appPathPrefix.length + 1);
  try {
    return decodeURIComponent(path) || null;
  } catch {
    return null;
  }
}

/** Find the channel and source index a device is playing. */
export function findCastChannel(
  channels: readonly Channel[],
  sourcePath: string,
  appPathPrefix = getAppPathPrefix(),
): { channel: Channel; sourceIndex: number } | null {
  if (!sourcePath) return null;
  for (const channel of channels) {
    const sourceIndex = channel.sources.findIndex(
      (source) => getCastSourcePath(source.url, appPathPrefix) === sourcePath,
    );
    if (sourceIndex !== -1) return { channel, sourceIndex };
  }
  return null;
}

const CAST_ERROR_KEYS: Record<string, TranslationKey> = {
  unreachable: "castErrorUnreachable",
  timeout: "castErrorTimeout",
  rejected: "castErrorRejected",
  format: "castErrorFormat",
  playback_failed: "castErrorPlaybackFailed",
  lost: "castErrorLost",
  unknown_device: "castErrorLost",
  stop_failed: "castErrorStopFailed",
  no_listener: "castErrorNoListener",
  unknown_source: "castErrorSource",
  unsupported_source: "castErrorSource",
  invalid_request: "castErrorSource",
  not_ready: "castErrorNotReady",
  forbidden: "castErrorForbidden",
  network: "castErrorNetwork",
};

export function getCastErrorKey(code: string): TranslationKey {
  return CAST_ERROR_KEYS[code] ?? "castErrorUnknown";
}
