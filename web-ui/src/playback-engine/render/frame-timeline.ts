/** Share of each new timing error that corrects the timeline once it has settled. */
const CORRECTION_GAIN = 0.05;

/**
 * Smooths the arrival times of video frames.
 *
 * Browsers hand 25 fps frames to the page on refresh boundaries, and near a boundary
 * they often come one refresh early or late: at 60 Hz the steps between frames are
 * then 1 or 4 refreshes instead of 2 or 3. The media clock itself is steady, so this
 * advances by media time and only slowly follows the measured arrival times.
 */
export class FrameTimeline {
  private time = 0;
  private lastMediaMs = 0;
  private samples = 0;

  /** Call on seeks and source changes, where media time does not continue. */
  reset(): void {
    this.samples = 0;
  }

  /** Smoothed arrival time of a frame that arrived at `now`, on the same clock as `now`. */
  advance(now: DOMHighResTimeStamp, mediaMs: number, playbackRate: number): DOMHighResTimeStamp {
    const elapsed = (mediaMs - this.lastMediaMs) / (playbackRate || 1);
    const predicted = this.time + elapsed;
    const error = now - predicted;
    this.lastMediaMs = mediaMs;
    // An error of a whole frame is a stall or a clock change, not jitter.
    if (this.samples === 0 || Math.abs(error) > elapsed) {
      this.samples = 1;
      this.time = now;
    } else {
      // Average the first frames evenly so that an unlucky first arrival does not linger.
      this.samples++;
      this.time = predicted + error * Math.max(CORRECTION_GAIN, 1 / this.samples);
    }
    return this.time;
  }
}
