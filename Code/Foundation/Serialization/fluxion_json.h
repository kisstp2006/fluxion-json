/* SPDX-License-Identifier: CC0-1.0 */
/*
 * Fluxion JSON - the C core.
 *
 * JSON (strict, with comments, or JSON5) and CBOR read one token at a time
 * and written one value at a time, byte for byte as the Zig library reads
 * and writes them: the same tokens, the same error messages at the same
 * places, the same text compact or laid out with indentation, the same CBOR.
 * Numbers are read and printed here too: the shortest text that reads back as
 * a float, and floats read from text rounded correctly.
 *
 * The Zig module builds its trees and its comptime, type-driven parse and
 * write on these functions; C#, C3 and C call them token by token.
 *
 * Conventions
 *   - Functions that can fail return an fxjs_status (0 = FXJS_OK).
 *   - Nothing allocates except through an fxjs_realloc_fn the caller hands
 *     in: a reader's decoded strings and its CBOR nesting, and an
 *     fxjs_buffer's bytes. A writer writes into an fxjs_sink.
 *   - A token's text points into the input or into the reader, and is valid
 *     until the next call on that reader.
 */
#ifndef FLUXION_JSON_H
#define FLUXION_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32) && defined(FX_JSON_SHARED)
# ifdef FX_JSON_BUILD
#  define FX_JSON_API __declspec(dllexport)
# else
#  define FX_JSON_API __declspec(dllimport)
# endif
#elif defined(FX_JSON_SHARED) && defined(FX_JSON_BUILD) && defined(__GNUC__)
# define FX_JSON_API __attribute__((visibility("default")))
#else
# define FX_JSON_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define FX_JSON_ABI_VERSION 1u

/* The deepest nesting a reader can be allowed, and a writer writes. */
#define FXJS_MAX_DEPTH_LIMIT 1024u
/* Room enough for fxjs_format_float and fxjs_format_float_bits. */
#define FXJS_MAX_FLOAT_LEN 64u
/* Room enough for fxjs_diagnostics_format. */
#define FXJS_MAX_DIAGNOSTICS_TEXT 1200u

typedef enum fxjs_status {
    FXJS_OK = 0,
    /* The input is not JSON, or not the JSON the options allow. */
    FXJS_SYNTAX_ERROR = 1,
    /* Nested deeper than max_depth. */
    FXJS_TOO_DEEP = 2,
    /* An fxjs_realloc_fn refused. */
    FXJS_OUT_OF_MEMORY = 3,
    /* An fxjs_sink's write refused. */
    FXJS_WRITE_FAILED = 4,
    /* NaN or an infinity, written with FXJS_NON_FINITE_FAIL. */
    FXJS_NON_FINITE_NUMBER = 5,
} fxjs_status;

typedef enum fxjs_syntax {
    /* RFC 8259 and nothing more. */
    FXJS_SYNTAX_JSON = 0,
    /* Also comments and trailing commas. */
    FXJS_SYNTAX_JSONC = 1,
    /* All of JSON5. */
    FXJS_SYNTAX_JSON5 = 2,
} fxjs_syntax;

typedef enum fxjs_format {
    FXJS_FORMAT_JSON = 0,
    FXJS_FORMAT_CBOR = 1,
    /* Read: CBOR if the input starts with the self-described tag 55799. */
    FXJS_FORMAT_AUTO = 2,
} fxjs_format;

typedef enum fxjs_kind {
    FXJS_OBJECT_BEGIN = 0,
    FXJS_OBJECT_END = 1,
    FXJS_ARRAY_BEGIN = 2,
    FXJS_ARRAY_END = 3,
    FXJS_KEY = 4,
    FXJS_STRING = 5,
    FXJS_NUMBER = 6,
    FXJS_BOOL = 7,
    FXJS_NULL = 8,
    /* No more tokens: the value is whole and nothing but white space follows. */
    FXJS_END = 9,
} fxjs_kind;

typedef enum fxjs_non_finite {
    /* null, as JavaScript writes NaN and the infinities. */
    FXJS_NON_FINITE_NULL = 0,
    /* NaN, Infinity and -Infinity; in CBOR the floats themselves. */
    FXJS_NON_FINITE_LITERAL = 1,
    /* Refused with FXJS_NON_FINITE_NUMBER. */
    FXJS_NON_FINITE_FAIL = 2,
} fxjs_non_finite;

/* Grows, shrinks or frees (new_size 0) a block, like realloc, with the old
   size given; returns NULL when it cannot (or when freeing). */
typedef void *(*fxjs_realloc_fn)(void *context, void *ptr, size_t old_size, size_t new_size);

/* Where reading went wrong and why. The Zig library's json.Diagnostics is
   this struct, field for field. */
typedef struct fxjs_diagnostics {
    /* 1-based; zero when the place is a CBOR byte, or nowhere. */
    uint32_t line;
    uint32_t column;
    /* Bytes from the start of the input. */
    size_t offset;
    /* The place is a byte of CBOR, which has no lines. */
    bool binary;
    uint16_t message_len;
    uint16_t path_len;
    uint16_t file_len;
    uint16_t snippet_len;
    /* Where the caret goes under snippet_buf. */
    uint16_t caret;
    char message_buf[240];
    /* A JSON Pointer to where in the document, set by typed reading. */
    char path_buf[240];
    char file_buf[240];
    /* The line of text the problem is on, cut down to fit around it. */
    char snippet_buf[120];
} fxjs_diagnostics;

/* Point at `offset` in `source`: line, column, and the line around it. */
FX_JSON_API void fxjs_diagnostics_place(fxjs_diagnostics *d, const uint8_t *source, size_t length, size_t offset);
/* Point at a byte of CBOR. */
FX_JSON_API void fxjs_diagnostics_place_byte(fxjs_diagnostics *d, size_t offset);
/* No place at all. */
FX_JSON_API void fxjs_diagnostics_place_nowhere(fxjs_diagnostics *d);
/* Set the message, the path or the file name: cut to fit, ending in "...". */
FX_JSON_API void fxjs_diagnostics_set_message(fxjs_diagnostics *d, const char *text, size_t length);
FX_JSON_API void fxjs_diagnostics_set_path(fxjs_diagnostics *d, const char *text, size_t length);
FX_JSON_API void fxjs_diagnostics_set_file(fxjs_diagnostics *d, const char *text, size_t length);
/* The diagnostics as a person reads them:
     settings.json:3:14: expected ',' or '}' after an object member
         "volume": 0.8
                  ^
   into `out`, which has room for FXJS_MAX_DIAGNOSTICS_TEXT bytes. Returns the
   length. */
FX_JSON_API size_t fxjs_diagnostics_format(const fxjs_diagnostics *d, char *out);
/* The 1-based line and column (in characters) of `offset` in `source`. */
FX_JSON_API void fxjs_locate(const uint8_t *source, size_t length, size_t offset, uint32_t *line, uint32_t *column);

/* ------------------------------------------------------------------------
   Reading
   ------------------------------------------------------------------------ */

typedef struct fxjs_reader_options {
    uint8_t syntax; /* fxjs_syntax */
    uint8_t format; /* fxjs_format */
    /* At most FXJS_MAX_DEPTH_LIMIT; 512 is the Zig library's default. */
    uint16_t max_depth;
    /* Filled in when reading fails; may be NULL. */
    fxjs_diagnostics *diagnostics;
} fxjs_reader_options;

typedef struct fxjs_token {
    /* A key's or string's text with escapes decoded, a number's text as it
       is written (for CBOR, as JSON would write it). */
    const uint8_t *text;
    size_t length;
    uint8_t kind; /* fxjs_kind */
    bool boolean;
} fxjs_token;

/* A CBOR map or array still open. */
typedef struct fxjs_cbor_frame {
    uint64_t remaining;
    size_t opened_at;
    uint8_t is_object;
    uint8_t indefinite;
    uint8_t want_key;
} fxjs_cbor_frame;

/* All of it is the reader's own; what a binding may read is `input`,
   `length`, `token_start` (where the last token begins) and `depth`. */
typedef struct fxjs_reader {
    const uint8_t *input;
    size_t length;
    size_t pos;
    size_t token_start;
    fxjs_diagnostics *diagnostics;
    fxjs_realloc_fn realloc_fn;
    void *context;
    uint8_t *scratch;
    size_t scratch_length;
    size_t scratch_capacity;
    fxjs_cbor_frame *frames;
    size_t frame_count;
    size_t frame_capacity;
    uint8_t *base64;
    size_t base64_capacity;
    uint64_t objects[FXJS_MAX_DEPTH_LIMIT / 64];
    uint16_t depth;
    uint16_t max_depth;
    uint8_t syntax;
    uint8_t state;
    uint8_t binary;
    uint8_t cbor_done;
    uint8_t peeked;
    fxjs_token peeked_token;
    char number[FXJS_MAX_FLOAT_LEN];
} fxjs_reader;

FX_JSON_API void fxjs_reader_init(fxjs_reader *r, const uint8_t *input, size_t length, const fxjs_reader_options *options,
                               fxjs_realloc_fn realloc_fn, void *context);
FX_JSON_API void fxjs_reader_free(fxjs_reader *r);
/* The next token, or FXJS_END after the last. */
FX_JSON_API fxjs_status fxjs_reader_next(fxjs_reader *r, fxjs_token *token);
/* The next token's kind without taking it. In text it is told from the
   token's first character. */
FX_JSON_API fxjs_status fxjs_reader_peek(fxjs_reader *r, uint8_t *kind);
/* Pass over the next value, however deep, without decoding its strings. */
FX_JSON_API fxjs_status fxjs_reader_skip(fxjs_reader *r);
/* Where the last token is: its line and column in text, 0 and 0 in CBOR. */
FX_JSON_API void fxjs_reader_location(const fxjs_reader *r, uint32_t *line, uint32_t *column);
/* Point `d` at `offset` as this reader would: a line in text, a byte in CBOR. */
FX_JSON_API void fxjs_reader_place(const fxjs_reader *r, fxjs_diagnostics *d, size_t offset);
/* Whether `input` is one value and nothing else. Allocates nothing: CBOR's
   open maps and arrays are kept in `frames`, room for FXJS_MAX_DEPTH_LIMIT
   of them (NULL refuses CBOR that nests). */
FX_JSON_API bool fxjs_valid(const uint8_t *input, size_t length, uint8_t syntax, uint8_t format, uint16_t max_depth,
                            fxjs_cbor_frame *frames);

/* ------------------------------------------------------------------------
   Numbers
   ------------------------------------------------------------------------ */

/* Written without a fraction or an exponent: 12, -7, 0x1F. */
FX_JSON_API bool fxjs_number_is_integer(const uint8_t *text, size_t length);
/* Written as JSON itself writes a number, not only as JSON5 does. */
FX_JSON_API bool fxjs_number_is_json(const uint8_t *text, size_t length);
/* A number's text (any JSON or JSON5 spelling) as the nearest double or
   float. False only for text that is not a number; the Zig library then
   reads it with std.fmt.parseFloat. */
FX_JSON_API bool fxjs_number_to_f64(const uint8_t *text, size_t length, double *value);
FX_JSON_API bool fxjs_number_to_f32(const uint8_t *text, size_t length, float *value);
/* As an integer, if it is a whole number that fits: 3, 3.0 and 3e2 are;
   3.5 and 1e400 are not. */
FX_JSON_API bool fxjs_number_to_i64(const uint8_t *text, size_t length, int64_t *value);
FX_JSON_API bool fxjs_number_to_u64(const uint8_t *text, size_t length, uint64_t *value);

/* The shortest text that reads back as exactly `value`, laid out as
   JavaScript lays numbers out (0.1, 1e+21, 1e-7), with a whole number
   keeping a ".0". `value` must be finite. Returns the length. */
FX_JSON_API size_t fxjs_format_f64(double value, char *out);
FX_JSON_API size_t fxjs_format_f32(float value, char *out);
/* The same for a float of any width up to 64 bits given by its bits: 10
   mantissa and 5 exponent bits for a half. */
FX_JSON_API size_t fxjs_format_float_bits(uint64_t bits, uint32_t mantissa_bits, uint32_t exponent_bits, char *out);

/* ------------------------------------------------------------------------
   Writing
   ------------------------------------------------------------------------ */

/* Where a writer's bytes go. `buffer[end..capacity]` is room it may fill
   directly; for more it calls `write`, which takes all the bytes or returns
   nonzero, and may hand over new room by changing buffer, end and capacity. */
typedef struct fxjs_sink {
    uint8_t *buffer;
    size_t end;
    size_t capacity;
    int (*write)(struct fxjs_sink *sink, const uint8_t *bytes, size_t length);
    void *context;
} fxjs_sink;

/* A sink that grows in memory: its bytes are sink.buffer[0..sink.end]. */
typedef struct fxjs_buffer {
    fxjs_sink sink;
    fxjs_realloc_fn realloc_fn;
    void *context;
} fxjs_buffer;

FX_JSON_API void fxjs_buffer_init(fxjs_buffer *b, fxjs_realloc_fn realloc_fn, void *context);
FX_JSON_API void fxjs_buffer_free(fxjs_buffer *b);

typedef struct fxjs_writer_options {
    uint8_t format; /* FXJS_FORMAT_JSON or FXJS_FORMAT_CBOR */
    /* Spaces a level; 0 writes one line without spaces. */
    uint8_t indent;
    uint8_t use_tabs;
    uint8_t escape_unicode;
    uint8_t non_finite; /* fxjs_non_finite */
    /* With indent: what fits in this many columns stays on a line, and a
       long list of plain values is wrapped at it. 80 is the Zig default; 0
       gives every item a line; at most 240. */
    uint16_t line_width;
} fxjs_writer_options;

typedef struct fxjs_layout_event {
    uint8_t kind;
    uint16_t start;
    uint16_t length;
} fxjs_layout_event;

typedef struct fxjs_layout_level {
    uint8_t is_object;
    uint8_t first;
    uint8_t after_key;
} fxjs_layout_level;

/* All of it is the writer's own. */
typedef struct fxjs_writer {
    fxjs_sink *sink;
    fxjs_writer_options options;
    uint16_t depth;
    uint8_t first;
    uint8_t awaiting_value;
    uint8_t tagged;
    uint8_t in_string;
    uint8_t pending_len;
    uint8_t pending[4];
    uint64_t objects[FXJS_MAX_DEPTH_LIMIT / 64];
    /* The indented layout. */
    size_t column;
    size_t held_at;
    size_t width;
    uint16_t line_depth;
    uint16_t event_count;
    uint16_t text_len;
    uint16_t level_count;
    uint8_t style;
    uint8_t line_first;
    uint8_t after_key;
    uint8_t holding;
    uint64_t line_objects[FXJS_MAX_DEPTH_LIMIT / 64];
    fxjs_layout_event events[128];
    fxjs_layout_level levels[129];
    uint8_t text[256];
} fxjs_writer;

FX_JSON_API void fxjs_writer_init(fxjs_writer *w, fxjs_sink *sink, const fxjs_writer_options *options);
FX_JSON_API fxjs_status fxjs_write_begin_object(fxjs_writer *w);
FX_JSON_API fxjs_status fxjs_write_end_object(fxjs_writer *w);
FX_JSON_API fxjs_status fxjs_write_begin_array(fxjs_writer *w);
FX_JSON_API fxjs_status fxjs_write_end_array(fxjs_writer *w);
/* The name of the next member; its value comes next. */
FX_JSON_API fxjs_status fxjs_write_key(fxjs_writer *w, const uint8_t *name, size_t length);
FX_JSON_API fxjs_status fxjs_write_null(fxjs_writer *w);
FX_JSON_API fxjs_status fxjs_write_bool(fxjs_writer *w, bool value);
/* Bytes that are not UTF-8 are written as U+FFFD. */
FX_JSON_API fxjs_status fxjs_write_string(fxjs_writer *w, const uint8_t *text, size_t length);
/* A string a part at a time; a part may end inside a character. */
FX_JSON_API fxjs_status fxjs_write_begin_string(fxjs_writer *w);
FX_JSON_API fxjs_status fxjs_write_string_part(fxjs_writer *w, const uint8_t *part, size_t length);
FX_JSON_API fxjs_status fxjs_write_end_string(fxjs_writer *w);
FX_JSON_API fxjs_status fxjs_write_i64(fxjs_writer *w, int64_t value);
FX_JSON_API fxjs_status fxjs_write_u64(fxjs_writer *w, uint64_t value);
/* An integer of up to 128 bits as a sign and a magnitude. */
FX_JSON_API fxjs_status fxjs_write_int128(fxjs_writer *w, bool negative, uint64_t magnitude_lo, uint64_t magnitude_hi);
FX_JSON_API fxjs_status fxjs_write_f64(fxjs_writer *w, double value);
FX_JSON_API fxjs_status fxjs_write_f32(fxjs_writer *w, float value);
FX_JSON_API fxjs_status fxjs_write_f16(fxjs_writer *w, uint16_t bits);
/* A number from a reader: as written if that is JSON, converted if not. */
FX_JSON_API fxjs_status fxjs_write_number(fxjs_writer *w, const uint8_t *text, size_t length);
/* A number already in its final text (finite, JSON), written as it is. */
FX_JSON_API fxjs_status fxjs_write_raw_number(fxjs_writer *w, const uint8_t *text, size_t length);

/* Lay `input` out again without a tree - compact, indented, as CBOR - with
   keys in their order and numbers keeping their digits. */
FX_JSON_API fxjs_status fxjs_reformat(const uint8_t *input, size_t length, const fxjs_reader_options *read,
                                   const fxjs_writer_options *write, fxjs_sink *sink,
                                   fxjs_realloc_fn realloc_fn, void *context);

FX_JSON_API uint32_t fxjs_abi_version(void);
/* sizeof(fxjs_reader) and sizeof(fxjs_writer), for bindings that hold them
   as opaque memory. */
FX_JSON_API size_t fxjs_reader_size(void);
FX_JSON_API size_t fxjs_writer_size(void);

#ifdef __cplusplus
}
#endif

#endif
