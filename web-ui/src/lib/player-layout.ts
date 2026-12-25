/** The player's side-by-side layout. Keep in sync with the `split` variant in index.css. */
const SPLIT_LAYOUT_QUERY = "(min-width: 560px) and (min-aspect-ratio: 5/4)";

export function isSplitLayout(): boolean {
  return window.matchMedia(SPLIT_LAYOUT_QUERY).matches;
}

/** Whether the right safe-area inset may only mirror the cutout on the left. */
export function hasMirroredRightInset(): boolean {
  // At 90° the cutout is on the left, and iOS reports the same inset on the right although nothing
  // is there. At 270° and other angles, including naturally landscape devices, the inset is real.
  const { angle, type } = screen.orientation;
  return type.startsWith("landscape") && angle === 90;
}
