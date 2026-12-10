import { native } from "ziran";

export interface Entry {
  name: string;
  size: number;
  compressedSize: number;
  directory: boolean;
}

export interface Archive {
  ready: () => boolean;
  error: () => string;
  entries: () => Entry[];
  readText: (entry: string, maxBytes?: number) => string;
  extract: (entry: string, root: string, name: string) => void;
  close: () => void;
}

/** Opens an archive previously copied into the caller's private directory. */
export const open: (root: string, name: string) => Archive = native("zip.open");
