/*
 * MP2 to FLAC transcoder backed by the bundled WASM module.
 *
 * All per-sample work (decoding, block assembly, encoding) stays inside WASM
 * memory: callers see decoded sample counts and finished FLAC frames, never PCM.
 */

import Log from "../utils/logger";

const TAG = "Mp2Transcoder";

/** Samples per channel in every FLAC frame. Equals one Layer II frame. */
export const FLAC_BLOCK_SIZE = 1152;

const MAX_SAMPLES_PER_FRAME = 1152 * 2;
/** Smallest valid Layer II frame, bounding the number of frames in a payload. */
const MIN_FRAME_BYTES = 96;
/** Carry buffer on the WASM side (one partial frame at most). */
const CARRY_MAX = 2048;
/** Silence is encoded in chunks so that long gaps do not need a large output buffer. */
const MAX_WRITE_SAMPLES = 32 * FLAC_BLOCK_SIZE;

// mpeg_audio_decode_payload info array (7 × i32)
const INFO_SAMPLES = 0;
const INFO_SAMPLE_RATE = 1;
const INFO_CHANNELS = 2;
const INFO_SAMPLES_BEFORE_INPUT = 6;
const INFO_I32_COUNT = 7;

interface TranscoderExports {
  memory: WebAssembly.Memory;
  _initialize(): void;
  malloc(size: number): number;
  free(ptr: number): void;
  mpeg_audio_decoder_create(): number;
  mpeg_audio_decoder_destroy(decoder: number): void;
  mpeg_audio_decoder_reset(decoder: number): void;
  mpeg_audio_decode_payload(
    decoder: number,
    input: number,
    inputSize: number,
    output: number,
    outputCapacity: number,
    info: number,
  ): number;
  flac_encoder_create(sampleRate: number, channels: number): number;
  flac_encoder_destroy(encoder: number): void;
  flac_encoder_max_frame_bytes(): number;
  flac_encoder_write(
    encoder: number,
    pcm: number,
    samples: number,
    output: number,
    outputCapacity: number,
    frameSizes: number,
  ): number;
}

export interface DecodedPayload {
  /** Samples per channel, held in WASM memory until the next decode. */
  samples: number;
  sampleRate: number;
  channels: number;
  /** Samples of a frame that began in the previous payload, i.e. before this payload's timestamp. */
  samplesBeforeInput: number;
}

export interface AudioTranscoder {
  /** Decode the complete frames of a PES payload; a trailing partial frame is carried over. */
  decode(payload: Uint8Array): DecodedPayload | null;
  /** Drop partial input and filter history before unrelated input. */
  resetDecoder(): void;
  /** Start a new FLAC stream, discarding an unfinished block. */
  startEncoder(sampleRate: number, channels: number): void;
  /** Encode the last decoded payload from sample `skip` on. Returns the completed frames. */
  encodeDecoded(skip: number): Uint8Array[];
  /** Encode silence. Returns the completed frames. */
  encodeSilence(samples: number): Uint8Array[];
}

let cachedWasmUrl: string | null = null;
let cachedExports: TranscoderExports | null = null;

async function loadExports(wasmUrl: string, signal: AbortSignal): Promise<TranscoderExports> {
  if (!cachedExports || cachedWasmUrl !== wasmUrl) {
    const response = await fetch(wasmUrl, { signal });
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    cachedExports = await instantiateTranscoder(await response.arrayBuffer());
    cachedWasmUrl = wasmUrl;
  }
  return cachedExports;
}

export async function instantiateTranscoder(wasm: BufferSource): Promise<TranscoderExports> {
  const { instance } = await WebAssembly.instantiate(wasm, { env: { emscripten_notify_memory_growth: () => {} } });
  const exports = instance.exports as unknown as TranscoderExports;
  exports._initialize();
  return exports;
}

export class Mp2Transcoder implements AudioTranscoder {
  private readonly wasm: TranscoderExports;
  private readonly decoderPtr: number;
  private readonly infoPtr: number;
  private readonly frameSizesPtr: number;
  private readonly flacPtr: number;
  private readonly flacCapacity: number;
  private encoderPtr = 0;
  private inputPtr = 0;
  private inputCapacity = 0;
  private pcmPtr = 0;
  /** Capacity of the PCM buffer in samples (all channels). */
  private pcmCapacity = 0;
  private decoded: DecodedPayload | null = null;

  static async load(wasmUrl: string, signal: AbortSignal): Promise<Mp2Transcoder> {
    return new Mp2Transcoder(await loadExports(wasmUrl, signal));
  }

  constructor(wasm: TranscoderExports) {
    this.wasm = wasm;
    const maxFrames = MAX_WRITE_SAMPLES / FLAC_BLOCK_SIZE + 1;
    this.flacCapacity = maxFrames * wasm.flac_encoder_max_frame_bytes();
    this.decoderPtr = wasm.mpeg_audio_decoder_create();
    this.infoPtr = wasm.malloc(INFO_I32_COUNT * 4);
    this.frameSizesPtr = wasm.malloc(maxFrames * 4);
    this.flacPtr = wasm.malloc(this.flacCapacity);
    if (!this.decoderPtr || !this.infoPtr || !this.frameSizesPtr || !this.flacPtr) {
      throw new Error("Out of memory");
    }
  }

  decode(payload: Uint8Array): DecodedPayload | null {
    const { wasm } = this;
    this.decoded = null;
    if (payload.byteLength > this.inputCapacity) {
      wasm.free(this.inputPtr);
      this.inputCapacity = Math.max(payload.byteLength, 4096);
      this.inputPtr = wasm.malloc(this.inputCapacity);
    }
    const pcmCapacity = (Math.floor((CARRY_MAX + payload.byteLength) / MIN_FRAME_BYTES) + 2) * MAX_SAMPLES_PER_FRAME;
    if (pcmCapacity > this.pcmCapacity) {
      wasm.free(this.pcmPtr);
      this.pcmCapacity = pcmCapacity;
      this.pcmPtr = wasm.malloc(pcmCapacity * 2);
    }

    new Uint8Array(wasm.memory.buffer).set(payload, this.inputPtr);
    const samples = wasm.mpeg_audio_decode_payload(
      this.decoderPtr,
      this.inputPtr,
      payload.byteLength,
      this.pcmPtr,
      this.pcmCapacity,
      this.infoPtr,
    );
    if (samples <= 0) return null;

    const info = new Int32Array(wasm.memory.buffer, this.infoPtr, INFO_I32_COUNT);
    this.decoded = {
      samples: info[INFO_SAMPLES],
      sampleRate: info[INFO_SAMPLE_RATE],
      channels: info[INFO_CHANNELS],
      samplesBeforeInput: info[INFO_SAMPLES_BEFORE_INPUT],
    };
    return this.decoded;
  }

  resetDecoder(): void {
    this.decoded = null;
    this.wasm.mpeg_audio_decoder_reset(this.decoderPtr);
  }

  startEncoder(sampleRate: number, channels: number): void {
    this.wasm.flac_encoder_destroy(this.encoderPtr);
    this.encoderPtr = this.wasm.flac_encoder_create(sampleRate, channels);
    if (!this.encoderPtr) throw new Error(`Cannot encode ${channels} channels at ${sampleRate} Hz`);
    Log.i(TAG, `Transcoding MP2 to FLAC: ${sampleRate} Hz, ${channels} ch`);
  }

  encodeDecoded(skip: number): Uint8Array[] {
    if (!this.decoded) return [];
    const { samples, channels } = this.decoded;
    return this.encode(this.pcmPtr + skip * channels * 2, samples - skip, channels);
  }

  encodeSilence(samples: number): Uint8Array[] {
    return this.encode(0, samples, 0);
  }

  destroy(): void {
    const { wasm } = this;
    wasm.mpeg_audio_decoder_destroy(this.decoderPtr);
    wasm.flac_encoder_destroy(this.encoderPtr);
    for (const ptr of [this.infoPtr, this.frameSizesPtr, this.flacPtr, this.inputPtr, this.pcmPtr]) {
      wasm.free(ptr);
    }
  }

  private encode(pcmPtr: number, samples: number, channels: number): Uint8Array[] {
    const { wasm } = this;
    const frames: Uint8Array[] = [];
    for (let done = 0; done < samples; ) {
      const count = Math.min(samples - done, MAX_WRITE_SAMPLES);
      const frameCount = wasm.flac_encoder_write(
        this.encoderPtr,
        pcmPtr + done * channels * 2,
        count,
        this.flacPtr,
        this.flacCapacity,
        this.frameSizesPtr,
      );
      if (frameCount < 0) throw new Error("FLAC encoding failed");
      done += count;
      let offset = this.flacPtr;
      for (const size of new Int32Array(wasm.memory.buffer, this.frameSizesPtr, frameCount)) {
        frames.push(new Uint8Array(wasm.memory.buffer, offset, size).slice());
        offset += size;
      }
    }
    return frames;
  }
}
