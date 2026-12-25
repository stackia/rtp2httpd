const ua = self.navigator?.userAgent.toLowerCase() ?? "";

/** Firefox — the only browser supporting 'audio/mp4; codecs="mp3"'. */
export const isFirefox = ua.includes("firefox");
