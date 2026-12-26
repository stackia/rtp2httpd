import { getRuntimeLogLevel } from "../../lib/runtime-config";

const MAX_LOG_LEVEL = 4;

function normalizeLogLevel(value: number | undefined): number {
  return value !== undefined && Number.isFinite(value)
    ? Math.max(0, Math.min(MAX_LOG_LEVEL, Math.trunc(value)))
    : MAX_LOG_LEVEL;
}

let logLevel = normalizeLogLevel(getRuntimeLogLevel());

function createLogFunction(level: number, method: "error" | "warn" | "info" | "log") {
  return (tag: string, ...args: unknown[]): void => {
    if (logLevel >= level) {
      console[method](`[${tag}] >`, ...args);
    }
  };
}

const Log = {
  /** Returns the level that is in effect, which is always valid. */
  setLogLevel(value: number | undefined): number {
    logLevel = normalizeLogLevel(value);
    return logLevel;
  },
  e: createLogFunction(1, "error"),
  w: createLogFunction(2, "warn"),
  i: createLogFunction(3, "info"),
  v: createLogFunction(4, "log"),
};

export default Log;
