import type { Buffer } from "../bytes/buffer";

export interface ZlibOptions {
  level?: number;
  maxOutputLength?: number;
}

export type ZlibInput = string | Uint8Array;
export type ZlibCallback = (error: Error | null, value: Buffer) => void;

export interface ZlibOperation {
  (data: ZlibInput, options: ZlibOptions, callback: ZlibCallback): void;
  (data: ZlibInput, callback: ZlibCallback): void;
  __promisify__: (data: ZlibInput, options?: ZlibOptions) => Promise<Buffer>;
}
