import { useCallback, useEffect, useEffectEvent, useRef, useState } from "react";
import {
  type CastDevice,
  CastError,
  type CastSelection,
  castApi,
  castTimeline,
  isCastActive,
  sameCast,
} from "../lib/cast";
import { getCastTarget, saveCastTarget } from "../lib/player-storage";
import { isCastEnabled } from "../lib/runtime-config";

export interface CastTarget {
  id: string;
  name: string;
}

const POLL_INTERVAL_MS = 1500;
const POLL_BUSY_MS = 250;
/** Zapping through channels sends only the one it ends on. */
const CHANNEL_CHANGE_DELAY_MS = 400;

interface UseCastOptions {
  /** Source selected in the page, as known to the server; null if there is none. */
  sourcePath: string | null;
  catchup: string;
  /** Freeze the local playback position when the user chooses a device. */
  onHandoff: () => string;
  onResume: (position: Date) => void;
  /** The playlist is loaded, so sourcePath reflects a real selection. */
  ready: boolean;
  /**
   * The device plays another channel than the page selected: another viewer changed it.
   * @returns Whether the page could follow
   */
  onRemoteSource: (selection: CastSelection) => boolean;
}

/**
 * Casting to a DLNA device. While `target` is set the page must not play anything
 * itself. The device keeps playing when the page closes; a page opened later picks
 * the session up again.
 */
export function useCast({ sourcePath, catchup, onHandoff, onResume, ready, onRemoteSource }: UseCastOptions) {
  const [enabled] = useState(isCastEnabled);
  const [target, setTarget] = useState<CastTarget | null>(() => (enabled ? getCastTarget() : null));
  /** A target from an earlier visit, until its device turns out to be still playing. */
  const [isRestoring, setIsRestoring] = useState(target !== null);
  /** Waiting for the device to stop before the page plays again. */
  const [isLeaving, setIsLeaving] = useState(false);
  const [isPickerOpen, setIsPickerOpen] = useState(false);
  const [devices, setDevices] = useState<CastDevice[]>([]);
  const [isSearching, setIsSearching] = useState(false);
  const [listError, setListError] = useState<string | null>(null);
  /** Failure of the latest command; errors at the device are part of its state. */
  const [commandError, setCommandError] = useState<string | null>(null);

  /** Source the device was last told to play, or was found playing. */
  const requestedSourceRef = useRef<CastSelection | null>(null);
  /** Selection to leave alone, because the page could not follow the device. */
  const ignoredSourceRef = useRef<CastSelection | null>(null);
  /** Bumped around every command, so a status requested before it is not mistaken for its result. */
  const commandGenRef = useRef(0);
  const pendingCommandsRef = useRef(0);
  const resumeRef = useRef<Date | null>(null);

  const device = target ? (devices.find((item) => item.id === target.id) ?? null) : null;

  const changeTarget = useCallback((next: CastTarget | null) => {
    resumeRef.current = null;
    saveCastTarget(next);
    setTarget(next);
    setIsRestoring(false);
    setIsLeaving(false);
    setCommandError(null);
    requestedSourceRef.current = null;
    ignoredSourceRef.current = null;
  }, []);

  const followDevice = useEffectEvent((current: CastSelection) => {
    requestedSourceRef.current = current;
    ignoredSourceRef.current = null;
    const selected = sourcePath ? { source: sourcePath, catchup } : null;
    if (!sameCast(current, selected) && !onRemoteSource(current)) ignoredSourceRef.current = selected;
  });

  const refresh = useEffectEvent(async () => {
    const generation = commandGenRef.current;
    try {
      const status = await castApi.status();
      if (generation !== commandGenRef.current || pendingCommandsRef.current > 0) return;
      setDevices(status.devices);
      setIsSearching(status.searching);
      setListError(null);
      if (!target) return;

      const current = status.devices.find((item) => item.id === target.id);
      const isActive = current !== undefined && isCastActive(current.state);
      if (isRestoring) {
        // Playlist first: the page has to follow the device, not the other way round
        if (isActive && !ready) return;
        if (isActive) {
          setIsRestoring(false);
          followDevice(current);
        } else if (current || !status.searching) {
          changeTarget(null);
        }
      } else if (isLeaving) {
        // An unanswered stop could leave the device playing next to the page, so say so first
        if (current?.error === "stop_failed") setIsLeaving(false);
        else if (!isActive) {
          if (resumeRef.current) onResume(resumeRef.current);
          changeTarget(null);
        }
      } else if (isActive && current.source && !sameCast(current, requestedSourceRef.current)) {
        followDevice(current);
      }
    } catch (error) {
      if (generation !== commandGenRef.current) return;
      const code = error instanceof CastError ? error.code : "network";
      setListError(code);
      if (isRestoring) changeTarget(null);
    }
  });

  const isPolling = target !== null || isPickerOpen;
  const pollInterval =
    device?.state === "connecting" || device?.state === "buffering" || device?.state === "stopping"
      ? POLL_BUSY_MS
      : device?.state === "playing" && device.catchup
        ? 1000
        : POLL_INTERVAL_MS;
  useEffect(() => {
    if (!isPolling) return;
    let timer = 0;
    let isStopped = false;
    const poll = async () => {
      if (!document.hidden) await refresh();
      if (!isStopped) timer = window.setTimeout(poll, pollInterval);
    };
    void poll();
    return () => {
      isStopped = true;
      window.clearTimeout(timer);
    };
  }, [isPolling, pollInterval]);

  /** @returns Whether the server accepted the command */
  const runCommand = useCallback(async (command: () => Promise<unknown>): Promise<boolean> => {
    commandGenRef.current++;
    pendingCommandsRef.current++;
    setCommandError(null);
    try {
      await command();
      return true;
    } catch (error) {
      setCommandError(error instanceof CastError ? error.code : "network");
      return false;
    } finally {
      commandGenRef.current++;
      pendingCommandsRef.current--;
    }
  }, []);

  const search = useCallback(async () => {
    setIsSearching(true);
    try {
      await castApi.search();
    } catch (error) {
      setIsSearching(false);
      setListError(error instanceof CastError ? error.code : "network");
    }
  }, []);

  const openPicker = useCallback(() => {
    setListError(null);
    setIsPickerOpen(true);
    void search();
  }, [search]);
  const closePicker = useCallback(() => setIsPickerOpen(false), []);

  const play = useCallback(
    (deviceId: string, selection: CastSelection) => {
      requestedSourceRef.current = selection;
      ignoredSourceRef.current = null;
      setIsLeaving(false);
      setDevices((items) =>
        items.map((item) =>
          item.id === deviceId ? { ...item, state: "connecting", elapsedMs: 0, ...selection, error: "" } : item,
        ),
      );
      return runCommand(() => castApi.play(deviceId, selection));
    },
    [runCommand],
  );

  const stopDevice = useCallback(
    (deviceId: string) => {
      setDevices((items) => items.map((item) => (item.id === deviceId ? { ...item, state: "stopping" } : item)));
      return runCommand(() => castApi.stop(deviceId));
    },
    [runCommand],
  );

  /** Hand the selected channel to a device. A device cast to before is stopped. */
  const start = useCallback(
    (next: CastDevice) => {
      if (target && target.id !== next.id && device && isCastActive(device.state)) void stopDevice(target.id);
      changeTarget({ id: next.id, name: next.name });
      setIsPickerOpen(false);
      if (sourcePath) void play(next.id, { source: sourcePath, catchup: target ? catchup : onHandoff() });
      else setCommandError("unknown_source");
    },
    [target, device, stopDevice, changeTarget, sourcePath, catchup, onHandoff, play],
  );

  /** Send the selected channel again after the device stopped or failed. */
  const restart = useCallback(() => {
    if (target && sourcePath) void play(target.id, { source: sourcePath, catchup });
  }, [target, sourcePath, catchup, play]);

  /** Stop the device but stay in cast mode, so that the page does not start playing by itself. */
  const stop = useCallback(() => {
    // Suppress a seek or channel change still waiting for its debounce timer.
    ignoredSourceRef.current = sourcePath ? { source: sourcePath, catchup } : null;
    if (target) void stopDevice(target.id);
  }, [target, sourcePath, catchup, stopDevice]);

  /** Leave cast mode for playback in the page, once the device has stopped. */
  const playHere = useCallback(async () => {
    if (!target) return;
    ignoredSourceRef.current = sourcePath ? { source: sourcePath, catchup } : null;
    if (!device || !isCastActive(device.state)) changeTarget(null);
    else {
      const timeline = castTimeline(device.catchup, device.elapsedMs ?? 0);
      resumeRef.current =
        timeline && device.source === sourcePath && device.catchup === catchup
          ? new Date(Math.min(timeline.end - 1, timeline.position) * 1000)
          : null;
      if (await stopDevice(target.id)) setIsLeaving(true);
    }
  }, [target, device, stopDevice, changeTarget, sourcePath, catchup]);

  // Zapping in the page changes the channel at the device
  const deviceId = target?.id;
  useEffect(() => {
    if (!deviceId || isRestoring || !sourcePath) return;
    const timer = window.setTimeout(() => {
      const selection = { source: sourcePath, catchup };
      if (sameCast(selection, requestedSourceRef.current) || sameCast(selection, ignoredSourceRef.current)) return;
      void play(deviceId, selection);
    }, CHANNEL_CHANGE_DELAY_MS);
    return () => window.clearTimeout(timer);
  }, [deviceId, isRestoring, sourcePath, catchup, play]);

  return {
    enabled,
    target,
    device,
    devices,
    isRestoring,
    isSearching,
    isPickerOpen,
    listError,
    commandError,
    openPicker,
    closePicker,
    search,
    start,
    restart,
    stop,
    playHere,
  };
}

export type Cast = ReturnType<typeof useCast>;
