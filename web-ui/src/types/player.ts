export interface Source {
  url: string;
  catchup?: string;
  catchupSource?: string;
  label?: string;
}

export interface Channel {
  /** Channel number, unique in the playlist: `tvg-chno` ("5" or "5.1") or an assigned integer. */
  id: string;
  name: string;
  logo?: string;
  groups: string[];
  tvgId?: string;
  tvgName?: string;
  /** Normalized `tvg-chno`; absent when missing or invalid. */
  tvgChno?: string;
  sources: Source[];
}

export interface EPGProgram {
  /** Unique among the channel's programmes: the timeline and the guide list key their rows by it. */
  id: string;
  title?: string;
  start: Date;
  end: Date;
}

export interface M3UMetadata {
  tvgUrl?: string;
  channels: Channel[];
  groups: string[];
}
