#include "../bytes/ieee754.h"
#include "../python/py_common.h"
#include <zx.h>

static size_t item_size(char code) {
  switch (code) {
  case 'x':
  case 'c':
  case 'b':
  case 'B':
  case '?':
  case 's':
  case 'p':
    return 1;
  case 'h':
  case 'H':
  case 'e':
    return 2;
  case 'i':
  case 'I':
  case 'l':
  case 'L':
  case 'f':
    return 4;
  case 'q':
  case 'Q':
  case 'd':
    return 8;
  default:
    py_throw("error", "bad char in struct format");
  }
}

static int is_big_endian(const char **fmt) {
  char c = **fmt;
  if (c == '<') {
    (*fmt)++;
    return 0;
  }
  if (c == '>' || c == '!') {
    (*fmt)++;
    return 1;
  }
  if (c == '=' || c == '@') {
    (*fmt)++;
    return 0;
  }
  return 0;
}

static size_t calc_size_cstr(const char *fmt) {
  is_big_endian(&fmt);
  size_t total = 0;
  while (*fmt) {
    if (*fmt == ' ' || *fmt == '\t') {
      fmt++;
      continue;
    }
    size_t count = 1;
    if (*fmt >= '0' && *fmt <= '9') {
      count = 0;
      while (*fmt >= '0' && *fmt <= '9') {
        count = count * 10 + (size_t)(*fmt++ - '0');
      }
      if (!*fmt) {
        py_throw("error", "repeat count given without format specifier");
      }
    }
    total += count * item_size(*fmt++);
  }
  return total;
}

static void write_u64(uint8_t *dst, uint64_t val, size_t nbytes, int big) {
  for (size_t i = 0; i < nbytes; i++) {
    size_t shift = big ? (nbytes - 1 - i) * 8 : i * 8;
    dst[i] = (uint8_t)((val >> shift) & 0xffu);
  }
}

static uint64_t read_u64(const uint8_t *src, size_t nbytes, int big) {
  uint64_t val = 0;
  for (size_t i = 0; i < nbytes; i++) {
    size_t shift = big ? (nbytes - 1 - i) * 8 : i * 8;
    val |= ((uint64_t)src[i]) << shift;
  }
  return val;
}

static zx_value pack_into_buf(const char *fmt, zx_value args, size_t arg_start,
                              uint8_t *out, size_t out_len) {
  int big = is_big_endian(&fmt);
  size_t pos = 0, aidx = arg_start, argc = (size_t)zxv_length(args);
  while (*fmt) {
    if (*fmt == ' ' || *fmt == '\t') {
      fmt++;
      continue;
    }
    size_t count = 1;
    int has_count = 0;
    if (*fmt >= '0' && *fmt <= '9') {
      has_count = 1;
      count = 0;
      while (*fmt >= '0' && *fmt <= '9') {
        count = count * 10 + (size_t)(*fmt++ - '0');
      }
    }
    char code = *fmt++;
    size_t sz = item_size(code);
    if (pos + count * sz > out_len) {
      py_throw("error", "buffer too small for pack");
    }
    if (code == 'x') {
      memset(out + pos, 0, count);
      pos += count;
      continue;
    }
    if (code == 's' || code == 'p') {
      if (aidx >= argc) {
        py_throw("error", "pack requires more arguments");
      }
      size_t blen = 0;
      uint8_t *src = py_bytes_data(zxv_get(args, zxv_number((double)aidx++)), &blen);
      if (code == 's') {
        size_t copy = blen < count ? blen : count;
        memset(out + pos, 0, count);
        memcpy(out + pos, src, copy);
      } else {
        size_t maxc = count > 0 ? count - 1 : 0;
        size_t copy = blen < maxc ? blen : maxc;
        if (copy > 255) {
          copy = 255;
        }
        memset(out + pos, 0, count);
        if (count > 0) {
          out[pos] = (uint8_t)copy;
          memcpy(out + pos + 1, src, copy);
        }
      }
      free(src);
      pos += count;
      continue;
    }
    (void)has_count;
    for (size_t k = 0; k < count; k++) {
      if (aidx >= argc) {
        py_throw("error", "pack requires more arguments");
      }
      zx_value v = zxv_get(args, zxv_number((double)aidx++));
      if (code == 'c') {
        size_t blen = 0;
        uint8_t *src = py_bytes_data(v, &blen);
        if (blen != 1) {
          free(src);
          py_throw("error", "char format requires a bytes object of length 1");
        }
        out[pos++] = src[0];
        free(src);
      } else if (code == '?') {
        out[pos++] = py_truth(v) ? 1 : 0;
      } else if (code == 'e' || code == 'f' || code == 'd') {
        double value = zxv_as_number(v);
        /* Finite values at the midpoint above the largest binary16 round to
         * infinity. Python signals overflow instead of storing that result. */
        if (code == 'e' && isfinite(value) && fabs(value) >= 65520.0) {
          py_throw("OverflowError", "float too large to pack with e format");
        }
        ziran_pack_float_ordered(out + pos, value, (int)sz, big);
        pos += sz;
      } else {
        int64_t iv = (int64_t)zxv_as_number(v);
        write_u64(out + pos, (uint64_t)iv, sz, big);
        pos += sz;
      }
    }
  }
  return zxv_null();
}

static zx_value unpack_from_buf(zx_value ctx, const char *fmt, const uint8_t *buf,
                                size_t blen) {
  int big = is_big_endian(&fmt);
  zx_value out = zxv_array();
  size_t pos = 0, idx = 0;
  while (*fmt) {
    if (*fmt == ' ' || *fmt == '\t') {
      fmt++;
      continue;
    }
    size_t count = 1;
    if (*fmt >= '0' && *fmt <= '9') {
      count = 0;
      while (*fmt >= '0' && *fmt <= '9') {
        count = count * 10 + (size_t)(*fmt++ - '0');
      }
    }
    char code = *fmt++;
    size_t sz = item_size(code);
    if (pos + count * sz > blen) {
      py_throw("error", "unpack requires a buffer of sufficient size");
    }
    if (code == 'x') {
      pos += count;
      continue;
    }
    if (code == 's') {
      zxv_set(out, zxv_number((double)idx++), py_make_bytes(buf + pos, count));
      pos += count;
      continue;
    }
    if (code == 'p') {
      size_t plen = count > 0 ? buf[pos] : 0;
      if (plen > count - 1) {
        plen = count - 1;
      }
      zxv_set(out, zxv_number((double)idx++), py_make_bytes(buf + pos + 1, plen));
      pos += count;
      continue;
    }
    for (size_t k = 0; k < count; k++) {
      if (code == 'c') {
        zxv_set(out, zxv_number((double)idx++), py_make_bytes(buf + pos, 1));
      } else if (code == '?') {
        zxv_set(out, zxv_number((double)idx++), zxv_boolean(buf[pos] != 0));
      } else if (code == 'e' || code == 'f' || code == 'd') {
        zxv_set(out, zxv_number((double)idx++),
                py_float(ctx, ziran_unpack_float_ordered(buf + pos, (int)sz, big)));
      } else {
        uint64_t u = read_u64(buf + pos, sz, big);
        if (code == 'b') {
          zxv_set(out, zxv_number((double)idx++), zxv_number((double)(int8_t)u));
        } else if (code == 'B') {
          zxv_set(out, zxv_number((double)idx++), zxv_number((double)(uint8_t)u));
        } else if (code == 'h') {
          zxv_set(out, zxv_number((double)idx++), zxv_number((double)(int16_t)u));
        } else if (code == 'H') {
          zxv_set(out, zxv_number((double)idx++), zxv_number((double)(uint16_t)u));
        } else if (code == 'i' || code == 'l') {
          zxv_set(out, zxv_number((double)idx++), zxv_number((double)(int32_t)u));
        } else if (code == 'I' || code == 'L') {
          zxv_set(out, zxv_number((double)idx++), zxv_number((double)(uint32_t)u));
        } else if (code == 'q') {
          zxv_set(out, zxv_number((double)idx++), zxv_number((double)(int64_t)u));
        } else {
          zxv_set(out, zxv_number((double)idx++), zxv_number((double)u));
        }
      }
      pos += sz;
    }
  }
  return py_tuple_from_array(out);
}

static zx_value py_calcsize(zx_value ctx, zx_value args) {
  (void)ctx;
  char *fmt = py_cstr(zxv_get(args, zxv_number(0)), NULL);
  size_t sz = calc_size_cstr(fmt);
  free(fmt);
  return zxv_number((double)sz);
}

static zx_value py_pack(zx_value ctx, zx_value args) {
  (void)ctx;
  char *fmt = py_cstr(zxv_get(args, zxv_number(0)), NULL);
  size_t sz = calc_size_cstr(fmt);
  uint8_t *buf = (uint8_t *)calloc(sz ? sz : 1, 1);
  pack_into_buf(fmt, args, 1, buf, sz);
  zx_value out = py_make_bytes(buf, sz);
  free(buf);
  free(fmt);
  return out;
}

static zx_value py_unpack(zx_value ctx, zx_value args) {
  (void)ctx;
  char *fmt = py_cstr(zxv_get(args, zxv_number(0)), NULL);
  size_t sz = calc_size_cstr(fmt);
  size_t blen = 0;
  uint8_t *buf = py_bytes_data(zxv_get(args, zxv_number(1)), &blen);
  if (blen != sz) {
    free(buf);
    free(fmt);
    py_throw("error", "unpack requires a buffer of exact size");
  }
  zx_value out = unpack_from_buf(ctx, fmt, buf, blen);
  free(buf);
  free(fmt);
  return out;
}

static size_t buffer_offset(Value v, size_t len, size_t size) {
  double offset = py_absent(v) ? 0 : zx_number(v);
  if (offset < 0) {
    offset += len;
  }
  if (offset < 0 || offset != floor(offset) || size > len || offset > len - size) {
    py_throw("error", "record does not fit in buffer");
  }
  return (size_t)offset;
}

static Value py_unpack_from(Value ctx, Value args) {
  (void)ctx;
  char *fmt = py_cstr(zx_get(args, 0), NULL);
  size_t size = calc_size_cstr(fmt), len;
  uint8_t *data = py_bytes_data(zx_get(args, 1), &len);
  size_t offset = buffer_offset(zx_get(args, 2), len, size);
  Value out = unpack_from_buf(ctx, fmt, data + offset, size);
  free(fmt);
  free(data);
  return out;
}

static Value py_pack_into(Value ctx, Value args) {
  (void)ctx;
  char *fmt = py_cstr(zx_get(args, 0), NULL);
  size_t size = calc_size_cstr(fmt);
  Value target = zx_get(args, 1);
  int view = zx_truth(zx_get(target, "$buffer"));
  if (view && zx_number(zx_get(target, "$stride")) != 1) {
    py_throw("BufferError", "expected a contiguous buffer");
  }
  size_t len = view ? (size_t)zx_number(zx_method(target, "__len__"))
                    : (size_t)zx_length(target);
  size_t offset = buffer_offset(zx_get(args, 2), len, size);
  uint8_t *data = calloc(size ? size : 1, 1);
  pack_into_buf(fmt, args, 3, data, size);
  for (size_t i = 0; i < size; i++) {
    if (view) {
      zx_method(target, "__setitem__", offset + i, data[i]);
    } else {
      zx_set(target, offset + i, data[i]);
    }
  }
  free(fmt);
  free(data);
  return zx_null();
}

static Value py_iter_unpack(Value ctx, Value args) {
  (void)ctx;
  char *fmt = py_cstr(zx_get(args, 0), NULL);
  size_t size = calc_size_cstr(fmt), len;
  uint8_t *data = py_bytes_data(zx_get(args, 1), &len);
  if (!size || len % size) {
    free(fmt);
    free(data);
    py_throw("error", "iter_unpack requires a nonzero record size dividing the buffer");
  }
  Value result = zx_array();
  for (size_t i = 0; i < len; i += size) {
    zx_set(result, i / size, unpack_from_buf(ctx, fmt, data + i, size));
  }
  free(fmt);
  free(data);
  return result;
}

static Value struct_error(Value ctx, Value args) {
  (void)ctx;
  return zx_props("kind", "error", "message", zx_get(args, 0), "args",
                  py_tuple_from_array(args));
}

static zx_value prepend_format(zx_value self, zx_value args) {
  zx_value full = zxv_array();
  zxv_set(full, zxv_number(0), zxv_get(self, zxv_string("format")));
  size_t len = (size_t)zxv_length(args);
  for (size_t i = 0; i < len; i++) {
    zxv_set(full, zxv_number((double)(i + 1)), zxv_get(args, zxv_number((double)i)));
  }
  return full;
}

static Value struct_obj_pack(Value self, Value args) {
  return py_pack(zx_undefined(), prepend_format(self, args));
}

static Value struct_obj_unpack(Value self, Value args) {
  return py_unpack(self, prepend_format(self, args));
}

static Value struct_obj_pack_into(Value self, Value args) {
  return py_pack_into(zx_undefined(), prepend_format(self, args));
}

static Value struct_obj_unpack_from(Value self, Value args) {
  return py_unpack_from(self, prepend_format(self, args));
}

static Value struct_obj_iter_unpack(Value self, Value args) {
  return py_iter_unpack(self, prepend_format(self, args));
}

static zx_value struct_ctor(zx_value ctx, zx_value args) {
  (void)ctx;
  zx_value fmt = zxv_get(args, zxv_number(0));
  zx_value sz = py_calcsize(zxv_undefined(), zxv_list(fmt));
  zx_value obj =
      zxv_record("format", fmt, "size", sz, "$float", py_numeric_factory(ctx));
  zxv_set(obj, zxv_string("pack"), zxv_bind(struct_obj_pack, obj));
  zxv_set(obj, zxv_string("unpack"), zxv_bind(struct_obj_unpack, obj));
  zx_set(obj, "pack_into", zxv_bind(struct_obj_pack_into, obj));
  zx_set(obj, "unpack_from", zxv_bind(struct_obj_unpack_from, obj));
  zx_set(obj, "iter_unpack", zxv_bind(struct_obj_iter_unpack, obj));
  return obj;
}

static Value python_numeric(Value unused, Value args) {
  (void)unused;
  Value ctx = py_numeric_context(zx_get(args, 0), zx_undefined());
  return zx_props("unpack", zxv_bind(py_unpack, ctx), "unpack_from",
                  zxv_bind(py_unpack_from, ctx), "iter_unpack",
                  zxv_bind(py_iter_unpack, ctx), "Struct", zxv_bind(struct_ctor, ctx));
}

static void zx_module_init(void) {
  zxv_export("_python_numeric", zxv_bind(python_numeric, zx_undefined()),
             "(wrap: (value: number) => any) => any");
  Value error = zxv_bind(struct_error, zx_undefined());
  zx_set(error, "kind", "error");
  zx_set(error, "__name__", "error");
  zxv_export("error", error, "any");
  zxv_export(
      "pack_into", zxv_bind(py_pack_into, zx_undefined()),
      "(format: string, buffer: Uint8Array, offset: number, ...values: any[]) => void");
  zxv_export("iter_unpack", zxv_bind(py_iter_unpack, zx_undefined()),
             "(format: string, buffer: Uint8Array) => any[]");
  zxv_export("calcsize", zxv_bind(py_calcsize, zxv_undefined()),
             "(format: string) => number");
  zxv_export("pack", zxv_bind(py_pack, zxv_undefined()),
             "(format: string, ...values: any[]) => Uint8Array");
  zxv_export("unpack", zxv_bind(py_unpack, zxv_undefined()),
             "(format: string, buffer: Uint8Array) => any[]");
  zxv_export("unpack_from", zxv_bind(py_unpack_from, zxv_undefined()),
             "(format: string, buffer: Uint8Array, offset?: number) => any[]");
  zxv_export("Struct", zxv_bind(struct_ctor, zxv_undefined()),
             "(format: string) => any");
}
