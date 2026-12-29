import { describe, expect, it } from "vitest";
import type { Channel } from "../types/player";
import {
  castRange,
  castTimeline,
  findCastChannel,
  getCastErrorKey,
  getCastSourcePath,
  isCastActive,
  sameCast,
  seekCastRange,
} from "./cast";

function channel(id: string, ...urls: string[]): Channel {
  return { id, name: id, group: "TV", sources: urls.map((url) => ({ url })) } as unknown as Channel;
}

describe("getCastSourcePath", () => {
  it("decodes the path below the app prefix", () => {
    expect(getCastSourcePath("/TV/News%20%26%20Co", "")).toBe("TV/News & Co");
    expect(getCastSourcePath("/iptv/TV/%E4%BD%93%E8%82%B2", "/iptv")).toBe("TV/体育");
  });

  it("drops query and label", () => {
    expect(getCastSourcePath("/TV/One?r2h-token=secret", "")).toBe("TV/One");
    expect(getCastSourcePath("/TV/One$HD", "")).toBe("TV/One");
  });

  it("rejects URLs the server does not serve", () => {
    expect(getCastSourcePath("http://example.com/live.ts", "")).toBeNull();
    expect(getCastSourcePath("/other/TV/One", "/iptv")).toBeNull();
    expect(getCastSourcePath("/", "")).toBeNull();
    expect(getCastSourcePath("/TV/%E4%ZZ", "")).toBeNull();
  });
});

describe("findCastChannel", () => {
  const channels = [channel("a", "/TV/A"), channel("b", "/TV/B$SD", "/TV/B/HD?r2h-token=x")];

  it("finds the channel and its source", () => {
    expect(findCastChannel(channels, "TV/B/HD", "")).toEqual({ channel: channels[1], sourceIndex: 1 });
  });

  it("returns null for unknown sources", () => {
    expect(findCastChannel(channels, "TV/C", "")).toBeNull();
    expect(findCastChannel(channels, "", "")).toBeNull();
  });
});

it("treats every state between play and stop as active", () => {
  expect(["connecting", "buffering", "playing", "paused", "stopping"].every((s) => isCastActive(s as never))).toBe(
    true,
  );
  expect(["idle", "stopped", "error"].some((s) => isCastActive(s as never))).toBe(false);
});

it("maps unknown error codes to a general message", () => {
  expect(getCastErrorKey("lost")).toBe("castErrorLost");
  expect(getCastErrorKey("something_new")).toBe("castErrorUnknown");
});

describe("catch-up selection", () => {
  const now = 1704117600000;
  it("preserves the handoff position and stops at the programme boundary", () => {
    expect(castRange(new Date(1704110412345), new Date(1704114000000), now)).toBe("1704110412-1704114000");
  });
  it("keeps a timeshift request in the recorded part of the stream", () => {
    expect(castRange(new Date(now - 60000), new Date(now + 3600000), now)).toBe("1704117540-1704117590");
    expect(castRange(new Date(now - 60000), undefined, now)).toBe("1704117540-1704117590");
  });
  it("shows the full programme after seeking partway through it", () => {
    const start = new Date(1704110400000);
    expect(castTimeline("1704111000-1704114000", 12500, start)).toEqual({
      start: 1704110400,
      end: 1704114000,
      position: 1704111012,
    });
    expect(castTimeline("1704111000-1704114000", 6000000, start)?.position).toBe(1704114000);
  });
  it("uses the requested window without a guide and hides the slider for live TV", () => {
    expect(castTimeline("1100-1200", 26000)).toEqual({ start: 1100, end: 1200, position: 1126 });
    expect(castTimeline("", 0)).toBeNull();
    expect(castTimeline("1200-1200", 0)).toBeNull();
  });
  it("can seek in both directions and always requests a non-empty range", () => {
    expect(seekCastRange(1000, 1200, 900)).toBe("1000-1200");
    expect(seekCastRange(1000, 1200, 1130)).toBe("1130-1200");
    expect(seekCastRange(1000, 1200, 1200)).toBe("1199-1200");
  });
  it("distinguishes programmes, live playback and sources on one channel", () => {
    const selected = { source: "News/HD", catchup: "1704110400-1704114000" };
    expect(sameCast(selected, { ...selected })).toBe(true);
    expect(sameCast(selected, { ...selected, catchup: "" })).toBe(false);
    expect(sameCast(selected, { ...selected, catchup: "1704114000-1704117600" })).toBe(false);
    expect(sameCast(selected, { ...selected, source: "News/SD" })).toBe(false);
  });
});
