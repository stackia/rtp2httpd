import { afterEach, describe, expect, it, vi } from "vitest";
import { PlayerErrors } from "../errors";
import FetchLoader from "./fetch-loader";

const URL = "http://example.test/stream";

/** Response whose body is fed by the test. */
function streamResponse(headers: Record<string, string> = {}) {
  let controller!: ReadableStreamDefaultController<Uint8Array>;
  const body = new ReadableStream<Uint8Array>({
    start(c) {
      controller = c;
    },
  });
  return { response: new Response(body, { headers }), controller };
}

function createLoader(...responses: Response[]) {
  const fetch = vi.fn(async (_url: string, _init: RequestInit) => responses.shift() as Response);
  vi.stubGlobal("fetch", fetch);
  vi.spyOn(console, "error").mockImplementation(() => {});
  vi.spyOn(console, "warn").mockImplementation(() => {});
  const events: unknown[] = [];
  const loader = new FetchLoader(URL);
  loader.onComplete = () => events.push("complete");
  loader.onError = (type, { code }) => events.push([type, code]);
  loader.onRestarted = () => events.push("restarted");
  loader.onHLSDetected = (text) => events.push(["hls", text]);
  /** Takes data in groups of four bytes. */
  loader.onDataArrival = (data, byteStart) => {
    events.push([byteStart, ...data]);
    return data.length - (data.length % 4);
  };
  return { loader, events, fetch };
}

const settle = () => new Promise((resolve) => setTimeout(resolve));

afterEach(() => {
  vi.unstubAllGlobals();
  vi.restoreAllMocks();
});

describe("FetchLoader", () => {
  it("passes unconsumed bytes again, in front of the next data", async () => {
    const { response, controller } = streamResponse();
    const { loader, events } = createLoader(response);
    loader.open();
    controller.enqueue(new Uint8Array([1, 2, 3, 4, 5]));
    controller.enqueue(new Uint8Array([6]));
    controller.enqueue(new Uint8Array([7, 8, 9]));
    controller.close();
    await settle();
    expect(events).toEqual([[0, 1, 2, 3, 4, 5], [4, 5, 6], [4, 5, 6, 7, 8, 9], "complete"]);
  });

  it("starts over with a new request after a pause", async () => {
    const first = streamResponse();
    const second = streamResponse();
    const { loader, events, fetch } = createLoader(first.response, second.response);
    loader.open();
    first.controller.enqueue(new Uint8Array([1, 2]));
    await settle();
    loader.pause();
    expect(fetch.mock.calls[0][1].signal?.aborted).toBe(true);
    first.controller.enqueue(new Uint8Array([3, 4]));
    await settle();
    loader.resume();
    second.controller.enqueue(new Uint8Array([5]));
    await settle();
    expect(events).toEqual([[0, 1, 2], "restarted", [0, 5]]);
    loader.resume();
    expect(fetch).toHaveBeenCalledTimes(2);
  });

  it("reports HTTP errors and responses that end early", async () => {
    const missing = createLoader(new Response(null, { status: 404 }));
    missing.loader.open();
    await settle();
    expect(missing.events).toEqual([[PlayerErrors.HTTP_STATUS_CODE_INVALID, 404]]);

    const { response, controller } = streamResponse({ "Content-Length": "8" });
    const short = createLoader(response);
    short.loader.open();
    controller.enqueue(new Uint8Array(4));
    controller.close();
    await settle();
    expect(short.events).toEqual([
      [0, 0, 0, 0, 0],
      [PlayerErrors.EARLY_EOF, -1],
    ]);
  });

  it("hands over playlists as text", async () => {
    const headers = { "Content-Type": "application/vnd.apple.mpegurl" };
    const { loader, events } = createLoader(new Response("#EXTM3U", { headers }));
    loader.open();
    await settle();
    expect(events).toEqual([["hls", "#EXTM3U"]]);
  });
});
