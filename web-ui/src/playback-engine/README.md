# Playback Engine

This directory contains the media playback engine used by the web player. Its public entry point is `index.ts`; UI code should not import private MSE pipeline modules directly.

## Module boundaries

- `backends/`: public MSE and Native backend implementations behind the shared `PlaybackBackend` contract.
- `mse/`: private MSE playback controller, MediaSource integration, and live-sync policy.
- `timeline/`: wall-clock mapping shared by the engine and player UI, and buffered-range helpers.
- `worker/`: transmux worker protocol, source scheduling, and pipeline orchestration.
- `demux/`, `remux/`, `hls/`, and `io/`: transport and container processing used by the MSE backend.
- `transcode/`: MP2 transcoding to FLAC, for audio that browsers cannot decode.
- `render/`: WebGL deinterlacing and video enhancement for the MSE backend. The player owns one renderer and points it at the visible slot's video.
- `wasm/`: bundled native sources and WebAssembly artifacts.

Dependencies should flow from `backends/` into the implementation modules. Private implementation modules must not import UI components, and code outside the engine should use `index.ts` unless it needs a documented timeline helper.

## MP2 audio

Most browsers cannot decode MP2, so the worker transcodes it and the media element plays a regular FLAC track:

```text
TS demuxer → MP2 payloads → WASM (decode, encode) → FLAC frames → fMP4 audio track → SourceBuffer
```

- WASM does all per-sample work, so PCM never crosses into JavaScript. `transcode/mp2-transcoder.ts` wraps it, and `transcode/transcoded-audio-track.ts` places its output on the timeline.
- Audio is mapped to the output timeline with the same offset as video. Missing audio becomes silence and repeated audio is trimmed, so the track stays gapless and in sync.
- Output is held back while the transcoder loads. If it cannot be loaded within 10 seconds, the stream plays as video only and reports `CodecUnsupported` for the audio track.
- Browsers without FLAC in fMP4 report the same error when the audio `SourceBuffer` is created.

Rebuild `wasm/minimp3/mp2_decoder.wasm` with `make -C wasm` (requires Emscripten), or without installing it:

```bash
docker run --rm -v "$PWD/wasm:/src" -w /src emscripten/emsdk make
```
