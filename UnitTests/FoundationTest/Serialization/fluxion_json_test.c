/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* The C API from C: tokens read from text and CBOR, mistakes and the
   diagnostics they leave, writing compact, indented and as CBOR, reformat,
   valid, and numbers both ways - against bytes the Zig library gives. */
#include "fluxion_test.h"
#include "fluxion_json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *heap(void *context, void *ptr, size_t old_size, size_t new_size) {
    (void)context;
    (void)old_size;
    if (!new_size) {
        free(ptr);
        return NULL;
    }
    return realloc(ptr, new_size);
}

static bool same(const uint8_t *bytes, size_t length, const char *expected) {
    return length == strlen(expected) && memcmp(bytes, expected, length) == 0;
}

/* Every token of `input`, one a line: kind and text. */
static void tokens(const char *input, size_t length, uint8_t format, char *out) {
    static const char *const names[] = {"{", "}", "[", "]", "key", "string", "number", "bool", "null"};
    fx_json_reader_options o = {FX_JSON_SYNTAX_JSON5, format, 512, NULL};
    fx_json_reader r;
    fx_json_token t;
    fx_json_reader_init(&r, (const uint8_t *)input, length, &o, heap, NULL);
    out[0] = 0;
    while (fx_json_reader_next(&r, &t) == FX_JSON_OK && t.kind != FX_JSON_END) {
        strcat(out, names[t.kind]);
        if (t.kind == FX_JSON_KEY || t.kind == FX_JSON_STRING || t.kind == FX_JSON_NUMBER) {
            strcat(out, " ");
            strncat(out, (const char *)t.text, t.length);
        }
        if (t.kind == FX_JSON_BOOL) strcat(out, t.boolean ? " true" : " false");
        strcat(out, ";");
    }
    fx_json_reader_free(&r);
}

static void test_reading(void) {
    char got[512];
    const char *text = "{name: 'Ada', \"tags\": [0x1F, +1.5, Infinity, \"a\\u00e9\\n\", true, null,], // trailing\n}";
    tokens(text, strlen(text), FX_JSON_FORMAT_AUTO, got);
    FX_CHECK(strcmp(got, "{;key name;string Ada;key tags;[;number 0x1F;number +1.5;number Infinity;string a\xC3\xA9\n;bool true;null;];};") == 0);

    /* {"a": [1, -2, 1.5, h'fbff']} with the self-described tag. */
    static const char cbor[] = "\xD9\xD9\xF7\xA1\x61\x61\x84\x01\x21\xF9\x3E\x00\x42\xFB\xFF";
    tokens(cbor, sizeof cbor - 1, FX_JSON_FORMAT_AUTO, got);
    FX_CHECK(strcmp(got, "{;key a;[;number 1;number -2;number 1.5;string -_8;];};") == 0);

    /* peek, skip, location. */
    const char *doc = "{\"skip\": {\"deep\": [1, {\"x\": \"\\n\"}]},\n \"keep\": 7}";
    fx_json_reader_options o = {FX_JSON_SYNTAX_JSON, FX_JSON_FORMAT_JSON, 512, NULL};
    fx_json_reader r;
    fx_json_token t;
    uint8_t kind;
    uint32_t line, column;
    fx_json_reader_init(&r, (const uint8_t *)doc, strlen(doc), &o, heap, NULL);
    FX_CHECK(fx_json_reader_peek(&r, &kind) == FX_JSON_OK && kind == FX_JSON_OBJECT_BEGIN);
    FX_CHECK(fx_json_reader_next(&r, &t) == FX_JSON_OK && t.kind == FX_JSON_OBJECT_BEGIN);
    FX_CHECK(fx_json_reader_next(&r, &t) == FX_JSON_OK && same(t.text, t.length, "skip"));
    FX_CHECK(fx_json_reader_skip(&r) == FX_JSON_OK);
    FX_CHECK(fx_json_reader_next(&r, &t) == FX_JSON_OK && same(t.text, t.length, "keep"));
    fx_json_reader_location(&r, &line, &column);
    FX_CHECK(line == 2 && column == 2);
    FX_CHECK(fx_json_reader_next(&r, &t) == FX_JSON_OK && t.kind == FX_JSON_NUMBER && r.depth == 1);
    FX_CHECK(fx_json_reader_next(&r, &t) == FX_JSON_OK && t.kind == FX_JSON_OBJECT_END);
    FX_CHECK(fx_json_reader_next(&r, &t) == FX_JSON_OK && t.kind == FX_JSON_END);
    fx_json_reader_free(&r);

    FX_CHECK(fx_json_valid((const uint8_t *)"[1, 2]", 6, FX_JSON_SYNTAX_JSON, FX_JSON_FORMAT_AUTO, 512, NULL));
    FX_CHECK(!fx_json_valid((const uint8_t *)"[1, 2,]", 7, FX_JSON_SYNTAX_JSON, FX_JSON_FORMAT_AUTO, 512, NULL));
    FX_CHECK(fx_json_valid((const uint8_t *)"[1, 2,]", 7, FX_JSON_SYNTAX_JSONC, FX_JSON_FORMAT_AUTO, 512, NULL));
    FX_CHECK(!fx_json_valid((const uint8_t *)"[[1]]", 5, FX_JSON_SYNTAX_JSON, FX_JSON_FORMAT_AUTO, 1, NULL));
    fx_json_cbor_frame *frames = malloc(FX_JSON_MAX_DEPTH_LIMIT * sizeof *frames);
    FX_CHECK(fx_json_valid((const uint8_t *)cbor, sizeof cbor - 1, FX_JSON_SYNTAX_JSON, FX_JSON_FORMAT_AUTO, 512, frames));
    FX_CHECK(!fx_json_valid((const uint8_t *)cbor, sizeof cbor - 2, FX_JSON_SYNTAX_JSON, FX_JSON_FORMAT_AUTO, 512, frames));
    free(frames);
}

static void expect_error(const char *input, fx_json_status status, const char *expected) {
    fx_json_diagnostics d;
    char out[FX_JSON_MAX_DIAGNOSTICS_TEXT];
    fx_json_reader_options o = {FX_JSON_SYNTAX_JSON, FX_JSON_FORMAT_JSON, 2, &d};
    fx_json_reader r;
    fx_json_token t;
    fx_json_status got;
    memset(&d, 0, sizeof d);
    fx_json_diagnostics_set_file(&d, "settings.json", 13);
    fx_json_reader_init(&r, (const uint8_t *)input, strlen(input), &o, heap, NULL);
    while ((got = fx_json_reader_next(&r, &t)) == FX_JSON_OK && t.kind != FX_JSON_END) {}
    fx_json_reader_free(&r);
    FX_CHECK(got == status);
    size_t n = fx_json_diagnostics_format(&d, out);
    FX_CHECK(n == strlen(expected) && memcmp(out, expected, n) == 0);
    if (n != strlen(expected) || memcmp(out, expected, n) != 0) fprintf(stderr, "got: %.*s\n", (int)n, out);
}

static void test_mistakes(void) {
    expect_error("{\n  \"volume\": 0.8\n  \"muted\": true\n}", FX_JSON_SYNTAX_ERROR,
                 "settings.json:3:3: expected ',' or '}' after an object member, found '\"'\n      \"muted\": true\n      ^");
    expect_error("[01]", FX_JSON_SYNTAX_ERROR, "settings.json:1:2: JSON numbers cannot have leading zeros: write 1\n    [01]\n     ^");
    expect_error("{'a': 1}", FX_JSON_SYNTAX_ERROR,
                 "settings.json:1:2: keys need double quotes in JSON, \"like this\" (single quotes are JSON5)\n    {'a': 1}\n     ^");
    expect_error("[True]", FX_JSON_SYNTAX_ERROR, "settings.json:1:2: JSON is case-sensitive: write true, not True\n    [True]\n     ^");
    expect_error("[1, [2", FX_JSON_SYNTAX_ERROR,
                 "settings.json:1:7: the text ends before the array opened at line 1, column 5 is closed\n    [1, [2\n          ^");
    expect_error("[[[1]]]", FX_JSON_TOO_DEEP, "settings.json:1:3: nested deeper than 2 levels\n    [[[1]]]\n      ^");
}

static fx_json_writer_options writing(uint8_t format, uint8_t indent) {
    fx_json_writer_options o = {format, indent, 0, 0, FX_JSON_NON_FINITE_NULL, 80};
    return o;
}

static void write_sample(fx_json_writer *w) {
    FX_CHECK(fx_json_write_begin_object(w) == FX_JSON_OK);
    fx_json_write_key(w, (const uint8_t *)"name", 4);
    fx_json_write_string(w, (const uint8_t *)"Ada", 3);
    fx_json_write_key(w, (const uint8_t *)"pos", 3);
    fx_json_write_begin_array(w);
    fx_json_write_f64(w, 1.5);
    fx_json_write_f32(w, 0.1f);
    fx_json_write_i64(w, -7);
    fx_json_write_end_array(w);
    fx_json_write_key(w, (const uint8_t *)"note", 4);
    fx_json_write_begin_string(w);
    fx_json_write_string_part(w, (const uint8_t *)"caf\xC3", 4);
    fx_json_write_string_part(w, (const uint8_t *)"\xA9", 1);
    fx_json_write_end_string(w);
    fx_json_write_key(w, (const uint8_t *)"nan", 3);
    fx_json_write_f64(w, 0.0 / 0.0);
    fx_json_write_key(w, (const uint8_t *)"ok", 2);
    fx_json_write_bool(w, true);
    FX_CHECK(fx_json_write_end_object(w) == FX_JSON_OK);
}

static void test_writing(void) {
    fx_json_buffer b;
    fx_json_writer *w = malloc(sizeof *w);
    fx_json_writer_options o = writing(FX_JSON_FORMAT_JSON, 0);

    fx_json_buffer_init(&b, heap, NULL);
    fx_json_writer_init(w, &b.sink, &o);
    write_sample(w);
    FX_CHECK(same(b.sink.buffer, b.sink.end, "{\"name\":\"Ada\",\"pos\":[1.5,0.1,-7],\"note\":\"caf\xC3\xA9\",\"nan\":null,\"ok\":true}"));
    fx_json_buffer_free(&b);

    o = writing(FX_JSON_FORMAT_JSON, 2);
    fx_json_buffer_init(&b, heap, NULL);
    fx_json_writer_init(w, &b.sink, &o);
    write_sample(w);
    FX_CHECK(same(b.sink.buffer, b.sink.end,
               "{\n  \"name\": \"Ada\",\n  \"pos\": [1.5, 0.1, -7],\n  \"note\": \"caf\xC3\xA9\",\n  \"nan\": null,\n  \"ok\": true\n}"));
    fx_json_buffer_free(&b);

    /* The same in CBOR, as the Zig library writes it. */
    static const uint8_t cbor[] = {0xD9, 0xD9, 0xF7, 0xBF, 0x64, 'n', 'a', 'm', 'e', 0x63, 'A', 'd', 'a', 0x63, 'p', 'o', 's', 0x9F,
                                   0xF9, 0x3E, 0x00, 0xFA, 0x3D, 0xCC, 0xCC, 0xCD, 0x26, 0xFF, 0x64, 'n', 'o', 't', 'e', 0x7F,
                                   0x63, 'c', 'a', 'f', 0x62, 0xC3, 0xA9, 0xFF, 0x63, 'n', 'a', 'n', 0xF6, 0x62, 'o', 'k', 0xF5, 0xFF};
    o = writing(FX_JSON_FORMAT_CBOR, 0);
    fx_json_buffer_init(&b, heap, NULL);
    fx_json_writer_init(w, &b.sink, &o);
    write_sample(w);
    FX_CHECK(b.sink.end == sizeof cbor && memcmp(b.sink.buffer, cbor, sizeof cbor) == 0);

    /* And back to text. */
    fx_json_buffer text;
    fx_json_reader_options read = {FX_JSON_SYNTAX_JSON, FX_JSON_FORMAT_AUTO, 512, NULL};
    fx_json_writer_options compact = writing(FX_JSON_FORMAT_JSON, 0);
    fx_json_buffer_init(&text, heap, NULL);
    FX_CHECK(fx_json_reformat(b.sink.buffer, b.sink.end, &read, &compact, &text.sink, heap, NULL) == FX_JSON_OK);
    FX_CHECK(same(text.sink.buffer, text.sink.end, "{\"name\":\"Ada\",\"pos\":[1.5,0.10000000149011612,-7],\"note\":\"caf\xC3\xA9\",\"nan\":null,\"ok\":true}"));
    fx_json_buffer_free(&text);
    fx_json_buffer_free(&b);

    /* A sink with fixed room and nothing more fails, with what fitted written. */
    uint8_t small[8];
    fx_json_sink fixed = {small, 0, sizeof small, NULL, NULL};
    o = writing(FX_JSON_FORMAT_JSON, 0);
    fx_json_writer_init(w, &fixed, &o);
    fx_json_write_begin_array(w);
    FX_CHECK(fx_json_write_string(w, (const uint8_t *)"abc", 3) == FX_JSON_OK);
    free(w);
}

static int refuse(fx_json_sink *sink, const uint8_t *bytes, size_t length) {
    (void)sink;
    (void)bytes;
    (void)length;
    return 1;
}

static void test_write_failure(void) {
    uint8_t small[6];
    fx_json_sink fixed = {small, 0, sizeof small, refuse, NULL};
    fx_json_writer_options o = writing(FX_JSON_FORMAT_JSON, 0);
    fx_json_writer *w = malloc(sizeof *w);
    fx_json_writer_init(w, &fixed, &o);
    fx_json_write_begin_array(w);
    FX_CHECK(fx_json_write_string(w, (const uint8_t *)"abcdefgh", 8) == FX_JSON_WRITE_FAILED);
    o.non_finite = FX_JSON_NON_FINITE_FAIL;
    fixed.end = 0;
    fx_json_writer_init(w, &fixed, &o);
    FX_CHECK(fx_json_write_f64(w, 1.0 / 0.0) == FX_JSON_NON_FINITE_NUMBER);
    free(w);
}

static void expect_float(double value, const char *expected) {
    char out[FX_JSON_MAX_FLOAT_LEN];
    size_t n = fx_json_format_f64(value, out);
    FX_CHECK(n == strlen(expected) && memcmp(out, expected, n) == 0);
}

static void test_numbers(void) {
    expect_float(0, "0.0");
    expect_float(-0.0, "-0.0");
    expect_float(0.1, "0.1");
    expect_float(1e-7, "1e-7");
    expect_float(1e21, "1e+21");
    expect_float(1e20, "100000000000000000000.0");
    expect_float(0.1 + 0.2, "0.30000000000000004");
    expect_float(5e-324, "5e-324");
    expect_float(1.7976931348623157e308, "1.7976931348623157e+308");
    char out[FX_JSON_MAX_FLOAT_LEN];
    FX_CHECK(fx_json_format_f32(0.1f, out) == 3 && memcmp(out, "0.1", 3) == 0);
    FX_CHECK(fx_json_format_float_bits(0x7BFF, 10, 5, out) == 7 && memcmp(out, "65500.0", 7) == 0);

    double d;
    float f;
    int64_t i;
    uint64_t u;
    FX_CHECK(fx_json_number_to_f64((const uint8_t *)"0.1", 3, &d) && d == 0.1);
    FX_CHECK(fx_json_number_to_f64((const uint8_t *)"2.2250738585072011e-308", 23, &d) && d == 2.2250738585072011e-308);
    FX_CHECK(fx_json_number_to_f64((const uint8_t *)"9007199254740993", 16, &d) && d == 9007199254740992.0);
    FX_CHECK(fx_json_number_to_f64((const uint8_t *)"-Infinity", 9, &d) && d < 0 && d * 0 != 0);
    FX_CHECK(fx_json_number_to_f64((const uint8_t *)"0x1F", 4, &d) && d == 31);
    FX_CHECK(fx_json_number_to_f64((const uint8_t *)".5", 2, &d) && d == 0.5);
    FX_CHECK(!fx_json_number_to_f64((const uint8_t *)"1e", 2, &d));
    FX_CHECK(fx_json_number_to_f32((const uint8_t *)"1e39", 4, &f) && f > 3.0e38f);
    FX_CHECK(fx_json_number_to_i64((const uint8_t *)"-9223372036854775808", 20, &i) && i == INT64_MIN);
    FX_CHECK(!fx_json_number_to_i64((const uint8_t *)"9223372036854775808", 19, &i));
    FX_CHECK(fx_json_number_to_i64((const uint8_t *)"3e2", 3, &i) && i == 300);
    FX_CHECK(!fx_json_number_to_i64((const uint8_t *)"3.5", 3, &i));
    FX_CHECK(fx_json_number_to_u64((const uint8_t *)"18446744073709551615", 20, &u) && u == UINT64_MAX);
    FX_CHECK(fx_json_number_is_integer((const uint8_t *)"-0x10", 5) && !fx_json_number_is_integer((const uint8_t *)"1e3", 3));
    FX_CHECK(fx_json_number_is_json((const uint8_t *)"-1.5E-3", 7) && !fx_json_number_is_json((const uint8_t *)"+1", 2));
}

int main(void) {
    FX_CHECK(fx_json_abi_version() == FX_JSON_ABI_VERSION);
    test_reading();
    test_mistakes();
    test_writing();
    test_write_failure();
    test_numbers();
    return fx_test_result("fluxion_json C API");
}
