import { Activity, Gauge, Layers, Users } from "lucide-react";
import {
  StrictMode,
  startTransition,
  useCallback,
  useDeferredValue,
  useEffect,
  useMemo,
  useRef,
  useState,
} from "react";
import { createRoot } from "react-dom/client";
import { PlayerToast, usePlayerToast } from "../components/player/player-toast";
import { ConnectionsSection } from "../components/status/connections-section";
import { LogsSection } from "../components/status/logs-section";
import { ServiceControlSection } from "../components/status/service-control-section";
import { StatusHeader } from "../components/status/status-header";
import { SummaryStats } from "../components/status/summary-stats";
import { WorkersSection } from "../components/status/workers-section";
import { useBandwidthUnit } from "../hooks/use-bandwidth-unit";
import { useLocale } from "../hooks/use-locale";
import { useSse } from "../hooks/use-sse";
import { useStatusApi } from "../hooks/use-status-api";
import { useStatusTranslation } from "../hooks/use-status-translation";
import { useTheme } from "../hooks/use-theme";
import { formatBandwidth, formatBytes, formatDuration } from "../lib/format";
import type { Locale } from "../lib/locale";
import { mergeClients } from "../lib/status";
import { buildAppPath, NO_EXTERNAL_M3U_OR_EPG_ERROR } from "../lib/url";
import type { ClientRow, LogEntry, StatusPayload } from "../types";
import type { ConnectionState } from "../types/ui";

const LOG_LEVELS: Array<{ value: number; label: string }> = [
  { value: 0, label: "FATAL" },
  { value: 1, label: "ERROR" },
  { value: 2, label: "WARN" },
  { value: 3, label: "INFO" },
  { value: 4, label: "DEBUG" },
];

const LOG_LEVEL_OPTIONS = LOG_LEVELS.map((level) => ({ value: String(level.value), label: level.label }));
const EMPTY_WORKERS: NonNullable<StatusPayload["workers"]> = [];

const MAX_LOG_ENTRIES = 500;
const MIN_RELOAD_ANIMATION_MS = 600;
const RELOAD_M3U_MISSING_POLL_DELAYS_MS = [150, 200, 250, 300, 350, 400, 400, 500, 500, 500, 500, 500];
const RELOAD_M3U_REFRESH_POLL_DELAYS_MS = [150, 200, 250, 300, 300, 300];

interface ReloadLogWatch {
  afterLogTimestamp: number;
  failed: boolean;
  m3uSucceeded: boolean;
  epgExpected: boolean;
  epgSucceeded: boolean;
}

function sleep(ms: number): Promise<void> {
  return new Promise((resolve) => window.setTimeout(resolve, ms));
}

async function waitRemainingAnimation(startedAt: number): Promise<void> {
  const remaining = MIN_RELOAD_ANIMATION_MS - (Date.now() - startedAt);
  if (remaining > 0) {
    await sleep(remaining);
  }
}

async function probePlaylist(): Promise<{ ok: boolean; etag: string | null }> {
  try {
    const response = await fetch(buildAppPath("/playlist.m3u"), { cache: "no-store" });
    if (!response.ok) {
      return { ok: false, etag: null };
    }
    const content = await response.text();
    return {
      ok: content.includes("#EXTINF:"),
      etag: response.headers.get("etag"),
    };
  } catch {
    return { ok: false, etag: null };
  }
}

function StatusPage() {
  const { locale, setLocale } = useLocale("rtp2httpd-status-locale");
  const t = useStatusTranslation(locale);

  const { theme, setTheme } = useTheme("rtp2httpd-status-theme");
  const { bandwidthUnit, setBandwidthUnit } = useBandwidthUnit("rtp2httpd-status-bandwidth-unit");
  const { disconnectClient, setLogLevel, clearLogs, reloadConfig, reloadM3u, restartWorkers } = useStatusApi();
  const { toast, showToast } = usePlayerToast();
  const reloadLogWatchRef = useRef<ReloadLogWatch | null>(null);
  const latestLogTimestampRef = useRef(0);
  const isMountedRef = useRef(true);

  useEffect(() => {
    isMountedRef.current = true;
    return () => {
      isMountedRef.current = false;
    };
  }, []);

  const handlePayload = useCallback((incoming: StatusPayload) => {
    setPayload(incoming);
    setClientsMap((previous) => mergeClients(previous, incoming.clients));
    setLastUpdated(new Date().toLocaleTimeString());

    if (incoming.logs.length > 0) {
      const lastTimestamp = incoming.logs[incoming.logs.length - 1].timestamp;
      if (lastTimestamp > latestLogTimestampRef.current) {
        latestLogTimestampRef.current = lastTimestamp;
      }
    }

    const watch = reloadLogWatchRef.current;
    if (watch && incoming.logsMode !== "none" && incoming.logs.length > 0) {
      for (const entry of incoming.logs) {
        if (incoming.logsMode === "full" && entry.timestamp <= watch.afterLogTimestamp) {
          continue;
        }
        if (
          entry.message.includes("Async external M3U fetch failed") ||
          entry.message.includes("EPG fetch failed") ||
          entry.message.includes("no external M3U or EPG URL is configured")
        ) {
          watch.failed = true;
        }
        if (
          entry.message.includes("Found EPG URL in M3U header") ||
          entry.message.includes("Starting async EPG fetch")
        ) {
          watch.epgExpected = true;
        }
        if (entry.message.includes("External M3U reloaded successfully")) {
          watch.m3uSucceeded = true;
        }
        if (entry.message.includes("EPG data cached:")) {
          watch.epgSucceeded = true;
        }
      }
    }

    setLogs((prev) => {
      if (incoming.logsMode === "full") {
        return incoming.logs.slice(-MAX_LOG_ENTRIES);
      }
      if (incoming.logsMode === "incremental" && incoming.logs.length > 0) {
        const merged = [...prev, ...incoming.logs];
        return merged.slice(-MAX_LOG_ENTRIES);
      }
      return prev;
    });
  }, []);

  const [connectionState, setConnectionState] = useState<ConnectionState>("reconnecting");
  const [payload, setPayload] = useState<StatusPayload | null>(null);
  const [clientsMap, setClientsMap] = useState<Map<string, ClientRow>>(new Map());
  const [logs, setLogs] = useState<LogEntry[]>([]);
  const [showDisconnected, setShowDisconnected] = useState(false);
  const [disconnectingIds, setDisconnectingIds] = useState<Set<string>>(new Set());
  const [lastUpdated, setLastUpdated] = useState<string>("--");

  useSse(handlePayload, setConnectionState);

  const clients = useMemo(() => {
    const values = Array.from(clientsMap.values());
    values.sort((a, b) => {
      if (a.isDisconnected !== b.isDisconnected) {
        return a.isDisconnected ? 1 : -1;
      }
      return b.lastSeen - a.lastSeen;
    });
    return showDisconnected ? values : values.filter((client) => !client.isDisconnected);
  }, [clientsMap, showDisconnected]);
  const deferredClients = useDeferredValue(clients);
  const deferredLogs = useDeferredValue(logs);
  const workers = payload?.workers ?? EMPTY_WORKERS;
  const deferredWorkers = useDeferredValue(workers);

  const handleLocaleChange = useCallback(
    (nextLocale: Locale) => {
      startTransition(() => setLocale(nextLocale));
    },
    [setLocale],
  );

  const handleThemeChange = useCallback(
    (nextTheme: Parameters<typeof setTheme>[0]) => {
      startTransition(() => setTheme(nextTheme));
    },
    [setTheme],
  );

  const handleDisconnect = useCallback(
    async (clientId: string) => {
      setDisconnectingIds((prev) => new Set(prev).add(clientId));
      try {
        await disconnectClient(clientId);
      } catch (error) {
        window.alert(`Failed to disconnect client: ${error}`);
      } finally {
        setDisconnectingIds((prev) => {
          const next = new Set(prev);
          next.delete(clientId);
          return next;
        });
      }
    },
    [disconnectClient],
  );

  const handleLogLevelChange = useCallback(
    async (nextLevel: string) => {
      try {
        await setLogLevel(nextLevel);
      } catch (error) {
        window.alert(`Failed to change log level: ${error}`);
      }
    },
    [setLogLevel],
  );

  const handleClearLogs = useCallback(async () => {
    try {
      await clearLogs();
      setLogs([]);
    } catch (error) {
      window.alert(`Failed to clear logs: ${error}`);
    }
  }, [clearLogs]);

  const handleReloadM3u = useCallback(async () => {
    const startedAt = Date.now();
    const initialPlaylist = await probePlaylist();
    const watch: ReloadLogWatch = {
      afterLogTimestamp: latestLogTimestampRef.current,
      failed: false,
      m3uSucceeded: false,
      epgExpected: false,
      epgSucceeded: false,
    };
    reloadLogWatchRef.current = watch;

    try {
      try {
        await reloadM3u();
      } catch (error) {
        await waitRemainingAnimation(startedAt);
        if (!isMountedRef.current) return;
        const rawMessage = error instanceof Error ? error.message : String(error);
        const message =
          rawMessage === NO_EXTERNAL_M3U_OR_EPG_ERROR
            ? t("noExternalM3uOrEpg")
            : `${t("reloadM3uFailed")}: ${rawMessage}`;
        showToast(message, "error");
        return;
      }

      const pollDelays = initialPlaylist.ok ? RELOAD_M3U_REFRESH_POLL_DELAYS_MS : RELOAD_M3U_MISSING_POLL_DELAYS_MS;
      let latestPlaylistOk = initialPlaylist.ok;

      for (const delayMs of pollDelays) {
        await sleep(delayMs);
        if (!isMountedRef.current) return;

        if (watch.failed) {
          await waitRemainingAnimation(startedAt);
          if (isMountedRef.current) {
            showToast(t("reloadM3uFailedCheckLogs"), "error");
          }
          return;
        }

        const current = await probePlaylist();
        if (!isMountedRef.current) return;
        latestPlaylistOk = current.ok;

        if (watch.failed) {
          await waitRemainingAnimation(startedAt);
          if (isMountedRef.current) {
            showToast(t("reloadM3uFailedCheckLogs"), "error");
          }
          return;
        }

        const logsConfirmedDone =
          (watch.m3uSucceeded && (!watch.epgExpected || watch.epgSucceeded)) ||
          (!watch.m3uSucceeded && watch.epgSucceeded);
        const playlistBecameReady = !initialPlaylist.ok && current.ok && !watch.epgExpected;
        const playlistUpdated =
          initialPlaylist.ok &&
          current.ok &&
          initialPlaylist.etag !== null &&
          current.etag !== null &&
          current.etag !== initialPlaylist.etag &&
          !watch.epgExpected;

        if (logsConfirmedDone || playlistBecameReady || playlistUpdated) {
          await waitRemainingAnimation(startedAt);
          if (!isMountedRef.current) return;
          if (watch.failed) {
            showToast(t("reloadM3uFailedCheckLogs"), "error");
          } else {
            showToast(t("reloadM3uSuccess"));
          }
          return;
        }
      }

      await waitRemainingAnimation(startedAt);
      if (!isMountedRef.current) return;
      if (watch.failed) {
        showToast(t("reloadM3uFailedCheckLogs"), "error");
      } else if (!latestPlaylistOk && !watch.epgSucceeded) {
        showToast(t("reloadM3uPending"), "error");
      } else {
        showToast(t("reloadM3uSuccess"));
      }
    } finally {
      if (reloadLogWatchRef.current === watch) {
        reloadLogWatchRef.current = null;
      }
    }
  }, [reloadM3u, showToast, t]);

  const handleReloadConfig = useCallback(async () => {
    try {
      await reloadConfig();
    } catch (error) {
      window.alert(`Failed to reload config: ${error}`);
    }
  }, [reloadConfig]);

  const handleRestartWorkers = useCallback(async () => {
    try {
      await restartWorkers();
    } catch (error) {
      window.alert(`Failed to restart workers: ${error}`);
    }
  }, [restartWorkers]);

  const uptime = payload ? formatDuration(payload.uptimeMs) : "--";

  const totalBandwidthDisplay = payload ? formatBandwidth(payload.totalBandwidth, bandwidthUnit) : "--";
  const totalTrafficDisplay = payload ? formatBytes(payload.totalBytesSent) : "--";
  const totalClients = payload ? payload.totalClients : 0;
  const maxClientsDisplay = payload ? String(payload.maxClients) : "--";
  const logLevelValue = payload ? String(payload.currentLogLevel) : undefined;

  const statusLabel = useMemo(() => {
    switch (connectionState) {
      case "connected":
        return t("connected");
      case "reconnecting":
        return t("reconnecting");
      default:
        return t("disconnected");
    }
  }, [connectionState, t]);

  const statusAccent =
    connectionState === "connected"
      ? "border-emerald-500/25 bg-emerald-500/10 text-emerald-700 shadow-[0_0_24px_-12px_rgba(16,185,129,0.85)] dark:text-emerald-300"
      : connectionState === "reconnecting"
        ? "border-amber-500/25 bg-amber-500/10 text-amber-700 shadow-[0_0_24px_-12px_rgba(245,158,11,0.8)] dark:text-amber-300"
        : "border-rose-500/25 bg-rose-500/10 text-rose-700 shadow-[0_0_24px_-12px_rgba(244,63,94,0.8)] dark:text-rose-300";

  const stats = useMemo(
    () => [
      {
        title: t("totalClients"),
        value: totalClients.toString(),
        icon: Users,
        tone: "violet" as const,
      },
      {
        title: t("totalBandwidth"),
        value: totalBandwidthDisplay,
        icon: Activity,
        tone: "emerald" as const,
      },
      {
        title: t("totalTraffic"),
        value: totalTrafficDisplay,
        icon: Layers,
        tone: "sky" as const,
      },
      {
        title: t("maxClients"),
        value: maxClientsDisplay,
        icon: Gauge,
        tone: "amber" as const,
      },
    ],
    [t, totalClients, totalBandwidthDisplay, totalTrafficDisplay, maxClientsDisplay],
  );

  return (
    <>
      <title>{t("title")}</title>
      <div className="relative isolate min-h-screen overflow-x-hidden bg-background bg-[radial-gradient(circle_at_8%_-8%,hsl(252_92%_72%/0.2),transparent_34rem),radial-gradient(circle_at_96%_2%,hsl(190_96%_60%/0.14),transparent_30rem),linear-gradient(180deg,hsl(226_56%_98%/0.68),hsl(var(--background))_28rem)] bg-fixed pb-12 dark:bg-[radial-gradient(circle_at_8%_-10%,hsl(252_92%_66%/0.18),transparent_36rem),radial-gradient(circle_at_94%_0%,hsl(190_96%_52%/0.11),transparent_32rem),linear-gradient(180deg,hsl(231_48%_9%/0.8),hsl(var(--background))_30rem)] max-md:bg-scroll">
        <div className="relative z-10 mx-auto flex w-full flex-col gap-4 p-3 sm:gap-6 sm:p-6">
          <StatusHeader
            statusAccent={statusAccent}
            statusLabel={statusLabel}
            lastUpdated={lastUpdated}
            uptime={uptime}
            version={payload?.version ?? "--"}
            locale={locale}
            onLocaleChange={handleLocaleChange}
            theme={theme}
            onThemeChange={handleThemeChange}
            bandwidthUnit={bandwidthUnit}
            onBandwidthUnitChange={setBandwidthUnit}
          />

          <SummaryStats stats={stats} />

          <ConnectionsSection
            clients={deferredClients}
            locale={locale}
            showDisconnected={showDisconnected}
            onShowDisconnectedChange={setShowDisconnected}
            disconnectingIds={disconnectingIds}
            onDisconnect={handleDisconnect}
            bandwidthUnit={bandwidthUnit}
          />

          <WorkersSection workers={deferredWorkers} locale={locale} bandwidthUnit={bandwidthUnit} />

          <LogsSection
            logs={deferredLogs}
            options={LOG_LEVEL_OPTIONS}
            logLevelValue={logLevelValue}
            onLogLevelChange={handleLogLevelChange}
            disabled={!logLevelValue}
            locale={locale}
          />

          <ServiceControlSection
            onReloadM3u={handleReloadM3u}
            onReloadConfig={handleReloadConfig}
            onRestartWorkers={handleRestartWorkers}
            onClearLogs={handleClearLogs}
            disabled={connectionState !== "connected"}
            locale={locale}
          />
        </div>
        <PlayerToast toast={toast} position="fixed" />
      </div>
    </>
  );
}

// Mount the app
createRoot(document.getElementById("root") as HTMLElement).render(
  <StrictMode>
    <StatusPage />
  </StrictMode>,
);
