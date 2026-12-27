import Log from "../utils/logger";

const TAG = "OutputGain";
/** Highest gain the UI can request: 6x = 600% (+15.6dB). */
const MAX_BOOST = 6;

interface GainStage {
  context: AudioContext;
  gain: GainNode;
}

/**
 * Voice per media element: `createMediaElementSource` may only be called once for
 * the lifetime of an element, and both player slots keep their element across
 * channel switches and player rebuilds.
 */
const stages = new WeakMap<HTMLVideoElement, GainStage>();

function ensureStage(video: HTMLVideoElement): GainStage | null {
  const existing = stages.get(video);
  if (existing) return existing;

  const scope = window as unknown as {
    AudioContext?: typeof AudioContext;
    webkitAudioContext?: typeof AudioContext;
  };
  const AudioContextCtor = scope.AudioContext ?? scope.webkitAudioContext;
  if (!AudioContextCtor) {
    Log.w(TAG, "WebAudio unavailable, volume boost disabled");
    return null;
  }

  try {
    const context = new AudioContextCtor();
    const source = context.createMediaElementSource(video);
    const gain = context.createGain();
    // Anything above unity would clip, and clipping is audible as crackle on
    // speech, so peaks are compressed by a limiter after the gain stage.
    const limiter = context.createDynamicsCompressor();
    limiter.threshold.value = -6;
    limiter.knee.value = 6;
    limiter.ratio.value = 12;
    limiter.attack.value = 0.003;
    limiter.release.value = 0.25;
    source.connect(gain);
    gain.connect(limiter);
    limiter.connect(context.destination);
    // The context is created without a user gesture (e.g. a restored level at page
    // load), so resume it as soon as playback or volume activity grants activation.
    const resume = () => {
      if (context.state === "suspended") context.resume().catch(() => {});
    };
    video.addEventListener("playing", resume);
    video.addEventListener("volumechange", resume);
    const stage: GainStage = { context, gain };
    stages.set(video, stage);
    return stage;
  } catch (error) {
    Log.w(TAG, "Failed to create output gain stage", error);
    return null;
  }
}

/**
 * Set the gain above unity applied to the element's audio output.
 * 1 = untouched native audio path; up to 6 composes with the element's own volume/mute.
 */
export function setOutputBoost(video: HTMLVideoElement, level: number): void {
  const boost = Math.max(1, Math.min(MAX_BOOST, Number.isFinite(level) ? level : 1));
  const existing = stages.get(video);
  // At 100% (the default) leave the element on its native audio path untouched.
  if (!existing && boost <= 1) return;
  const stage = existing ?? ensureStage(video);
  if (!stage) return;
  stage.gain.gain.setValueAtTime(boost, stage.context.currentTime);
  if (stage.context.state === "suspended") stage.context.resume().catch(() => {});
}
