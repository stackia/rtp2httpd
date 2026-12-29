import { getAppPathPrefix, getStatusPath } from "./runtime-config";

export { getAppPathPrefix, getStatusPath } from "./runtime-config";

export const NO_EXTERNAL_M3U_OR_EPG_ERROR = "No external M3U or EPG URL configured";

export function buildAppPath(path: string): string {
  const prefix = getAppPathPrefix();
  const normalizedPath = path.startsWith("/") ? path : `/${path}`;
  return `${prefix}${normalizedPath}`;
}

export function getStatusBasePath(): string {
  const currentPath = window.location.pathname.replace(/\/+$/, "");
  return currentPath === "" ? "/" : currentPath;
}

export function buildStatusPath(suffix: string): string {
  const basePath = getStatusBasePath();
  if (!suffix) {
    return basePath;
  }

  const normalizedSuffix = suffix.startsWith("/") ? suffix : `/${suffix}`;
  if (basePath === "/") {
    return normalizedSuffix;
  }

  return `${basePath}${normalizedSuffix}`;
}

export function buildStatusApiPath(endpoint: string): string {
  const normalizedStatusPath = (getStatusPath() ?? "/status").replace(/\/+$/, "");
  const normalizedEndpoint = endpoint.startsWith("/") ? endpoint : `/${endpoint}`;
  return buildAppPath(`${normalizedStatusPath}/api${normalizedEndpoint}`);
}

export async function requestReloadM3u(url = buildStatusApiPath("/reload-m3u")): Promise<void> {
  const response = await fetch(url, {
    method: "POST",
  });
  const data = (await response.json().catch(() => undefined)) as { error?: string } | undefined;
  if (!response.ok) {
    throw new Error(data?.error ?? `Request failed with status ${response.status}`);
  }
}

/**
 * Strip scheme/host from playlist URLs, leaving site-root-relative paths.
 * Matches server use-relative-path-in-m3u output (e.g. /app/rtp2httpd/Channel).
 * Query-only templates (e.g. ?playseek=...) are returned unchanged.
 */
export function toPlaylistRelativePath(url: string): string {
  if (!url) {
    return url;
  }

  if (!url.startsWith("http://") && !url.startsWith("https://")) {
    return url;
  }

  try {
    const parsed = new URL(url);
    return `${parsed.pathname}${parsed.search}${parsed.hash}`;
  } catch {
    return url;
  }
}
