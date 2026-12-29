import { clsx } from "clsx";
import {
  Cast as CastIcon,
  ChevronDown,
  ChevronLeft,
  ChevronRight,
  CircleAlert,
  RefreshCw,
  Smartphone,
  Square,
} from "lucide-react";
import { useRef, useState } from "react";
import type { Cast } from "../../hooks/use-cast";
import { usePlayerTranslation } from "../../hooks/use-player-translation";
import type { TranslationKey } from "../../i18n/player";
import { type CastState, castTimeline, getCastErrorKey, isCastActive, seekCastRange } from "../../lib/cast";
import type { Locale } from "../../lib/locale";
import { formatPlaybackTime } from "../../lib/program-timeline";
import type { Channel, EPGProgram } from "../../types/player";
import { PLAYER_CONTROL_BUTTON_CLASS } from "./classnames";

interface CastPanelProps {
  cast: Cast;
  catchupRange: string;
  program: EPGProgram | null;
  onSeek: (range: string) => void;
  onGoLive: () => void;
  channel: Channel | null;
  locale: Locale;
  activeSourceIndex: number;
  onSourceChange: (index: number) => void;
  onChannelNavigate: (target: "prev" | "next") => void;
}

const STATE_KEYS: Record<CastState, TranslationKey> = {
  idle: "castStateStopped",
  connecting: "castStateConnecting",
  buffering: "castStateBuffering",
  playing: "castStatePlaying",
  paused: "castStatePaused",
  stopping: "castStateStopping",
  stopped: "castStateStopped",
  error: "castStateFailed",
};

const ACTION_BUTTON_CLASS = clsx(
  PLAYER_CONTROL_BUTTON_CLASS,
  "flex min-h-10 cursor-pointer items-center gap-1.5 whitespace-nowrap border-blue-100/20 bg-blue-300/10 px-3 font-medium text-sm",
);
const ICON_BUTTON_CLASS = clsx(
  PLAYER_CONTROL_BUTTON_CLASS,
  "flex size-10 shrink-0 cursor-pointer items-center justify-center",
);

/** A drag previews the new time locally. Commit once on release so the TV
 * never has to open a stream for every intermediate position. */
function CastProgress({
  timeline,
  label,
  disabled,
  onSeek,
}: {
  timeline: NonNullable<ReturnType<typeof castTimeline>>;
  label: string;
  disabled: boolean;
  onSeek: (range: string) => void;
}) {
  const { end, position } = timeline;
  // Without EPG data keep the first known start when seeking forward.
  const [initialStart] = useState(timeline.start);
  const start = Math.min(initialStart, timeline.start);
  const dragging = useRef(false);
  const [preview, setPreview] = useState<number | null>(null);
  const value = preview ?? position;
  const elapsed = formatPlaybackTime(value - start);
  const duration = formatPlaybackTime(end - start);
  const commit = (time: number) => onSeek(seekCastRange(start, end, time));

  return (
    <div className="flex w-full max-w-md items-center gap-2 px-1 text-blue-50/80 text-xs tabular-nums split:text-sm">
      <span>{elapsed}</span>
      <input
        type="range"
        min={start}
        max={end}
        step={1}
        value={value}
        aria-label={label}
        aria-valuetext={`${elapsed} / ${duration}`}
        disabled={disabled}
        className="h-8 min-w-0 flex-1 cursor-pointer touch-none accent-blue-300 disabled:opacity-50"
        onPointerDown={(event) => {
          if (event.button !== 0 || !event.isPrimary) return;
          event.currentTarget.setPointerCapture(event.pointerId);
          dragging.current = true;
          setPreview(event.currentTarget.valueAsNumber);
        }}
        onChange={(event) => {
          if (dragging.current) setPreview(event.currentTarget.valueAsNumber);
          else commit(event.currentTarget.valueAsNumber);
        }}
        onPointerUp={(event) => {
          if (!dragging.current || !event.isPrimary) return;
          dragging.current = false;
          setPreview(null);
          commit(event.currentTarget.valueAsNumber);
        }}
        onLostPointerCapture={() => {
          dragging.current = false;
          setPreview(null);
        }}
      />
      <span>{duration}</span>
    </div>
  );
}

/** Takes the place of the video player while a device plays the channel. */
export function CastPanel({
  cast,
  catchupRange,
  program,
  onSeek,
  onGoLive,
  channel,
  locale,
  activeSourceIndex,
  onSourceChange,
  onChannelNavigate,
}: CastPanelProps) {
  const t = usePlayerTranslation(locale);
  const { target, device, isRestoring } = cast;
  const catchupTitle = catchupRange ? program?.title || t("catchup") : null;
  const elapsed = device?.catchup === catchupRange ? device.elapsedMs : 0;
  const timeline = castTimeline(catchupRange, elapsed ?? 0, program?.start);
  // A device that vanished from the list was switched off or left the network
  const errorCode = cast.commandError ?? cast.listError ?? (device ? device.error : isRestoring ? "" : "lost");
  // After a refused command the device goes on with what it was playing
  const isActive = isRestoring || (device !== null && isCastActive(device.state));
  const isBusy =
    isRestoring ||
    (isActive && (device?.state === "connecting" || device?.state === "buffering" || device?.state === "stopping"));
  const stateKey = isRestoring
    ? "castStateRestoring"
    : !device || (cast.commandError && !isActive)
      ? "castStateFailed"
      : STATE_KEYS[device.state];

  return (
    <section
      aria-label={t("cast")}
      className="player-performance-video-background dark w-full bg-[radial-gradient(circle_at_50%_35%,#102044_0%,#050b18_58%,#01030a_100%)] pt-[env(safe-area-inset-top)] pr-[env(safe-area-inset-right)] pl-[env(safe-area-inset-left)] text-white split:h-full split:pr-0"
    >
      <div
        className={clsx(
          "flex aspect-video min-h-fit w-full flex-col items-center justify-center px-3 text-center split:aspect-auto split:h-full split:gap-5",
          timeline ? "gap-1.5 py-2" : "gap-3 py-4",
        )}
      >
        <button
          type="button"
          title={t("castChangeDevice")}
          onClick={cast.openPicker}
          className={clsx(
            PLAYER_CONTROL_BUTTON_CLASS,
            "flex max-w-full cursor-pointer items-center gap-2 px-3 py-1 text-blue-100/75 text-xs split:text-base",
          )}
        >
          <CastIcon className="h-4 w-4 shrink-0 split:h-5 split:w-5" aria-hidden="true" />
          <span className="min-w-0 truncate">
            {t("castingTo")} {device?.name ?? target?.name}
          </span>
          <ChevronDown className="h-4 w-4 shrink-0" aria-hidden="true" />
        </button>

        <div className="flex w-full max-w-md items-center justify-center gap-2">
          <button
            type="button"
            className={ICON_BUTTON_CLASS}
            title={t("previousChannel")}
            disabled={isRestoring}
            onClick={() => onChannelNavigate("prev")}
          >
            <ChevronLeft className="h-6 w-6" aria-hidden="true" />
          </button>
          <div className="min-w-0 flex-1">
            <h2 className="truncate font-bold text-lg split:text-2xl">{catchupTitle ?? channel?.name}</h2>
            <div role="status" className="mt-0.5 flex items-center justify-center gap-1.5 text-blue-50/70 text-sm">
              {isBusy ? (
                <span className="player-performance-loading-spinner h-3 w-3 shrink-0 animate-spin rounded-full border border-blue-200 border-t-transparent" />
              ) : (
                <span
                  className={clsx(
                    "h-2 w-2 shrink-0 rounded-full",
                    device?.state === "playing" ? "bg-emerald-400" : errorCode ? "bg-rose-400" : "bg-slate-400",
                  )}
                />
              )}
              {catchupTitle && (
                <span className="truncate">
                  {channel?.name} · {t("catchup")}
                </span>
              )}
              <span className="shrink-0">{t(stateKey)}</span>
            </div>
          </div>
          <button
            type="button"
            className={ICON_BUTTON_CLASS}
            title={t("nextChannel")}
            disabled={isRestoring}
            onClick={() => onChannelNavigate("next")}
          >
            <ChevronRight className="h-6 w-6" aria-hidden="true" />
          </button>
        </div>

        {timeline && (
          <CastProgress
            key={`${target?.id}/${channel?.id}/${timeline.end}`}
            timeline={timeline}
            label={t("seekTo")}
            disabled={isRestoring || device?.state === "stopping"}
            onSeek={onSeek}
          />
        )}

        {errorCode && (
          <div role="alert" className="flex max-w-md items-start gap-1.5 text-pretty text-left text-rose-200 text-xs">
            <CircleAlert className="mt-px h-3.5 w-3.5 shrink-0" aria-hidden="true" />
            <span className="min-w-0">
              {t(getCastErrorKey(errorCode))}
              {!cast.commandError && device?.upnpError ? ` (UPnP ${device.upnpError})` : ""}
            </span>
          </div>
        )}

        <div className="flex max-w-full flex-wrap items-center justify-center gap-2">
          {catchupTitle && (
            <button type="button" className={ACTION_BUTTON_CLASS} onClick={onGoLive} disabled={isRestoring}>
              {t("goLive")}
            </button>
          )}
          {channel && channel.sources.length > 1 && (
            <select
              aria-label={t("source")}
              value={activeSourceIndex}
              disabled={isRestoring}
              onChange={(event) => onSourceChange(Number(event.target.value))}
              className="min-h-10 max-w-32 cursor-pointer truncate rounded-full border border-blue-100/20 bg-slate-800 px-3 text-sm text-white"
            >
              {channel.sources.map((source, index) => (
                <option
                  key={source.url}
                  value={index}
                  disabled={!!catchupTitle && !(source.catchup && source.catchupSource)}
                >
                  {source.label || `${t("source")} ${index + 1}`}
                </option>
              ))}
            </select>
          )}
          {isActive ? (
            <button
              type="button"
              className={ACTION_BUTTON_CLASS}
              disabled={isRestoring || device?.state === "stopping"}
              onClick={cast.stop}
            >
              <Square className="h-4 w-4" aria-hidden="true" />
              {t("castStop")}
            </button>
          ) : (
            <button type="button" className={ACTION_BUTTON_CLASS} onClick={cast.restart}>
              <RefreshCw className="h-4 w-4" aria-hidden="true" />
              {t("castRestart")}
            </button>
          )}
          <button
            type="button"
            className={ACTION_BUTTON_CLASS}
            disabled={device?.state === "stopping"}
            onClick={cast.playHere}
          >
            <Smartphone className="h-4 w-4" aria-hidden="true" />
            {t("castPlayHere")}
          </button>
        </div>
      </div>
    </section>
  );
}
