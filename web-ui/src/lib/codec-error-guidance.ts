import type { TranslationKey } from "../i18n/player";
import type { DesktopOS } from "./platform";

/** Microsoft's "HEVC Video Extensions" listing in the Microsoft Store. */
export const HEVC_VIDEO_EXTENSION_URL = "https://apps.microsoft.com/detail/9nmzlz57r3t7";

export interface CodecErrorGuidance {
  messageKey: TranslationKey;
  suggestionKey: TranslationKey;
  link?: { href: string; labelKey: TranslationKey };
}

/** Whether a codecs string (possibly a comma-separated muxed list) contains HEVC. */
export function isHevcCodec(codec: string | undefined): boolean {
  return !!codec && /(^|,)\s*(hvc1|hev1)(\.|$)/i.test(codec);
}

/**
 * Pick user-facing guidance for a video codec the browser cannot decode.
 *
 * HEVC gets dedicated advice because it is by far the most common cause: Windows
 * browsers that decode through Media Foundation need the Store extension, and most
 * other failures come down to missing hardware decoding.
 */
export function getCodecErrorGuidance(codec: string | undefined, desktopOS: DesktopOS | null): CodecErrorGuidance {
  if (!isHevcCodec(codec)) {
    return { messageKey: "codecError", suggestionKey: "codecSuggestion" };
  }
  if (desktopOS === "windows") {
    return {
      messageKey: "hevcCodecError",
      suggestionKey: "hevcWindowsSuggestion",
      link: { href: HEVC_VIDEO_EXTENSION_URL, labelKey: "hevcExtensionLink" },
    };
  }
  if (desktopOS === "macos") {
    return { messageKey: "hevcCodecError", suggestionKey: "hevcMacSuggestion" };
  }
  return { messageKey: "hevcCodecError", suggestionKey: "hevcSuggestion" };
}
