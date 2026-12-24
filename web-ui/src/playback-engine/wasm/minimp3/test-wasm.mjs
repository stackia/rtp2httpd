// Ad-hoc smoke test for mp2_decoder.wasm (MP2 decoder payload loop + FLAC encoder).
// Usage: ffmpeg -y -f lavfi -i "sine=frequency=440:sample_rate=48000:duration=5" \
//          -ac 2 -c:a mp2 -b:a 192k /tmp/test.mp2 && node test-wasm.mjs && ffprobe /tmp/test.flac
import { readFileSync, writeFileSync } from "node:fs";

const wasmBuf = readFileSync(new URL("./mp2_decoder.wasm", import.meta.url));
const { instance } = await WebAssembly.instantiate(wasmBuf, {
  env: { emscripten_notify_memory_growth: () => {} },
});
const ex = instance.exports;
ex._initialize();

// ---- Decoder: feed in irregular chunks to exercise the carry buffer ----
const mp2 = readFileSync("/tmp/test.mp2");
const dec = ex.mpeg_audio_decoder_create();
const infoPtr = ex.malloc(7 * 4);
const inPtr = ex.malloc(8192);
const outCap = 200 * 2304;
const outPtr = ex.malloc(outCap * 2);

let totalSamples = 0;
let totalFrames = 0;
let totalSamplesBeforeInput = 0;
let sr = 0;
let ch = 0;
let pos = 0;
let chunkIdx = 0;
const pcmAll = [];
while (pos < mp2.length) {
  // Irregular chunk sizes simulating PES payloads (incl. tiny ones)
  const size = Math.min([512, 1733, 97, 4096, 2304, 333][chunkIdx++ % 6], mp2.length - pos, 8192);
  const chunk = mp2.subarray(pos, pos + size);
  pos += size;
  new Uint8Array(ex.memory.buffer).set(chunk, inPtr);
  const n = ex.mpeg_audio_decode_payload(dec, inPtr, chunk.length, outPtr, outCap, infoPtr);
  const info = new Int32Array(ex.memory.buffer, infoPtr, 7);
  if (n > 0) {
    totalSamples += info[0];
    totalFrames += info[3];
    totalSamplesBeforeInput += info[6];
    sr = info[1];
    ch = info[2];
    pcmAll.push(new Int16Array(ex.memory.buffer, outPtr, info[0] * info[2]).slice());
  }
}
const expected = 5 * 48000;
console.log(
  `decoded: ${totalSamples} samples/ch (${(totalSamples / sr).toFixed(3)}s), ${totalFrames} frames, ${sr}Hz ${ch}ch, ` +
    `${totalSamplesBeforeInput} samples/ch before input`,
);
if (Math.abs(totalSamples - expected) > 1152 * 2) throw new Error("sample count mismatch");
if (sr !== 48000 || ch !== 2) throw new Error("format mismatch");

// Concatenate PCM and measure tone frequency via zero crossings
const pcm = new Int16Array(totalSamples * ch);
{
  let off = 0;
  for (const p of pcmAll) {
    pcm.set(p, off);
    off += p.length;
  }
}
function zeroCrossFreq(buf, channels, sampleRate) {
  // Skip head/tail (decoder startup transient, partial windows)
  const total = Math.floor(buf.length / channels);
  const start = Math.min(4800, total >> 2);
  const end = total - start;
  let zc = 0;
  let prev = buf[start * channels];
  for (let i = start + 1; i < end; i++) {
    const v = buf[i * channels];
    if ((prev < 0 && v >= 0) || (prev >= 0 && v < 0)) zc++;
    prev = v;
  }
  return (zc / 2) * (sampleRate / (end - start));
}
const f0 = zeroCrossFreq(pcm, ch, sr);
console.log(`decoded tone frequency ≈ ${f0.toFixed(1)} Hz (expect ~440)`);
if (Math.abs(f0 - 440) > 5) throw new Error("decoded tone frequency off");

// ---- Encoder: write the decoded audio to a playable file ----
const encoder = ex.flac_encoder_create(sr, ch);
const pcmPtr = ex.malloc(pcm.length * 2);
new Int16Array(ex.memory.buffer, pcmPtr, pcm.length).set(pcm);
const maxFrames = Math.ceil(totalSamples / 1152);
const flacCap = maxFrames * ex.flac_encoder_max_frame_bytes();
const flacPtr = ex.malloc(flacCap);
const sizesPtr = ex.malloc(maxFrames * 4);
const frames = ex.flac_encoder_write(encoder, pcmPtr, totalSamples, flacPtr, flacCap, sizesPtr);
const flacBytes = new Int32Array(ex.memory.buffer, sizesPtr, frames).reduce((sum, size) => sum + size, 0);
// STREAMINFO: 1152-sample blocks, 48 kHz, 2 channels, 16 bits, everything else unknown
const header = Buffer.from(`664c614380000022${"0480".repeat(2)}${"00".repeat(6)}0bb802f0${"00".repeat(20)}`, "hex");
writeFileSync("/tmp/test.flac", Buffer.concat([header, new Uint8Array(ex.memory.buffer, flacPtr, flacBytes)]));
console.log(
  `encoded: ${frames} frames, ${Math.round((flacBytes * 8) / (totalSamples / sr) / 1000)} kbps -> /tmp/test.flac`,
);

console.log("ALL OK");
