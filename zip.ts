import { native } from "ziran";
import { zx_zip_begin, zx_zip_create, zx_zip_open } from "./client.c";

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
  /** Writes the entry into a new file. Each file is on the disk before the next one starts,
      which is slow for many: with sync false a power cut can still damage them, so only
      where they can be unpacked again. */
  extract: (
    entry: string,
    root: string,
    name: string,
    options?: { sync?: boolean }
  ) => void;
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

export interface Limits {
  /** For the archive as well as for all its files together: 64 MiB, at most 2 GiB less
      one byte. */
  maxBytes?: number;
  /** 1,024, at most 65,535. */
  maxEntries?: number;
}

/** Opens an archive previously copied into the caller's private directory. It is read
    in place, so memory does not limit its size. */
export const open: (root: string, name: string, limits?: Limits) => Archive = (
  root: unknown,
  name: unknown,
  limits?: unknown
) => zx_zip_open(files, root, name, limits) as Archive;

/** Writes an archive straight into a file. Any error throws and removes it. */
export interface Writer {
  /** Adds the file root/name unchanged as entry. */
  write: (root: string, name: string, entry: string) => void;
  /** Adds text or bytes, compressed where that makes them smaller. */
  writestr: (entry: string, data: string | number[] | Uint8Array) => void;
  /** Completes the archive, which only then takes its place. */
  close: () => void;
  abort: () => void;
}

/** Starts the archive root/name, replacing a file of that name when it is complete. */
export const create: (root: string, name: string, limits?: Limits) => Writer = (
  root: unknown,
  name: unknown,
  limits?: unknown
) => zx_zip_create(files, root, name, limits) as Writer;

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
