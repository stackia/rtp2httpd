function findRangeEnd(ranges: TimeRanges, time: number): number | null {
  for (let i = 0; i < ranges.length; i++) {
    if (time >= ranges.start(i) && time <= ranges.end(i)) return ranges.end(i);
  }
  return null;
}

export function containsTime(ranges: TimeRanges, time: number): boolean {
  return findRangeEnd(ranges, time) !== null;
}

/**
 * Seconds of media buffered ahead of the playhead. Only counts the range that contains it:
 * after a seek to an unbuffered position, ranges further ahead are stale.
 */
export function forwardBufferAhead(video: HTMLMediaElement): number {
  const { buffered, currentTime } = video;
  return (findRangeEnd(buffered, currentTime) ?? currentTime) - currentTime;
}
