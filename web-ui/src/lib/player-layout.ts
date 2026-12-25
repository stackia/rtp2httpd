/** The player's side-by-side layout. Keep in sync with the `split` variant in index.css. */
const SPLIT_LAYOUT_QUERY = "(min-width: 560px) and (min-aspect-ratio: 5/4)";

export function isSplitLayout(): boolean {
  return window.matchMedia(SPLIT_LAYOUT_QUERY).matches;
}
