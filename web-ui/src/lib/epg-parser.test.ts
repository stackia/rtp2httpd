import { afterEach, describe, expect, it, vi } from "vitest";
import type { EPGProgram } from "../types/player";
import { fillEPGGaps, parseEPG } from "./epg-parser";

function xmltv(...elements: string[]): string {
  return `<?xml version="1.0" encoding="UTF-8"?><tv>${elements.join("")}</tv>`;
}

function channel(id: string, ...displayNames: string[]): string {
  return `<channel id="${id}">${displayNames.map((name) => `<display-name>${name}</display-name>`).join("")}</channel>`;
}

/** A programme row; times are China Standard Time, as in the guides users load. */
function programme(channelId: string, start: string, stop: string, title: string): string {
  return `<programme channel="${channelId}" start="${start} +0800" stop="${stop} +0800"><title>${title}</title></programme>`;
}

const titles = (programs: readonly EPGProgram[]) => programs.map((program) => program.title);
const uniqueIdCount = (programs: readonly EPGProgram[]) => new Set(programs.map((program) => program.id)).size;

describe("parseEPG", () => {
  it("drops programmes that a merged guide lists twice", () => {
    const schedule = [
      programme("CCTV1", "20261218100000", "20261218103000", "此刻的生活(4)"),
      programme("CCTV1", "20261218103000", "20261218110000", "此刻的生活(5)"),
    ];
    const epg = parseEPG(xmltv(channel("CCTV1", "CCTV-1综合"), ...schedule, ...schedule));

    expect(titles(epg.CCTV1)).toEqual(["此刻的生活(4)", "此刻的生活(5)"]);
    // Every alias of the channel sees the same deduplicated list.
    expect(epg["CCTV-1综合"]).toBe(epg.CCTV1);
  });

  it("keeps different rows that start at the same moment, each under its own id", () => {
    const epg = parseEPG(
      xmltv(
        programme("CCTV4K", "20251231120200", "20251231120200", "4K超清视野"),
        programme("CCTV4K", "20251231120200", "20251231120200", "4K节目预告"),
        programme("CCTV4K", "20251231120200", "20251231123200", "考古公开课(4K)"),
      ),
    );

    expect(titles(epg.CCTV4K)).toEqual(["4K超清视野", "4K节目预告", "考古公开课(4K)"]);
    expect(uniqueIdCount(epg.CCTV4K)).toBe(3);
    // Only the rows after the first are renamed.
    expect(epg.CCTV4K[0].id).toBe(`CCTV4K-${Date.UTC(2025, 11, 31, 4, 2)}`);
  });

  it("deduplicates across channel ids merged through a shared display name", () => {
    const epg = parseEPG(
      xmltv(
        channel("cctv1", "CCTV-1"),
        channel("CCTV1", "CCTV-1"),
        programme("cctv1", "20261218120000", "20261218123000", "新闻30分"),
        programme("CCTV1", "20261218120000", "20261218123000", "新闻30分"),
      ),
    );

    expect(titles(epg["CCTV-1"])).toEqual(["新闻30分"]);
  });
});

describe("fillEPGGaps", () => {
  afterEach(() => {
    vi.useRealTimers();
  });

  it("keeps ids unique within the channel once fallback programmes are added", () => {
    vi.useFakeTimers();
    vi.setSystemTime(new Date("2026-12-18T12:00:00+08:00"));
    const schedule = [
      programme("CCTV1", "20261218100000", "20261218103000", "此刻的生活(4)"),
      programme("CCTV1", "20261218103000", "20261218110000", "此刻的生活(5)"),
      programme("CCTV1", "20261218103000", "20261218103000", "宣传片"),
    ];
    const parsed = parseEPG(xmltv(channel("CCTV1", "CCTV-1综合"), ...schedule, ...schedule));
    const epg = fillEPGGaps(parsed, [{ tvgId: "CCTV1", name: "CCTV-1综合", hasCatchup: true }]);

    expect(epg.CCTV1.length).toBeGreaterThan(schedule.length);
    expect(uniqueIdCount(epg.CCTV1)).toBe(epg.CCTV1.length);
  });
});
