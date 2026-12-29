import { clsx } from "clsx";
import { RefreshCw, Tv, X } from "lucide-react";
import { useEffect, useRef } from "react";
import type { Cast } from "../../hooks/use-cast";
import { usePlayerTranslation } from "../../hooks/use-player-translation";
import { getCastErrorKey, isCastActive } from "../../lib/cast";
import type { Locale } from "../../lib/locale";

interface CastPickerProps {
  cast: Cast;
  locale: Locale;
}

const ICON_BUTTON_CLASS =
  "player-performance-motion flex size-10 cursor-pointer items-center justify-center rounded-xl text-slate-500 transition-colors hover:bg-blue-400/10 hover:text-blue-700 disabled:cursor-default dark:text-slate-400 dark:hover:text-blue-200";

/** Choice of the device to cast to: a sheet at the bottom on phones, a dialog in the split layout. */
export function CastPicker({ cast, locale }: CastPickerProps) {
  const t = usePlayerTranslation(locale);
  const dialogRef = useRef<HTMLDivElement>(null);
  const { closePicker, devices, isSearching, listError } = cast;

  useEffect(() => {
    const previousFocus = document.activeElement;
    dialogRef.current?.focus();

    const handleKeyDown = (event: KeyboardEvent) => {
      // Keys belong to the dialog; the player behind it would zap or seek
      event.stopPropagation();
      if (event.key === "Escape") closePicker();
    };
    window.addEventListener("keydown", handleKeyDown, true);
    return () => {
      window.removeEventListener("keydown", handleKeyDown, true);
      if (previousFocus instanceof HTMLElement) previousFocus.focus();
    };
  }, [closePicker]);

  return (
    <div className="absolute inset-0 z-[70] flex items-end justify-center split:items-center">
      <button
        type="button"
        tabIndex={-1}
        aria-label={t("dismiss")}
        className="absolute inset-0 cursor-default bg-slate-950/55"
        onClick={closePicker}
      />
      <div
        ref={dialogRef}
        role="dialog"
        aria-modal="true"
        aria-label={t("castPickDevice")}
        tabIndex={-1}
        className="player-performance-panel-background player-performance-effect player-performance-gradient relative flex max-h-[80%] w-full max-w-md flex-col rounded-t-3xl border border-blue-900/12 bg-[linear-gradient(145deg,rgba(255,255,255,0.98),rgba(238,242,255,0.97))] pr-[env(safe-area-inset-right)] pb-[env(safe-area-inset-bottom)] pl-[env(safe-area-inset-left)] text-foreground shadow-[0_20px_55px_rgba(30,64,175,0.18)] outline-none! dark:border-blue-100/15 dark:bg-[linear-gradient(145deg,rgba(7,20,43,0.98),rgba(26,24,72,0.97))] dark:shadow-[0_22px_60px_rgba(1,7,24,0.62)] split:rounded-3xl split:p-0"
      >
        <div className="flex shrink-0 items-center gap-1 pt-3 pr-3 pb-1 pl-5">
          <h2 className="min-w-0 flex-1 truncate font-semibold text-base">{t("castPickDevice")}</h2>
          <button
            type="button"
            className={ICON_BUTTON_CLASS}
            title={t("castSearchAgain")}
            disabled={isSearching}
            onClick={cast.search}
          >
            <RefreshCw
              className={clsx("h-5 w-5", isSearching && "player-performance-loading-spinner animate-spin")}
              aria-hidden="true"
            />
          </button>
          <button type="button" className={ICON_BUTTON_CLASS} title={t("dismiss")} onClick={closePicker}>
            <X className="h-5 w-5" aria-hidden="true" />
          </button>
        </div>

        <div className="min-h-32 overflow-y-auto px-3 pb-2" aria-live="polite">
          {devices.map((device) => {
            const isTarget = device.id === cast.target?.id;
            return (
              <button
                type="button"
                key={device.id}
                onClick={() => cast.start(device)}
                className={clsx(
                  "player-performance-motion flex min-h-14 w-full cursor-pointer items-center gap-3 rounded-2xl px-3 py-2 text-left transition-colors",
                  isTarget ? "bg-blue-500/12" : "hover:bg-blue-400/10",
                )}
              >
                <Tv className="h-6 w-6 shrink-0 text-blue-600 dark:text-blue-300" aria-hidden="true" />
                <span className="min-w-0 flex-1">
                  <span className="block truncate font-medium text-sm">{device.name}</span>
                  {(isCastActive(device.state) ? device.title : device.model) && (
                    <span className="block truncate text-muted-foreground text-xs">
                      {isCastActive(device.state) ? device.title : device.model}
                    </span>
                  )}
                </span>
                {(isTarget || isCastActive(device.state)) && (
                  <span className="shrink-0 rounded-full bg-blue-500/12 px-2 py-0.5 font-medium text-blue-700 text-xs dark:text-blue-200">
                    {isTarget ? t("castConnected") : t("castInUse")}
                  </span>
                )}
              </button>
            );
          })}

          {devices.length === 0 && (
            <div className="flex min-h-28 flex-col items-center justify-center gap-1 px-4 text-center text-sm">
              {listError ? (
                <span className="text-rose-600 dark:text-rose-300">{t(getCastErrorKey(listError))}</span>
              ) : isSearching ? (
                <span className="text-muted-foreground">{t("castSearching")}</span>
              ) : (
                <>
                  <span className="font-medium">{t("castNoDevices")}</span>
                  <span className="text-pretty text-muted-foreground text-xs leading-5">{t("castNoDevicesHint")}</span>
                </>
              )}
            </div>
          )}
        </div>

        <p className="shrink-0 text-pretty border-blue-900/10 border-t px-5 py-3 text-muted-foreground text-xs leading-5 dark:border-blue-100/10">
          {t("castPickHint")}
        </p>
      </div>
    </div>
  );
}
