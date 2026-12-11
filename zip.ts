import { native } from "ziran";
import { zx_zip_begin, zx_zip_open } from "./client.c";

function files(request: unknown): unknown {
  const call = native("zip.files") as (request: unknown) => unknown;
  return call(request);
}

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
  readBytes: (entry: string, maxBytes?: number) => number[];
  extract: (entry: string, root: string, name: string) => void;
  /** Verify the declared size, CRC-32 and expected SHA-256 in bounded chunks. */
  checkEntry: (entry: string, size: number, sha256: string) => boolean;
  /** Atomically replace a private file after the same verification. */
  extractChecked: (
    entry: string,
    size: number,
    sha256: string,
    root: string,
    name: string
  ) => boolean;
  close: () => void;
}

/** Opens an archive previously copied into the caller's private directory. */
export const open: (root: string, name: string) => Archive = (
  root: unknown,
  name: unknown
) => zx_zip_open(files, root, name) as Archive;

export interface ByteBuffer {
  /** Append up to 1 MiB. Invalid bytes or excess input permanently close it. */
  append: (bytes: number[]) => boolean;
  /** Consume the complete buffer and validate the ZIP directory. */
  finish: () => Archive | undefined;
  close: () => void;
}

/** Assemble an archive of exactly size bytes (22 bytes to 64 MiB) in C.
    Entry reads verify the complete extracted content and CRC before returning. */
export const beginBytes: (size: number) => ByteBuffer | undefined = (size: unknown) =>
  zx_zip_begin(files, size) as ByteBuffer | undefined;
