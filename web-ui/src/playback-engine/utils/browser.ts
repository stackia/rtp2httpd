// Browser differences in codec handling. Demuxing and remuxing run in the worker, so this can't use
// lib/platform.ts, which reads the page.
const ua = globalThis.navigator?.userAgent.toLowerCase() ?? "";

/** Firefox — the only browser supporting 'audio/mp4; codecs="mp3"'. */
export const isFirefox = ua.includes("firefox");

export const isAndroid = ua.includes("android");
