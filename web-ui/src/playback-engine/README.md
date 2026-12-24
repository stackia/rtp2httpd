# Playback Engine

This directory contains the media playback engine used by the web player. Its public entry point is `index.ts`; UI code should not import private MSE pipeline modules directly.

## Module boundaries

- `backends/`: public MSE and Native backend implementations behind the shared `PlaybackBackend` contract.
- `mse/`: private MSE playback controller, MediaSource integration, and live-sync policy.
- `timeline/`: wall-clock mapping shared by the engine and player UI.
- `worker/`: transmux worker protocol, source scheduling, and pipeline orchestration.
- `demux/`, `remux/`, `hls/`, and `io/`: transport and container processing used by the MSE backend.
- `audio/` and `decoder/`: software-decoded audio playback and decoder adapters.
- `render/`: WebGL deinterlacing and video enhancement used by the MSE backend.
- `wasm/`: bundled native sources and WebAssembly artifacts.

Dependencies should flow from `backends/` into the implementation modules. Private implementation modules must not import UI components, and code outside the engine should use `index.ts` unless it needs a documented timeline helper.

## Software-decoded audio sync

`video.currentTime` is the position on screen, while `AudioContext.currentTime` runs ahead of what is heard by the output lag: device buffers, Bluetooth, or about 2 s for AirPlay. `audio/output-lag.ts` measures that lag and `audio/pcm-audio-player.ts` schedules PCM ahead of the video by the same amount.

- The lag can only be compensated with PCM that is already buffered. During startup the player slows the video until enough has arrived; during live playback `mse/live-sync.ts` raises its target latency and slows the video slightly. Until then audio plays continuously, late by the remainder.
- The video element decides whether sound plays. System controls, interruptions and background policies act on it, so `reconcileOutput()` compares the output with `video.paused` on every related event and four times a second, instead of relying on single play/pause calls.
- Drift is corrected while the picture is visible, including picture-in-picture over a hidden page. Otherwise audio runs freely at the video's rate and is aligned again when the video is back.
- `audio/audio-output.ts` keeps one unlocked output for the next stream, because WebKit wants a user gesture for every new `AudioContext`.
- iOS routes audio through a `MediaStream` and an `<audio>` element, which keeps it playing in Silent Mode and in the background. WebKit suspends a context connected to `destination` in the background, unless the page sets `navigator.audioSession.type`. The detour adds a few tens of milliseconds that `outputLatency` does not include.
- Safari before 18.4 has no `outputLatency`, and its output timestamp describes the render position, so the device and route latency stays uncompensated there. Newer Safari versions refresh `outputLatency` when the audio session is activated or its sample rate or buffer size changes, not on every route change.
