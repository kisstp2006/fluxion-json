/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Fluxion JSON's C core. See fluxion_json.h. */

#include "fluxion_json.h"

#include <stdarg.h>
#include <string.h>

#define COLD __attribute__((cold, noinline))
#define TRY(expr) do { int s_ = (expr); if (FX_UNLIKELY(s_ != FX_JSON_OK)) return s_; } while (0)

#include "pow5_tables.inc"

/* ==========================================================================
   Small helpers
   ========================================================================== */

static int clz64(uint64_t x) { return x ? __builtin_clzll(x) : 64; }

/* The 128-bit product of two 64-bit numbers. */
static uint64_t mul64(uint64_t a, uint64_t b, uint64_t *hi) {
#ifdef __SIZEOF_INT128__
    unsigned __int128 p = (unsigned __int128)a * b;
    *hi = (uint64_t)(p >> 64);
    return (uint64_t)p;
#else
    uint64_t a0 = (uint32_t)a, a1 = a >> 32, b0 = (uint32_t)b, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    *hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    return (mid << 32) | (uint32_t)p00;
#endif
}

static uint64_t bits_of_double(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static double double_of_bits(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }
static uint32_t bits_of_float(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float float_of_bits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static size_t cstr_length(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static bool is_digit(uint8_t c) { return c >= '0' && c <= '9'; }
static bool is_hex(uint8_t c) { return is_digit(c) || ((c | 0x20) >= 'a' && (c | 0x20) <= 'f'); }
static int hex_value(uint8_t c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; }
static bool is_alpha(uint8_t c) { return (c | 0x20) >= 'a' && (c | 0x20) <= 'z'; }
static bool is_word_start(uint8_t c) { return is_alpha(c) || c == '_' || c == '$'; }
static bool is_word_part(uint8_t c) { return is_word_start(c) || is_digit(c); }
static bool is_continuation(uint8_t c) { return (c & 0xC0) == 0x80; }

/* ==========================================================================
   UTF-8
   ========================================================================== */

/* The length of the valid UTF-8 character at s[0..n], or 0. Overlong forms,
   surrogates and anything past U+10FFFF are not valid. */
static size_t utf8_length(const uint8_t *s, size_t n) {
    uint8_t c = s[0], low = 0x80, high = 0xBF;
    size_t len;
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) len = 2;
    else if (c == 0xE0) { len = 3; low = 0xA0; }
    else if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF) len = 3;
    else if (c == 0xED) { len = 3; high = 0x9F; }
    else if (c == 0xF0) { len = 4; low = 0x90; }
    else if (c >= 0xF1 && c <= 0xF3) len = 4;
    else if (c == 0xF4) { len = 4; high = 0x8F; }
    else return 0;
    if (n < len || s[1] < low || s[1] > high) return 0;
    for (size_t i = 2; i < len; i++) if (!is_continuation(s[i])) return 0;
    return len;
}

/* How long a character starting with `lead` is, from that byte alone. */
static size_t lead_length(uint8_t lead) {
    if (lead < 0x80) return 1;
    if (lead >= 0xC2 && lead <= 0xDF) return 2;
    if (lead >= 0xE0 && lead <= 0xEF) return 3;
    if (lead >= 0xF0 && lead <= 0xF4) return 4;
    return 0;
}

static size_t utf8_encode(uint32_t cp, uint8_t *out) {
    if (cp < 0x80) { out[0] = (uint8_t)cp; return 1; }
    if (cp < 0x800) { out[0] = (uint8_t)(0xC0 | (cp >> 6)); out[1] = (uint8_t)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) {
        out[0] = (uint8_t)(0xE0 | (cp >> 12)); out[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F)); out[2] = (uint8_t)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (uint8_t)(0xF0 | (cp >> 18)); out[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (uint8_t)(0x80 | (cp & 0x3F));
    return 4;
}

#if defined(__clang__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define FX_JSON_VECTORS 1
typedef uint8_t v16 __attribute__((vector_size(16)));
typedef bool b16 __attribute__((ext_vector_type(16)));
/* The index of the first byte of a 16-byte mask that is set, or 16: one
   movemask where the target has it. */
static size_t first_set(v16 mask) {
    b16 bits = __builtin_convertvector(mask, b16);
    uint16_t m;
    memcpy(&m, &bits, 2);
    return m ? (size_t)__builtin_ctz(m) : 16;
}
#endif

/* The run scanners are kept out of the per-token path: inlined, their
   vector registers would make every caller save and restore xmm6 and up
   (callee-saved on Windows) on every token, whether it ran or not. */

/* The first index from `i` of a byte a string cannot pass over without a
   look: `quote`, a backslash, a control character or a byte past ASCII. */
static FX_NOINLINE size_t plain_run(const uint8_t *s, size_t i, size_t n, uint8_t quote) {
#ifdef FX_JSON_VECTORS
    while (i + 16 <= n) {
        v16 c;
        memcpy(&c, s + i, 16);
        v16 stop = (v16)((c == quote) | (c == '\\') | (c < 0x20) | (c >= 0x80));
        size_t at = first_set(stop);
        if (at < 16) return i + at;
        i += 16;
    }
#endif
    while (i < n) {
        uint8_t c = s[i];
        if (c == quote || c == '\\' || c < 0x20 || c >= 0x80) return i;
        i++;
    }
    return i;
}

/* The first index from `i` of a byte past ASCII. */
static FX_NOINLINE size_t ascii_run(const uint8_t *s, size_t i, size_t n) {
#ifdef FX_JSON_VECTORS
    while (i + 16 <= n) {
        v16 c;
        memcpy(&c, s + i, 16);
        size_t at = first_set((v16)(c >= 0x80));
        if (at < 16) return i + at;
        i += 16;
    }
#endif
    while (i < n && s[i] < 0x80) i++;
    return i;
}

/* How much of s is whole characters: all of it, unless it ends inside one
   the bytes after it could still complete. */
static size_t whole_length(const uint8_t *s, size_t n) {
    size_t lead = n;
    while (lead > 0 && n - lead < 3) {
        lead--;
        if (is_continuation(s[lead])) continue;
        size_t wanted = lead_length(s[lead]);
        if (wanted == 0) return n;
        return n - lead < wanted ? lead : n;
    }
    return n;
}

/* ==========================================================================
   Formatted text into a fixed buffer
   ========================================================================== */

typedef struct text_out {
    char *buf;
    size_t len, cap;
    bool overflow;
} text_out;

static void out_bytes(text_out *o, const void *bytes, size_t n) {
    size_t room = o->cap - o->len;
    if (n > room) { n = room; o->overflow = true; }
    memcpy(o->buf + o->len, bytes, n);
    o->len += n;
}

static void out_str(text_out *o, const char *s) { out_bytes(o, s, cstr_length(s)); }

static size_t format_u64(uint64_t v, char *end) {
    char *p = end;
    do { *--p = (char)('0' + v % 10); v /= 10; } while (v);
    return (size_t)(end - p);
}

static void out_u64(text_out *o, uint64_t v) {
    char buf[24];
    size_t n = format_u64(v, buf + 24);
    out_bytes(o, buf + 24 - n, n);
}

static void out_hex(text_out *o, uint32_t v, int width, bool upper) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char buf[8];
    int n = 0;
    do { buf[7 - n++] = digits[v & 15]; v >>= 4; } while (v);
    while (n < width) buf[7 - n++] = '0';
    out_bytes(o, buf + 8 - n, (size_t)n);
}

/* %s a C string, %S a pointer and a size_t length, %c a character, %u a
   uint64_t, %2X %4X %4x an unsigned int in hex. */
static void out_vformat(text_out *o, const char *fmt, va_list ap) {
    for (const char *f = fmt; *f; f++) {
        if (*f != '%') { out_bytes(o, f, 1); continue; }
        f++;
        int width = 0;
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        switch (*f) {
        case 's': out_str(o, va_arg(ap, const char *)); break;
        case 'S': {
            const void *p = va_arg(ap, const void *);
            size_t n = va_arg(ap, size_t);
            out_bytes(o, p, n);
            break;
        }
        case 'c': { char c = (char)va_arg(ap, int); out_bytes(o, &c, 1); break; }
        case 'u': out_u64(o, va_arg(ap, uint64_t)); break;
        case 'X': out_hex(o, va_arg(ap, unsigned), width, true); break;
        case 'x': out_hex(o, va_arg(ap, unsigned), width, false); break;
        default: out_bytes(o, f, 1); break;
        }
    }
}

/* ==========================================================================
   Diagnostics
   ========================================================================== */

/* `text` cut to fit `cap` bytes, ending in "..." when it did not. */
static uint16_t clip(char *buf, size_t cap, const char *text, size_t n, bool overflow) {
    if (n > cap) { n = cap; overflow = true; }
    if (buf != text) memmove(buf, text, n);
    if (!overflow) return (uint16_t)n;
    size_t keep = cap - 3;
    while (keep > 0 && is_continuation((uint8_t)buf[keep])) keep--;
    memcpy(buf + keep, "...", 3);
    return (uint16_t)(keep + 3);
}

void fx_json_diagnostics_set_message(fx_json_diagnostics *d, const char *text, size_t length) {
    d->message_len = clip(d->message_buf, sizeof d->message_buf, text, length, false);
}

void fx_json_diagnostics_set_path(fx_json_diagnostics *d, const char *text, size_t length) {
    d->path_len = clip(d->path_buf, sizeof d->path_buf, text, length, false);
}

void fx_json_diagnostics_set_file(fx_json_diagnostics *d, const char *text, size_t length) {
    d->file_len = clip(d->file_buf, sizeof d->file_buf, text, length, false);
}

static void message(fx_json_diagnostics *d, const char *fmt, va_list ap) {
    text_out o = {d->message_buf, 0, sizeof d->message_buf, false};
    out_vformat(&o, fmt, ap);
    d->message_len = clip(d->message_buf, sizeof d->message_buf, d->message_buf, o.len, o.overflow);
    d->path_len = 0;
}

void fx_json_locate(const uint8_t *source, size_t length, size_t offset, uint32_t *line, uint32_t *column) {
    size_t at = offset < length ? offset : length;
    uint32_t lines = 1, chars = 0;
    for (size_t i = 0; i < at; i++) {
        if (source[i] == '\n') { lines++; chars = 0; }
        else chars += !is_continuation(source[i]);
    }
    *line = lines;
    *column = chars + 1;
}

void fx_json_diagnostics_place(fx_json_diagnostics *d, const uint8_t *source, size_t length, size_t offset) {
    size_t at = offset < length ? offset : length;
    size_t line_start = at;
    while (line_start > 0 && source[line_start - 1] != '\n') line_start--;
    size_t line_end = at;
    while (line_end < length && source[line_end] != '\n') line_end++;
    if (line_end > line_start && source[line_end - 1] == '\r') line_end--;

    fx_json_locate(source, length, at, &d->line, &d->column);
    d->offset = at;
    d->binary = false;

    const size_t room = sizeof d->snippet_buf - 6;
    size_t start = line_start, end = line_end;
    if (end - start > room) {
        size_t from = at > room / 2 ? at - room / 2 : 0;
        start = from > line_start ? from : line_start;
        while (start > line_start && is_continuation(source[start])) start--;
        end = start + room < line_end ? start + room : line_end;
        while (end > start && end < line_end && is_continuation(source[end])) end--;
    }
    text_out o = {d->snippet_buf, 0, sizeof d->snippet_buf, false};
    if (start > line_start) out_str(&o, "...");
    size_t lead = o.len;
    out_bytes(&o, source + start, end - start);
    if (end < line_end) out_str(&o, "...");
    d->snippet_len = (uint16_t)o.len;
    size_t upto = at < end ? at : end, from = start < at ? start : at;
    d->caret = (uint16_t)(lead + upto - from);
}

void fx_json_diagnostics_place_nowhere(fx_json_diagnostics *d) {
    d->line = 0;
    d->column = 0;
    d->offset = 0;
    d->binary = false;
    d->snippet_len = 0;
    d->caret = 0;
}

void fx_json_diagnostics_place_byte(fx_json_diagnostics *d, size_t offset) {
    fx_json_diagnostics_place_nowhere(d);
    d->offset = offset;
    d->binary = true;
}

size_t fx_json_diagnostics_format(const fx_json_diagnostics *d, char *out) {
    text_out o = {out, 0, FX_JSON_MAX_DIAGNOSTICS_TEXT, false};
    if (d->binary) {
        if (d->file_len > 0) { out_bytes(&o, d->file_buf, d->file_len); out_str(&o, ": "); }
        out_str(&o, "byte "); out_u64(&o, d->offset); out_str(&o, ": ");
    } else if (d->file_len > 0) {
        out_bytes(&o, d->file_buf, d->file_len);
        if (d->line > 0) {
            out_str(&o, ":"); out_u64(&o, d->line); out_str(&o, ":"); out_u64(&o, d->column);
        }
        out_str(&o, ": ");
    } else if (d->line > 0) {
        out_str(&o, "line "); out_u64(&o, d->line); out_str(&o, ", column "); out_u64(&o, d->column); out_str(&o, ": ");
    }
    out_bytes(&o, d->message_buf, d->message_len);
    if (d->path_len > 0) { out_str(&o, " (at "); out_bytes(&o, d->path_buf, d->path_len); out_str(&o, ")"); }
    if (d->snippet_len == 0) return o.len;
    out_str(&o, "\n    ");
    out_bytes(&o, d->snippet_buf, d->snippet_len);
    out_str(&o, "\n    ");
    size_t upto = d->caret < d->snippet_len ? d->caret : d->snippet_len;
    for (size_t i = 0; i < upto; i++) {
        uint8_t c = (uint8_t)d->snippet_buf[i];
        if (is_continuation(c)) continue;
        out_bytes(&o, c == '\t' ? "\t" : " ", 1);
    }
    out_str(&o, "^");
    return o.len;
}

/* ==========================================================================
   Numbers: integers
   ========================================================================== */

/* Without its sign. */
static void unsigned_body(const uint8_t **s, size_t *n) {
    if (*n > 0 && ((*s)[0] == '-' || (*s)[0] == '+')) { (*s)++; (*n)--; }
}

static bool hex_body(const uint8_t *s, size_t n) {
    return n > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
}

bool fx_json_number_is_integer(const uint8_t *text, size_t length) {
    unsigned_body(&text, &length);
    if (hex_body(text, length)) return true;
    if (length == 0) return false;
    for (size_t i = 0; i < length; i++) if (!is_digit(text[i])) return false;
    return true;
}

bool fx_json_number_is_json(const uint8_t *s, size_t n) {
    size_t i = n > 0 && s[0] == '-';
    if (i >= n) return false;
    if (s[i] == '0') i++;
    else if (s[i] >= '1' && s[i] <= '9') while (i < n && is_digit(s[i])) i++;
    else return false;
    if (i < n && s[i] == '.') {
        size_t digits = ++i;
        while (i < n && is_digit(s[i])) i++;
        if (i == digits) return false;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-')) i++;
        size_t digits = i;
        while (i < n && is_digit(s[i])) i++;
        if (i == digits) return false;
    }
    return i == n;
}

/* An integer's text - [+-] then decimal digits, or 0x and hex digits - as
   a sign and a 128-bit magnitude. False if it is not one, or the magnitude
   passes `limit_hi`:all-ones (a 128-bit bound, as two halves). */
typedef struct u128 { uint64_t lo, hi; } u128;

static bool parse_magnitude(const uint8_t *s, size_t n, bool *negative, u128 *out) {
    *negative = n > 0 && s[0] == '-';
    unsigned_body(&s, &n);
    unsigned base = 10;
    if (n >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; n -= 2; }
    if (n == 0) return false;
    u128 v = {0, 0};
    for (size_t i = 0; i < n; i++) {
        if (base == 16 ? !is_hex(s[i]) : !is_digit(s[i])) return false;
        uint64_t hi;
        uint64_t lo = mul64(v.lo, base, &hi);
        uint64_t top_hi;
        uint64_t top = mul64(v.hi, base, &top_hi);
        if (top_hi) return false;
        hi += top;
        if (hi < top) return false;
        uint64_t d = (uint64_t)hex_value(s[i]);
        v.lo = lo + d;
        v.hi = hi + (v.lo < d);
        if (v.hi < hi) return false;
    }
    *out = v;
    return true;
}

/* As i128, as Zig's std.fmt.parseInt(i128, text, 0) reads it. */
static bool parse_i128(const uint8_t *s, size_t n, bool *negative, u128 *magnitude) {
    if (!parse_magnitude(s, n, negative, magnitude)) return false;
    const uint64_t top = 0x8000000000000000u;
    if (*negative) return magnitude->hi < top || (magnitude->hi == top && magnitude->lo == 0);
    return magnitude->hi < top;
}

/* The magnitude in decimal, ending at `end`. */
static size_t format_u128(u128 v, char *end) {
    char *p = end;
    while (v.hi) {
        /* Divide by 10^19 in two steps of 64 / 32 bits... by 10 at a time. */
        uint64_t rem = 0;
        uint64_t parts[4] = {v.hi >> 32, v.hi & 0xFFFFFFFFu, v.lo >> 32, v.lo & 0xFFFFFFFFu};
        for (int i = 0; i < 4; i++) {
            uint64_t cur = (rem << 32) | parts[i];
            parts[i] = cur / 10;
            rem = cur % 10;
        }
        v.hi = (parts[0] << 32) | parts[1];
        v.lo = (parts[2] << 32) | parts[3];
        *--p = (char)('0' + rem);
    }
    p -= format_u64(v.lo, p);
    return (size_t)(end - p);
}

/* The nearest double to a 128-bit magnitude. */
static double u128_to_double(u128 v) {
    if (v.hi == 0) return (double)v.lo;
    int shift = 64 - clz64(v.hi);
    uint64_t top = shift == 64 ? v.hi : (v.hi << (64 - shift)) | (v.lo >> shift);
    if (shift == 64 ? v.lo != 0 : (v.lo << (64 - shift)) != 0) top |= 1;
    double d = (double)top;
    for (int i = 0; i < shift; i++) d *= 2.0;
    return d;
}

/* ==========================================================================
   Numbers: reading floats
   ========================================================================== */

typedef struct float_format {
    int mantissa_bits;      /* explicit */
    int exponent_bits;
    int min_exponent;       /* -bias */
    int infinite_power;
    int smallest_power_of_ten;
    int largest_power_of_ten;
    int min_round_to_even;
    int max_round_to_even;
    int max_fast_exponent;
    int max_disguised_exponent;
} float_format;

static const float_format f64_format = {52, 11, -1023, 0x7FF, -342, 308, -4, 23, 22, 37};
static const float_format f32_format = {23, 8, -127, 0xFF, -65, 38, -17, 10, 10, 17};

static const double exact_pow10[23] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
                                       1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
static const uint64_t int_pow10[20] = {1u, 10u, 100u, 1000u, 10000u, 100000u, 1000000u, 10000000u,
                                       100000000u, 1000000000u, 10000000000u, 100000000000u,
                                       1000000000000u, 10000000000000u, 100000000000000u,
                                       1000000000000000u, 10000000000000000u, 100000000000000000u,
                                       1000000000000000000u, 10000000000000000000u};

/* Eisel-Lemire: w * 10^q rounded, as a biased power of two and a mantissa;
   -1 in power2 when the product is too close to call. */
static void eisel_lemire(const float_format *f, int64_t q, uint64_t w, bool exact_only, int *power2_out, uint64_t *mantissa_out) {
    *power2_out = 0;
    *mantissa_out = 0;
    if (w == 0 || q < f->smallest_power_of_ten) return;
    if (q > f->largest_power_of_ten) { *power2_out = f->infinite_power; return; }
    int lz = clz64(w);
    w <<= lz;
    const uint64_t *pow5 = lemire_pow5[q + 342];
    uint64_t hi, lo = mul64(w, pow5[0], &hi);
    uint64_t mask = 0xFFFFFFFFFFFFFFFFu >> (f->mantissa_bits + 3);
    if ((hi & mask) == mask) {
        uint64_t second_hi;
        mul64(w, pow5[1], &second_hi);
        lo += second_hi;
        if (second_hi > lo) hi++;
    }
    if (lo == 0xFFFFFFFFFFFFFFFFu && !(q >= -27 && q <= 55) && exact_only) { *power2_out = -1; return; }
    int upper = (int)(hi >> 63);
    int shift = upper + 64 - f->mantissa_bits - 3;
    uint64_t mantissa = hi >> shift;
    int power2 = (int)((((int32_t)q * (152170 + 65536)) >> 16) + 63) + upper - lz - f->min_exponent;
    if (power2 <= 0) {
        if (-power2 + 1 >= 64) return;
        mantissa >>= -power2 + 1;
        mantissa += mantissa & 1;
        mantissa >>= 1;
        *power2_out = mantissa >= ((uint64_t)1 << f->mantissa_bits);
        *mantissa_out = mantissa;
        return;
    }
    if (lo <= 1 && q >= f->min_round_to_even && q <= f->max_round_to_even && (mantissa & 3) == 1 &&
        (mantissa << shift) == hi)
        mantissa &= ~(uint64_t)1;
    mantissa += mantissa & 1;
    mantissa >>= 1;
    if (mantissa >= ((uint64_t)2 << f->mantissa_bits)) {
        mantissa = (uint64_t)1 << f->mantissa_bits;
        power2++;
    }
    mantissa &= ~((uint64_t)1 << f->mantissa_bits);
    if (power2 >= f->infinite_power) { *power2_out = f->infinite_power; *mantissa_out = 0; return; }
    *power2_out = power2;
    *mantissa_out = mantissa;
}

/* --- The exact way, for the numbers Eisel-Lemire cannot call ----------- */

#define BIG_LIMBS 200
typedef struct big { uint32_t limb[BIG_LIMBS]; int len; } big;

static void big_set(big *b, uint64_t v) {
    b->len = 0;
    while (v) { b->limb[b->len++] = (uint32_t)v; v >>= 32; }
}

static void big_mul_small(big *b, uint32_t m, uint32_t add) {
    uint64_t carry = add;
    for (int i = 0; i < b->len; i++) {
        uint64_t p = (uint64_t)b->limb[i] * m + carry;
        b->limb[i] = (uint32_t)p;
        carry = p >> 32;
    }
    if (carry && b->len < BIG_LIMBS) b->limb[b->len++] = (uint32_t)carry;
}

static void big_mul_pow5(big *b, int n) {
    while (n >= 13) { big_mul_small(b, 1220703125u, 0); n -= 13; }
    static const uint32_t small[13] = {1, 5, 25, 125, 625, 3125, 15625, 78125, 390625, 1953125, 9765625, 48828125, 244140625};
    if (n > 0) big_mul_small(b, small[n], 0);
}

static void big_shl(big *b, int n) {
    if (b->len == 0) return;
    int words = n / 32, bits = n % 32;
    if (bits) {
        uint32_t carry = 0;
        for (int i = 0; i < b->len; i++) {
            uint32_t v = b->limb[i];
            b->limb[i] = (v << bits) | carry;
            carry = v >> (32 - bits);
        }
        if (carry && b->len < BIG_LIMBS) b->limb[b->len++] = carry;
    }
    if (words) {
        if (b->len + words > BIG_LIMBS) words = BIG_LIMBS - b->len;
        memmove(b->limb + words, b->limb, (size_t)b->len * 4);
        memset(b->limb, 0, (size_t)words * 4);
        b->len += words;
    }
}

static int big_cmp(const big *a, const big *b) {
    if (a->len != b->len) return a->len < b->len ? -1 : 1;
    for (int i = a->len; i-- > 0;)
        if (a->limb[i] != b->limb[i]) return a->limb[i] < b->limb[i] ? -1 : 1;
    return 0;
}

/* The digits of a decimal number, read again for the exact comparison. */
typedef struct digits {
    const uint8_t *s;
    size_t n;
    int64_t exponent; /* value = (all digits as an integer) * 10^exponent */
} digits;

#define MAX_EXACT_DIGITS 800

/* Compare the number with (h * 2^e2): -1, 0 or 1. */
static int compare_exact(const digits *d, uint64_t h, int e2) {
    big A, B;
    A.len = 0;
    size_t count = 0;
    bool sticky = false;
    int64_t dropped = 0;
    for (size_t i = 0; i < d->n; i++) {
        uint8_t c = d->s[i];
        if (!is_digit(c)) continue;
        if (count == 0 && c == '0') continue;
        if (count < MAX_EXACT_DIGITS) {
            big_mul_small(&A, 10, (uint32_t)(c - '0'));
            count++;
        } else {
            dropped++;
            if (c != '0') sticky = true;
        }
    }
    int64_t e10 = d->exponent + dropped;
    big_set(&B, h);
    if (A.len == 0) return B.len == 0 ? 0 : -1;
    if (e10 >= 0) big_mul_pow5(&A, (int)e10); else big_mul_pow5(&B, (int)-e10);
    int64_t two = e10 - e2;
    if (two >= 0) big_shl(&A, (int)two); else big_shl(&B, (int)-two);
    int c = big_cmp(&A, &B);
    if (c == 0 && sticky) c = 1;
    return c;
}

/* The float nearest the number, from a guess within an ulp or two. */
static uint64_t exact_round(const float_format *f, const digits *d, int power2, uint64_t mantissa) {
    /* As an integer m and a power e: value = m * 2^e, m with its hidden bit. */
    const int bias_shift = -f->min_exponent + f->mantissa_bits; /* 1075 for doubles */
    const uint64_t hidden = (uint64_t)1 << f->mantissa_bits;
    if (power2 >= f->infinite_power) { power2 = f->infinite_power - 1; mantissa = hidden - 1; }
    for (int round = 0; round < 64; round++) {
        uint64_t m = power2 == 0 ? mantissa : mantissa | hidden;
        int e = (power2 == 0 ? 1 : power2) - bias_shift;
        /* Up: halfway to the next float, (2m + 1) * 2^(e - 1). */
        int c = compare_exact(d, 2 * m + 1, e - 1);
        if (c > 0 || (c == 0 && (m & 1))) {
            if (power2 == f->infinite_power - 1 && mantissa == hidden - 1) return (uint64_t)f->infinite_power << f->mantissa_bits;
            mantissa++;
            if (mantissa == hidden) { mantissa = 0; power2++; }
            continue;
        }
        if (power2 == 0 && mantissa == 0) return 0;
        /* Down: halfway to the float below. */
        uint64_t below_h;
        int below_e;
        if (power2 > 1 && mantissa == 0) { below_h = 4 * m - 1; below_e = e - 2; }
        else { below_h = 2 * m - 1; below_e = e - 1; }
        c = compare_exact(d, below_h, below_e);
        if (c < 0 || (c == 0 && (m & 1))) {
            if (mantissa == 0) { mantissa = hidden - 1; power2--; } else mantissa--;
            continue;
        }
        break;
    }
    return ((uint64_t)power2 << f->mantissa_bits) | mantissa;
}

/* A decimal number's text, read as Zig's std.fmt.parseFloat reads it. */
typedef struct decimal {
    uint64_t mantissa;
    int64_t exponent;
    bool many_digits;
    digits all;
} decimal;

static bool parse_decimal(const uint8_t *s, size_t n, decimal *out) {
    size_t i = 0;
    uint64_t mantissa = 0;
    size_t int_start = i;
    while (i < n && is_digit(s[i])) mantissa = mantissa * 10 + (uint64_t)(s[i++] - '0');
    size_t int_end = i;
    int64_t n_digits = (int64_t)(int_end - int_start);
    int64_t exponent = 0;
    size_t frac_start = n;
    if (i < n && s[i] == '.') {
        frac_start = ++i;
        while (i < n && is_digit(s[i])) mantissa = mantissa * 10 + (uint64_t)(s[i++] - '0');
        exponent = -(int64_t)(i - frac_start);
        n_digits += (int64_t)(i - frac_start);
    }
    if (n_digits == 0) return false;
    size_t digits_end = i;
    int64_t exp_number = 0;
    if (i < n && (s[i] | 0x20) == 'e') {
        i++;
        bool neg = false;
        if (i < n && (s[i] == '-' || s[i] == '+')) { neg = s[i] == '-'; i++; }
        if (i >= n || !is_digit(s[i])) return false;
        while (i < n && is_digit(s[i])) {
            if (exp_number < 0x10000000) exp_number = exp_number * 10 + (s[i] - '0');
            i++;
        }
        if (neg) exp_number = -exp_number;
        exponent += exp_number;
    }
    if (i != n) return false;
    out->many_digits = false;
    out->all.s = s;
    out->all.n = digits_end;
    out->all.exponent = (frac_start < n ? -(int64_t)(digits_end - frac_start) : 0) + exp_number;
    if (n_digits > 19) {
        /* Leading zeros do not count. */
        int64_t significant = n_digits - 19;
        for (size_t j = 0; j < digits_end && (s[j] == '0' || s[j] == '.'); j++) significant -= s[j] == '0';
        if (significant > 0) {
            out->many_digits = true;
            /* The first 19 significant digits. */
            mantissa = 0;
            size_t j = 0;
            while (j < int_end && mantissa < 1000000000000000000u) mantissa = mantissa * 10 + (uint64_t)(s[j++] - '0');
            if (mantissa >= 1000000000000000000u) {
                exponent = (int64_t)int_end - (int64_t)j;
            } else {
                j = frac_start;
                while (j < digits_end && mantissa < 1000000000000000000u) mantissa = mantissa * 10 + (uint64_t)(s[j++] - '0');
                exponent = (int64_t)frac_start - (int64_t)j;
            }
            exponent += exp_number;
        }
    }
    out->mantissa = mantissa;
    out->exponent = exponent;
    return true;
}

static uint64_t decimal_to_bits(const float_format *f, const decimal *d) {
    /* Exactly, with one rounding, when w and 10^|q| are both exact. */
    if (!d->many_digits && d->exponent >= -f->max_fast_exponent && d->exponent <= f->max_disguised_exponent &&
        d->mantissa <= ((uint64_t)2 << f->mantissa_bits)) {
        uint64_t w = d->mantissa;
        int64_t q = d->exponent;
        bool ok = true;
        if (q > f->max_fast_exponent) {
            uint64_t scale = int_pow10[q - f->max_fast_exponent], hi;
            uint64_t lo = mul64(w, scale, &hi);
            if (hi || lo > ((uint64_t)2 << f->mantissa_bits)) ok = false;
            w = lo;
            q = f->max_fast_exponent;
        }
        if (ok) {
            if (f == &f64_format) {
                double v = (double)w;
                v = q < 0 ? v / exact_pow10[-q] : v * exact_pow10[q];
                return bits_of_double(v);
            }
            float v = (float)w;
            v = q < 0 ? v / (float)exact_pow10[-q] : v * (float)exact_pow10[q];
            return bits_of_float(v);
        }
    }
    int power2;
    uint64_t mantissa;
    eisel_lemire(f, d->exponent, d->mantissa, true, &power2, &mantissa);
    if (power2 >= 0 && d->many_digits) {
        int power2b;
        uint64_t mantissab;
        eisel_lemire(f, d->exponent, d->mantissa + 1, true, &power2b, &mantissab);
        if (power2b != power2 || mantissab != mantissa) power2 = -1;
    }
    if (power2 >= 0) return ((uint64_t)power2 << f->mantissa_bits) | mantissa;
    eisel_lemire(f, d->exponent, d->mantissa, false, &power2, &mantissa);
    return exact_round(f, &d->all, power2, mantissa);
}

/* A hex integer, read as Zig's std.fmt.parseFloat reads 0x... */
static uint64_t hex_to_bits(const float_format *f, const uint8_t *s, size_t n) {
    uint64_t mantissa = 0;
    for (size_t i = 0; i < n; i++) mantissa = mantissa * 16 + (uint64_t)hex_value(s[i]);
    int64_t exponent = 0;
    bool many = false;
    if (n > 16) {
        int64_t extra = (int64_t)n - 16;
        for (size_t i = 0; i < n && s[i] == '0'; i++) extra--;
        if (extra > 0) {
            many = true;
            mantissa = 0;
            size_t j = 0;
            while (mantissa < 1000000000000000u && j < n) mantissa = mantissa * 16 + (uint64_t)hex_value(s[j++]);
            exponent = ((int64_t)n - (int64_t)j) * 4;
        }
    }
    if (mantissa == 0) return 0;
    const int mantissa_bits = f->mantissa_bits, fractional_bits = f->mantissa_bits;
    const int max_exp = -f->min_exponent, min_exp = f->min_exponent + 1, exp_bias = min_exp - 1;
    exponent += fractional_bits;
    while (mantissa != 0 && mantissa >> (mantissa_bits + 2) == 0) { mantissa <<= 1; exponent--; }
    if (many) mantissa |= 1;
    while (mantissa >> (1 + fractional_bits + 2) != 0) { mantissa = (mantissa >> 1) | (mantissa & 1); exponent++; }
    while (mantissa > 1 && exponent < min_exp - 2) { mantissa = (mantissa >> 1) | (mantissa & 1); exponent++; }
    uint64_t round = mantissa & 3;
    mantissa >>= 2;
    round |= mantissa & 1;
    exponent += 2;
    if (round == 3) {
        mantissa++;
        if (mantissa == (uint64_t)1 << (1 + fractional_bits)) { mantissa >>= 1; exponent++; }
    }
    if (mantissa >> fractional_bits == 0) exponent = exp_bias;
    if (exponent > max_exp) return (uint64_t)f->infinite_power << mantissa_bits;
    return (mantissa & (((uint64_t)1 << mantissa_bits) - 1)) |
           ((uint64_t)((exponent - exp_bias) & ((1 << f->exponent_bits) - 1)) << mantissa_bits);
}

/* The float a number's text stands for, as bits; false for text that is
   not a number in a JSON or JSON5 spelling. */
static bool number_bits(const float_format *f, const uint8_t *s, size_t n, uint64_t *bits) {
    bool negative = n > 0 && s[0] == '-';
    unsigned_body(&s, &n);
    uint64_t sign = negative ? (uint64_t)1 << (f->mantissa_bits + f->exponent_bits) : 0;
    if (n == 8 && memcmp(s, "Infinity", 8) == 0) { *bits = sign | ((uint64_t)f->infinite_power << f->mantissa_bits); return true; }
    if (n == 3 && memcmp(s, "NaN", 3) == 0) {
        *bits = ((uint64_t)f->infinite_power << f->mantissa_bits) | ((uint64_t)1 << (f->mantissa_bits - 1));
        return true;
    }
    if (n >= 2 && s[0] == '0' && (s[1] | 0x20) == 'x') {
        s += 2; n -= 2;
        if (n == 0) return false;
        for (size_t i = 0; i < n; i++) if (!is_hex(s[i])) return false;
        *bits = sign | hex_to_bits(f, s, n);
        return true;
    }
    decimal d;
    if (n == 0 || !parse_decimal(s, n, &d)) return false;
    *bits = sign | decimal_to_bits(f, &d);
    return true;
}

bool fx_json_number_to_f64(const uint8_t *text, size_t length, double *value) {
    uint64_t bits;
    if (!number_bits(&f64_format, text, length, &bits)) return false;
    *value = double_of_bits(bits);
    return true;
}

bool fx_json_number_to_f32(const uint8_t *text, size_t length, float *value) {
    uint64_t bits;
    if (!number_bits(&f32_format, text, length, &bits)) return false;
    *value = float_of_bits((uint32_t)bits);
    return true;
}

/* A whole double inside [lowest, limit), as Zig's floatToInt checks it. */
static bool whole_double(double f) {
    return f - f == 0 && __builtin_floor(f) == f;
}

bool fx_json_number_to_i64(const uint8_t *text, size_t length, int64_t *value) {
    bool negative;
    u128 m;
    if (fx_json_number_is_integer(text, length)) {
        if (!parse_magnitude(text, length, &negative, &m) || m.hi) return false;
        if (negative) {
            if (m.lo > 0x8000000000000000u) return false;
            *value = (int64_t)(0 - m.lo);
        } else {
            if (m.lo > 0x7FFFFFFFFFFFFFFFu) return false;
            *value = (int64_t)m.lo;
        }
        return true;
    }
    double f;
    if (!fx_json_number_to_f64(text, length, &f) || !whole_double(f)) return false;
    if (f < -9223372036854775808.0 || f >= 9223372036854775808.0) return false;
    *value = (int64_t)f;
    return true;
}

bool fx_json_number_to_u64(const uint8_t *text, size_t length, uint64_t *value) {
    bool negative;
    u128 m;
    if (fx_json_number_is_integer(text, length)) {
        if (!parse_magnitude(text, length, &negative, &m) || m.hi) return false;
        if (negative && m.lo != 0) return false;
        *value = m.lo;
        return true;
    }
    double f;
    if (!fx_json_number_to_f64(text, length, &f) || !whole_double(f)) return false;
    if (f < 0 || f >= 18446744073709551616.0) return false;
    *value = (uint64_t)f;
    return true;
}

/* ==========================================================================
   Numbers: printing floats (Ryu, for any width up to 64 bits)
   ========================================================================== */

static uint32_t pow5_bits(uint32_t e) { return (uint32_t)(((uint64_t)e * 163391164108059u) >> 46) + 1; }
static uint32_t log10_pow2(uint32_t e) { return (uint32_t)(((uint64_t)e * 169464822037455u) >> 49); }
static uint32_t log10_pow5(uint32_t e) { return (uint32_t)(((uint64_t)e * 196742565691928u) >> 48); }

static uint32_t pow5_factor(uint64_t v) {
    uint32_t count = 0;
    while (v > 0) {
        if (v % 5 != 0) return count;
        v /= 5;
        count++;
    }
    return 0;
}

static uint64_t mul_shift(uint64_t m, const uint64_t *mul, uint32_t j) {
    uint64_t b0_hi, b2_hi;
    mul64(m, mul[0], &b0_hi);
    uint64_t b2_lo = mul64(m, mul[1], &b2_hi);
    if (j >= 128) return 0;
    /* ((b0 >> 64) + b2) >> (j - 64) */
    uint64_t sum_lo = b2_lo + b0_hi, sum_hi = b2_hi + (sum_lo < b2_lo);
    uint32_t shift = j - 64;
    if (shift == 0) return sum_lo;
    if (shift >= 64) return sum_hi >> (shift - 64);
    return (sum_lo >> shift) | (sum_hi << (64 - shift));
}

/* The shortest decimal of a float: digits * 10^exponent. */
static void shortest(uint64_t bits, uint32_t mantissa_bits, uint32_t exponent_bits, uint64_t *digits_out, int32_t *exponent_out) {
    const uint32_t bias = (1u << (exponent_bits - 1)) - 1;
    uint64_t ieee_mantissa = bits & (((uint64_t)1 << mantissa_bits) - 1);
    uint32_t ieee_exponent = (uint32_t)((bits >> mantissa_bits) & ((1u << exponent_bits) - 1));
    if (ieee_exponent == 0 && ieee_mantissa == 0) { *digits_out = 0; *exponent_out = 0; return; }
    int32_t e2;
    uint64_t m2;
    if (ieee_exponent == 0) {
        e2 = 1 - (int32_t)bias - (int32_t)mantissa_bits - 2;
        m2 = ieee_mantissa;
    } else {
        e2 = (int32_t)ieee_exponent - (int32_t)bias - (int32_t)mantissa_bits - 2;
        m2 = ((uint64_t)1 << mantissa_bits) | ieee_mantissa;
    }
    const bool accept_bounds = (m2 & 1) == 0;
    const uint64_t mv = 4 * m2;
    const uint32_t mm_shift = ieee_mantissa != 0 || ieee_exponent == 0;

    uint64_t vr, vp, vm;
    int32_t e10;
    bool vm_trailing_zeros = false, vr_trailing_zeros = false;
    if (e2 >= 0) {
        uint32_t q = log10_pow2((uint32_t)e2) - (e2 > 3);
        e10 = (int32_t)q;
        int32_t k = 125 + (int32_t)pow5_bits(q) - 1;
        uint32_t i = (uint32_t)(-e2 + (int32_t)q + k);
        const uint64_t *pow5 = ryu_pow5_inv[q];
        vr = mul_shift(4 * m2, pow5, i);
        vp = mul_shift(4 * m2 + 2, pow5, i);
        vm = mul_shift(4 * m2 - 1 - mm_shift, pow5, i);
        if (q <= 21) {
            if (mv % 5 == 0) vr_trailing_zeros = pow5_factor(mv) >= q;
            else if (accept_bounds) vm_trailing_zeros = pow5_factor(mv - 1 - mm_shift) >= q;
            else vp -= pow5_factor(mv + 2) >= q;
        }
    } else {
        uint32_t q = log10_pow5((uint32_t)-e2) - (-e2 > 1);
        e10 = (int32_t)q + e2;
        int32_t i = -e2 - (int32_t)q;
        int32_t k = (int32_t)pow5_bits((uint32_t)i) - 125;
        uint32_t j = (uint32_t)((int32_t)q - k);
        const uint64_t *pow5 = ryu_pow5[i];
        vr = mul_shift(4 * m2, pow5, j);
        vp = mul_shift(4 * m2 + 2, pow5, j);
        vm = mul_shift(4 * m2 - 1 - mm_shift, pow5, j);
        if (q <= 1) {
            vr_trailing_zeros = true;
            if (accept_bounds) vm_trailing_zeros = mm_shift == 1;
            else vp--;
        } else if (q < 63) {
            vr_trailing_zeros = (mv & (((uint64_t)1 << q) - 1)) == 0;
        }
    }

    int32_t removed = 0;
    uint8_t last_removed = 0;
    while (vp / 10 > vm / 10) {
        vm_trailing_zeros = vm_trailing_zeros && vm % 10 == 0;
        vr_trailing_zeros = vr_trailing_zeros && last_removed == 0;
        last_removed = (uint8_t)(vr % 10);
        vr /= 10; vp /= 10; vm /= 10;
        removed++;
    }
    if (vm_trailing_zeros) {
        while (vm % 10 == 0) {
            vr_trailing_zeros = vr_trailing_zeros && last_removed == 0;
            last_removed = (uint8_t)(vr % 10);
            vr /= 10; vp /= 10; vm /= 10;
            removed++;
        }
    }
    if (vr_trailing_zeros && last_removed == 5 && vr % 2 == 0) last_removed = 4;
    *digits_out = vr + ((vr == vm && (!accept_bounds || !vm_trailing_zeros)) || last_removed >= 5);
    *exponent_out = e10 + removed;
}

/* Digits and a power of ten laid out as JavaScript does, a whole number
   keeping ".0". */
static size_t layout_float(bool negative, uint64_t value, int32_t exponent, char *out) {
    char digits[24];
    size_t count = format_u64(value, digits + 24);
    const char *all = digits + 24 - count;
    int32_t point = exponent + (int32_t)count; /* where the decimal point goes */
    size_t n = 0;
    if (negative) out[n++] = '-';
    if (point >= 1 && point <= 21) {
        size_t whole = (size_t)point;
        if (count <= whole) {
            memcpy(out + n, all, count); n += count;
            memset(out + n, '0', whole - count); n += whole - count;
            out[n++] = '.'; out[n++] = '0';
        } else {
            memcpy(out + n, all, whole); n += whole;
            out[n++] = '.';
            memcpy(out + n, all + whole, count - whole); n += count - whole;
        }
    } else if (point > -6 && point <= 0) {
        out[n++] = '0'; out[n++] = '.';
        memset(out + n, '0', (size_t)-point); n += (size_t)-point;
        memcpy(out + n, all, count); n += count;
    } else {
        out[n++] = all[0];
        if (count > 1) { out[n++] = '.'; memcpy(out + n, all + 1, count - 1); n += count - 1; }
        int32_t e = point - 1;
        out[n++] = 'e';
        out[n++] = e < 0 ? '-' : '+';
        char eb[12];
        size_t el = format_u64((uint64_t)(e < 0 ? -e : e), eb + 12);
        memcpy(out + n, eb + 12 - el, el); n += el;
    }
    return n;
}

size_t fx_json_format_float_bits(uint64_t bits, uint32_t mantissa_bits, uint32_t exponent_bits, char *out) {
    uint64_t digits;
    int32_t exponent;
    shortest(bits, mantissa_bits, exponent_bits, &digits, &exponent);
    bool negative = (bits >> (mantissa_bits + exponent_bits)) & 1;
    if (digits == 0) exponent = 0;
    return layout_float(negative, digits == 0 ? 0 : digits, exponent, out);
}

size_t fx_json_format_f64(double value, char *out) { return fx_json_format_float_bits(bits_of_double(value), 52, 11, out); }
size_t fx_json_format_f32(float value, char *out) { return fx_json_format_float_bits(bits_of_float(value), 23, 8, out); }

static bool is_finite_double(double v) { return v - v == 0; }

/* "NaN", "Infinity", "-Infinity", or the shortest digits. */
static size_t float_text(double v, char *out) {
    if (v != v) { memcpy(out, "NaN", 3); return 3; }
    if (!is_finite_double(v)) {
        if (v > 0) { memcpy(out, "Infinity", 8); return 8; }
        memcpy(out, "-Infinity", 9);
        return 9;
    }
    return fx_json_format_f64(v, out);
}

/* A half's value as a double. */
static double half_to_double(uint16_t h) {
    uint64_t sign = (uint64_t)(h >> 15) << 63;
    uint32_t e = (h >> 10) & 0x1F, m = h & 0x3FF;
    if (e == 0x1F) return double_of_bits(sign | 0x7FF0000000000000u | ((uint64_t)m << 42));
    if (e == 0) {
        double v = (double)m / 16777216.0; /* m * 2^-24 */
        return sign ? -v : v;
    }
    return double_of_bits(sign | ((uint64_t)(e - 15 + 1023) << 52) | ((uint64_t)m << 42));
}

/* ==========================================================================
   CBOR heads
   ========================================================================== */

enum { MAJOR_UNSIGNED, MAJOR_NEGATIVE, MAJOR_BYTES, MAJOR_TEXT, MAJOR_ARRAY, MAJOR_MAP, MAJOR_TAG, MAJOR_SIMPLE };
#define INDEFINITE 31
#define BREAK_BYTE 0xFF

typedef struct head {
    uint8_t major, info, size;
    uint64_t argument;
} head;

/* 0, or 1 when the bytes end inside the head, 2 when it is reserved. */
static int read_head(const uint8_t *s, size_t n, head *h) {
    if (n == 0) return 1;
    h->major = s[0] >> 5;
    h->info = s[0] & 0x1F;
    if (h->info <= 23 || h->info == INDEFINITE) {
        h->size = 1;
        h->argument = h->info == INDEFINITE ? 0 : h->info;
        return 0;
    }
    if (h->info >= 28) return 2;
    h->size = (uint8_t)(1 + (1u << (h->info - 24)));
    if (n < h->size) return 1;
    uint64_t v = 0;
    for (int i = 1; i < h->size; i++) v = (v << 8) | s[i];
    h->argument = v;
    return 0;
}

static double head_float(const head *h) {
    if (h->info == 25) return half_to_double((uint16_t)h->argument);
    if (h->info == 26) return (double)float_of_bits((uint32_t)h->argument);
    return double_of_bits(h->argument);
}

/* ==========================================================================
   Reading
   ========================================================================== */

enum { ST_START, ST_VALUE, ST_ITEM, ST_ITEM_OR_END, ST_KEY, ST_KEY_OR_END, ST_COLON, ST_COMMA_OR_END, ST_DONE };

static void *grow(fx_json_reader *r, void *ptr, size_t *capacity, size_t needed, size_t item) {
    if (needed <= *capacity) return ptr;
    size_t cap = *capacity ? *capacity : 64 / item + 1;
    while (cap < needed) cap += cap / 2 + 8;
    void *p = r->realloc_fn(r->context, ptr, *capacity * item, cap * item);
    if (!p) return NULL;
    *capacity = cap;
    return p;
}

static int scratch_append(fx_json_reader *r, const uint8_t *bytes, size_t n) {
    if (r->scratch_length + n > r->scratch_capacity) {
        void *p = grow(r, r->scratch, &r->scratch_capacity, r->scratch_length + n, 1);
        if (!p) return FX_JSON_OUT_OF_MEMORY;
        r->scratch = p;
    }
    if (n) memcpy(r->scratch + r->scratch_length, bytes, n);
    r->scratch_length += n;
    return FX_JSON_OK;
}

void fx_json_reader_init(fx_json_reader *r, const uint8_t *input, size_t length, const fx_json_reader_options *o,
                      fx_json_realloc_fn realloc_fn, void *context) {
    memset(r, 0, offsetof(fx_json_reader, objects));
    r->input = input;
    r->length = length;
    r->diagnostics = o->diagnostics;
    r->realloc_fn = realloc_fn;
    r->context = context;
    r->depth = 0;
    r->max_depth = o->max_depth < FX_JSON_MAX_DEPTH_LIMIT ? o->max_depth : FX_JSON_MAX_DEPTH_LIMIT;
    r->state = ST_START;
    r->cbor_done = 0;
    r->peeked = 0;
    r->syntax = o->syntax;
    bool cbor = o->format == FX_JSON_FORMAT_CBOR ||
                (o->format == FX_JSON_FORMAT_AUTO && length >= 3 && input[0] == 0xD9 && input[1] == 0xD9 && input[2] == 0xF7);
    r->binary = cbor;
    if (cbor) r->syntax = FX_JSON_SYNTAX_JSON;
    else if (length >= 3 && input[0] == 0xEF && input[1] == 0xBB && input[2] == 0xBF) r->pos = 3;
}

void fx_json_reader_free(fx_json_reader *r) {
    if (r->scratch) r->realloc_fn(r->context, r->scratch, r->scratch_capacity, 0);
    if (r->frames) r->realloc_fn(r->context, r->frames, r->frame_capacity * sizeof *r->frames, 0);
    if (r->base64) r->realloc_fn(r->context, r->base64, r->base64_capacity, 0);
    r->scratch = NULL;
    r->frames = NULL;
    r->base64 = NULL;
}

void fx_json_reader_place(const fx_json_reader *r, fx_json_diagnostics *d, size_t offset) {
    if (r->binary) fx_json_diagnostics_place_byte(d, offset);
    else fx_json_diagnostics_place(d, r->input, r->length, offset);
}

void fx_json_reader_location(const fx_json_reader *r, uint32_t *line, uint32_t *column) {
    if (r->binary) { *line = 0; *column = 0; return; }
    fx_json_locate(r->input, r->length, r->token_start, line, column);
}

static COLD int fail(fx_json_reader *r, size_t at, const char *fmt, ...) {
    fx_json_diagnostics *d = r->diagnostics;
    if (d) {
        fx_json_reader_place(r, d, at);
        va_list ap;
        va_start(ap, fmt);
        message(d, fmt, ap);
        va_end(ap);
    }
    return FX_JSON_SYNTAX_ERROR;
}

static COLD int too_deep(fx_json_reader *r) {
    fx_json_diagnostics *d = r->diagnostics;
    if (d) {
        fx_json_reader_place(r, d, r->binary ? r->token_start : r->pos);
        text_out o = {d->message_buf, 0, sizeof d->message_buf, false};
        out_str(&o, "nested deeper than ");
        out_u64(&o, r->max_depth);
        out_str(&o, " levels");
        d->message_len = (uint16_t)o.len;
        d->path_len = 0;
    }
    return FX_JSON_TOO_DEEP;
}

/* What is at `at`, for a message: 'x', a line break, the end of the text. */
static const char *found(const fx_json_reader *r, size_t at, char *buf) {
    text_out o = {buf, 0, 24, false};
    if (at >= r->length) return "the end of the text";
    uint8_t c = r->input[at];
    if (c == '\n' || c == '\r') return "a line break";
    if (c == '\t') return "a tab";
    if (c < 0x20 || c == 0x7F) { out_str(&o, "control character U+"); out_hex(&o, c, 4, true); }
    else if (c < 0x7F) { out_str(&o, "'"); out_bytes(&o, &c, 1); out_str(&o, "'"); }
    else {
        size_t len = c >= 0xC0 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF7 ? 4 : 1;
        size_t end = at + len < r->length ? at + len : r->length;
        if (len > 1 && utf8_length(r->input + at, end - at) == len) { out_str(&o, "'"); out_bytes(&o, r->input + at, len); out_str(&o, "'"); }
        else { out_str(&o, "byte 0x"); out_hex(&o, c, 2, true); }
    }
    buf[o.len] = 0;
    return buf;
}

static bool in_object(const fx_json_reader *r) {
    if (r->depth == 0) return false;
    unsigned level = r->depth - 1u;
    return (r->objects[level / 64] >> (level % 64)) & 1;
}

static void after_value(fx_json_reader *r) { r->state = r->depth == 0 ? ST_DONE : ST_COMMA_OR_END; }

/* Where the innermost object or array still open at the end begins: the
   last opening at the depth the text ends at (as deep as the limit). Strings
   and comments are passed over; both passes see the same brackets. */
static size_t innermost_opening(const fx_json_reader *r) {
    size_t target = 0, found = 0;
    for (int pass = 0; pass < 2; pass++) {
        size_t depth = 0;
        const uint8_t *in = r->input;
        size_t n = r->length;
        for (size_t i = 0; i < n; i++) {
            uint8_t c = in[i];
            if (c == '{' || c == '[') {
                if (depth == target) found = i;
                depth++;
            } else if (c == '}' || c == ']') {
                if (depth > 0) depth--;
            } else if (c == '"' || c == '\'') {
                i++;
                while (i < n && in[i] != c) { if (in[i] == '\\') i++; i++; }
            } else if (c == '/' && i + 1 < n && in[i + 1] == '/') {
                while (i < n && in[i] != '\n') i++;
            } else if (c == '/' && i + 1 < n && in[i + 1] == '*') {
                size_t j = i + 2;
                while (j + 1 < n && !(in[j] == '*' && in[j + 1] == '/')) j++;
                i = (j + 1 < n ? j : n) + 1;
            }
        }
        if (depth == 0) return 0;
        target = (depth < FX_JSON_MAX_DEPTH_LIMIT ? depth : FX_JSON_MAX_DEPTH_LIMIT) - 1;
    }
    return found;
}

static COLD int fail_end(fx_json_reader *r) {
    size_t end = r->length;
    switch (r->state) {
    case ST_START: return fail(r, end, "there is no JSON value here: the text is empty");
    case ST_VALUE: return fail(r, end, "the text ends where a value should follow ':'");
    case ST_COLON: return fail(r, end, "the text ends after a key, where ':' and a value should follow");
    default: {
        uint32_t line, column;
        fx_json_locate(r->input, r->length, innermost_opening(r), &line, &column);
        return fail(r, end, "the text ends before the %s opened at line %u, column %u is closed",
                    in_object(r) ? "object" : "array", (uint64_t)line, (uint64_t)column);
    }
    }
}

static size_t word_end(const fx_json_reader *r, size_t start) {
    size_t end = start;
    while (end < r->length && is_word_part(r->input[end])) end++;
    return end;
}

static size_t number_end(const fx_json_reader *r, size_t start) {
    size_t end = start + 1;
    while (end < r->length) {
        uint8_t c = r->input[end];
        if (!(is_word_part(c) || c == '.' || c == '+' || c == '-')) break;
        end++;
    }
    return end;
}

static size_t digits_end(const uint8_t *in, size_t n, size_t i) {
    while (i < n && is_digit(in[i])) i++;
    return i;
}

static bool equal_ignore_case(const uint8_t *a, size_t n, const char *b) {
    if (cstr_length(b) != n) return false;
    for (size_t i = 0; i < n; i++) {
        uint8_t x = a[i], y = (uint8_t)b[i];
        if (x >= 'A' && x <= 'Z') x |= 0x20;
        if (y >= 'A' && y <= 'Z') y |= 0x20;
        if (x != y) return false;
    }
    return true;
}

static bool equal(const uint8_t *a, size_t n, const char *b) { return cstr_length(b) == n && memcmp(a, b, n) == 0; }

static COLD int explain_number(fx_json_reader *r, size_t start) {
    const uint8_t *in = r->input;
    size_t n = r->length;
    bool json5 = r->syntax == FX_JSON_SYNTAX_JSON5;
    if (!json5 && in[start] == '+') return fail(r, start, "JSON numbers cannot start with '+' (JSON5 ones can)");
    if (!json5 && in[start] == '.') return fail(r, start, "a JSON number needs a digit before the '.': write 0.5, not .5");
    size_t i = start + (in[start] == '-' || in[start] == '+');
    size_t we = word_end(r, i);
    if (!json5 && (equal(in + i, we - i, "Infinity") || equal(in + i, we - i, "NaN")))
        return fail(r, start, "%S is not a JSON number (JSON5 allows it)", in + i, we - i);
    if (json5 && we - i >= 2 && in[i] == '0' && (in[i + 1] | 0x20) == 'x' && (we - i == 2 || !is_hex(in[i + 2])))
        return fail(r, start, "expected hex digits after '0x'");
    if (i + 1 < n && in[i] == '0' && is_digit(in[i + 1])) {
        bool negative = in[start] == '-';
        size_t ne = number_end(r, start);
        size_t d = start + negative;
        while (ne - d > 1 && in[d] == '0' && is_digit(in[d + 1])) d++;
        return fail(r, start, "JSON numbers cannot have leading zeros: write %s%S", negative ? "-" : "", in + d, ne - d);
    }
    size_t whole = digits_end(in, n, i) - i;
    i += whole;
    if (whole == 0 && !(json5 && i < n && in[i] == '.')) return fail(r, start, "expected a digit after '%c'", in[start]);
    if (i < n && in[i] == '.') {
        size_t fraction = digits_end(in, n, i + 1) - (i + 1);
        i += 1 + fraction;
        if (fraction == 0 && !(json5 && whole > 0)) return fail(r, i, "expected a digit after the decimal point");
    }
    if (i < n && (in[i] | 0x20) == 'e') {
        i++;
        if (i < n && (in[i] == '+' || in[i] == '-')) i++;
        if (digits_end(in, n, i) == i) return fail(r, i, "expected a digit in the exponent");
    }
    size_t ne = number_end(r, start);
    return fail(r, start, "'%S' is not a number", in + start, ne - start);
}

static COLD int explain_word(fx_json_reader *r, size_t start) {
    const uint8_t *w = r->input + start;
    size_t n = word_end(r, start) - start;
    if (equal(w, n, "Infinity") || equal(w, n, "NaN")) return fail(r, start, "%S is not a JSON number (JSON5 allows it)", w, n);
    static const char *const literals[3] = {"true", "false", "null"};
    for (int i = 0; i < 3; i++)
        if (equal_ignore_case(w, n, literals[i])) return fail(r, start, "JSON is case-sensitive: write %s, not %S", literals[i], w, n);
    static const char *const absent[3] = {"None", "nil", "undefined"};
    for (int i = 0; i < 3; i++)
        if (equal(w, n, absent[i])) return fail(r, start, "JSON has no %S: an empty value is written null", w, n);
    return fail(r, start, "unexpected word '%S': text needs double quotes, \"%S\"", w, n, w, n);
}

/* What is wrong at r->pos, where the text cannot go on as it does. */
static COLD int explain(fx_json_reader *r) {
    size_t at = r->pos;
    char buf[32];
    if (at >= r->length) return fail_end(r);
    uint8_t c = r->input[at];
    switch (r->state) {
    case ST_DONE: return fail(r, at, "unexpected %s after the end of the JSON value", found(r, at, buf));
    case ST_COLON: return fail(r, at, "expected ':' after the key, found %s", found(r, at, buf));
    case ST_COMMA_OR_END:
        if (in_object(r)) return fail(r, at, "expected ',' or '}' after an object member, found %s", found(r, at, buf));
        return fail(r, at, "expected ',' or ']' after an array item, found %s", found(r, at, buf));
    case ST_KEY:
    case ST_KEY_OR_END:
        if (c == '}') return fail(r, at, "JSON does not allow a comma before '}' (.jsonc and .json5 do)");
        if (c == '\'') return fail(r, at, "keys need double quotes in JSON, \"like this\" (single quotes are JSON5)");
        if (is_word_start(c))
            return fail(r, at, "keys need double quotes in JSON: \"%S\" (unquoted keys are JSON5)", r->input + at, word_end(r, at) - at);
        if (r->state == ST_KEY_OR_END) return fail(r, at, "expected a key in double quotes or '}', found %s", found(r, at, buf));
        return fail(r, at, "expected a key in double quotes, found %s", found(r, at, buf));
    default:
        if (c == '-' || c == '+' || c == '.' || is_digit(c)) return explain_number(r, at);
        if (c == '\'') return fail(r, at, "text needs double quotes in JSON, \"like this\" (single quotes are JSON5)");
        if (c == ']') {
            if (r->state == ST_ITEM) return fail(r, at, "JSON does not allow a comma before ']' (.jsonc and .json5 do)");
            return fail(r, at, "expected a value, found ']'");
        }
        if (is_word_start(c)) return explain_word(r, at);
        if (r->state == ST_VALUE) return fail(r, at, "expected a value after ':', found %s", found(r, at, buf));
        return fail(r, at, "expected a value, found %s", found(r, at, buf));
    }
}

static COLD int explain_close(fx_json_reader *r) {
    if (in_object(r)) return fail(r, r->pos, "expected '}' to close the object, found ']'");
    return fail(r, r->pos, "expected ']' to close the array, found '}'");
}

static COLD int explain_utf8(fx_json_reader *r, size_t at) {
    uint8_t first = r->input[at];
    if (first >= 0xC2 && first <= 0xF4) return fail(r, at, "this is not UTF-8 text: byte 0x%2X starts a broken character", (unsigned)first);
    return fail(r, at, "this is not UTF-8 text: byte 0x%2X cannot be here", (unsigned)first);
}

static COLD int unclosed_string(fx_json_reader *r, size_t opening) {
    return fail(r, opening, "this string is never closed: its closing %c is missing", r->input[opening]);
}

static COLD int control_in_string(fx_json_reader *r, size_t at) {
    uint8_t c = r->input[at];
    if (c == '\n' || c == '\r') return fail(r, at, "a string cannot hold a line break as it is: write \\n");
    if (c == '\t') return fail(r, at, "a string cannot hold a tab as it is: write \\t");
    return fail(r, at, "a string cannot hold control character U+%4X as it is: write \\u%4x", (unsigned)c, (unsigned)c);
}

static int char_length(fx_json_reader *r, size_t at, size_t *len) {
    *len = utf8_length(r->input + at, r->length - at);
    return *len ? FX_JSON_OK : explain_utf8(r, at);
}

static int hex_digits(fx_json_reader *r, size_t escape_at, size_t at, int count, uint32_t *cp) {
    if (at + (size_t)count > r->length) return fail(r, escape_at, "expected %u hex digits in this escape", (uint64_t)count);
    uint32_t v = 0;
    for (int i = 0; i < count; i++) {
        uint8_t c = r->input[at + (size_t)i];
        if (!is_hex(c)) return fail(r, escape_at, "expected %u hex digits in this escape", (uint64_t)count);
        v = v * 16 + (uint32_t)hex_value(c);
    }
    *cp = v;
    return FX_JSON_OK;
}

/* Decode the escape at `at` (a backslash); where the string continues. */
static int escape(fx_json_reader *r, size_t at, bool skip, size_t *next) {
    const uint8_t *in = r->input;
    size_t n = r->length;
    if (at + 1 >= n) return unclosed_string(r, at);
    uint8_t buf[4];
    const uint8_t *bytes = buf;
    size_t len = 1, after = at + 2;
    uint8_t c = in[at + 1];
    switch (c) {
    case '"': case '\\': case '/': buf[0] = c; break;
    case 'b': buf[0] = 0x08; break;
    case 'f': buf[0] = 0x0C; break;
    case 'n': buf[0] = '\n'; break;
    case 'r': buf[0] = '\r'; break;
    case 't': buf[0] = '\t'; break;
    case 'u': {
        uint32_t cp, low = 0;
        TRY(hex_digits(r, at, after, 4, &cp));
        after += 4;
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (after + 6 <= n && in[after] == '\\' && in[after + 1] == 'u') TRY(hex_digits(r, after, after + 2, 4, &low));
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                after += 6;
            } else cp = 0xFFFD;
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) cp = 0xFFFD;
        len = utf8_encode(cp, buf);
        break;
    }
    default:
        if (r->syntax != FX_JSON_SYNTAX_JSON5) {
            char fb[32];
            if (c == '\'') return fail(r, at, "JSON strings do not escape ': write it as it is");
            if (c >= 0x20 && c < 0x7F) return fail(r, at, "'\\%c' is not a JSON escape", c);
            return fail(r, at, "a backslash cannot be followed by %s", found(r, at + 1, fb));
        }
        switch (c) {
        case '\'': buf[0] = '\''; break;
        case 'v': buf[0] = 0x0B; break;
        case '0':
            if (after < n && is_digit(in[after])) return fail(r, at, "'\\0' cannot be followed by a digit");
            buf[0] = 0;
            break;
        case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': case '9':
            return fail(r, at, "'\\%c' is not an escape", c);
        case 'x': {
            uint32_t cp;
            TRY(hex_digits(r, at, after, 2, &cp));
            after += 2;
            len = utf8_encode(cp, buf);
            break;
        }
        case '\n': len = 0; break;
        case '\r':
            if (after < n && in[after] == '\n') after++;
            len = 0;
            break;
        default:
            if (c < 0x80) { buf[0] = c; break; }
            TRY(char_length(r, at + 1, &len));
            after = at + 1 + len;
            bytes = in + at + 1;
            if (len == 3 && in[at + 1] == 0xE2 && in[at + 2] == 0x80 && (in[at + 3] == 0xA8 || in[at + 3] == 0xA9)) len = 0;
            break;
        }
    }
    if (!skip) TRY(scratch_append(r, bytes, len));
    *next = after;
    return FX_JSON_OK;
}

static int escaped_string(fx_json_reader *r, uint8_t quote, bool skip, size_t i, const uint8_t **text, size_t *length);

/* A quoted string; points into the input when it has no escapes. */
static int string(fx_json_reader *r, uint8_t quote, bool skip, const uint8_t **text, size_t *length) {
    const uint8_t *in = r->input;
    size_t n = r->length, opening = r->pos, start = opening + 1, i = start, len;
    for (;;) {
        i = plain_run(in, i, n, quote);
        if (FX_UNLIKELY(i >= n)) return unclosed_string(r, opening);
        uint8_t c = in[i];
        if (c == quote) {
            r->pos = i + 1;
            *text = in + start;
            *length = i - start;
            return FX_JSON_OK;
        }
        if (c == '\\') return escaped_string(r, quote, skip, i, text, length);
        if (c < 0x20) return control_in_string(r, i);
        TRY(char_length(r, i, &len));
        i += len;
    }
}

/* The rest of a string from its first escape at `i`, decoded into scratch. */
static FX_NOINLINE int escaped_string(fx_json_reader *r, uint8_t quote, bool skip, size_t i, const uint8_t **text, size_t *length) {
    const uint8_t *in = r->input;
    size_t n = r->length, opening = r->pos, run = opening + 1, len;
    if (!skip) r->scratch_length = 0;
    for (;;) {
        i = plain_run(in, i, n, quote);
        if (i >= n) return unclosed_string(r, opening);
        uint8_t c = in[i];
        if (c == quote || c == '\\') {
            if (!skip) TRY(scratch_append(r, in + run, i - run));
            if (c == quote) {
                r->pos = i + 1;
                *text = skip ? in : r->scratch;
                *length = skip ? 0 : r->scratch_length;
                return FX_JSON_OK;
            }
            TRY(escape(r, i, skip, &i));
            run = i;
            continue;
        }
        if (c < 0x20) return control_in_string(r, i);
        TRY(char_length(r, i, &len));
        i += len;
    }
}

/* JSON5's other white space: U+00A0, U+FEFF and the Unicode spaces. */
static FX_NOINLINE size_t json5_space_length(const uint8_t *s, size_t n) {
    if (n >= 2 && s[0] == 0xC2 && s[1] == 0xA0) return 2;
    if (n < 3 || (s[0] & 0xF0) != 0xE0 || !is_continuation(s[1]) || !is_continuation(s[2])) return 0;
    uint32_t cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    if (cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F ||
        cp == 0x3000 || cp == 0xFEFF)
        return 3;
    return 0;
}

/* A JSON5 key without quotes. */
static FX_NOINLINE int identifier(fx_json_reader *r, bool skip, const uint8_t **text, size_t *length) {
    const uint8_t *in = r->input;
    size_t n = r->length, start = r->pos, i = start;
    bool escaped = false;
    if (!skip) r->scratch_length = 0;
    while (i < n) {
        uint8_t c = in[i];
        if (c == '\\') {
            if (i + 1 >= n || in[i + 1] != 'u') return fail(r, i, "only \\u escapes can be used in a key without quotes");
            uint32_t cp;
            TRY(hex_digits(r, i, i + 2, 4, &cp));
            if (!escaped && !skip) TRY(scratch_append(r, in + start, i - start));
            escaped = true;
            if (cp >= 0xD800 && cp <= 0xDFFF) return fail(r, i, "\\u%4x cannot be in a key", (unsigned)cp);
            uint8_t buf[4];
            size_t len = utf8_encode(cp, buf);
            if (!skip) TRY(scratch_append(r, buf, len));
            i += 6;
            continue;
        }
        size_t len = 1;
        if (c >= 0x80) TRY(char_length(r, i, &len));
        if (c < 0x80 && !is_word_part(c)) break;
        if (c >= 0x80 && json5_space_length(in + i, n - i)) break;
        if (escaped && !skip) TRY(scratch_append(r, in + i, len));
        i += len;
    }
    if (i == start) {
        char buf[32];
        return fail(r, start, "expected a key, found %s", found(r, start, buf));
    }
    r->pos = i;
    if (!escaped) { *text = in + start; *length = i - start; }
    else { *text = skip ? in : r->scratch; *length = skip ? 0 : r->scratch_length; }
    return FX_JSON_OK;
}

static int comment(fx_json_reader *r, size_t at, size_t *next) {
    const uint8_t *in = r->input;
    size_t n = r->length;
    if (at + 1 < n && in[at + 1] == '/') {
        size_t j = at + 2;
        while (j < n && in[j] != '\n') j++;
        *next = j;
        return FX_JSON_OK;
    }
    if (at + 1 < n && in[at + 1] == '*') {
        for (size_t j = at + 2; j + 1 < n; j++)
            if (in[j] == '*' && in[j + 1] == '/') { *next = j + 2; return FX_JSON_OK; }
        return fail(r, at, "this comment is never closed: its */ is missing");
    }
    return fail(r, at, "a comment starts with // or /*");
}

static int skip_space_and_comments(fx_json_reader *r) {
    const uint8_t *in = r->input;
    size_t n = r->length, i = r->pos;
    while (i < n) {
        uint8_t c = in[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') { i++; continue; }
        if (c == '/') {
            if (r->syntax == FX_JSON_SYNTAX_JSON) return fail(r, i, "JSON does not allow comments (.jsonc and .json5 do)");
            TRY(comment(r, i, &i));
            continue;
        }
        if (r->syntax != FX_JSON_SYNTAX_JSON5) break;
        if (c == 0x0B || c == 0x0C) { i++; continue; }
        if (c == 0xC2 || c == 0xE1 || c == 0xE2 || c == 0xE3 || c == 0xEF) {
            size_t len = json5_space_length(in + i, n - i);
            if (!len) break;
            i += len;
            continue;
        }
        break;
    }
    r->pos = i;
    return FX_JSON_OK;
}

static inline int skip_space(fx_json_reader *r) {
    if (FX_LIKELY(r->pos < r->length)) {
        uint8_t c = r->input[r->pos];
        if (c > ' ' && c != '/' && c < 0x80) return FX_JSON_OK;
    }
    return skip_space_and_comments(r);
}

/* Pass over white space and the ':' or ',' before the next token. */
static FX_ALWAYS_INLINE int settle(fx_json_reader *r) {
    TRY(skip_space(r));
    for (;;) {
        if (r->state == ST_COLON) {
            if (r->pos >= r->length || r->input[r->pos] != ':') return explain(r);
            r->pos++;
            TRY(skip_space(r));
            r->state = ST_VALUE;
        } else if (r->state == ST_COMMA_OR_END) {
            if (r->pos >= r->length) return explain(r);
            if (r->input[r->pos] != ',') return FX_JSON_OK;
            r->pos++;
            TRY(skip_space(r));
            r->state = in_object(r) ? ST_KEY : ST_ITEM;
        } else return FX_JSON_OK;
    }
}

static int open(fx_json_reader *r, bool is_object) {
    if (r->depth >= r->max_depth) return too_deep(r);
    uint64_t bit = (uint64_t)1 << (r->depth % 64);
    if (is_object) r->objects[r->depth / 64] |= bit;
    else r->objects[r->depth / 64] &= ~bit;
    r->depth++;
    r->pos++;
    return FX_JSON_OK;
}

static int close_(fx_json_reader *r, fx_json_token *t) {
    bool is_object = in_object(r);
    if (is_object != (r->input[r->pos] == '}')) return explain_close(r);
    r->token_start = r->pos;
    r->pos++;
    r->depth--;
    after_value(r);
    t->kind = is_object ? FX_JSON_OBJECT_END : FX_JSON_ARRAY_END;
    return FX_JSON_OK;
}

static size_t exponent_end(const uint8_t *in, size_t n, size_t i) {
    if (i < n && (in[i] | 0x20) == 'e') {
        i++;
        if (i < n && (in[i] == '+' || in[i] == '-')) i++;
        size_t d = i;
        i = digits_end(in, n, i);
        if (i == d) return 0;
    }
    if (i < n && (is_word_part(in[i]) || in[i] == '.')) return 0;
    return i;
}

/* Where the number at `start` ends, or 0 if there is none. */
static size_t scan_number(const uint8_t *in, size_t n, size_t start) {
    size_t i = start;
    if (i < n && in[i] == '-') i++;
    if (i >= n) return 0;
    if (in[i] == '0') i++;
    else if (in[i] >= '1' && in[i] <= '9') i = digits_end(in, n, i + 1);
    else return 0;
    if (i < n && in[i] == '.') {
        size_t f = i + 1;
        i = digits_end(in, n, f);
        if (i == f) return 0;
    }
    return exponent_end(in, n, i);
}

static size_t scan_number5(const uint8_t *in, size_t n, size_t start) {
    size_t i = start;
    if (i < n && (in[i] == '-' || in[i] == '+')) i++;
    const uint8_t *rest = in + i;
    size_t rn = n - i;
    if ((rn >= 8 && memcmp(rest, "Infinity", 8) == 0) || (rn >= 3 && memcmp(rest, "NaN", 3) == 0)) {
        i += rest[0] == 'I' ? 8 : 3;
    } else if (rn > 2 && rest[0] == '0' && (rest[1] | 0x20) == 'x' && is_hex(rest[2])) {
        i += 2;
        while (i < n && is_hex(in[i])) i++;
    } else {
        size_t whole = i;
        i = i < n && in[i] == '0' ? i + 1 : digits_end(in, n, i);
        bool fraction = false;
        if (i < n && in[i] == '.') {
            size_t after = i + 1;
            i = digits_end(in, n, after);
            fraction = i > after;
        }
        if (i == whole || (i == whole + 1 && in[whole] == '.' && !fraction)) return 0;
        return exponent_end(in, n, i);
    }
    if (i < n && (is_word_part(in[i]) || in[i] == '.')) return 0;
    return i;
}

static int number_token(fx_json_reader *r, fx_json_token *t) {
    size_t start = r->pos;
    size_t end = r->syntax == FX_JSON_SYNTAX_JSON5 ? scan_number5(r->input, r->length, start) : scan_number(r->input, r->length, start);
    if (!end) return explain(r);
    r->pos = end;
    after_value(r);
    t->kind = FX_JSON_NUMBER;
    t->text = r->input + start;
    t->length = end - start;
    return FX_JSON_OK;
}

static int literal(fx_json_reader *r, const char *name, size_t len, fx_json_token *t, uint8_t kind, bool value) {
    const uint8_t *in = r->input;
    size_t end = r->pos + len;
    if (end > r->length || memcmp(in + r->pos, name, len) != 0 || (end < r->length && is_word_part(in[end]))) return explain(r);
    r->pos = end;
    after_value(r);
    t->kind = kind;
    t->boolean = value;
    return FX_JSON_OK;
}

static int text_key(fx_json_reader *r, bool skip, fx_json_token *t) {
    if (r->pos >= r->length) return explain(r);
    uint8_t c = r->input[r->pos];
    r->token_start = r->pos;
    if (c == '"') TRY(string(r, '"', skip, &t->text, &t->length));
    else if (c == '}') {
        if (r->state == ST_KEY_OR_END || r->syntax != FX_JSON_SYNTAX_JSON) return close_(r, t);
        return explain(r);
    } else if (r->syntax != FX_JSON_SYNTAX_JSON5) return explain(r);
    else if (c == '\'') TRY(string(r, '\'', skip, &t->text, &t->length));
    else if (is_word_start(c) || c == '\\' || c >= 0x80) TRY(identifier(r, skip, &t->text, &t->length));
    else return explain(r);
    r->state = ST_COLON;
    t->kind = FX_JSON_KEY;
    return FX_JSON_OK;
}

static int text_value(fx_json_reader *r, bool skip, fx_json_token *t) {
    if (r->pos >= r->length) return explain(r);
    uint8_t c = r->input[r->pos];
    r->token_start = r->pos;
    switch (c) {
    case '{':
        TRY(open(r, true));
        r->state = ST_KEY_OR_END;
        t->kind = FX_JSON_OBJECT_BEGIN;
        return FX_JSON_OK;
    case '[':
        TRY(open(r, false));
        r->state = ST_ITEM_OR_END;
        t->kind = FX_JSON_ARRAY_BEGIN;
        return FX_JSON_OK;
    case '"':
        TRY(string(r, '"', skip, &t->text, &t->length));
        after_value(r);
        t->kind = FX_JSON_STRING;
        return FX_JSON_OK;
    case '-': case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': case '9':
        return number_token(r, t);
    case 't': return literal(r, "true", 4, t, FX_JSON_BOOL, true);
    case 'f': return literal(r, "false", 5, t, FX_JSON_BOOL, false);
    case 'n': return literal(r, "null", 4, t, FX_JSON_NULL, false);
    case ']':
        if (r->state == ST_ITEM_OR_END || (r->state == ST_ITEM && r->syntax != FX_JSON_SYNTAX_JSON)) return close_(r, t);
        return explain(r);
    default:
        if (r->syntax == FX_JSON_SYNTAX_JSON5) {
            if (c == '\'') {
                TRY(string(r, '\'', skip, &t->text, &t->length));
                after_value(r);
                t->kind = FX_JSON_STRING;
                return FX_JSON_OK;
            }
            if (c == '+' || c == '.' || c == 'I' || c == 'N') return number_token(r, t);
        }
        return explain(r);
    }
}

static int text_next(fx_json_reader *r, bool skip, fx_json_token *t) {
    TRY(settle(r));
    switch (r->state) {
    case ST_DONE:
        if (r->pos >= r->length) { t->kind = FX_JSON_END; return FX_JSON_OK; }
        return explain(r);
    case ST_COMMA_OR_END: {
        uint8_t c = r->input[r->pos];
        if (c == '}' || c == ']') return close_(r, t);
        return explain(r);
    }
    case ST_KEY:
    case ST_KEY_OR_END: return text_key(r, skip, t);
    default: return text_value(r, skip, t);
    }
}

/* --- CBOR ------------------------------------------------------------- */

static COLD int cbor_ends(fx_json_reader *r) {
    if (r->frame_count == 0) return fail(r, r->length, "the CBOR ends before its value is complete");
    const fx_json_cbor_frame *top = &r->frames[r->frame_count - 1];
    return fail(r, r->length, "the CBOR ends before the %s opened at byte %u is closed", top->is_object ? "map" : "array",
                (uint64_t)top->opened_at);
}

static int cbor_read_head(fx_json_reader *r, head *h) {
    int e = read_head(r->input + r->pos, r->length - r->pos, h);
    if (e == 1) return cbor_ends(r);
    if (e == 2)
        return fail(r, r->pos, "byte 0x%2X starts no CBOR item: additional information %u is reserved",
                    (unsigned)r->input[r->pos], (uint64_t)(r->input[r->pos] & 0x1F));
    r->pos += h->size;
    return FX_JSON_OK;
}

/* The next item's head, past any tags on it. */
static int cbor_head(fx_json_reader *r, head *h) {
    for (;;) {
        r->token_start = r->pos;
        TRY(cbor_read_head(r, h));
        if (h->major != MAJOR_TAG) return FX_JSON_OK;
        if (h->info == INDEFINITE) return fail(r, r->token_start, "a tag cannot be of indefinite length");
        if (h->argument == 2 || h->argument == 3)
            return fail(r, r->token_start, "a big number (tag %u) has no JSON form here", h->argument);
    }
}

static int cbor_chunk(fx_json_reader *r, uint64_t length, bool text, const uint8_t **bytes) {
    if (length > r->length - r->pos) return cbor_ends(r);
    size_t start = r->pos, n = (size_t)length;
    const uint8_t *b = r->input + start;
    r->pos += n;
    if (text) {
        size_t i = 0;
        for (;;) {
            i = ascii_run(b, i, n);
            if (i >= n) break;
            size_t len = utf8_length(b + i, n - i);
            if (!len) return explain_utf8(r, start + i);
            i += len;
        }
    }
    *bytes = b;
    return FX_JSON_OK;
}

static int cbor_bytes(fx_json_reader *r, const head *h, uint8_t major, bool skip, const uint8_t **text, size_t *length) {
    if (h->info != INDEFINITE) {
        *length = (size_t)h->argument;
        return cbor_chunk(r, h->argument, major == MAJOR_TEXT, text);
    }
    if (!skip) r->scratch_length = 0;
    const char *name = major == MAJOR_TEXT ? "text string" : "byte string";
    for (;;) {
        if (r->pos >= r->length) return cbor_ends(r);
        if (r->input[r->pos] == BREAK_BYTE) {
            r->pos++;
            *text = skip ? r->input : r->scratch;
            *length = skip ? 0 : r->scratch_length;
            if (!*text) *text = r->input;
            return FX_JSON_OK;
        }
        size_t part_at = r->pos;
        head part;
        TRY(cbor_read_head(r, &part));
        if (part.major != major || part.info == INDEFINITE)
            return fail(r, part_at, "a %s of unknown length is made of %ss of known length, and this part is not", name, name);
        const uint8_t *bytes;
        TRY(cbor_chunk(r, part.argument, major == MAJOR_TEXT, &bytes));
        if (!skip) TRY(scratch_append(r, bytes, (size_t)part.argument));
    }
}

static void cbor_done(fx_json_reader *r) {
    if (r->frame_count == 0) { r->cbor_done = 1; return; }
    fx_json_cbor_frame *top = &r->frames[r->frame_count - 1];
    if (top->is_object) top->want_key = 1;
    if (!top->indefinite) top->remaining--;
}

static void cbor_close(fx_json_reader *r, fx_json_token *t) {
    bool is_object = r->frames[--r->frame_count].is_object;
    r->depth--;
    cbor_done(r);
    t->kind = is_object ? FX_JSON_OBJECT_END : FX_JSON_ARRAY_END;
}

static const char *cbor_kind(const head *h) {
    switch (h->major) {
    case MAJOR_UNSIGNED: case MAJOR_NEGATIVE: return "a number";
    case MAJOR_BYTES: return "a byte string";
    case MAJOR_TEXT: return "text";
    case MAJOR_ARRAY: return "an array";
    case MAJOR_MAP: return "a map";
    case MAJOR_TAG: return "a tag";
    default:
        if (h->info == 20 || h->info == 21) return "a boolean";
        if (h->info == 22 || h->info == 23) return "null";
        if (h->info >= 25 && h->info <= 27) return "a number";
        if (h->info == INDEFINITE) return "a break (0xFF)";
        return "a simple value";
    }
}

static int base64url(fx_json_reader *r, const uint8_t *bytes, size_t n, fx_json_token *t) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t out_len = n / 3 * 4 + (n % 3 ? n % 3 + 1 : 0);
    if (out_len > r->base64_capacity) {
        void *p = grow(r, r->base64, &r->base64_capacity, out_len, 1);
        if (!p) return FX_JSON_OUT_OF_MEMORY;
        r->base64 = p;
    }
    uint8_t *o = r->base64;
    size_t i = 0, k = 0;
    for (; i + 3 <= n; i += 3) {
        uint32_t v = ((uint32_t)bytes[i] << 16) | ((uint32_t)bytes[i + 1] << 8) | bytes[i + 2];
        o[k++] = (uint8_t)alphabet[v >> 18]; o[k++] = (uint8_t)alphabet[(v >> 12) & 63];
        o[k++] = (uint8_t)alphabet[(v >> 6) & 63]; o[k++] = (uint8_t)alphabet[v & 63];
    }
    if (n - i == 1) {
        uint32_t v = (uint32_t)bytes[i] << 16;
        o[k++] = (uint8_t)alphabet[v >> 18]; o[k++] = (uint8_t)alphabet[(v >> 12) & 63];
    } else if (n - i == 2) {
        uint32_t v = ((uint32_t)bytes[i] << 16) | ((uint32_t)bytes[i + 1] << 8);
        o[k++] = (uint8_t)alphabet[v >> 18]; o[k++] = (uint8_t)alphabet[(v >> 12) & 63]; o[k++] = (uint8_t)alphabet[(v >> 6) & 63];
    }
    t->text = o ? o : r->input;
    t->length = k;
    return FX_JSON_OK;
}

static int cbor_value(fx_json_reader *r, bool skip, fx_json_token *t) {
    head h;
    TRY(cbor_head(r, &h));
    switch (h.major) {
    case MAJOR_UNSIGNED:
    case MAJOR_NEGATIVE: {
        if (h.info == INDEFINITE) return fail(r, r->token_start, "a number cannot be of indefinite length");
        char *end = r->number + sizeof r->number;
        size_t n;
        if (skip) { r->number[0] = '0'; n = 1; end = r->number + 1; }
        else if (h.major == MAJOR_UNSIGNED) n = format_u64(h.argument, end);
        else if (h.argument == UINT64_MAX) { memcpy(r->number, "-18446744073709551616", 21); n = 21; end = r->number + 21; }
        else { n = format_u64(h.argument + 1, end); end[-(ptrdiff_t)n - 1] = '-'; n++; }
        cbor_done(r);
        t->kind = FX_JSON_NUMBER;
        t->text = (const uint8_t *)end - n;
        t->length = n;
        return FX_JSON_OK;
    }
    case MAJOR_BYTES: {
        const uint8_t *bytes;
        size_t n;
        TRY(cbor_bytes(r, &h, MAJOR_BYTES, skip, &bytes, &n));
        if (skip) { t->text = r->input; t->length = 0; }
        else TRY(base64url(r, bytes, n, t));
        cbor_done(r);
        t->kind = FX_JSON_STRING;
        return FX_JSON_OK;
    }
    case MAJOR_TEXT:
        TRY(cbor_bytes(r, &h, MAJOR_TEXT, skip, &t->text, &t->length));
        cbor_done(r);
        t->kind = FX_JSON_STRING;
        return FX_JSON_OK;
    case MAJOR_ARRAY:
    case MAJOR_MAP: {
        bool is_object = h.major == MAJOR_MAP;
        if (r->depth >= r->max_depth) return too_deep(r);
        if (r->frame_capacity == 0) {
            void *p = r->realloc_fn(r->context, NULL, 0, r->max_depth * sizeof *r->frames);
            if (!p) return FX_JSON_OUT_OF_MEMORY;
            r->frames = p;
            r->frame_capacity = r->max_depth;
        }
        fx_json_cbor_frame *f = &r->frames[r->frame_count++];
        f->remaining = h.argument;
        f->opened_at = r->token_start;
        f->is_object = is_object;
        f->indefinite = h.info == INDEFINITE;
        f->want_key = is_object;
        r->depth++;
        t->kind = is_object ? FX_JSON_OBJECT_BEGIN : FX_JSON_ARRAY_BEGIN;
        return FX_JSON_OK;
    }
    default: /* simple values and floats */
        switch (h.info) {
        case 20: case 21: t->kind = FX_JSON_BOOL; t->boolean = h.info == 21; break;
        case 22: case 23: t->kind = FX_JSON_NULL; break;
        case 25: case 26: case 27:
            t->kind = FX_JSON_NUMBER;
            t->text = (const uint8_t *)r->number;
            t->length = float_text(head_float(&h), r->number);
            break;
        case INDEFINITE:
            if (r->frame_count == 0) return fail(r, r->token_start, "a break (0xFF) with nothing open for it to close");
            return fail(r, r->token_start, "a break (0xFF) in %s of known length, which ends without one",
                        r->frames[r->frame_count - 1].is_object ? "a map" : "an array");
        default: return fail(r, r->token_start, "simple value %u has no JSON form", h.argument);
        }
        cbor_done(r);
        return FX_JSON_OK;
    }
}

static int cbor_next(fx_json_reader *r, bool skip, fx_json_token *t) {
    if (r->cbor_done) {
        if (r->pos < r->length) return fail(r, r->pos, "unexpected byte 0x%2X after the end of the CBOR value", (unsigned)r->input[r->pos]);
        t->kind = FX_JSON_END;
        return FX_JSON_OK;
    }
    if (r->frame_count > 0) {
        fx_json_cbor_frame *top = &r->frames[r->frame_count - 1];
        if (top->indefinite) {
            if (r->pos < r->length && r->input[r->pos] == BREAK_BYTE) {
                if (top->is_object && !top->want_key) return fail(r, r->pos, "this map ends between a key and its value");
                r->token_start = r->pos;
                r->pos++;
                cbor_close(r, t);
                return FX_JSON_OK;
            }
        } else if (top->remaining == 0) {
            r->token_start = r->pos;
            cbor_close(r, t);
            return FX_JSON_OK;
        }
        if (top->is_object && top->want_key) {
            head h;
            TRY(cbor_head(r, &h));
            if (h.major != MAJOR_TEXT)
                return fail(r, r->token_start, "a key must be text for JSON, and this map has %s as one", cbor_kind(&h));
            TRY(cbor_bytes(r, &h, MAJOR_TEXT, skip, &t->text, &t->length));
            r->frames[r->frame_count - 1].want_key = 0;
            t->kind = FX_JSON_KEY;
            return FX_JSON_OK;
        }
    }
    return cbor_value(r, skip, t);
}

/* --- Both ------------------------------------------------------------- */

static int advance(fx_json_reader *r, bool skip, fx_json_token *t) {
    if (r->peeked) {
        if (r->peeked == 1) *t = r->peeked_token;
        else t->kind = FX_JSON_END;
        r->peeked = 0;
        if (t->kind == FX_JSON_END) r->peeked = 2;
        return FX_JSON_OK;
    }
    return r->binary ? cbor_next(r, skip, t) : text_next(r, skip, t);
}

fx_json_status fx_json_reader_next(fx_json_reader *r, fx_json_token *token) {
    if (FX_LIKELY(!r->binary && !r->peeked)) return (fx_json_status)text_next(r, false, token);
    return (fx_json_status)advance(r, false, token);
}

static int peek_text(fx_json_reader *r, uint8_t *kind) {
    TRY(settle(r));
    if (r->state == ST_DONE) {
        if (r->pos >= r->length) { *kind = FX_JSON_END; return FX_JSON_OK; }
        return explain(r);
    }
    if (r->pos >= r->length) return explain(r);
    r->token_start = r->pos;
    uint8_t c = r->input[r->pos];
    switch (r->state) {
    case ST_COMMA_OR_END:
        if (c == '}') *kind = FX_JSON_OBJECT_END;
        else if (c == ']') *kind = FX_JSON_ARRAY_END;
        else return explain(r);
        return FX_JSON_OK;
    case ST_KEY:
    case ST_KEY_OR_END: *kind = c == '}' ? FX_JSON_OBJECT_END : FX_JSON_KEY; return FX_JSON_OK;
    default:
        switch (c) {
        case '{': *kind = FX_JSON_OBJECT_BEGIN; break;
        case '[': *kind = FX_JSON_ARRAY_BEGIN; break;
        case ']': *kind = FX_JSON_ARRAY_END; break;
        case '"': case '\'': *kind = FX_JSON_STRING; break;
        case 't': case 'f': *kind = FX_JSON_BOOL; break;
        case 'n': *kind = FX_JSON_NULL; break;
        default: *kind = FX_JSON_NUMBER; break;
        }
        return FX_JSON_OK;
    }
}

fx_json_status fx_json_reader_peek(fx_json_reader *r, uint8_t *kind) {
    if (r->peeked) {
        *kind = r->peeked == 1 ? r->peeked_token.kind : FX_JSON_END;
        return FX_JSON_OK;
    }
    if (!r->binary) return (fx_json_status)peek_text(r, kind);
    fx_json_token t;
    TRY(advance(r, false, &t));
    r->peeked = t.kind == FX_JSON_END ? 2 : 1;
    r->peeked_token = t;
    *kind = t.kind;
    return FX_JSON_OK;
}

fx_json_status fx_json_reader_skip(fx_json_reader *r) {
    fx_json_token t;
    TRY(advance(r, true, &t));
    if (t.kind != FX_JSON_OBJECT_BEGIN && t.kind != FX_JSON_ARRAY_BEGIN) return FX_JSON_OK;
    unsigned outside = r->depth - 1u;
    while (r->depth > outside) {
        TRY(advance(r, true, &t));
        if (t.kind == FX_JSON_END) return (fx_json_status)fail_end(r);
    }
    return FX_JSON_OK;
}

static void *fixed_realloc(void *context, void *ptr, size_t old_size, size_t new_size) {
    (void)ptr; (void)old_size;
    struct { uint8_t *bytes; size_t size; } *fixed = context;
    if (new_size == 0 || new_size > fixed->size) return NULL;
    return fixed->bytes;
}

bool fx_json_valid(const uint8_t *input, size_t length, uint8_t syntax, uint8_t format, uint16_t max_depth,
                fx_json_cbor_frame *frames) {
    struct { uint8_t *bytes; size_t size; } fixed = {(uint8_t *)frames, frames ? FX_JSON_MAX_DEPTH_LIMIT * sizeof *frames : 0};
    fx_json_reader_options o = {syntax, format, max_depth, NULL};
    fx_json_reader r;
    fx_json_reader_init(&r, input, length, &o, fixed_realloc, &fixed);
    fx_json_token t;
    return fx_json_reader_skip(&r) == FX_JSON_OK && fx_json_reader_next(&r, &t) == FX_JSON_OK && t.kind == FX_JSON_END;
}

/* ==========================================================================
   Writing
   ========================================================================== */

static int put(fx_json_sink *s, const void *bytes, size_t n) {
    if (FX_LIKELY(s->capacity - s->end >= n)) {
        if (n) memcpy(s->buffer + s->end, bytes, n);
        s->end += n;
        return FX_JSON_OK;
    }
    return s->write(s, bytes, n) ? FX_JSON_WRITE_FAILED : FX_JSON_OK;
}

static int put_byte(fx_json_sink *s, uint8_t c) {
    if (FX_LIKELY(s->end < s->capacity)) {
        s->buffer[s->end++] = c;
        return FX_JSON_OK;
    }
    return s->write(s, &c, 1) ? FX_JSON_WRITE_FAILED : FX_JSON_OK;
}

/* A line break and `n` of `c`, a space or a tab: copied from a run of them. */
static int put_line(fx_json_sink *s, uint8_t c, size_t n) {
    static const char spaces[] = "\n                                                                ";
    static const char tabs[] = "\n\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t";
    const char *run = c == ' ' ? spaces : tabs;
    size_t room = (c == ' ' ? sizeof spaces : sizeof tabs) - 2, k = n < room ? n : room;
    TRY(put(s, run, k + 1));
    for (n -= k; n; n -= k) {
        k = n < room ? n : room;
        TRY(put(s, run + 1, k));
    }
    return FX_JSON_OK;
}

static int fixed_write(fx_json_sink *s, const uint8_t *bytes, size_t n) {
    (void)s; (void)bytes; (void)n;
    return 1;
}

static int buffer_write(fx_json_sink *s, const uint8_t *bytes, size_t n) {
    fx_json_buffer *b = (fx_json_buffer *)s;
    size_t need = s->end + n, cap = s->capacity ? s->capacity : 256;
    while (cap < need) cap += cap / 2;
    uint8_t *p = b->realloc_fn(b->context, s->buffer, s->capacity, cap);
    if (!p) return 1;
    s->buffer = p;
    s->capacity = cap;
    memcpy(s->buffer + s->end, bytes, n);
    s->end += n;
    return 0;
}

void fx_json_buffer_init(fx_json_buffer *b, fx_json_realloc_fn realloc_fn, void *context) {
    memset(b, 0, sizeof *b);
    b->sink.write = buffer_write;
    b->realloc_fn = realloc_fn;
    b->context = context;
}

void fx_json_buffer_free(fx_json_buffer *b) {
    if (b->sink.buffer) b->realloc_fn(b->context, b->sink.buffer, b->sink.capacity, 0);
    b->sink.buffer = NULL;
    b->sink.end = b->sink.capacity = 0;
}

/* What an ASCII byte becomes inside quotes: 0 for itself, else the escape. */
static const char *short_escape(uint8_t c) {
    switch (c) {
    case '"': return "\\\"";
    case '\\': return "\\\\";
    case '\n': return "\\n";
    case '\r': return "\\r";
    case '\t': return "\\t";
    case 0x08: return "\\b";
    case 0x0C: return "\\f";
    default: return c < 0x20 ? "\\u0000" : NULL;
    }
}

/* How long s is once quoted and escaped. */
static size_t quoted_length(const uint8_t *s, size_t n, bool ascii) {
    size_t total = 2 + n, i = 0;
    for (;;) {
        i = plain_run(s, i, n, '"');
        if (i >= n) return total;
        uint8_t c = s[i];
        if (c < 0x80) {
            total += cstr_length(short_escape(c)) - 1;
            i++;
            continue;
        }
        size_t len = utf8_length(s + i, n - i);
        if (!len) {
            total += ascii ? 5 : 2;
            i++;
            continue;
        }
        if (ascii) total += (len == 4 ? 12 : 6) - len;
        i += len;
    }
}

static int put_u_escape(fx_json_sink *o, uint32_t v) {
    static const char hexd[] = "0123456789abcdef";
    uint8_t b[6] = {'\\', 'u', (uint8_t)hexd[(v >> 12) & 15], (uint8_t)hexd[(v >> 8) & 15], (uint8_t)hexd[(v >> 4) & 15], (uint8_t)hexd[v & 15]};
    return put(o, b, 6);
}

/* s escaped as JSON requires; bytes that are not UTF-8 become U+FFFD. */
static int put_escaped(fx_json_sink *o, const uint8_t *s, size_t n, bool ascii) {
    size_t run = 0, i = 0;
    for (;;) {
        i = plain_run(s, i, n, '"');
        if (i >= n) break;
        uint8_t c = s[i];
        if (c < 0x80) {
            TRY(put(o, s + run, i - run));
            const char *e = short_escape(c);
            if (e[1] != 'u') TRY(put(o, e, 2));
            else TRY(put_u_escape(o, c));
            run = ++i;
            continue;
        }
        size_t len = utf8_length(s + i, n - i);
        if (!len) {
            TRY(put(o, s + run, i - run));
            TRY(ascii ? put(o, "\\ufffd", 6) : put(o, "\xEF\xBF\xBD", 3));
            run = ++i;
            continue;
        }
        if (ascii) {
            TRY(put(o, s + run, i - run));
            uint32_t cp;
            const uint8_t *p = s + i;
            if (len == 2) cp = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
            else if (len == 3) cp = ((uint32_t)(p[0] & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            else cp = ((uint32_t)(p[0] & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) | ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
            if (cp >= 0x10000) {
                uint32_t off = cp - 0x10000;
                TRY(put_u_escape(o, 0xD800 + (off >> 10)));
                TRY(put_u_escape(o, 0xDC00 + (off & 0x3FF)));
            } else TRY(put_u_escape(o, cp));
            run = i + len;
        }
        i += len;
    }
    return put(o, s + run, n - run);
}

static int put_quoted(fx_json_sink *o, const uint8_t *s, size_t n, bool ascii) {
    TRY(put_byte(o, '"'));
    TRY(put_escaped(o, s, n, ascii));
    return put_byte(o, '"');
}

/* --- CBOR ------------------------------------------------------------- */

static int cbor_put_head(fx_json_sink *o, uint8_t major, uint64_t argument) {
    uint8_t buf[9], m = (uint8_t)(major << 5);
    size_t size;
    if (argument < 24) { buf[0] = m | (uint8_t)argument; size = 1; }
    else if (argument <= 0xFF) { buf[0] = m | 24; size = 2; }
    else if (argument <= 0xFFFF) { buf[0] = m | 25; size = 3; }
    else if (argument <= 0xFFFFFFFFu) { buf[0] = m | 26; size = 5; }
    else { buf[0] = m | 27; size = 9; }
    for (size_t i = 1; i < size; i++) buf[i] = (uint8_t)(argument >> (8 * (size - 1 - i)));
    return put(o, buf, size);
}

/* Whether a double is exactly a half, and which. */
static bool exact_half(double v, uint16_t *out) {
    uint64_t bits = bits_of_double(v);
    uint16_t sign = (uint16_t)((bits >> 48) & 0x8000);
    int e = (int)((bits >> 52) & 0x7FF);
    uint64_t m = bits & 0xFFFFFFFFFFFFFu;
    if (e == 0 && m == 0) { *out = sign; return true; }
    if (e == 0x7FF) { if (m) return false; *out = sign | 0x7C00; return true; }
    int exp = e - 1023;
    if (e == 0) return false;
    if (exp >= -14 && exp <= 15) {
        if (m & ((1ull << 42) - 1)) return false;
        *out = sign | (uint16_t)((exp + 15) << 10) | (uint16_t)(m >> 42);
        return true;
    }
    if (exp >= -24 && exp < -14) {
        uint64_t full = m | (1ull << 52);
        int shift = 52 - (exp + 24); /* value = full * 2^(exp-52) = k * 2^-24 */
        if (full & ((1ull << shift) - 1)) return false;
        *out = sign | (uint16_t)(full >> shift);
        return true;
    }
    return false;
}

static int cbor_put_float(fx_json_sink *o, double v) {
    uint8_t buf[9];
    if (v != v) return put(o, "\xF9\x7E\x00", 3);
    uint16_t half;
    if (exact_half(v, &half)) {
        buf[0] = 0xF9; buf[1] = (uint8_t)(half >> 8); buf[2] = (uint8_t)half;
        return put(o, buf, 3);
    }
    float single = (float)v;
    if ((double)single == v) {
        uint32_t b = bits_of_float(single);
        buf[0] = 0xFA;
        for (int i = 0; i < 4; i++) buf[1 + i] = (uint8_t)(b >> (24 - 8 * i));
        return put(o, buf, 5);
    }
    uint64_t b = bits_of_double(v);
    buf[0] = 0xFB;
    for (int i = 0; i < 8; i++) buf[1 + i] = (uint8_t)(b >> (56 - 8 * i));
    return put(o, buf, 9);
}

/* Text with every byte that is not UTF-8 as U+FFFD. */
static int cbor_put_text(fx_json_sink *o, const uint8_t *s, size_t n) {
    size_t extra = 0, i = 0;
    for (;;) {
        i = ascii_run(s, i, n);
        if (i >= n) break;
        size_t len = utf8_length(s + i, n - i);
        if (len) i += len;
        else { i++; extra += 2; }
    }
    TRY(cbor_put_head(o, MAJOR_TEXT, n + extra));
    if (!extra) return put(o, s, n);
    size_t run = 0;
    i = 0;
    while (i < n) {
        if (s[i] < 0x80) { i++; continue; }
        size_t len = utf8_length(s + i, n - i);
        if (len) { i += len; continue; }
        TRY(put(o, s + run, i - run));
        TRY(put(o, "\xEF\xBF\xBD", 3));
        run = ++i;
    }
    return put(o, s + run, n - run);
}

/* --- The writer ------------------------------------------------------- */

enum { EV_OBJECT, EV_ARRAY, EV_CLOSE, EV_KEY, EV_VALUE };
enum { STYLE_EXPANDED, STYLE_FILLED };
#define MAX_EVENTS 128
#define TEXT_CAPACITY 256
#define MAX_LINE_WIDTH 240
#define TAB_COLUMNS 4

void fx_json_writer_init(fx_json_writer *w, fx_json_sink *sink, const fx_json_writer_options *options) {
    memset(w, 0, offsetof(fx_json_writer, events));
    w->sink = sink;
    w->options = *options;
    w->first = 1;
    w->line_first = 1;
    w->style = STYLE_EXPANDED;
}

static size_t line_width(const fx_json_writer *w) {
    return w->options.line_width < MAX_LINE_WIDTH ? w->options.line_width : MAX_LINE_WIDTH;
}

static void after_scalar(fx_json_writer *w) {
    w->awaiting_value = 0;
    w->first = 0;
}

static int cbor_start(fx_json_writer *w) {
    if (w->tagged) return FX_JSON_OK;
    w->tagged = 1;
    return put(w->sink, "\xD9\xD9\xF7", 3);
}

/* A piece of text: raw (written as it is) or a string to quote. */
typedef struct piece {
    const uint8_t *bytes;
    size_t length;
    bool string;
} piece;

static size_t piece_length(const fx_json_writer *w, piece p) {
    return p.string ? quoted_length(p.bytes, p.length, w->options.escape_unicode) : p.length;
}

static int piece_put(fx_json_writer *w, piece p) {
    return p.string ? put_quoted(w->sink, p.bytes, p.length, w->options.escape_unicode) : put(w->sink, p.bytes, p.length);
}

static int newline(fx_json_writer *w, size_t level) {
    if (w->options.use_tabs) {
        TRY(put_line(w->sink, '\t', level));
        w->column = level * TAB_COLUMNS;
    } else {
        TRY(put_line(w->sink, ' ', level * w->options.indent));
        w->column = level * w->options.indent;
    }
    return FX_JSON_OK;
}

/* What goes before an item of the innermost written container. */
static int line_prefix(fx_json_writer *w, size_t len) {
    if (w->line_depth == 0) return FX_JSON_OK;
    if (w->after_key) { w->after_key = 0; return FX_JSON_OK; }
    if (w->style == STYLE_EXPANDED) {
        if (!w->line_first) TRY(put_byte(w->sink, ','));
        TRY(newline(w, w->line_depth));
    } else if (w->line_first) {
        TRY(newline(w, w->line_depth));
    } else if (w->column + 2 + len + 1 <= line_width(w)) {
        TRY(put(w->sink, ", ", 2));
        w->column += 2;
    } else {
        TRY(put_byte(w->sink, ','));
        TRY(newline(w, w->line_depth));
    }
    w->line_first = 0;
    return FX_JSON_OK;
}

static void push_line(fx_json_writer *w, bool is_object, uint8_t style) {
    uint64_t bit = (uint64_t)1 << (w->line_depth % 64);
    if (is_object) w->line_objects[w->line_depth / 64] |= bit;
    else w->line_objects[w->line_depth / 64] &= ~bit;
    w->line_depth++;
    w->style = style;
    w->line_first = 1;
    w->after_key = 0;
}

static void start_holding(fx_json_writer *w, bool is_object) {
    w->holding = 1;
    w->held_at = w->column;
    w->levels[0] = (fx_json_layout_level){is_object, 1, 0};
    w->level_count = 1;
    w->width = 0;
}

static int line_open(fx_json_writer *w, bool is_object) {
    if (w->style == STYLE_FILLED) w->style = STYLE_EXPANDED;
    TRY(line_prefix(w, 1));
    TRY(put_byte(w->sink, is_object ? '{' : '['));
    w->column++;
    w->event_count = 0;
    w->text_len = 0;
    if (line_width(w) > 0) start_holding(w, is_object);
    else push_line(w, is_object, STYLE_EXPANDED);
    return FX_JSON_OK;
}

static int line_key(fx_json_writer *w, const uint8_t *quoted, size_t n) {
    TRY(line_prefix(w, 0));
    TRY(put(w->sink, quoted, n));
    TRY(put(w->sink, ": ", 2));
    w->column += n + 2;
    w->after_key = 1;
    return FX_JSON_OK;
}

static int line_value(fx_json_writer *w, const uint8_t *text, size_t n) {
    TRY(line_prefix(w, n));
    TRY(put(w->sink, text, n));
    w->column += n;
    return FX_JSON_OK;
}

static int line_close(fx_json_writer *w) {
    w->line_depth--;
    bool is_object = (w->line_objects[w->line_depth / 64] >> (w->line_depth % 64)) & 1;
    if (!w->line_first) TRY(newline(w, w->line_depth));
    TRY(put_byte(w->sink, is_object ? '}' : ']'));
    w->column++;
    w->style = STYLE_EXPANDED;
    w->line_first = 0;
    w->after_key = 0;
    return FX_JSON_OK;
}

/* Escape a piece into the text buffer after what is held, without keeping
   it: its length, or -1 if it does not fit. */
static ptrdiff_t stage(fx_json_writer *w, piece p) {
    uint8_t *room = w->text + w->text_len;
    size_t room_len = TEXT_CAPACITY - w->text_len;
    if (!p.string) {
        if (p.length > room_len) return -1;
        memcpy(room, p.bytes, p.length);
        return (ptrdiff_t)p.length;
    }
    if (p.length + 2 <= room_len && plain_run(p.bytes, 0, p.length, '"') == p.length) {
        room[0] = '"';
        memcpy(room + 1, p.bytes, p.length);
        room[p.length + 1] = '"';
        return (ptrdiff_t)(p.length + 2);
    }
    fx_json_sink fixed = {room, 0, room_len, fixed_write, NULL};
    if (put_quoted(&fixed, p.bytes, p.length, w->options.escape_unicode)) return -1;
    return (ptrdiff_t)fixed.end;
}

static void measure(fx_json_writer *w, uint8_t kind, size_t len) {
    fx_json_layout_level *top = &w->levels[w->level_count - 1];
    switch (kind) {
    case EV_KEY:
        w->width += (top->first ? 1u : 2u) + len + 2;
        top->first = 0;
        top->after_key = 1;
        break;
    case EV_CLOSE: {
        fx_json_layout_level closed = w->levels[--w->level_count];
        w->width += closed.is_object && !closed.first ? 2 : 1;
        break;
    }
    default:
        if (top->after_key) top->after_key = 0;
        else {
            if (!top->first) w->width += 2;
            top->first = 0;
        }
        if (kind == EV_VALUE) w->width += len;
        else {
            w->width += 1;
            w->levels[w->level_count++] = (fx_json_layout_level){kind == EV_OBJECT, 1, 0};
        }
        break;
    }
}

/* Keep an event whose text is already staged. False if there is no room. */
static bool hold(fx_json_writer *w, uint8_t kind, size_t len) {
    if (w->event_count == MAX_EVENTS) return false;
    w->events[w->event_count++] = (fx_json_layout_event){kind, w->text_len, (uint16_t)len};
    w->text_len += (uint16_t)len;
    measure(w, kind, len);
    return true;
}

static bool held_fits(const fx_json_writer *w) {
    size_t closers = 0;
    for (size_t i = 0; i < w->level_count; i++) closers += w->levels[i].is_object && !w->levels[i].first ? 2 : 1;
    return w->held_at + w->width + closers + 1 < line_width(w);
}

/* One line's worth of held events: written if `write`, measured either way. */
static int walk_line(fx_json_writer *w, bool write, const fx_json_layout_event *events, size_t count, bool is_object, size_t *width_out) {
    fx_json_layout_level levels[MAX_EVENTS + 1];
    levels[0] = (fx_json_layout_level){is_object, 1, 0};
    size_t depth = 1, width = 0;
    for (size_t k = 0; k < count; k++) {
        fx_json_layout_event e = events[k];
        fx_json_layout_level *top = &levels[depth - 1];
        const uint8_t *parts[3] = {(const uint8_t *)"", (const uint8_t *)"", (const uint8_t *)""};
        size_t lens[3] = {0, 0, 0};
        switch (e.kind) {
        case EV_KEY:
            parts[0] = (const uint8_t *)(top->first ? " " : ", ");
            lens[0] = top->first ? 1 : 2;
            parts[1] = w->text + e.start;
            lens[1] = e.length;
            parts[2] = (const uint8_t *)": ";
            lens[2] = 2;
            top->first = 0;
            top->after_key = 1;
            break;
        case EV_CLOSE: {
            fx_json_layout_level closed = levels[--depth];
            const char *c = !closed.is_object ? "]" : closed.first ? "}" : " }";
            parts[1] = (const uint8_t *)c;
            lens[1] = cstr_length(c);
            break;
        }
        default:
            if (top->after_key) top->after_key = 0;
            else {
                if (!top->first) { parts[0] = (const uint8_t *)", "; lens[0] = 2; }
                top->first = 0;
            }
            if (e.kind == EV_VALUE) { parts[1] = w->text + e.start; lens[1] = e.length; }
            else {
                parts[1] = (const uint8_t *)(e.kind == EV_OBJECT ? "{" : "[");
                lens[1] = 1;
                levels[depth++] = (fx_json_layout_level){e.kind == EV_OBJECT, 1, 0};
            }
            break;
        }
        for (int p = 0; p < 3; p++) {
            width += lens[p];
            if (write) TRY(put(w->sink, parts[p], lens[p]));
        }
    }
    *width_out = width;
    return FX_JSON_OK;
}

static bool has_container(const fx_json_layout_event *events, size_t count) {
    for (size_t i = 0; i < count; i++) if (events[i].kind == EV_OBJECT || events[i].kind == EV_ARRAY) return true;
    return false;
}

static ptrdiff_t matching_close(const fx_json_layout_event *events, size_t count, size_t open_at) {
    size_t nesting = 0;
    for (size_t i = open_at; i < count; i++) {
        uint8_t k = events[i].kind;
        if (k == EV_OBJECT || k == EV_ARRAY) nesting++;
        else if (k == EV_CLOSE && --nesting == 0) return (ptrdiff_t)i;
    }
    return -1;
}

/* Hold back, as the undecided container, the events from `from` on. */
static void hold_from(fx_json_writer *w, size_t from, bool is_object) {
    size_t kept = w->event_count - from;
    size_t text_from = kept > 0 ? w->events[from].start : w->text_len;
    memmove(w->text, w->text + text_from, w->text_len - text_from);
    memmove(w->events, w->events + from, kept * sizeof *w->events);
    w->text_len = (uint16_t)(w->text_len - text_from);
    w->event_count = (uint16_t)kept;
    start_holding(w, is_object);
    for (size_t i = 0; i < kept; i++) {
        w->events[i].start = (uint16_t)(w->events[i].start - text_from);
        measure(w, w->events[i].kind, w->events[i].length);
    }
}

/* The held container does not fit on one line: write it out after all. */
static int unfold(fx_json_writer *w) {
    w->holding = 0;
    bool is_object = w->levels[0].is_object;
    push_line(w, is_object, !is_object && !has_container(w->events, w->event_count) ? STYLE_FILLED : STYLE_EXPANDED);
    for (size_t i = 0; i < w->event_count; i++) {
        fx_json_layout_event e = w->events[i];
        switch (e.kind) {
        case EV_KEY: TRY(line_key(w, w->text + e.start, e.length)); break;
        case EV_VALUE: TRY(line_value(w, w->text + e.start, e.length)); break;
        case EV_CLOSE: TRY(line_close(w)); break;
        default: {
            bool inner_is_object = e.kind == EV_OBJECT;
            if (w->style == STYLE_FILLED) w->style = STYLE_EXPANDED;
            TRY(line_prefix(w, 1));
            TRY(put_byte(w->sink, inner_is_object ? '{' : '['));
            w->column++;
            ptrdiff_t end = matching_close(w->events, w->event_count, i);
            if (end < 0) {
                hold_from(w, i + 1, inner_is_object);
                if (!held_fits(w)) return unfold(w);
                return FX_JSON_OK;
            }
            const fx_json_layout_event *inner = w->events + i + 1;
            size_t inner_count = (size_t)end - i, width;
            TRY(walk_line(w, false, inner, inner_count, inner_is_object, &width));
            if (w->column + width + 1 < line_width(w)) {
                TRY(walk_line(w, true, inner, inner_count, inner_is_object, &width));
                w->column += width;
                i = (size_t)end;
            } else {
                push_line(w, inner_is_object,
                          !inner_is_object && !has_container(inner, inner_count - 1) ? STYLE_FILLED : STYLE_EXPANDED);
            }
            break;
        }
        }
    }
    w->event_count = 0;
    w->text_len = 0;
    return FX_JSON_OK;
}

static int pretty_open(fx_json_writer *w, bool is_object) {
    while (w->holding) {
        if (hold(w, is_object ? EV_OBJECT : EV_ARRAY, 0)) return held_fits(w) ? FX_JSON_OK : unfold(w);
        TRY(unfold(w));
    }
    return line_open(w, is_object);
}

static int pretty_close(fx_json_writer *w) {
    while (w->holding) {
        if (hold(w, EV_CLOSE, 0)) {
            if (w->level_count > 0) return held_fits(w) ? FX_JSON_OK : unfold(w);
            if (w->held_at + w->width + 1 < line_width(w)) {
                size_t width;
                TRY(walk_line(w, true, w->events, w->event_count, w->levels[0].is_object, &width));
                w->column += w->width;
                w->holding = 0;
                w->event_count = 0;
                w->text_len = 0;
                return FX_JSON_OK;
            }
            return unfold(w);
        }
        TRY(unfold(w));
    }
    return line_close(w);
}

static int pretty_key(fx_json_writer *w, const uint8_t *name, size_t n) {
    bool ascii = w->options.escape_unicode;
    for (;;) {
        ptrdiff_t len = stage(w, (piece){name, n, true});
        if (len < 0) {
            if (w->holding) { TRY(unfold(w)); continue; }
            TRY(line_prefix(w, 0));
            TRY(put_quoted(w->sink, name, n, ascii));
            TRY(put(w->sink, ": ", 2));
            w->column += quoted_length(name, n, ascii) + 2;
            w->after_key = 1;
            return FX_JSON_OK;
        }
        if (w->holding) {
            if (hold(w, EV_KEY, (size_t)len)) return held_fits(w) ? FX_JSON_OK : unfold(w);
            TRY(unfold(w));
            continue;
        }
        return line_key(w, w->text + w->text_len, (size_t)len);
    }
}

static FX_NOINLINE int pretty_value(fx_json_writer *w, piece p) {
    for (;;) {
        if (!w->holding) {
            if (w->line_depth == 0 || w->style == STYLE_EXPANDED) {
                TRY(line_prefix(w, 0));
                return piece_put(w, p);
            }
            if (!p.string) return line_value(w, p.bytes, p.length);
            ptrdiff_t len = stage(w, p);
            if (len >= 0) return line_value(w, w->text + w->text_len, (size_t)len);
            size_t n = piece_length(w, p);
            TRY(line_prefix(w, n));
            TRY(piece_put(w, p));
            w->column += n;
            return FX_JSON_OK;
        }
        ptrdiff_t len = stage(w, p);
        if (len >= 0 && hold(w, EV_VALUE, (size_t)len)) return held_fits(w) ? FX_JSON_OK : unfold(w);
        TRY(unfold(w));
    }
}

static int text_scalar(fx_json_writer *w, piece p) {
    if (w->options.indent == 0) {
        if (!w->awaiting_value && w->depth > 0 && !w->first) TRY(put_byte(w->sink, ','));
        return piece_put(w, p);
    }
    return pretty_value(w, p);
}

static int writer_open(fx_json_writer *w, bool is_object) {
    if (w->depth >= FX_JSON_MAX_DEPTH_LIMIT) return FX_JSON_TOO_DEEP;
    if (w->options.format == FX_JSON_FORMAT_CBOR) {
        TRY(cbor_start(w));
        TRY(put_byte(w->sink, is_object ? 0xBF : 0x9F));
    } else if (w->options.indent == 0) {
        if (!w->awaiting_value && w->depth > 0 && !w->first) TRY(put_byte(w->sink, ','));
        TRY(put_byte(w->sink, is_object ? '{' : '['));
    } else TRY(pretty_open(w, is_object));
    w->awaiting_value = 0;
    uint64_t bit = (uint64_t)1 << (w->depth % 64);
    if (is_object) w->objects[w->depth / 64] |= bit;
    else w->objects[w->depth / 64] &= ~bit;
    w->depth++;
    w->first = 1;
    return FX_JSON_OK;
}

static int writer_close(fx_json_writer *w, bool is_object) {
    if (w->options.format == FX_JSON_FORMAT_CBOR) TRY(put_byte(w->sink, BREAK_BYTE));
    else if (w->options.indent == 0) TRY(put_byte(w->sink, is_object ? '}' : ']'));
    else TRY(pretty_close(w));
    w->depth--;
    w->first = 0;
    return FX_JSON_OK;
}

fx_json_status fx_json_write_begin_object(fx_json_writer *w) { return (fx_json_status)writer_open(w, true); }
fx_json_status fx_json_write_end_object(fx_json_writer *w) { return (fx_json_status)writer_close(w, true); }
fx_json_status fx_json_write_begin_array(fx_json_writer *w) { return (fx_json_status)writer_open(w, false); }
fx_json_status fx_json_write_end_array(fx_json_writer *w) { return (fx_json_status)writer_close(w, false); }

fx_json_status fx_json_write_key(fx_json_writer *w, const uint8_t *name, size_t length) {
    if (w->options.format == FX_JSON_FORMAT_CBOR) TRY(cbor_put_text(w->sink, name, length));
    else if (w->options.indent == 0) {
        if (!w->first) TRY(put_byte(w->sink, ','));
        w->first = 0;
        TRY(put_quoted(w->sink, name, length, w->options.escape_unicode));
        TRY(put_byte(w->sink, ':'));
    } else TRY(pretty_key(w, name, length));
    w->awaiting_value = 1;
    return FX_JSON_OK;
}

static int scalar(fx_json_writer *w, const char *text, uint8_t cbor_byte) {
    if (w->options.format == FX_JSON_FORMAT_CBOR) {
        TRY(cbor_start(w));
        TRY(put_byte(w->sink, cbor_byte));
    } else TRY(text_scalar(w, (piece){(const uint8_t *)text, cstr_length(text), false}));
    after_scalar(w);
    return FX_JSON_OK;
}

fx_json_status fx_json_write_null(fx_json_writer *w) { return (fx_json_status)scalar(w, "null", 0xF6); }
fx_json_status fx_json_write_bool(fx_json_writer *w, bool value) { return (fx_json_status)scalar(w, value ? "true" : "false", value ? 0xF5 : 0xF4); }

fx_json_status fx_json_write_string(fx_json_writer *w, const uint8_t *text, size_t length) {
    if (w->options.format == FX_JSON_FORMAT_CBOR) {
        TRY(cbor_start(w));
        TRY(cbor_put_text(w->sink, text, length));
    } else TRY(text_scalar(w, (piece){text, length, true}));
    after_scalar(w);
    return FX_JSON_OK;
}

fx_json_status fx_json_write_begin_string(fx_json_writer *w) {
    if (w->options.format == FX_JSON_FORMAT_CBOR) {
        TRY(cbor_start(w));
        TRY(put_byte(w->sink, 0x7F));
    } else {
        if (w->options.indent == 0) {
            if (!w->awaiting_value && w->depth > 0 && !w->first) TRY(put_byte(w->sink, ','));
        } else {
            while (w->holding) TRY(unfold(w));
            TRY(line_prefix(w, w->line_depth == 0 || w->style == STYLE_EXPANDED ? 0 : line_width(w)));
            w->column++;
        }
        TRY(put_byte(w->sink, '"'));
    }
    w->in_string = 1;
    return FX_JSON_OK;
}

/* Whole characters of a string written in parts. */
static int string_bytes(fx_json_writer *w, const uint8_t *s, size_t n) {
    if (n == 0) return FX_JSON_OK;
    if (w->options.format == FX_JSON_FORMAT_CBOR) return cbor_put_text(w->sink, s, n);
    bool ascii = w->options.escape_unicode;
    TRY(put_escaped(w->sink, s, n, ascii));
    if (w->options.indent != 0) w->column += quoted_length(s, n, ascii) - 2;
    return FX_JSON_OK;
}

fx_json_status fx_json_write_string_part(fx_json_writer *w, const uint8_t *part, size_t length) {
    if (w->pending_len > 0) {
        size_t wanted = lead_length(w->pending[0]);
        while (w->pending_len < wanted && length > 0 && is_continuation(part[0])) {
            w->pending[w->pending_len++] = part[0];
            part++;
            length--;
        }
        if (w->pending_len < wanted && length == 0) return FX_JSON_OK;
        TRY(string_bytes(w, w->pending, w->pending_len));
        w->pending_len = 0;
    }
    size_t whole = whole_length(part, length);
    TRY(string_bytes(w, part, whole));
    memcpy(w->pending, part + whole, length - whole);
    w->pending_len = (uint8_t)(length - whole);
    return FX_JSON_OK;
}

fx_json_status fx_json_write_end_string(fx_json_writer *w) {
    TRY(string_bytes(w, w->pending, w->pending_len));
    w->pending_len = 0;
    if (w->options.format == FX_JSON_FORMAT_CBOR) TRY(put_byte(w->sink, BREAK_BYTE));
    else {
        TRY(put_byte(w->sink, '"'));
        if (w->options.indent != 0) w->column++;
    }
    w->in_string = 0;
    after_scalar(w);
    return FX_JSON_OK;
}

/* Digits already in their final form, written as a number. */
static int raw_number(fx_json_writer *w, const uint8_t *text, size_t n) {
    TRY(text_scalar(w, (piece){text, n, false}));
    after_scalar(w);
    return FX_JSON_OK;
}

fx_json_status fx_json_write_raw_number(fx_json_writer *w, const uint8_t *text, size_t length) { return (fx_json_status)raw_number(w, text, length); }

fx_json_status fx_json_write_f64(fx_json_writer *w, double value) {
    bool finite = is_finite_double(value);
    if (w->options.format == FX_JSON_FORMAT_CBOR) {
        if (finite || w->options.non_finite == FX_JSON_NON_FINITE_LITERAL) {
            TRY(cbor_start(w));
            TRY(cbor_put_float(w->sink, value));
        } else if (w->options.non_finite == FX_JSON_NON_FINITE_NULL) {
            TRY(cbor_start(w));
            TRY(put_byte(w->sink, 0xF6));
        } else return FX_JSON_NON_FINITE_NUMBER;
        after_scalar(w);
        return FX_JSON_OK;
    }
    char buf[FX_JSON_MAX_FLOAT_LEN];
    if (finite) return (fx_json_status)raw_number(w, (const uint8_t *)buf, fx_json_format_f64(value, buf));
    if (w->options.non_finite == FX_JSON_NON_FINITE_FAIL) return FX_JSON_NON_FINITE_NUMBER;
    if (w->options.non_finite == FX_JSON_NON_FINITE_NULL) return (fx_json_status)raw_number(w, (const uint8_t *)"null", 4);
    return (fx_json_status)raw_number(w, (const uint8_t *)buf, float_text(value, buf));
}

/* A narrower float: shortest in its own digits in text, the double in CBOR. */
static int narrow_float(fx_json_writer *w, double wide, uint64_t bits, uint32_t mantissa_bits, uint32_t exponent_bits) {
    if (w->options.format == FX_JSON_FORMAT_CBOR || !is_finite_double(wide)) return fx_json_write_f64(w, wide);
    char buf[FX_JSON_MAX_FLOAT_LEN];
    return raw_number(w, (const uint8_t *)buf, fx_json_format_float_bits(bits, mantissa_bits, exponent_bits, buf));
}

fx_json_status fx_json_write_f32(fx_json_writer *w, float value) {
    return (fx_json_status)narrow_float(w, (double)value, bits_of_float(value), 23, 8);
}

fx_json_status fx_json_write_f16(fx_json_writer *w, uint16_t bits) {
    return (fx_json_status)narrow_float(w, half_to_double(bits), bits, 10, 5);
}

fx_json_status fx_json_write_int128(fx_json_writer *w, bool negative, uint64_t lo, uint64_t hi) {
    u128 m = {lo, hi};
    if (w->options.format == FX_JSON_FORMAT_CBOR) {
        if (hi == 0 && (!negative || lo != 0)) {
            TRY(cbor_start(w));
            if (negative) TRY(cbor_put_head(w->sink, MAJOR_NEGATIVE, lo - 1));
            else TRY(cbor_put_head(w->sink, MAJOR_UNSIGNED, lo));
            after_scalar(w);
            return FX_JSON_OK;
        }
        if (negative && hi == 1 && lo == 0) {
            TRY(cbor_start(w));
            TRY(cbor_put_head(w->sink, MAJOR_NEGATIVE, UINT64_MAX));
            after_scalar(w);
            return FX_JSON_OK;
        }
        if (hi == 0 && lo == 0) return fx_json_write_u64(w, 0);
        double d = u128_to_double(m);
        return fx_json_write_f64(w, negative ? -d : d);
    }
    char buf[48];
    size_t n = format_u128(m, buf + sizeof buf);
    if (negative && (lo | hi)) buf[sizeof buf - ++n] = '-';
    return (fx_json_status)raw_number(w, (const uint8_t *)buf + sizeof buf - n, n);
}

fx_json_status fx_json_write_i64(fx_json_writer *w, int64_t value) {
    bool negative = value < 0;
    uint64_t magnitude = negative ? 0 - (uint64_t)value : (uint64_t)value;
    if (w->options.format == FX_JSON_FORMAT_CBOR) return fx_json_write_int128(w, negative, magnitude, 0);
    char buf[24];
    size_t n = format_u64(magnitude, buf + 24);
    if (negative) buf[24 - ++n] = '-';
    return (fx_json_status)raw_number(w, (const uint8_t *)buf + 24 - n, n);
}

fx_json_status fx_json_write_u64(fx_json_writer *w, uint64_t value) {
    if (w->options.format == FX_JSON_FORMAT_CBOR) {
        TRY(cbor_start(w));
        TRY(cbor_put_head(w->sink, MAJOR_UNSIGNED, value));
        after_scalar(w);
        return FX_JSON_OK;
    }
    char buf[24];
    size_t n = format_u64(value, buf + 24);
    return (fx_json_status)raw_number(w, (const uint8_t *)buf + 24 - n, n);
}

static double number_f64(const uint8_t *text, size_t length) {
    double d;
    if (fx_json_number_to_f64(text, length, &d)) return d;
    return double_of_bits(0x7FF8000000000000u);
}

fx_json_status fx_json_write_number(fx_json_writer *w, const uint8_t *text, size_t length) {
    if (w->options.format == FX_JSON_FORMAT_CBOR || !fx_json_number_is_json(text, length)) {
        bool negative;
        u128 m;
        if (fx_json_number_is_integer(text, length) && parse_i128(text, length, &negative, &m))
            return fx_json_write_int128(w, negative, m.lo, m.hi);
        return fx_json_write_f64(w, number_f64(text, length));
    }
    return (fx_json_status)raw_number(w, text, length);
}

fx_json_status fx_json_reformat(const uint8_t *input, size_t length, const fx_json_reader_options *read, const fx_json_writer_options *write,
                          fx_json_sink *sink, fx_json_realloc_fn realloc_fn, void *context) {
    fx_json_reader r;
    fx_json_reader_init(&r, input, length, read, realloc_fn, context);
    fx_json_writer *w = realloc_fn(context, NULL, 0, sizeof *w);
    if (!w) { fx_json_reader_free(&r); return FX_JSON_OUT_OF_MEMORY; }
    fx_json_writer_init(w, sink, write);
    int status;
    fx_json_token t;
    for (;;) {
        status = fx_json_reader_next(&r, &t);
        if (status || t.kind == FX_JSON_END) break;
        switch (t.kind) {
        case FX_JSON_OBJECT_BEGIN: status = fx_json_write_begin_object(w); break;
        case FX_JSON_OBJECT_END: status = fx_json_write_end_object(w); break;
        case FX_JSON_ARRAY_BEGIN: status = fx_json_write_begin_array(w); break;
        case FX_JSON_ARRAY_END: status = fx_json_write_end_array(w); break;
        case FX_JSON_KEY: status = fx_json_write_key(w, t.text, t.length); break;
        case FX_JSON_STRING: status = fx_json_write_string(w, t.text, t.length); break;
        case FX_JSON_NUMBER: status = fx_json_write_number(w, t.text, t.length); break;
        case FX_JSON_BOOL: status = fx_json_write_bool(w, t.boolean); break;
        default: status = fx_json_write_null(w); break;
        }
        if (status) break;
    }
    realloc_fn(context, w, sizeof *w, 0);
    fx_json_reader_free(&r);
    return (fx_json_status)status;
}

uint32_t fx_json_abi_version(void) { return FX_JSON_ABI_VERSION; }
size_t fx_json_reader_size(void) { return sizeof(fx_json_reader); }
size_t fx_json_writer_size(void) { return sizeof(fx_json_writer); }
