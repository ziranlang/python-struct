#include "../bytes/ieee754.h"
#include "../python/py_common.h"
#include "../python/py_text.h"
#include <zx.h>

static Value error_type(void);

static Value add_note(Value error, Value args) {
  Value note = zx_get(args, 0);
  if (zx_length(args) != 1 || !zxv_is_string(note)) {
    py_throw("TypeError", "add_note() requires one string argument");
  }
  Value notes = zx_get(error, "__notes__");
  if (py_absent(notes)) {
    notes = zx_array();
    zx_set(error, "__notes__", notes);
  }
  zxv_append(notes, note);
  return zx_null();
}

static Value with_traceback(Value error, Value args) {
  Value trace = zx_get(args, 0);
  if (zx_length(args) != 1 ||
      (!py_absent(trace) && !zx_equal(zx_get(trace, "kind"), zx("traceback")))) {
    py_throw("TypeError", "__traceback__ must be a traceback or None");
  }
  zx_set(error, "__traceback__", py_absent(trace) ? zx_null() : trace);
  return error;
}

static Value make_error(Value ctx, Value args) {
  (void)ctx;
  Value message = zx_length(args) ? zx_get(args, 0) : zx("");
  Value error = zx_props("$type", error_type(), "kind", "error", "message", message,
                         "args", py_tuple_from_array(args), "__traceback__", zx_null());
  zx_set(error, "add_note", zxv_bind(add_note, error));
  zx_set(error, "with_traceback", zxv_bind(with_traceback, error));
  return error;
}

static Value error_type(void) {
  static Value type;
  if (!zx_equal(zxv_typeof(type), "function")) {
    type = zxv_bind(make_error, zx_undefined());
    zx_set(type, "kind", "error");
    zx_set(type, "__name__", "error");
    zx_set(type, "__module__", "struct");
  }
  return type;
}

static void fail_with(Value message) {
  zxv_throw(make_error(zx_undefined(), zx_list(message)));
}

static void fail(const char *message) {
  fail_with(zx(message));
}

/* A format says the byte order once and then lists items. Without a sign or with '@',
 * items have the sizes and the alignment of a 64-bit machine. */
typedef struct {
  const char *at;
  int big, native;
  char code;
  size_t count, size, offset, stride;
} Format;

static size_t item_size(char code, int native) {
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
  case 'f':
    return 4;
  case 'l':
  case 'L':
    return native ? 8 : 4;
  case 'n':
  case 'N':
  case 'P':
    return native ? 8 : 0;
  case 'q':
  case 'Q':
  case 'd':
    return 8;
  default:
    return 0;
  }
}

static Format format_start(const char *text) {
  Format f = {text, 0, 1, 0, 0, 0, 0, 0};
  if (*text && strchr("<>!=@", *text)) {
    f.at++;
    f.big = *text == '>' || *text == '!';
    f.native = *text == '@';
  }
  return f;
}

/* Reads the next item. OFFSET becomes the place of its first byte. */
static int format_next(Format *f) {
  if (f->count) {
    f->offset += (f->count - 1) * f->stride + f->size;
  }
  while (*f->at == ' ' || (*f->at >= '\t' && *f->at <= '\r')) {
    f->at++;
  }
  f->code = 0;
  if (!*f->at) {
    return 0;
  }
  f->count = 1;
  if (*f->at >= '0' && *f->at <= '9') {
    f->count = 0;
    while (*f->at >= '0' && *f->at <= '9') {
      f->count = f->count * 10 + (size_t)(*f->at++ - '0');
      if (f->count > 0x7fffffff) {
        fail("total struct size too long");
      }
    }
    if (!*f->at) {
      fail("repeat count given without format specifier");
    }
  }
  f->code = *f->at++;
  f->size = item_size(f->code, f->native);
  if (!f->size) {
    fail("bad char in struct format");
  }
  f->stride = f->size;
  if (f->native) {
    f->offset += (f->size - f->offset % f->size) % f->size;
  } else if (f->count == 1 && f->code != 'x' && f->code != 's' && f->code != 'p') {
    /* Standard layouts have no implicit alignment. Group identical scalars
     * separated by the same padding, leaving trailing padding for the next
     * field. String counts describe one value and must stay separate. */
    const char *next = f->at;
    while (*next == 'x') {
      next++;
    }
    if (*next == f->code) {
      size_t gap = (size_t)(next - f->at);
      f->stride += gap;
      do {
        f->count++;
        f->at = ++next;
        while (*next == 'x') {
          next++;
        }
      } while (*next == f->code && (size_t)(next - f->at) == gap);
    }
  }
  return 1;
}

static int is_text(char code) {
  return code == 's' || code == 'p';
}

/* Keep the first parsed field for the codec. Scalar records and homogeneous
 * runs then require no second format scan, even across iter_unpack records. */
static size_t record_size(const char *text, size_t *items, Format *initial) {
  Format f = format_start(text);
  size_t values = 0;
  format_next(&f);
  if (initial) {
    *initial = f;
  }
  while (f.code) {
    values += f.code == 'x' ? 0 : is_text(f.code) ? 1 : f.count;
    format_next(&f);
  }
  if (items) {
    *items = values;
  }
  return f.offset;
}

static Value count_text(double number) {
  return zxv_to_string(zx(number));
}

static char *format_text(Value value) {
  size_t length;
  char *text;
  if (zxv_is_string(value)) {
    /* CPython converts str to ASCII before it checks the format for NULs.
     * A non-ASCII run is reported in Python characters, not UTF-16 units. */
    length = (size_t)zx_length(value);
    text = malloc(length + 1);
    if (!text) {
      py_throw("MemoryError", "out of memory");
    }
    for (size_t i = 0; i < length; i++) {
      unsigned unit = (unsigned)zxv_char_code(value, i);
      if (unit >= 128) {
        free(text);
        size_t at = i, end = i;
        while (at < length && py_string_point(value, &at) >= 128) {
          end++;
        }
        Value types = zxv_import("ziran/python/exceptions.c", "types");
        zxv_throw(zx_call(zx_get(types, "UnicodeEncodeError"), "ascii", value, i, end,
                          "ordinal not in range(128)"));
      }
      text[i] = (char)unit;
    }
  } else {
    if (!py_is_bytes(value)) {
      py_throw_val("TypeError", zx_join("Struct() argument 1 must be a str or bytes "
                                        "object, not ",
                                        py_type_name(value)));
    }
    uint8_t *data = py_bytes_data(value, &length);
    text = realloc(data, length + 1);
    if (!text) {
      free(data);
      py_throw("MemoryError", "out of memory");
    }
  }
  text[length] = 0;
  if (strlen(text) != length) {
    free(text);
    fail("embedded null character");
  }
  return text;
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

static int is_signed(char code) {
  return code == 'b' || code == 'h' || code == 'i' || code == 'l' || code == 'q' ||
         code == 'n';
}

/* memoryview assignment uses the same native codecs as struct, but reports
 * an invalid type separately from an out-of-range value. */
static void invalid_assignment(char code, int wrong_type) {
  py_throw_val(wrong_type ? "TypeError" : "ValueError",
               zx_join("memoryview: invalid ", wrong_type ? "type" : "value",
                       " for format '", zxv_char(code), "'"));
}

/* Integers above 2**53 arrive as big integers, so the digits are read as text. */
static uint64_t integer_bits(Value value, const Format *f, int assignment) {
  if (!py_absent(value) && !py_is_float(value) &&
      zx_equal(zxv_typeof(value), "object") && !py_absent(zx_get(value, "__index__"))) {
    value = zx_method(value, "__index__");
  }
  int big = zx_equal(zxv_typeof(value), "bigint");
  if (!big && !zx_equal(zxv_typeof(value), "boolean") &&
      (!zxv_is_number(value) || py_is_float(value))) {
    if (assignment) {
      invalid_assignment(f->code, 1);
    }
    fail("required argument is not an integer");
  }
  uint64_t magnitude = 0,
           top = f->size == 8 ? UINT64_MAX : ((uint64_t)1 << (f->size * 8)) - 1;
  uint64_t limit = is_signed(f->code) ? top / 2 : top;
  int negative = 0, over = 0;
  if (big) {
    char *digits = py_cstr(zxv_to_string(value), NULL), *at = digits;
    negative = *at == '-';
    for (at += negative; *at; at++) {
      uint64_t digit = (uint64_t)(*at - '0');
      over = over || magnitude > (UINT64_MAX - digit) / 10;
      magnitude = magnitude * 10 + digit;
    }
    free(digits);
  } else {
    double number = zx_number(value);
    negative = number < 0;
    over = fabs(number) >= 18446744073709551616.0;
    magnitude = over ? 0 : (uint64_t)fabs(number);
  }
  uint64_t negative_limit = is_signed(f->code) || f->code == 'P' ? top / 2 + 1 : 0;
  if (over || magnitude > (negative ? negative_limit : limit)) {
    if (assignment) {
      invalid_assignment(f->code, 0);
    }
    if (f->code == 'P') {
      fail("int too large to convert");
    }
    char low[32] = "0", text[128];
    if (is_signed(f->code)) {
      snprintf(low, sizeof low, "-%llu", (unsigned long long)limit + 1);
    }
    snprintf(text, sizeof text, "'%c' format requires %s <= number <= %llu", f->code,
             low, (unsigned long long)limit);
    fail(text);
  }
  return negative ? 0 - magnitude : magnitude;
}

static void pack_text(const Format *f, Value value, uint8_t *out) {
  size_t length = 0;
  if (!py_is_bytes(value) && !zx_truth(zx_get(value, "$buffer"))) {
    fail(f->code == 's' ? "argument for 's' must be a bytes object"
                        : "argument for 'p' must be a bytes object");
  }
  uint8_t *data = py_bytes_data(value, &length);
  size_t head = f->code == 'p' && f->count > 0, room = f->count - head;
  size_t copy = length < room ? length : room;
  if (head) {
    copy = copy > 255 ? 255 : copy;
    out[0] = (uint8_t)copy;
  }
  memcpy(out + head, data, copy);
  free(data);
}

/* Only integer formats reach this helper. Keep index callbacks, floats and
 * out-of-range values on integer_bits for their precise diagnostics. */
static int small_bits(const Format *f, Value value, uint32_t *bits) {
  if (f->size > 4 || !zxv_is_number(value)) {
    return 0;
  }
  double n = zxv_as_number(value);
  double span = f->size == 4 ? 4294967296.0 : f->size == 2 ? 65536.0 : 256.0;
  double low = is_signed(f->code) ? -span / 2 : 0;
  if (n < low || n >= low + span || PY_NUMBER_IS_FLOAT(n)) {
    return 0;
  }
  *bits = (uint32_t)(n < 0 ? n + span : n);
  return 1;
}

static void pack_one(const Format *f, Value value, uint8_t *out, int assignment) {
  if (f->code == 'c') {
    size_t length = 0;
    uint8_t *data = py_is_bytes(value) ? py_bytes_data(value, &length) : NULL;
    if (length != 1) {
      free(data);
      if (assignment) {
        invalid_assignment(f->code, !py_is_bytes(value));
      }
      fail("char format requires a bytes object of length 1");
    }
    out[0] = data[0];
    free(data);
  } else if (f->code == '?') {
    out[0] = py_truth(value) ? 1 : 0;
  } else if (f->code == 'e' || f->code == 'f' || f->code == 'd') {
    if (!py_is_real(value) && !zx_equal(zxv_typeof(value), "bigint")) {
      if (assignment) {
        invalid_assignment(f->code, 1);
      }
      fail("required argument is not a float");
    }
    double number;
    if (zx_equal(zxv_typeof(value), "bigint")) {
      char *digits = py_cstr(zxv_to_string(value), NULL);
      number = strtod(digits, NULL);
      free(digits);
    } else {
      number = zx_number(value);
    }
    /* struct rejects overflow in binary16 and binary32. A view permits
     * binary32 rounding to infinity but rejects binary16 overflow. */
    if (isfinite(number) &&
        ((f->code == 'e' && fabs(number) >= 65520.0) ||
         (!assignment && f->code == 'f' && fabs(number) >= 3.4028235677973366e38))) {
      if (assignment) {
        invalid_assignment(f->code, 0);
      }
      py_throw("OverflowError", f->code == 'e'
                                    ? "float too large to pack with e format"
                                    : "float too large to pack with f format");
    }
    ziran_pack_float_ordered(out, number, (int)f->size, f->big);
  } else {
    uint32_t bits;
    if (small_bits(f, value, &bits)) {
      for (size_t i = 0; i < f->size; i++) {
        out[f->big ? f->size - 1 - i : i] = (uint8_t)(bits >> (8 * i));
      }
      return;
    }
    write_u64(out, integer_bits(value, f, assignment), f->size, f->big);
  }
}

/* The values of ARGS from FIRST on, as the bytes of one record. */
static uint8_t *pack_record(const char *text, Value args, size_t first, size_t *size) {
  size_t items, given = (size_t)zx_length(args) - first;
  Format f;
  *size = record_size(text, &items, &f);
  if (items != given) {
    fail_with(zx_join("pack expected ", count_text((double)items),
                      " items for packing (got ", count_text((double)given), ")"));
  }
  uint8_t *out = calloc(*size ? *size : 1, 1);
  for (; f.code; format_next(&f)) {
    if (f.code == 'x') {
      continue;
    }
    if (is_text(f.code)) {
      pack_text(&f, zx_get(args, first++), out + f.offset);
      continue;
    }
    for (size_t i = 0; i < f.count; i++) {
      pack_one(&f, zx_get(args, first++), out + f.offset + i * f.stride, 0);
    }
  }
  return out;
}

/* CONTEXT holds Python's constructor for integers above 2**53. */
static Value integer_value(Value context, uint64_t bits, const Format *f) {
  int negative = is_signed(f->code) && bits >> (f->size * 8 - 1);
  if (negative && f->size < 8) {
    bits |= ~(uint64_t)0 << (f->size * 8);
  }
  uint64_t magnitude = negative ? 0 - bits : bits;
  if (magnitude > 9007199254740991ULL) {
    Value wide = py_numeric_payload(context);
    if (zx_equal(zxv_typeof(wide), "function")) {
      char digits[32];
      snprintf(digits, sizeof digits, "%s%llu", negative ? "-" : "",
               (unsigned long long)magnitude);
      return zx_call(wide, digits);
    }
  }
  return zx(negative ? -(double)magnitude : (double)magnitude);
}

static Value unpack_one(Value context, const Format *f, const uint8_t *from) {
  if (f->code == 'c') {
    return py_make_bytes(from, 1);
  }
  if (f->code == '?') {
    return zx_bool(from[0] != 0);
  }
  if (f->code == 'e' || f->code == 'f' || f->code == 'd') {
    return py_float(context, ziran_unpack_float_ordered(from, (int)f->size, f->big));
  }
  return integer_value(context, read_u64(from, f->size, f->big), f);
}

/* Take a snapshot of a bytes field, even for a mutable exporter. */
static Value field_bytes(Value data, size_t start, size_t count) {
  if (zxv_is_array(data)) {
    return zxv_new_bytes(zxv_range(data, start, count));
  }
  return zx_method(data, "slice", start, start + count);
}

static Value unpack_scalar(Value context, const Format *f, Value data, size_t offset) {
  uint8_t bytes[8];
  for (size_t i = 0; i < f->size; i++) {
    bytes[i] = (uint8_t)zx_number(zx_get(data, offset + i));
  }
  return unpack_one(context, f, bytes);
}

/* Offsets refer to the validated byte range in the exporter. Padding need
 * never be copied, and only the scalar codecs need temporary storage. */
static Value unpack_record(Value context, Format f, Value data, size_t start) {
  Value out = zx_array();
  for (; f.code; format_next(&f)) {
    size_t from = start + f.offset;
    if (f.code == 's') {
      zxv_append(out, field_bytes(data, from, f.count));
    } else if (f.code == 'p') {
      size_t head = f.count != 0, room = f.count - head;
      size_t length = head ? (size_t)zx_number(zx_get(data, from)) : 0;
      zxv_append(out, field_bytes(data, from + head, length < room ? length : room));
    } else if (f.size == 4 && f.code != 'f') {
      /* All 32-bit integers fit exactly in a ZX number. Read even unaligned
       * records bytewise and choose the byte order once per run. */
      int sign = f.code == 'i' || f.code == 'l';
      size_t high = f.big ? 0 : 3, low = 3 - high;
      for (size_t i = 0; i < f.count; i++) {
        size_t p = from + i * f.stride;
        double top = zx_number(zx_get(data, p + high));
        if (sign && top >= 128) {
          top -= 256;
        }
        zxv_append(out,
                   zx(top * 16777216 + zx_number(zx_get(data, p + (high ^ 1))) * 65536 +
                      zx_number(zx_get(data, p + (low ^ 1))) * 256 +
                      zx_number(zx_get(data, p + low))));
      }
    } else if (f.code != 'x') {
      for (size_t i = 0; i < f.count; i++) {
        zxv_append(out, unpack_scalar(context, &f, data, from + i * f.stride));
      }
    }
    if (!*f.at) {
      break;
    }
  }
  return py_tuple_from_array(out);
}

static Value py_calcsize(Value ctx, Value args) {
  (void)ctx;
  char *fmt = format_text(zx_get(args, 0));
  size_t size = record_size(fmt, NULL, NULL);
  free(fmt);
  return zx((double)size);
}

/* A single scalar has no leading alignment or padding. Parse it directly
 * from a short text format without creating a C string or a heap record.
 * Do not narrow non-ASCII units before normal format validation. */
static int scalar_field(Value format, Format *field) {
  if (!zxv_is_string(format)) {
    return 0;
  }
  size_t length = (size_t)zx_length(format);
  if (length != 1 && length != 2) {
    return 0;
  }
  unsigned order = length == 2 ? (unsigned)zxv_char_code(format, 0) : '@';
  if (order != '@' && order != '<' && order != '>' && order != '=' && order != '!') {
    return 0;
  }
  unsigned code = (unsigned)zxv_char_code(format, length - 1);
  if (code >= 128 || code == 'x' || code == 's' || code == 'p') {
    return 0;
  }
  field->at = "";
  field->count = 1;
  field->code = (char)code;
  field->native = order == '@';
  field->big = order == '>' || order == '!';
  field->stride = field->size = item_size(field->code, field->native);
  return field->size != 0;
}

static Value py_pack(Value ctx, Value args) {
  (void)ctx;
  Value format = zx_get(args, 0);
  Format field = {0};
  /* A scalar descriptor contains only the layout and an empty suffix.
   * Snapshot it before invoking any user conversion, which may pack another
   * format recursively. Never retain a caller's mutable byte buffer. */
  static Value last_format;
  static Format cached;
  int scalar = 0;
  if (zx_length(args) == 2 && zxv_is_string(format)) {
    if (zxv_same(last_format, format)) {
      field = cached;
      scalar = 1;
    } else if (scalar_field(format, &field)) {
      cached = field;
      last_format = format;
      scalar = 1;
    }
  }
  if (scalar) {
    Value value = zx_get(args, 1);
    uint32_t bits;
    if ((field.code == 'b' || field.code == 'B' || field.code == 'h' ||
         field.code == 'H' || (field.size == 4 && field.code != 'f')) &&
        small_bits(&field, value, &bits)) {
      Value out = zxv_new_bytes(zx(field.size));
      size_t low = field.big ? field.size - 1 : 0;
      zx_set(out, low, bits & 255);
      if (field.size >= 2) {
        zx_set(out, low ^ 1, (bits >> 8) & 255);
      }
      if (field.size == 4) {
        zx_set(out, low ^ 2, (bits >> 16) & 255);
        zx_set(out, low ^ 3, (bits >> 24) & 255);
      }
      return out;
    }
    uint8_t bytes[8];
    pack_one(&field, value, bytes, 0);
    return py_make_bytes(bytes, field.size);
  }
  char *fmt = format_text(format);
  size_t size;
  uint8_t *data = pack_record(fmt, args, 1, &size);
  Value out = py_make_bytes(data, size);
  free(data);
  free(fmt);
  return out;
}

static size_t buffer_offset(Value v, size_t length, size_t size, const char *what) {
  double offset = py_absent(v) ? 0 : zx_number(v), given = offset;
  if (offset != floor(offset) || py_is_float(v)) {
    py_throw("TypeError", "'float' object cannot be interpreted as an integer");
  }
  int packing = !strcmp(what, "pack_into");
  if (offset < 0) {
    if (offset + size > 0) {
      fail_with(zx_join(packing ? "no space to pack " : "not enough data to unpack ",
                        count_text((double)size), " bytes at offset ",
                        count_text(given)));
    }
    offset += length;
    if (offset < 0) {
      fail_with(zx_join("offset ", count_text(given), " out of range for ",
                        count_text((double)length), "-byte buffer"));
    }
  }
  if (offset + size > length) {
    fail_with(zx_join(what, " requires a buffer of at least ",
                      count_text((double)size + offset), " bytes for ",
                      packing ? "packing " : "unpacking ", count_text((double)size),
                      " bytes at offset ", count_text(offset),
                      " (actual buffer size is ", count_text((double)length), ")"));
  }
  return (size_t)offset;
}

/* Offsets and sizes are bytes, even for a sliced, typed or multidimensional
 * view. Read only the requested record, without snapshotting the exporter. */
static Value read_record(Value ctx, Value format, Value source, Value at, int exact) {
  Format initial = {0};
  char *fmt = scalar_field(format, &initial) ? NULL : format_text(format);
  size_t size = fmt ? record_size(fmt, NULL, &initial) : initial.size;
  size_t start = 0, length;
  Value storage = source;
  if (!py_absent(source) && zx_truth(zx_get(source, "$buffer"))) {
    if (zx_truth(zx_get(source, "$view"))) {
      if (zx_truth(zx_get(source, "$released"))) {
        free(fmt);
        py_throw("ValueError", "operation forbidden on released memoryview object");
      }
      if (!zx_truth(zx_get(source, "c_contiguous"))) {
        free(fmt);
        py_throw("BufferError", "memoryview: underlying buffer is not C-contiguous");
      }
    }
    length = (size_t)zx_number(zx_get(source, "$count"));
    start = (size_t)zx_number(zx_get(source, "$start"));
    storage = zx_get(source, "$data");
  } else if (py_is_bytes(source)) {
    length = (size_t)zx_length(source);
  } else {
    free(fmt);
    py_throw_val("TypeError", zx_join("a bytes-like object is required, not '",
                                      py_type_name(source), "'"));
  }
  if (exact && length != size) {
    free(fmt);
    fail_with(
        zx_join("unpack requires a buffer of ", count_text((double)size), " bytes"));
  }
  if (!exact) {
    start += buffer_offset(at, length, size, "unpack_from");
  }
  Value out = unpack_record(ctx, initial, storage, start);
  free(fmt);
  return out;
}

static Value py_unpack(Value ctx, Value args) {
  return read_record(ctx, zx_get(args, 0), zx_get(args, 1), zx(0), 1);
}

static Value py_unpack_from(Value ctx, Value args) {
  Value kw;
  size_t n = py_split_args(args, &kw);
  Value source = py_require_arg(args, n, 1, kw, "buffer");
  return read_record(ctx, zx_get(args, 0), source,
                     py_arg(args, n, 2, kw, "offset", zx(0)), 0);
}

static Value py_pack_into(Value ctx, Value args) {
  char *fmt = format_text(zx_get(args, 0));
  Value target = zx_get(args, 1);
  int buffer = !py_absent(target) && zx_truth(zx_get(target, "$buffer"));
  int view = buffer && zx_truth(zx_get(target, "$view"));
  /* Python bytes are immutable. Other frontends also expose mutable typed
   * byte arrays directly, without a Python owner or a Python binding. */
  if ((!buffer && !py_absent(py_numeric_factory(ctx))) ||
      (view && (zx_truth(zx_get(target, "$released")) ||
                zx_truth(zx_get(target, "$readonly")) ||
                !zx_truth(zx_get(target, "c_contiguous"))))) {
    free(fmt);
    py_throw_val("TypeError",
                 zx_join("argument must be read-write bytes-like object, not ",
                         py_absent(target) ? zx("None") : py_type_name(target)));
  }
  /* Buffer offsets are bytes even for multidimensional and typed views. */
  size_t length =
      buffer ? (size_t)zx_number(zx_get(target, "$count")) : (size_t)zx_length(target);
  size_t start = buffer ? (size_t)zx_number(zx_get(target, "$start")) : 0;
  Value storage = buffer ? zx_get(target, "$data") : target;
  size_t size;
  uint8_t *data = pack_record(fmt, args, 3, &size);
  size_t offset = buffer_offset(zx_get(args, 2), length, size, "pack_into");
  for (size_t i = 0; i < size; i++) {
    zx_set(storage, start + offset + i, data[i]);
  }
  free(fmt);
  free(data);
  return zx_null();
}

static Value py_iter_unpack(Value ctx, Value args) {
  char *fmt = format_text(zx_get(args, 0));
  Format initial;
  size_t size = record_size(fmt, NULL, &initial), length;
  Value data = py_contiguous_bytes(zx_get(args, 1));
  if (!py_is_bytes(data) && !zxv_is_array(data)) {
    free(fmt);
    py_throw("TypeError", "a bytes-like object is required");
  }
  length = (size_t)zx_length(data);
  if (!size || length % size) {
    free(fmt);
    fail_with(size ? zx_join("iterative unpacking requires a buffer of a "
                             "multiple of ",
                             count_text((double)size), " bytes")
                   : zx("cannot iteratively unpack with a struct of "
                        "length 0"));
  }
  Value result = zx_array();
  for (size_t i = 0; i < length; i += size) {
    zxv_append(result, unpack_record(ctx, initial, data, i));
  }
  free(fmt);
  return result;
}

static Value prepend_format(Value self, Value args) {
  Value full = zx_list(zx_get(self, "format"));
  for (int i = 0; i < zx_length(args); i++) {
    zxv_append(full, zx_get(args, i));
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
  return py_pack_into(self, prepend_format(self, args));
}

static Value struct_obj_unpack_from(Value self, Value args) {
  return py_unpack_from(self, prepend_format(self, args));
}

static Value struct_obj_iter_unpack(Value self, Value args) {
  return py_iter_unpack(self, prepend_format(self, args));
}

static Value struct_obj_text(Value self, Value args) {
  (void)args;
  return zx_join("Struct('", zx_get(self, "format"), "')");
}

/* A view binds these two private operations to an already validated native
 * scalar format. No record allocation, format walk or whole-buffer copy is
 * needed to read or update an element. */
static Format scalar_format(Value self) {
  Format f = format_start("");
  f.code = (char)zx_number(zx_get(self, "$code"));
  f.size = (size_t)zx_number(zx_get(self, "size"));
  return f;
}

static Value read_scalar(Value self, Value args) {
  Format f = scalar_format(self);
  Value data = zx_get(args, 0);
  size_t offset = (size_t)zx_number(zx_get(args, 1));
  return unpack_scalar(self, &f, data, offset);
}

static Value write_scalar(Value self, Value args) {
  Format f = scalar_format(self);
  uint8_t bytes[8];
  pack_one(&f, zx_get(args, 0), bytes, 1);
  return py_make_bytes(bytes, f.size);
}

static Value scalar_codec(Value ctx, Value args) {
  Value fmt = zx_get(args, 0);
  int n = zx_length(fmt);
  int c = n ? (int)zxv_char_code(fmt, n - 1) : 0;
  if ((n != 1 && !(n == 2 && zxv_char_code(fmt, 0) == '@')) || c <= 0 || c >= 128 ||
      !strchr("bBc?hHiIlLqQnNPefd", c)) {
    py_throw("ValueError", "memoryview: destination format must be a native single "
                           "character format prefixed with an optional '@'");
  }
  Value obj = py_numeric_context(py_numeric_factory(ctx), py_numeric_payload(ctx));
  zx_set(obj, "format", fmt);
  zx_set(obj, "$code", c);
  zx_set(obj, "size", item_size((char)c, 1));
  zx_set(obj, "read", zxv_bind(read_scalar, obj));
  zx_set(obj, "pack", zxv_bind(write_scalar, obj));
  return obj;
}

static Value struct_ctor(Value ctx, Value args) {
  char *text = format_text(zx_get(args, 0));
  Value fmt = zxv_string(text), size = zx((double)record_size(text, NULL, NULL));
  free(text);
  Value obj = zx_props("format", fmt, "size", size, "$float", py_numeric_factory(ctx),
                       "$value", py_numeric_payload(ctx));
  zx_set(obj, "pack", zxv_bind(struct_obj_pack, obj));
  zx_set(obj, "unpack", zxv_bind(struct_obj_unpack, obj));
  zx_set(obj, "pack_into", zxv_bind(struct_obj_pack_into, obj));
  zx_set(obj, "unpack_from", zxv_bind(struct_obj_unpack_from, obj));
  zx_set(obj, "iter_unpack", zxv_bind(struct_obj_iter_unpack, obj));
  zx_set(obj, "__repr__", zxv_bind(struct_obj_text, obj));
  return obj;
}

static Value python_numeric(Value unused, Value args) {
  (void)unused;
  Value ctx = py_numeric_context(zx_get(args, 0), zx_get(args, 1));
  return zx_props("$scalar", zxv_bind(scalar_codec, ctx), "pack_into",
                  zxv_bind(py_pack_into, ctx), "unpack", zxv_bind(py_unpack, ctx),
                  "unpack_from", zxv_bind(py_unpack_from, ctx), "iter_unpack",
                  zxv_bind(py_iter_unpack, ctx), "Struct", zxv_bind(struct_ctor, ctx));
}

static void zx_module_init(void) {
  zxv_export("_python_numeric", zxv_bind(python_numeric, zx_undefined()));
  zxv_export("error", error_type());
  zxv_export("pack_into", zxv_bind(py_pack_into, zx_undefined()));
  zxv_export("iter_unpack", zxv_bind(py_iter_unpack, zx_undefined()));
  zxv_export("calcsize", zxv_bind(py_calcsize, zxv_undefined()));
  zxv_export("pack", zxv_bind(py_pack, zxv_undefined()));
  zxv_export("unpack", zxv_bind(py_unpack, zxv_undefined()));
  zxv_export("unpack_from", zxv_bind(py_unpack_from, zxv_undefined()));
  zxv_export("Struct", zxv_bind(struct_ctor, zxv_undefined()));
}
