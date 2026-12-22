/* Keep the C codec entry points private in the portable module. */
#define ZIRAN_ZIP_API static
#include "codecs.c"
#include "deflate.c"
#include <math.h>
#include <ziran_value.h>

static zx_value text(const char *s) {
  return zxv_string(s);
}

static zx_value argument(zx_value args, int index) {
  return zxv_get(args, zxv_number(index));
}

static void fail(zx_value error, const char *code) {
  zxv_set(error, text("code"), text(code));
  zxv_throw(error);
}

static double option(zx_value options, const char *name, double initial, double low,
                     double high) {
  if (zxv_equal(options, zxv_null()) ||
      !zxv_equal(zxv_typeof(options), text("object"))) {
    return initial;
  }
  zx_value value = zxv_get(options, text(name));
  if (zxv_equal(value, zxv_undefined())) {
    return initial;
  }
  if (!zxv_is_number(value)) {
    fail(zxv_type_error(text("Expected a numeric zlib option")),
         "ERR_INVALID_ARG_TYPE");
  }
  double n = zxv_as_number(value);
  if (!(n >= low && n <= high && n == floor(n))) {
    fail(zxv_range_error(text("Zlib option out of range")), "ERR_OUT_OF_RANGE");
  }
  return n;
}

static zx_value transform(zx_value unpack, zx_value args) {
  zx_value data = argument(args, 0), options = argument(args, 1);
  int level = (int)option(options, "level", -1, -1, 9);
  size_t limit = (size_t)option(options, "maxOutputLength", UINT32_MAX, 1, UINT32_MAX);
  if (zxv_is_string(data)) {
    data = zxv_call2(zxv_import("ziran/bytes/buffer.c", "zx_buffer_from"), data,
                     zxv_undefined());
  }
  size_t size = (size_t)zxv_length(data);
  uint8_t *input = malloc(size ? size : 1);
  if (!input) {
    fail(zxv_error(text("Insufficient memory")), "Z_MEM_ERROR");
  }
  for (size_t i = 0; i < size; i++) {
    input[i] = (uint8_t)zxv_as_number(zxv_get(data, zxv_number(i)));
  }
  size_t length = 0;
  ZcStatus status = ZC_OK;
  uint8_t *output = zxv_truth(unpack)
                        ? zc_gunzip(input, size, limit, &length, &status)
                        : zc_compress(ZC_GZIP, input, size, level, &length);
  free(input);
  if (status == ZC_LIMIT || length > limit) {
    free(output);
    fail(zxv_range_error(text("Cannot create a Buffer larger than maxOutputLength")),
         "ERR_BUFFER_TOO_LARGE");
  }
  if (!output) {
    if (status == ZC_TRUNCATED) {
      fail(zxv_error(text("unexpected end of file")), "Z_BUF_ERROR");
    }
    if (status == ZC_INVALID) {
      fail(zxv_error(text("Invalid gzip data")), "Z_DATA_ERROR");
    }
    fail(zxv_error(text("Insufficient memory")), "Z_MEM_ERROR");
  }
  zx_value result = zxv_new_bytes(zxv_number(length));
  for (size_t i = 0; i < length; i++) {
    zxv_set(result, zxv_number(i), zxv_number(output[i]));
  }
  free(output);
  return zxv_call1(zxv_import("ziran/bytes/buffer.c", "zx_buffer_wrap"), result);
}

static zx_value run(zx_value job, zx_value args) {
  (void)args;
  return transform(argument(job, 0), argument(job, 1));
}

static zx_value settle(zx_value result, zx_value unpack, zx_value args) {
  zx_value outcome = zxv_protect(zxv_bind(run, zxv_list(unpack, args)));
  zxv_awaitable_settle(result, argument(outcome, 1), !zxv_truth(argument(outcome, 0)));
  return zxv_undefined();
}

static zx_value promised(zx_value unpack, zx_value args) {
  zx_value result = zxv_awaitable_new();
  zxv_job_enqueue(zxv_callback(settle), zxv_list(result, unpack, args));
  return result;
}

static zx_value completed(zx_value callback, zx_value value) {
  return zxv_call2(callback, zxv_null(), value);
}

static zx_value failed(zx_value callback, zx_value error) {
  return zxv_call1(callback, error);
}

static zx_value callback_api(zx_value unpack, zx_value args) {
  zx_value callback = argument(args, 1);
  if (!zxv_equal(zxv_typeof(callback), text("function"))) {
    callback = argument(args, 2);
  }
  if (!zxv_equal(zxv_typeof(callback), text("function"))) {
    fail(zxv_type_error(text("Expected a callback function")), "ERR_INVALID_ARG_TYPE");
  }
  zxv_awaitable_react(promised(unpack, args), zxv_callback(completed),
                      zxv_callback(failed), callback);
  return zxv_undefined();
}

static zx_value operation(int decompress) {
  zx_value unpack = zxv_boolean(decompress);
  zx_value fn = zxv_bind(callback_api, unpack);
  zxv_set(fn, text("__promisify__"), zxv_bind(promised, unpack));
  return fn;
}

/* Declared public types beside the exports. C's own scalars carry the
 * types: double is number, char pointers are strings, bare zx_value is
 * any; the annotations cover what C has no word for. The gzip callbacks
 * accept either (data, callback) or (data, options, callback); the
 * declared vocabulary carries one signature, so the full form is spelled
 * and __promisify__ stays a runtime property. */
typedef struct ZlibOptions {
  ZX_OPTIONAL double level;
  ZX_OPTIONAL double maxOutputLength;
} ZlibOptions;

typedef union ZlibInput {
  const char *u0;
  ZX_BYTES zx_value u1;
} ZlibInput;

typedef void ZlibCallback(
    zx_value error,
    ZX_BYTES zx_value value
);

ZX_BYTES zx_value gzipSync(
    ZlibInput data,
    ZX_OPTIONAL ZlibOptions options
);
ZX_BYTES zx_value gunzipSync(
    ZlibInput data,
    ZX_OPTIONAL ZlibOptions options
);

void gzip(ZlibInput data, ZlibOptions options, ZlibCallback callback);
void gunzip(ZlibInput data, ZlibOptions options, ZlibCallback callback);

static void zx_module_init(void) {
  zxv_type_source(
      "type ZlibCallback = (error: { name: string; message: string; stack?: string; } | null, value: Uint8Array) => void;\n"
      "export interface ZlibOperation { (data: ZlibInput, options: ZlibOptions, "
      "callback: ZlibCallback): void; (data: ZlibInput, callback: ZlibCallback): void; "
      "__promisify__: (data: ZlibInput, options?: ZlibOptions) => Promise<Uint8Array>; "
      "}\n"
      "export declare const gzip: ZlibOperation;\n"
      "export declare const gunzip: ZlibOperation;\n");
  zxv_declared_public();
  zxv_export("gzipSync", zxv_bind(transform, zxv_boolean(0)));
  zxv_export("gunzipSync", zxv_bind(transform, zxv_boolean(1)));
  zxv_export("gzip", operation(0));
  zxv_export("gunzip", operation(1));
}
