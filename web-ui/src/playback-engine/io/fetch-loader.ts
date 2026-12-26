import { type LoaderErrorDetail, PlayerErrors } from "../errors";
import { concatBytes } from "../utils/bytes";
import Log from "../utils/logger";

/** Applied to all media and playlist requests. */
export const REFERRER_POLICY: ReferrerPolicy = "no-referrer-when-downgrade";

export interface LoaderErrorInfo {
  code: number;
  msg: string;
  /** Final request URL when available (after redirects). */
  url?: string;
}

class LoaderError extends Error {
  constructor(
    readonly type: LoaderErrorDetail,
    readonly code: number,
    message: string,
  ) {
    super(message);
  }
}

/** Streams a URL to a consumer, keeping back what the consumer cannot process yet. */
class FetchLoader {
  private readonly TAG = "FetchLoader";

  /** Returns how many bytes were consumed. The rest is passed again, followed by the next data. */
  onDataArrival: ((data: Uint8Array, byteStart: number) => number) | null = null;
  /** Called when loading resumes with a new request, before any of its data arrives. */
  onRestarted: (() => void) | null = null;
  onError: ((type: LoaderErrorDetail, info: LoaderErrorInfo) => void) | null = null;
  onComplete: (() => void) | null = null;
  /** Called with the playlist text and its final (post-redirect) URL when the response is an HLS playlist. */
  onHLSDetected: ((text: string, url: string) => void) | null = null;

  private readonly _url: string;
  /** Set while a request is running. */
  private _abort: AbortController | null = null;
  private _paused = false;

  constructor(url: string) {
    this._url = url;
  }

  open(): void {
    const abort = new AbortController();
    this._abort = abort;
    void this._load(abort);
  }

  destroy(): void {
    this._abort?.abort();
    this._abort = null;
    this._paused = false;
    this.onDataArrival = null;
    this.onRestarted = null;
    this.onError = null;
    this.onComplete = null;
    this.onHLSDetected = null;
  }

  pause(): void {
    if (this._abort) {
      this._abort.abort();
      this._abort = null;
      this._paused = true;
    }
  }

  /** Continue with a new request for the same URL, which is a live stream. */
  resume(): void {
    if (this._paused) {
      this._paused = false;
      this.onRestarted?.();
      this.open();
    }
  }

  private async _load(abort: AbortController): Promise<void> {
    const { signal } = abort;
    let url = this._url;
    try {
      const response = await fetch(url, { signal, referrerPolicy: REFERRER_POLICY });
      if (signal.aborted) return;
      url = response.url || url;
      if (!response.ok) {
        throw new LoaderError(PlayerErrors.HTTP_STATUS_CODE_INVALID, response.status, response.statusText);
      }

      const contentType = response.headers.get("Content-Type")?.toLowerCase() ?? "";
      if (contentType.includes("mpegurl") || contentType.includes("m3u")) {
        const text = await response.text();
        if (signal.aborted) return;
        this._abort = null;
        this.onHLSDetected?.(text, url);
        return;
      }

      await this._pump(response, signal);
      if (signal.aborted) return;
      this._abort = null;
      this.onComplete?.();
    } catch (error) {
      if (signal.aborted) return;
      this._abort = null;
      const { type, code, message } =
        error instanceof LoaderError
          ? error
          : { type: PlayerErrors.REQUEST_FAILED, code: -1, message: (error as Error).message };
      Log.e(this.TAG, `Loader error, code = ${code}, msg = ${message}, url = ${url}`);
      this.onError?.(type, { code, msg: message, url });
    }
  }

  private async _pump(response: Response, signal: AbortSignal): Promise<void> {
    const contentLength = Number.parseInt(response.headers.get("Content-Length") ?? "", 10) || Number.POSITIVE_INFINITY;
    const reader = (response.body as ReadableStream<Uint8Array>).getReader();
    let received = 0;
    let unconsumed = new Uint8Array();
    try {
      for (;;) {
        const { done, value } = await reader.read();
        if (signal.aborted) return;
        if (done) break;
        // The consumer may keep views of the data, so it always gets a buffer of its own.
        const data = unconsumed.byteLength > 0 ? concatBytes([unconsumed, value]) : value;
        const consumed = this.onDataArrival?.(data, received - unconsumed.byteLength) ?? 0;
        received += value.byteLength;
        unconsumed = data.slice(consumed);
      }
    } catch (error) {
      const { code, message } = error as DOMException;
      const isNetworkError = code === DOMException.NETWORK_ERR || message === "network error";
      if (isNetworkError && received < contentLength) {
        throw new LoaderError(PlayerErrors.EARLY_EOF, code ?? -1, "Fetch stream meet Early-EOF");
      }
      throw new LoaderError(PlayerErrors.EXCEPTION, code ?? -1, message);
    }
    if (Number.isFinite(contentLength) && received < contentLength) {
      throw new LoaderError(PlayerErrors.EARLY_EOF, -1, "Fetch stream meet Early-EOF");
    }
    if (unconsumed.byteLength > 0) {
      Log.w(this.TAG, `${unconsumed.byteLength} bytes left at the end of the stream, dropped`);
    }
  }
}

export default FetchLoader;
