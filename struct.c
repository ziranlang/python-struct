#include "py_common.h"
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

static uint64_t read_u64(const uint8_t *src, size_t nbytes, int big);

static void pack_f32(double x, uint8_t *out, int big) {
  uint32_t bits = 0;
  if (isnan(x)) {
    bits = 0x7fc00000u;
  } else {
    uint32_t sign = (x < 0.0 || (x == 0.0 && signbit(x))) ? 1u : 0u;
    double ax = fabs(x);
    if (ax == 0.0) {
      bits = sign << 31;
    } else if (isinf(ax)) {
      bits = (sign << 31) | 0x7f800000u;
    } else {
      int exp = 0;
      double m = frexp(ax, &exp);
      int e = exp + 126;
      if (e >= 255) {
        bits = (sign << 31) | 0x7f800000u;
      } else if (e <= 0) {
        uint32_t mant = (uint32_t)floor(ldexp(ax, 149) + 0.5);
        if (mant >= 0x800000u) {
          bits = (sign << 31) | (1u << 23) | (mant & 0x7fffffu);
        } else {
          bits = (sign << 31) | mant;
        }
      } else {
        uint32_t mant = (uint32_t)floor((m * 2.0 - 1.0) * 8388608.0 + 0.5);
        if (mant >= 0x800000u) {
          mant = 0;
          e++;
        }
        bits = (e >= 255) ? ((sign << 31) | 0x7f800000u)
                          : ((sign << 31) | ((uint32_t)e << 23) | (mant & 0x7fffffu));
      }
    }
  }
  write_u64(out, (uint64_t)bits, 4, big);
}

static double unpack_f32(const uint8_t *src, int big) {
  uint32_t bits = (uint32_t)read_u64(src, 4, big);
  uint32_t sign = (bits >> 31) & 1u;
  uint32_t e = (bits >> 23) & 0xffu;
  uint32_t mant = bits & 0x7fffffu;
  if (e == 0xffu) {
    return mant ? NAN : (sign ? -INFINITY : INFINITY);
  }
  double v = (e == 0) ? ldexp((double)mant, -149)
                      : ldexp(1.0 + (double)mant / 8388608.0, (int)e - 127);
  return sign ? -v : v;
}

static void pack_f64(double x, uint8_t *out, int big) {
  uint32_t hi = 0, lo = 0;
  if (isnan(x)) {
    hi = 0x7ff80000u;
  } else {
    uint32_t sign = (x < 0.0 || (x == 0.0 && signbit(x))) ? 1u : 0u;
    double ax = fabs(x);
    if (ax == 0.0) {
      hi = sign << 31;
    } else if (isinf(ax)) {
      hi = (sign << 31) | 0x7ff00000u;
    } else {
      int exp = 0;
      double m = frexp(ax, &exp);
      int e = exp + 1022;
      if (e >= 2047) {
        hi = (sign << 31) | 0x7ff00000u;
      } else if (e <= 0) {
        double scaled = ldexp(ax, 1074);
        double hi_d = floor(scaled / 4294967296.0);
        uint32_t mant_hi = (uint32_t)hi_d;
        lo = (uint32_t)floor(scaled - hi_d * 4294967296.0 + 0.5);
        hi = (sign << 31) | (mant_hi & 0xfffffu);
      } else {
        double frac = (m * 2.0 - 1.0) * 1048576.0; /* 2^20 */
        double hi_d = floor(frac);
        double lo_d = floor((frac - hi_d) * 4294967296.0 + 0.5);
        uint32_t mant_hi = (uint32_t)hi_d;
        if (lo_d >= 4294967296.0) {
          lo_d -= 4294967296.0;
          mant_hi++;
          if (mant_hi >= 0x100000u) {
            mant_hi = 0;
            e++;
          }
        }
        lo = (uint32_t)lo_d;
        hi = (e >= 2047) ? ((sign << 31) | 0x7ff00000u)
                         : ((sign << 31) | ((uint32_t)e << 20) | (mant_hi & 0xfffffu));
      }
    }
  }
  write_u64(out + (big ? 0 : 4), (uint64_t)hi, 4, big);
  write_u64(out + (big ? 4 : 0), (uint64_t)lo, 4, big);
}

static double unpack_f64(const uint8_t *src, int big) {
  uint32_t hi = (uint32_t)read_u64(src + (big ? 0 : 4), 4, big);
  uint32_t lo = (uint32_t)read_u64(src + (big ? 4 : 0), 4, big);
  uint32_t sign = (hi >> 31) & 1u;
  uint32_t e = (hi >> 20) & 0x7ffu;
  uint32_t mant_hi = hi & 0xfffffu;
  if (e == 0x7ffu) {
    return (mant_hi || lo) ? NAN : (sign ? -INFINITY : INFINITY);
  }
  double mant = (double)mant_hi * 4294967296.0 + (double)lo;
  double v = (e == 0) ? ldexp(mant, -1074)
                      : ldexp(1.0 + mant / 4503599627370496.0, (int)e - 1023);
  return sign ? -v : v;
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
        out[pos++] = zxv_truth(v) ? 1 : 0;
      } else if (code == 'f') {
        pack_f32(zxv_as_number(v), out + pos, big);
        pos += 4;
      } else if (code == 'd') {
        pack_f64(zxv_as_number(v), out + pos, big);
        pos += 8;
      } else {
        int64_t iv = (int64_t)zxv_as_number(v);
        write_u64(out + pos, (uint64_t)iv, sz, big);
        pos += sz;
      }
    }
  }
  return zxv_null();
}

static zx_value unpack_from_buf(const char *fmt, const uint8_t *buf, size_t blen) {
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
      } else if (code == 'f') {
        zxv_set(out, zxv_number((double)idx++), zxv_number(unpack_f32(buf + pos, big)));
      } else if (code == 'd') {
        zxv_set(out, zxv_number((double)idx++), zxv_number(unpack_f64(buf + pos, big)));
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
  zx_value out = unpack_from_buf(fmt, buf, blen);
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
  Value out = unpack_from_buf(fmt, data + offset, size);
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
    zx_set(result, i / size, unpack_from_buf(fmt, data + i, size));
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
  return py_unpack(zx_undefined(), prepend_format(self, args));
}

static Value struct_obj_pack_into(Value self, Value args) {
  return py_pack_into(zx_undefined(), prepend_format(self, args));
}

static Value struct_obj_unpack_from(Value self, Value args) {
  return py_unpack_from(zx_undefined(), prepend_format(self, args));
}

static Value struct_obj_iter_unpack(Value self, Value args) {
  return py_iter_unpack(zx_undefined(), prepend_format(self, args));
}

static zx_value struct_ctor(zx_value ctx, zx_value args) {
  (void)ctx;
  zx_value fmt = zxv_get(args, zxv_number(0));
  zx_value sz = py_calcsize(zxv_undefined(), zxv_list(fmt));
  zx_value obj = zxv_record("format", fmt, "size", sz);
  zxv_set(obj, zxv_string("pack"), zxv_bind(struct_obj_pack, obj));
  zxv_set(obj, zxv_string("unpack"), zxv_bind(struct_obj_unpack, obj));
  zx_set(obj, "pack_into", zxv_bind(struct_obj_pack_into, obj));
  zx_set(obj, "unpack_from", zxv_bind(struct_obj_unpack_from, obj));
  zx_set(obj, "iter_unpack", zxv_bind(struct_obj_iter_unpack, obj));
  return obj;
}

static void zx_module_init(void) {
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
