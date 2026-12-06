/* SPDX-License-Identifier: CC0-1.0 */
/* The C API from C: tokens read from text and CBOR, mistakes and the
   diagnostics they leave, writing compact, indented and as CBOR, reformat,
   valid, and numbers both ways - against bytes the Zig library gives. */
#include "fluxion_json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(x)                                                                  \
    do {                                                                          \
        if (!(x)) {                                                               \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #x); \
            ++failures;                                                           \
        }                                                                         \
    } while (0)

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
    fxjs_reader_options o = {FXJS_SYNTAX_JSON5, format, 512, NULL};
    fxjs_reader r;
    fxjs_token t;
    fxjs_reader_init(&r, (const uint8_t *)input, length, &o, heap, NULL);
    out[0] = 0;
    while (fxjs_reader_next(&r, &t) == FXJS_OK && t.kind != FXJS_END) {
        strcat(out, names[t.kind]);
        if (t.kind == FXJS_KEY || t.kind == FXJS_STRING || t.kind == FXJS_NUMBER) {
            strcat(out, " ");
            strncat(out, (const char *)t.text, t.length);
        }
        if (t.kind == FXJS_BOOL) strcat(out, t.boolean ? " true" : " false");
        strcat(out, ";");
    }
    fxjs_reader_free(&r);
}

static void test_reading(void) {
    char got[512];
    const char *text = "{name: 'Ada', \"tags\": [0x1F, +1.5, Infinity, \"a\\u00e9\\n\", true, null,], // trailing\n}";
    tokens(text, strlen(text), FXJS_FORMAT_AUTO, got);
    CHECK(strcmp(got, "{;key name;string Ada;key tags;[;number 0x1F;number +1.5;number Infinity;string a\xC3\xA9\n;bool true;null;];};") == 0);

    /* {"a": [1, -2, 1.5, h'fbff']} with the self-described tag. */
    static const char cbor[] = "\xD9\xD9\xF7\xA1\x61\x61\x84\x01\x21\xF9\x3E\x00\x42\xFB\xFF";
    tokens(cbor, sizeof cbor - 1, FXJS_FORMAT_AUTO, got);
    CHECK(strcmp(got, "{;key a;[;number 1;number -2;number 1.5;string -_8;];};") == 0);

    /* peek, skip, location. */
    const char *doc = "{\"skip\": {\"deep\": [1, {\"x\": \"\\n\"}]},\n \"keep\": 7}";
    fxjs_reader_options o = {FXJS_SYNTAX_JSON, FXJS_FORMAT_JSON, 512, NULL};
    fxjs_reader r;
    fxjs_token t;
    uint8_t kind;
    uint32_t line, column;
    fxjs_reader_init(&r, (const uint8_t *)doc, strlen(doc), &o, heap, NULL);
    CHECK(fxjs_reader_peek(&r, &kind) == FXJS_OK && kind == FXJS_OBJECT_BEGIN);
    CHECK(fxjs_reader_next(&r, &t) == FXJS_OK && t.kind == FXJS_OBJECT_BEGIN);
    CHECK(fxjs_reader_next(&r, &t) == FXJS_OK && same(t.text, t.length, "skip"));
    CHECK(fxjs_reader_skip(&r) == FXJS_OK);
    CHECK(fxjs_reader_next(&r, &t) == FXJS_OK && same(t.text, t.length, "keep"));
    fxjs_reader_location(&r, &line, &column);
    CHECK(line == 2 && column == 2);
    CHECK(fxjs_reader_next(&r, &t) == FXJS_OK && t.kind == FXJS_NUMBER && r.depth == 1);
    CHECK(fxjs_reader_next(&r, &t) == FXJS_OK && t.kind == FXJS_OBJECT_END);
    CHECK(fxjs_reader_next(&r, &t) == FXJS_OK && t.kind == FXJS_END);
    fxjs_reader_free(&r);

    CHECK(fxjs_valid((const uint8_t *)"[1, 2]", 6, FXJS_SYNTAX_JSON, FXJS_FORMAT_AUTO, 512, NULL));
    CHECK(!fxjs_valid((const uint8_t *)"[1, 2,]", 7, FXJS_SYNTAX_JSON, FXJS_FORMAT_AUTO, 512, NULL));
    CHECK(fxjs_valid((const uint8_t *)"[1, 2,]", 7, FXJS_SYNTAX_JSONC, FXJS_FORMAT_AUTO, 512, NULL));
    CHECK(!fxjs_valid((const uint8_t *)"[[1]]", 5, FXJS_SYNTAX_JSON, FXJS_FORMAT_AUTO, 1, NULL));
    fxjs_cbor_frame *frames = malloc(FXJS_MAX_DEPTH_LIMIT * sizeof *frames);
    CHECK(fxjs_valid((const uint8_t *)cbor, sizeof cbor - 1, FXJS_SYNTAX_JSON, FXJS_FORMAT_AUTO, 512, frames));
    CHECK(!fxjs_valid((const uint8_t *)cbor, sizeof cbor - 2, FXJS_SYNTAX_JSON, FXJS_FORMAT_AUTO, 512, frames));
    free(frames);
}

static void expect_error(const char *input, fxjs_status status, const char *expected) {
    fxjs_diagnostics d;
    char out[FXJS_MAX_DIAGNOSTICS_TEXT];
    fxjs_reader_options o = {FXJS_SYNTAX_JSON, FXJS_FORMAT_JSON, 2, &d};
    fxjs_reader r;
    fxjs_token t;
    fxjs_status got;
    memset(&d, 0, sizeof d);
    fxjs_diagnostics_set_file(&d, "settings.json", 13);
    fxjs_reader_init(&r, (const uint8_t *)input, strlen(input), &o, heap, NULL);
    while ((got = fxjs_reader_next(&r, &t)) == FXJS_OK && t.kind != FXJS_END) {}
    fxjs_reader_free(&r);
    CHECK(got == status);
    size_t n = fxjs_diagnostics_format(&d, out);
    CHECK(n == strlen(expected) && memcmp(out, expected, n) == 0);
    if (n != strlen(expected) || memcmp(out, expected, n) != 0) fprintf(stderr, "got: %.*s\n", (int)n, out);
}

static void test_mistakes(void) {
    expect_error("{\n  \"volume\": 0.8\n  \"muted\": true\n}", FXJS_SYNTAX_ERROR,
                 "settings.json:3:3: expected ',' or '}' after an object member, found '\"'\n      \"muted\": true\n      ^");
    expect_error("[01]", FXJS_SYNTAX_ERROR, "settings.json:1:2: JSON numbers cannot have leading zeros: write 1\n    [01]\n     ^");
    expect_error("{'a': 1}", FXJS_SYNTAX_ERROR,
                 "settings.json:1:2: keys need double quotes in JSON, \"like this\" (single quotes are JSON5)\n    {'a': 1}\n     ^");
    expect_error("[True]", FXJS_SYNTAX_ERROR, "settings.json:1:2: JSON is case-sensitive: write true, not True\n    [True]\n     ^");
    expect_error("[1, [2", FXJS_SYNTAX_ERROR,
                 "settings.json:1:7: the text ends before the array opened at line 1, column 5 is closed\n    [1, [2\n          ^");
    expect_error("[[[1]]]", FXJS_TOO_DEEP, "settings.json:1:3: nested deeper than 2 levels\n    [[[1]]]\n      ^");
}

static fxjs_writer_options writing(uint8_t format, uint8_t indent) {
    fxjs_writer_options o = {format, indent, 0, 0, FXJS_NON_FINITE_NULL, 80};
    return o;
}

static void write_sample(fxjs_writer *w) {
    CHECK(fxjs_write_begin_object(w) == FXJS_OK);
    fxjs_write_key(w, (const uint8_t *)"name", 4);
    fxjs_write_string(w, (const uint8_t *)"Ada", 3);
    fxjs_write_key(w, (const uint8_t *)"pos", 3);
    fxjs_write_begin_array(w);
    fxjs_write_f64(w, 1.5);
    fxjs_write_f32(w, 0.1f);
    fxjs_write_i64(w, -7);
    fxjs_write_end_array(w);
    fxjs_write_key(w, (const uint8_t *)"note", 4);
    fxjs_write_begin_string(w);
    fxjs_write_string_part(w, (const uint8_t *)"caf\xC3", 4);
    fxjs_write_string_part(w, (const uint8_t *)"\xA9", 1);
    fxjs_write_end_string(w);
    fxjs_write_key(w, (const uint8_t *)"nan", 3);
    fxjs_write_f64(w, 0.0 / 0.0);
    fxjs_write_key(w, (const uint8_t *)"ok", 2);
    fxjs_write_bool(w, true);
    CHECK(fxjs_write_end_object(w) == FXJS_OK);
}

static void test_writing(void) {
    fxjs_buffer b;
    fxjs_writer *w = malloc(sizeof *w);
    fxjs_writer_options o = writing(FXJS_FORMAT_JSON, 0);

    fxjs_buffer_init(&b, heap, NULL);
    fxjs_writer_init(w, &b.sink, &o);
    write_sample(w);
    CHECK(same(b.sink.buffer, b.sink.end, "{\"name\":\"Ada\",\"pos\":[1.5,0.1,-7],\"note\":\"caf\xC3\xA9\",\"nan\":null,\"ok\":true}"));
    fxjs_buffer_free(&b);

    o = writing(FXJS_FORMAT_JSON, 2);
    fxjs_buffer_init(&b, heap, NULL);
    fxjs_writer_init(w, &b.sink, &o);
    write_sample(w);
    CHECK(same(b.sink.buffer, b.sink.end,
               "{\n  \"name\": \"Ada\",\n  \"pos\": [1.5, 0.1, -7],\n  \"note\": \"caf\xC3\xA9\",\n  \"nan\": null,\n  \"ok\": true\n}"));
    fxjs_buffer_free(&b);

    /* The same in CBOR, as the Zig library writes it. */
    static const uint8_t cbor[] = {0xD9, 0xD9, 0xF7, 0xBF, 0x64, 'n', 'a', 'm', 'e', 0x63, 'A', 'd', 'a', 0x63, 'p', 'o', 's', 0x9F,
                                   0xF9, 0x3E, 0x00, 0xFA, 0x3D, 0xCC, 0xCC, 0xCD, 0x26, 0xFF, 0x64, 'n', 'o', 't', 'e', 0x7F,
                                   0x63, 'c', 'a', 'f', 0x62, 0xC3, 0xA9, 0xFF, 0x63, 'n', 'a', 'n', 0xF6, 0x62, 'o', 'k', 0xF5, 0xFF};
    o = writing(FXJS_FORMAT_CBOR, 0);
    fxjs_buffer_init(&b, heap, NULL);
    fxjs_writer_init(w, &b.sink, &o);
    write_sample(w);
    CHECK(b.sink.end == sizeof cbor && memcmp(b.sink.buffer, cbor, sizeof cbor) == 0);

    /* And back to text. */
    fxjs_buffer text;
    fxjs_reader_options read = {FXJS_SYNTAX_JSON, FXJS_FORMAT_AUTO, 512, NULL};
    fxjs_writer_options compact = writing(FXJS_FORMAT_JSON, 0);
    fxjs_buffer_init(&text, heap, NULL);
    CHECK(fxjs_reformat(b.sink.buffer, b.sink.end, &read, &compact, &text.sink, heap, NULL) == FXJS_OK);
    CHECK(same(text.sink.buffer, text.sink.end, "{\"name\":\"Ada\",\"pos\":[1.5,0.10000000149011612,-7],\"note\":\"caf\xC3\xA9\",\"nan\":null,\"ok\":true}"));
    fxjs_buffer_free(&text);
    fxjs_buffer_free(&b);

    /* A sink with fixed room and nothing more fails, with what fitted written. */
    uint8_t small[8];
    fxjs_sink fixed = {small, 0, sizeof small, NULL, NULL};
    o = writing(FXJS_FORMAT_JSON, 0);
    fxjs_writer_init(w, &fixed, &o);
    fxjs_write_begin_array(w);
    CHECK(fxjs_write_string(w, (const uint8_t *)"abc", 3) == FXJS_OK);
    free(w);
}

static int refuse(fxjs_sink *sink, const uint8_t *bytes, size_t length) {
    (void)sink;
    (void)bytes;
    (void)length;
    return 1;
}

static void test_write_failure(void) {
    uint8_t small[6];
    fxjs_sink fixed = {small, 0, sizeof small, refuse, NULL};
    fxjs_writer_options o = writing(FXJS_FORMAT_JSON, 0);
    fxjs_writer *w = malloc(sizeof *w);
    fxjs_writer_init(w, &fixed, &o);
    fxjs_write_begin_array(w);
    CHECK(fxjs_write_string(w, (const uint8_t *)"abcdefgh", 8) == FXJS_WRITE_FAILED);
    o.non_finite = FXJS_NON_FINITE_FAIL;
    fixed.end = 0;
    fxjs_writer_init(w, &fixed, &o);
    CHECK(fxjs_write_f64(w, 1.0 / 0.0) == FXJS_NON_FINITE_NUMBER);
    free(w);
}

static void expect_float(double value, const char *expected) {
    char out[FXJS_MAX_FLOAT_LEN];
    size_t n = fxjs_format_f64(value, out);
    CHECK(n == strlen(expected) && memcmp(out, expected, n) == 0);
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
    char out[FXJS_MAX_FLOAT_LEN];
    CHECK(fxjs_format_f32(0.1f, out) == 3 && memcmp(out, "0.1", 3) == 0);
    CHECK(fxjs_format_float_bits(0x7BFF, 10, 5, out) == 7 && memcmp(out, "65500.0", 7) == 0);

    double d;
    float f;
    int64_t i;
    uint64_t u;
    CHECK(fxjs_number_to_f64((const uint8_t *)"0.1", 3, &d) && d == 0.1);
    CHECK(fxjs_number_to_f64((const uint8_t *)"2.2250738585072011e-308", 23, &d) && d == 2.2250738585072011e-308);
    CHECK(fxjs_number_to_f64((const uint8_t *)"9007199254740993", 16, &d) && d == 9007199254740992.0);
    CHECK(fxjs_number_to_f64((const uint8_t *)"-Infinity", 9, &d) && d < 0 && d * 0 != 0);
    CHECK(fxjs_number_to_f64((const uint8_t *)"0x1F", 4, &d) && d == 31);
    CHECK(fxjs_number_to_f64((const uint8_t *)".5", 2, &d) && d == 0.5);
    CHECK(!fxjs_number_to_f64((const uint8_t *)"1e", 2, &d));
    CHECK(fxjs_number_to_f32((const uint8_t *)"1e39", 4, &f) && f > 3.0e38f);
    CHECK(fxjs_number_to_i64((const uint8_t *)"-9223372036854775808", 20, &i) && i == INT64_MIN);
    CHECK(!fxjs_number_to_i64((const uint8_t *)"9223372036854775808", 19, &i));
    CHECK(fxjs_number_to_i64((const uint8_t *)"3e2", 3, &i) && i == 300);
    CHECK(!fxjs_number_to_i64((const uint8_t *)"3.5", 3, &i));
    CHECK(fxjs_number_to_u64((const uint8_t *)"18446744073709551615", 20, &u) && u == UINT64_MAX);
    CHECK(fxjs_number_is_integer((const uint8_t *)"-0x10", 5) && !fxjs_number_is_integer((const uint8_t *)"1e3", 3));
    CHECK(fxjs_number_is_json((const uint8_t *)"-1.5E-3", 7) && !fxjs_number_is_json((const uint8_t *)"+1", 2));
}

int main(void) {
    CHECK(fxjs_abi_version() == FX_JSON_ABI_VERSION);
    test_reading();
    test_mistakes();
    test_writing();
    test_write_failure();
    test_numbers();
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("fluxion_json C API: all checks passed\n");
    return 0;
}
