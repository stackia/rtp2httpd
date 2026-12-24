/*
 * Web Audio output
 *
 * An AudioContext and, on iOS, the `<audio>` element it is played through.
 *
 * WebKit requires a user gesture for every new AudioContext. A stream rebuilt
 * without one (return from background, error recovery) would play video without
 * sound, so an output that is no longer needed is kept suspended for the next
 * player instead of being closed.
 */

import { isIOS } from "../../lib/platform";
import Log from "../utils/logger";

const TAG = "AudioOutput";

export interface AudioOutput {
  context: AudioContext;
  /** Node to connect the player's audio to. */
  sink: AudioNode;
  /** iOS only: plays the context's MediaStream, which ignores the mute switch. */
  element: HTMLAudioElement | null;
}

let idleOutput: AudioOutput | null = null;

function createAudioOutput(): AudioOutput {
  // Playback, not interaction: Chromium then opens the same output class as for
  // <video>. On Android the default is a low-latency stream that bypasses the
  // system's loudness processing. Other engines ignore the hint.
  const context = new AudioContext({ latencyHint: "playback" });
  Log.v(TAG, `AudioContext created, sampleRate: ${context.sampleRate}, state: ${context.state}`);

  if (isIOS()) {
    try {
      const destination = context.createMediaStreamDestination();
      // No autoplay attribute: the element must only play while the video does.
      const element = document.createElement("audio");
      element.srcObject = destination.stream;
      element.setAttribute("playsinline", "");
      element.setAttribute("webkit-playsinline", "");
      return { context, sink: destination, element };
    } catch (_e) {
      Log.w(TAG, "Failed to create MediaStream destination, falling back to default output");
    }
  }
  return { context, sink: context.destination, element: null };
}

function closeAudioOutput(output: AudioOutput): void {
  if (output.element) output.element.srcObject = null;
  if (output.context.state !== "closed") output.context.close().catch(() => {});
}

export function acquireAudioOutput(): AudioOutput {
  const output = idleOutput;
  idleOutput = null;
  return output && output.context.state !== "closed" ? output : createAudioOutput();
}

/** `reusable` is false for an output that stopped working and has to be replaced. */
export function releaseAudioOutput(output: AudioOutput, reusable = true): void {
  output.context.onstatechange = null;
  output.element?.pause();
  if (!reusable || idleOutput || output.context.state === "closed") {
    closeAudioOutput(output);
    return;
  }
  idleOutput = output;
  output.context.suspend().catch(() => {});
}

export function resetIdleAudioOutputForTesting(): void {
  idleOutput = null;
}
