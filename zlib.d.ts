// Generated from the ZX01 image descriptor table.
export type ZlibOperation = (((
  arg0: ZlibInput,
  arg1: ZlibOptions,
  arg2: ZlibCallback
) => void) & {
  __promisify__: (arg0: ZlibInput, arg1?: ZlibOptions) => Promise<Uint8Array>;
}) &
  ((arg0: ZlibInput, arg1: ZlibCallback) => void);
export type ZlibCallback = (
  arg0: { name: string; message: string; stack?: string } | null,
  arg1: Uint8Array
) => void;

export interface ZlibOptions {
  level?: number;
  maxOutputLength?: number;
}

export type ZlibInput = string | Uint8Array;
export declare const gunzip: ZlibOperation;
export declare const gzip: ZlibOperation;

export declare function gunzipSync(arg0: ZlibInput, arg1?: ZlibOptions): Uint8Array;

export declare function gzipSync(arg0: ZlibInput, arg1?: ZlibOptions): Uint8Array;
