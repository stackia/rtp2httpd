/// <reference types="vitest/config" />
import { resolve } from "node:path";
import tailwindcss from "@tailwindcss/vite";
import react from "@vitejs/plugin-react";
// import { analyzer } from "vite-bundle-analyzer";
import { defineConfig } from "vite";

export default defineConfig(({ mode }) => {
  const isDev = mode === "development";
  return {
    base: "./",
    plugins: [react(), tailwindcss()],
    define: {
      "process.env.NODE_ENV": JSON.stringify(mode),
    },
    build: {
      sourcemap: isDev,
      minify: !isDev,
      // scripts/embed-dist.js reads the manifest to find files only the player uses.
      manifest: true,
      rolldownOptions: {
        input: {
          status: resolve(import.meta.dirname, "status.html"),
          player: resolve(import.meta.dirname, "player.html"),
        },
      },
    },
    server: {
      proxy: {
        // "/playlist.m3u": "http://router.ccca.cc:5140",
        // "/epg.xml.gz": "http://router.ccca.cc:5140",
        // "^/%E5%A4%AE%E8%A7%86/.*": "http://router.ccca.cc:5140",
        // "^/%E8%B6%85%E9%AB%98%E6%B8%85/.*": "http://router.ccca.cc:5140",
        // "^/%E9%AB%98%E6%B8%85/.*": "http://router.ccca.cc:5140",
      },
    },
    test: {
      include: ["src/**/*.test.ts"],
    },
  };
});
