/* SPDX-License-Identifier: MIT OR Apache-2.0 */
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
 *   - Functions that can fail return an fx_json_status (0 = FX_JSON_OK).
 *   - Nothing allocates except through an fx_json_realloc_fn the caller hands
 *     in: a reader's decoded strings and its CBOR nesting, and an
 *     fx_json_buffer's bytes. A writer writes into an fx_json_sink.
 *   - A token's text points into the input or into the reader, and is valid
 *     until the next call on that reader.
 */
#ifndef FLUXION_JSON_H
#define FLUXION_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fluxion_basics.h"

#if !defined(FX_JSON_SHARED)
# define FX_JSON_API
#elif defined(FX_JSON_BUILD)
# define FX_JSON_API FX_EXPORT
#else
# define FX_JSON_API FX_IMPORT
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define FX_JSON_ABI_VERSION 1u

/* The deepest nesting a reader can be allowed, and a writer writes. */
#define FX_JSON_MAX_DEPTH_LIMIT 1024u
/* Room enough for fx_json_format_float and fx_json_format_float_bits. */
#define FX_JSON_MAX_FLOAT_LEN 64u
/* Room enough for fx_json_diagnostics_format. */
#define FX_JSON_MAX_DIAGNOSTICS_TEXT 1200u

typedef enum fx_json_status {
    FX_JSON_OK = 0,
    /* The input is not JSON, or not the JSON the options allow. */
    FX_JSON_SYNTAX_ERROR = 1,
    /* Nested deeper than max_depth. */
    FX_JSON_TOO_DEEP = 2,
    /* An fx_json_realloc_fn refused. */
    FX_JSON_OUT_OF_MEMORY = 3,
    /* An fx_json_sink's write refused. */
    FX_JSON_WRITE_FAILED = 4,
    /* NaN or an infinity, written with FX_JSON_NON_FINITE_FAIL. */
    FX_JSON_NON_FINITE_NUMBER = 5,
} fx_json_status;

typedef enum fx_json_syntax {
    /* RFC 8259 and nothing more. */
    FX_JSON_SYNTAX_JSON = 0,
    /* Also comments and trailing commas. */
    FX_JSON_SYNTAX_JSONC = 1,
    /* All of JSON5. */
    FX_JSON_SYNTAX_JSON5 = 2,
} fx_json_syntax;

typedef enum fx_json_format {
    FX_JSON_FORMAT_JSON = 0,
    FX_JSON_FORMAT_CBOR = 1,
    /* Read: CBOR if the input starts with the self-described tag 55799. */
    FX_JSON_FORMAT_AUTO = 2,
} fx_json_format;

typedef enum fx_json_kind {
    FX_JSON_OBJECT_BEGIN = 0,
    FX_JSON_OBJECT_END = 1,
    FX_JSON_ARRAY_BEGIN = 2,
    FX_JSON_ARRAY_END = 3,
    FX_JSON_KEY = 4,
    FX_JSON_STRING = 5,
    FX_JSON_NUMBER = 6,
    FX_JSON_BOOL = 7,
    FX_JSON_NULL = 8,
    /* No more tokens: the value is whole and nothing but white space follows. */
    FX_JSON_END = 9,
} fx_json_kind;

typedef enum fx_json_non_finite {
    /* null, as JavaScript writes NaN and the infinities. */
    FX_JSON_NON_FINITE_NULL = 0,
    /* NaN, Infinity and -Infinity; in CBOR the floats themselves. */
    FX_JSON_NON_FINITE_LITERAL = 1,
    /* Refused with FX_JSON_NON_FINITE_NUMBER. */
    FX_JSON_NON_FINITE_FAIL = 2,
} fx_json_non_finite;

/* Grows, shrinks or frees (new_size 0) a block, like realloc, with the old
   size given; returns NULL when it cannot (or when freeing). */
typedef void *(*fx_json_realloc_fn)(void *context, void *ptr, size_t old_size, size_t new_size);

/* Where reading went wrong and why. The Zig library's json.Diagnostics is
   this struct, field for field. */
typedef struct fx_json_diagnostics {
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
} fx_json_diagnostics;

/* Point at `offset` in `source`: line, column, and the line around it. */
FX_JSON_API void fx_json_diagnostics_place(fx_json_diagnostics *d, const uint8_t *source, size_t length, size_t offset);
/* Point at a byte of CBOR. */
FX_JSON_API void fx_json_diagnostics_place_byte(fx_json_diagnostics *d, size_t offset);
/* No place at all. */
FX_JSON_API void fx_json_diagnostics_place_nowhere(fx_json_diagnostics *d);
/* Set the message, the path or the file name: cut to fit, ending in "...". */
FX_JSON_API void fx_json_diagnostics_set_message(fx_json_diagnostics *d, const char *text, size_t length);
FX_JSON_API void fx_json_diagnostics_set_path(fx_json_diagnostics *d, const char *text, size_t length);
FX_JSON_API void fx_json_diagnostics_set_file(fx_json_diagnostics *d, const char *text, size_t length);
/* The diagnostics as a person reads them:
     settings.json:3:14: expected ',' or '}' after an object member
         "volume": 0.8
                  ^
   into `out`, which has room for FX_JSON_MAX_DIAGNOSTICS_TEXT bytes. Returns the
   length. */
FX_JSON_API size_t fx_json_diagnostics_format(const fx_json_diagnostics *d, char *out);
/* The 1-based line and column (in characters) of `offset` in `source`. */
FX_JSON_API void fx_json_locate(const uint8_t *source, size_t length, size_t offset, uint32_t *line, uint32_t *column);

/* ------------------------------------------------------------------------
   Reading
   ------------------------------------------------------------------------ */

typedef struct fx_json_reader_options {
    uint8_t syntax; /* fx_json_syntax */
    uint8_t format; /* fx_json_format */
    /* At most FX_JSON_MAX_DEPTH_LIMIT; 512 is the Zig library's default. */
    uint16_t max_depth;
    /* Filled in when reading fails; may be NULL. */
    fx_json_diagnostics *diagnostics;
} fx_json_reader_options;

typedef struct fx_json_token {
    /* A key's or string's text with escapes decoded, a number's text as it
       is written (for CBOR, as JSON would write it). */
    const uint8_t *text;
    size_t length;
    uint8_t kind; /* fx_json_kind */
    bool boolean;
} fx_json_token;

/* A CBOR map or array still open. */
typedef struct fx_json_cbor_frame {
    uint64_t remaining;
    size_t opened_at;
    uint8_t is_object;
    uint8_t indefinite;
    uint8_t want_key;
} fx_json_cbor_frame;

/* All of it is the reader's own; what a binding may read is `input`,
   `length`, `token_start` (where the last token begins) and `depth`. */
typedef struct fx_json_reader {
    const uint8_t *input;
    size_t length;
    size_t pos;
    size_t token_start;
    fx_json_diagnostics *diagnostics;
    fx_json_realloc_fn realloc_fn;
    void *context;
    uint8_t *scratch;
    size_t scratch_length;
    size_t scratch_capacity;
    fx_json_cbor_frame *frames;
    size_t frame_count;
    size_t frame_capacity;
    uint8_t *base64;
    size_t base64_capacity;
    uint64_t objects[FX_JSON_MAX_DEPTH_LIMIT / 64];
    uint16_t depth;
    uint16_t max_depth;
    uint8_t syntax;
    uint8_t state;
    uint8_t binary;
    uint8_t cbor_done;
    uint8_t peeked;
    fx_json_token peeked_token;
    char number[FX_JSON_MAX_FLOAT_LEN];
} fx_json_reader;

FX_JSON_API void fx_json_reader_init(fx_json_reader *r, const uint8_t *input, size_t length, const fx_json_reader_options *options,
                               fx_json_realloc_fn realloc_fn, void *context);
FX_JSON_API void fx_json_reader_free(fx_json_reader *r);
/* The next token, or FX_JSON_END after the last. */
FX_JSON_API fx_json_status fx_json_reader_next(fx_json_reader *r, fx_json_token *token);
/* The next token's kind without taking it. In text it is told from the
   token's first character. */
FX_JSON_API fx_json_status fx_json_reader_peek(fx_json_reader *r, uint8_t *kind);
/* Pass over the next value, however deep, without decoding its strings. */
FX_JSON_API fx_json_status fx_json_reader_skip(fx_json_reader *r);
/* Where the last token is: its line and column in text, 0 and 0 in CBOR. */
FX_JSON_API void fx_json_reader_location(const fx_json_reader *r, uint32_t *line, uint32_t *column);
/* Point `d` at `offset` as this reader would: a line in text, a byte in CBOR. */
FX_JSON_API void fx_json_reader_place(const fx_json_reader *r, fx_json_diagnostics *d, size_t offset);
/* Whether `input` is one value and nothing else. Allocates nothing: CBOR's
   open maps and arrays are kept in `frames`, room for FX_JSON_MAX_DEPTH_LIMIT
   of them (NULL refuses CBOR that nests). */
FX_JSON_API bool fx_json_valid(const uint8_t *input, size_t length, uint8_t syntax, uint8_t format, uint16_t max_depth,
                            fx_json_cbor_frame *frames);

/* ------------------------------------------------------------------------
   Numbers
   ------------------------------------------------------------------------ */

/* Written without a fraction or an exponent: 12, -7, 0x1F. */
FX_JSON_API bool fx_json_number_is_integer(const uint8_t *text, size_t length);
/* Written as JSON itself writes a number, not only as JSON5 does. */
FX_JSON_API bool fx_json_number_is_json(const uint8_t *text, size_t length);
/* A number's text (any JSON or JSON5 spelling) as the nearest double or
   float. False only for text that is not a number; the Zig library then
   reads it with std.fmt.parseFloat. */
FX_JSON_API bool fx_json_number_to_f64(const uint8_t *text, size_t length, double *value);
FX_JSON_API bool fx_json_number_to_f32(const uint8_t *text, size_t length, float *value);
/* As an integer, if it is a whole number that fits: 3, 3.0 and 3e2 are;
   3.5 and 1e400 are not. */
FX_JSON_API bool fx_json_number_to_i64(const uint8_t *text, size_t length, int64_t *value);
FX_JSON_API bool fx_json_number_to_u64(const uint8_t *text, size_t length, uint64_t *value);

/* The shortest text that reads back as exactly `value`, laid out as
   JavaScript lays numbers out (0.1, 1e+21, 1e-7), with a whole number
   keeping a ".0". `value` must be finite. Returns the length. */
FX_JSON_API size_t fx_json_format_f64(double value, char *out);
FX_JSON_API size_t fx_json_format_f32(float value, char *out);
/* The same for a float of any width up to 64 bits given by its bits: 10
   mantissa and 5 exponent bits for a half. */
FX_JSON_API size_t fx_json_format_float_bits(uint64_t bits, uint32_t mantissa_bits, uint32_t exponent_bits, char *out);

/* ------------------------------------------------------------------------
   Writing
   ------------------------------------------------------------------------ */

/* Where a writer's bytes go. `buffer[end..capacity]` is room it may fill
   directly; for more it calls `write`, which takes all the bytes or returns
   nonzero, and may hand over new room by changing buffer, end and capacity. */
typedef struct fx_json_sink {
    uint8_t *buffer;
    size_t end;
    size_t capacity;
    int (*write)(struct fx_json_sink *sink, const uint8_t *bytes, size_t length);
    void *context;
} fx_json_sink;

/* A sink that grows in memory: its bytes are sink.buffer[0..sink.end]. */
typedef struct fx_json_buffer {
    fx_json_sink sink;
    fx_json_realloc_fn realloc_fn;
    void *context;
} fx_json_buffer;

FX_JSON_API void fx_json_buffer_init(fx_json_buffer *b, fx_json_realloc_fn realloc_fn, void *context);
FX_JSON_API void fx_json_buffer_free(fx_json_buffer *b);

typedef struct fx_json_writer_options {
    uint8_t format; /* FX_JSON_FORMAT_JSON or FX_JSON_FORMAT_CBOR */
    /* Spaces a level; 0 writes one line without spaces. */
    uint8_t indent;
    uint8_t use_tabs;
    uint8_t escape_unicode;
    uint8_t non_finite; /* fx_json_non_finite */
    /* With indent: what fits in this many columns stays on a line, and a
       long list of plain values is wrapped at it. 80 is the Zig default; 0
       gives every item a line; at most 240. */
    uint16_t line_width;
} fx_json_writer_options;

typedef struct fx_json_layout_event {
    uint8_t kind;
    uint16_t start;
    uint16_t length;
} fx_json_layout_event;

typedef struct fx_json_layout_level {
    uint8_t is_object;
    uint8_t first;
    uint8_t after_key;
} fx_json_layout_level;

/* All of it is the writer's own. */
typedef struct fx_json_writer {
    fx_json_sink *sink;
    fx_json_writer_options options;
    uint16_t depth;
    uint8_t first;
    uint8_t awaiting_value;
    uint8_t tagged;
    uint8_t in_string;
    uint8_t pending_len;
    uint8_t pending[4];
    uint64_t objects[FX_JSON_MAX_DEPTH_LIMIT / 64];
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
    uint64_t line_objects[FX_JSON_MAX_DEPTH_LIMIT / 64];
    fx_json_layout_event events[128];
    fx_json_layout_level levels[129];
    uint8_t text[256];
} fx_json_writer;

FX_JSON_API void fx_json_writer_init(fx_json_writer *w, fx_json_sink *sink, const fx_json_writer_options *options);
FX_JSON_API fx_json_status fx_json_write_begin_object(fx_json_writer *w);
FX_JSON_API fx_json_status fx_json_write_end_object(fx_json_writer *w);
FX_JSON_API fx_json_status fx_json_write_begin_array(fx_json_writer *w);
FX_JSON_API fx_json_status fx_json_write_end_array(fx_json_writer *w);
/* The name of the next member; its value comes next. */
FX_JSON_API fx_json_status fx_json_write_key(fx_json_writer *w, const uint8_t *name, size_t length);
FX_JSON_API fx_json_status fx_json_write_null(fx_json_writer *w);
FX_JSON_API fx_json_status fx_json_write_bool(fx_json_writer *w, bool value);
/* Bytes that are not UTF-8 are written as U+FFFD. */
FX_JSON_API fx_json_status fx_json_write_string(fx_json_writer *w, const uint8_t *text, size_t length);
/* A string a part at a time; a part may end inside a character. */
FX_JSON_API fx_json_status fx_json_write_begin_string(fx_json_writer *w);
FX_JSON_API fx_json_status fx_json_write_string_part(fx_json_writer *w, const uint8_t *part, size_t length);
FX_JSON_API fx_json_status fx_json_write_end_string(fx_json_writer *w);
FX_JSON_API fx_json_status fx_json_write_i64(fx_json_writer *w, int64_t value);
FX_JSON_API fx_json_status fx_json_write_u64(fx_json_writer *w, uint64_t value);
/* An integer of up to 128 bits as a sign and a magnitude. */
FX_JSON_API fx_json_status fx_json_write_int128(fx_json_writer *w, bool negative, uint64_t magnitude_lo, uint64_t magnitude_hi);
FX_JSON_API fx_json_status fx_json_write_f64(fx_json_writer *w, double value);
FX_JSON_API fx_json_status fx_json_write_f32(fx_json_writer *w, float value);
FX_JSON_API fx_json_status fx_json_write_f16(fx_json_writer *w, uint16_t bits);
/* A number from a reader: as written if that is JSON, converted if not. */
FX_JSON_API fx_json_status fx_json_write_number(fx_json_writer *w, const uint8_t *text, size_t length);
/* A number already in its final text (finite, JSON), written as it is. */
FX_JSON_API fx_json_status fx_json_write_raw_number(fx_json_writer *w, const uint8_t *text, size_t length);

/* Lay `input` out again without a tree - compact, indented, as CBOR - with
   keys in their order and numbers keeping their digits. */
FX_JSON_API fx_json_status fx_json_reformat(const uint8_t *input, size_t length, const fx_json_reader_options *read,
                                   const fx_json_writer_options *write, fx_json_sink *sink,
                                   fx_json_realloc_fn realloc_fn, void *context);

FX_JSON_API uint32_t fx_json_abi_version(void);
/* sizeof(fx_json_reader) and sizeof(fx_json_writer), for bindings that hold them
   as opaque memory. */
FX_JSON_API size_t fx_json_reader_size(void);
FX_JSON_API size_t fx_json_writer_size(void);

#ifdef __cplusplus
}
#endif

#endif
