/**
 * Platform detection helpers for the web player UI.
 */

/** Detect iOS and iPadOS devices for player defaults and platform workarounds. */
export function isIOS(): boolean {
  return document.documentElement.dataset.playerPlatform === "ios";
}

/** Whether the player is running as an installed PWA / home-screen app.
 *
 * Reads the tag that `player.html` sets from `navigator.standalone` /
 * `(display-mode: standalone)` before React boots.
 */
export function isStandalonePlayer(): boolean {
  return document.documentElement.dataset.playerStandalone === "true";
}

/** Detect LG TV browsers that should use the platform-native media pipeline. */
export function isLGWebOS(): boolean {
  return document.documentElement.dataset.playerPlatform === "lg-webos";
}

/** Whether the current browser is a desktop-class device eligible for MSE video processing. */
export function isDesktopDevice(): boolean {
  return document.documentElement.dataset.playerPlatform === "desktop";
}

export type DesktopOS = "windows" | "macos";

/** Desktop operating system for OS-specific guidance, or null when not a recognised desktop. */
export function getDesktopOS(): DesktopOS | null {
  if (!isDesktopDevice()) return null;
  const platform = (navigator.userAgentData?.platform || navigator.platform || "").toLowerCase();
  const ua = navigator.userAgent.toLowerCase();
  if (platform.startsWith("win") || ua.includes("windows nt")) return "windows";
  if (platform.startsWith("mac") || ua.includes("mac os x")) return "macos";
  return null;
}

/**
 * Whether `HTMLMediaElement.volume` actually affects playback.
 *
 * iOS and iPadOS ignore volume writes because the level belongs to the hardware buttons;
 * `muted` stays settable, so muting still works. Feature-detecting this does not work:
 * assigning to a detached element's `volume` reads the value back unchanged, so a probe
 * reports support that playback then does not honour. Hence the UA check, reusing the
 * platform tag that `player.html` sets — it also covers iOS-wrapped browsers (CriOS,
 * FxiOS, ...) and iPadOS reporting itself as MacIntel.
 */
export function isVolumeControlSupported(): boolean {
  return !isIOS();
}

/**
 * Whether fullscreen should use the video element's native player (`webkitEnterFullscreen`).
 *
 * iPhone has no standard Fullscreen API for page elements; iPad does, so it is not included.
 * The UA check is deliberate: it was kept after testing the alternatives.
 */
export function usesNativeVideoFullscreen(): boolean {
  return /iPhone|iPod/.test(navigator.userAgent);
}
