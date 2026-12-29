import { afterEach, describe, expect, it, vi } from "vitest";
import type { RuntimeConfig } from "./runtime-config";
import { buildAppPath, buildStatusApiPath, NO_EXTERNAL_M3U_OR_EPG_ERROR, requestReloadM3u } from "./url";

const globalWithConfig = globalThis as { __RTP2HTTPD_CONFIG__?: RuntimeConfig };

afterEach(() => {
  delete globalWithConfig.__RTP2HTTPD_CONFIG__;
  vi.restoreAllMocks();
});

describe("buildStatusApiPath", () => {
  it("defaults to /status/api/<endpoint> when runtime config is absent", () => {
    expect(buildStatusApiPath("/reload-m3u")).toBe("/status/api/reload-m3u");
    expect(buildStatusApiPath("reload-m3u")).toBe("/status/api/reload-m3u");
  });

  it("combines appPathPrefix and custom statusPath", () => {
    globalWithConfig.__RTP2HTTPD_CONFIG__ = {
      appPathPrefix: "/app/rtp2httpd",
      statusPath: "/admin-status",
    };
    expect(buildAppPath("/playlist.m3u")).toBe("/app/rtp2httpd/playlist.m3u");
    expect(buildStatusApiPath("/reload-m3u")).toBe("/app/rtp2httpd/admin-status/api/reload-m3u");
  });

  it("handles root statusPath with and without appPathPrefix", () => {
    globalWithConfig.__RTP2HTTPD_CONFIG__ = { statusPath: "/" };
    expect(buildStatusApiPath("/reload-m3u")).toBe("/api/reload-m3u");

    globalWithConfig.__RTP2HTTPD_CONFIG__ = {
      appPathPrefix: "/app/rtp2httpd",
      statusPath: "/",
    };
    expect(buildStatusApiPath("/reload-m3u")).toBe("/app/rtp2httpd/api/reload-m3u");
  });
});

describe("requestReloadM3u", () => {
  it("POSTs to the configured status reload-m3u endpoint", async () => {
    globalWithConfig.__RTP2HTTPD_CONFIG__ = {
      appPathPrefix: "/r2h",
      statusPath: "/panel",
    };
    const fetchMock = vi.fn().mockResolvedValue({
      ok: true,
      status: 200,
      json: async () => ({ success: true, message: "M3U/EPG reload triggered" }),
    });
    vi.stubGlobal("fetch", fetchMock);

    await expect(requestReloadM3u()).resolves.toBeUndefined();
    expect(fetchMock).toHaveBeenCalledWith("/r2h/panel/api/reload-m3u", { method: "POST" });
  });

  it("throws the backend JSON error message on failure", async () => {
    const fetchMock = vi.fn().mockResolvedValue({
      ok: false,
      status: 400,
      json: async () => ({ success: false, error: NO_EXTERNAL_M3U_OR_EPG_ERROR }),
    });
    vi.stubGlobal("fetch", fetchMock);

    await expect(requestReloadM3u("/status/api/reload-m3u")).rejects.toThrow(NO_EXTERNAL_M3U_OR_EPG_ERROR);
  });

  it("falls back to HTTP status when response body is not JSON", async () => {
    const fetchMock = vi.fn().mockResolvedValue({
      ok: false,
      status: 401,
      json: async () => {
        throw new Error("invalid json");
      },
    });
    vi.stubGlobal("fetch", fetchMock);

    await expect(requestReloadM3u("/status/api/reload-m3u")).rejects.toThrow("Request failed with status 401");
  });
});
