// SPDX-License-Identifier: MIT OR Apache-2.0
<*
 Fluxion JSON for C3: JSON (strict, JSONC or JSON5) and CBOR read a token at
 a time and written a value at a time, through the C core
 (Code/Foundation/Serialization/fluxion_json.h), byte for byte as the Zig
 library reads and writes them. Link the static library (`zig build native`
 -> zig-out/lib/fluxion_json_static.lib or libfluxion_json_static.a) or the
 shared one.

 ```c3
 import fluxion::foundation::json;

 json::Reader r;
 r.init(text, syntax: json::SYNTAX_JSON5);
 defer r.free();
 while (true)
 {
 	json::Token t = r.next()!;
 	if (t.kind == json::END) break;
 	if (t.kind == json::NUMBER) total += json::to_f64(t.str())!;
 }

 json::Writer w;
 w.init(indent: 2);
 defer w.free();
 w.begin_object()!;
 w.key("name")!;
 w.write_string("Ada")!;
 w.end_object()!;
 String out = w.written();
 ```

 Every fallible function returns an Optional whose excuse names what the C
 core said: `json::SYNTAX_ERROR`, `json::TOO_DEEP` and the rest. A reader
 given a Diagnostics says where and why.
*>
module fluxion::foundation::json;
import libc;

// ------------------------------------------------------------------- C ABI

const uint ABI_VERSION = 1;
const usz MAX_DEPTH_LIMIT = 1024;
const usz MAX_FLOAT_LEN = 64;
const usz MAX_DIAGNOSTICS_TEXT = 1200;

const char SYNTAX_JSON = 0;
const char SYNTAX_JSONC = 1;
const char SYNTAX_JSON5 = 2;

const char FORMAT_JSON = 0;
const char FORMAT_CBOR = 1;
const char FORMAT_AUTO = 2;

const char OBJECT_BEGIN = 0;
const char OBJECT_END = 1;
const char ARRAY_BEGIN = 2;
const char ARRAY_END = 3;
const char KEY = 4;
const char STRING = 5;
const char NUMBER = 6;
const char BOOL = 7;
const char NULL = 8;
const char END = 9;

const char NON_FINITE_NULL = 0;
const char NON_FINITE_LITERAL = 1;
const char NON_FINITE_FAIL = 2;

alias ReallocFn = fn void*(void* context, void* ptr, usz old_size, usz new_size);
alias SinkWriteFn = fn CInt(Sink* sink, char* bytes, usz length);

<*
 Where reading went wrong and why: the Zig library's json.Diagnostics.
*>
struct Diagnostics
{
	uint line;
	uint column;
	usz offset;
	bool binary;
	ushort message_len;
	ushort path_len;
	ushort file_len;
	ushort snippet_len;
	ushort caret;
	char[240] message_buf;
	char[240] path_buf;
	char[240] file_buf;
	char[120] snippet_buf;
}

struct ReaderOptions
{
	char syntax;
	char format;
	ushort max_depth;
	Diagnostics* diagnostics;
}

struct Token
{
	char* text;
	usz length;
	char kind;
	bool boolean;
}

struct CborFrame
{
	ulong remaining;
	usz opened_at;
	char is_object;
	char indefinite;
	char want_key;
}

struct CReader
{
	char* input;
	usz length;
	usz pos;
	usz token_start;
	Diagnostics* diagnostics;
	ReallocFn realloc_fn;
	void* context;
	char* scratch;
	usz scratch_length;
	usz scratch_capacity;
	CborFrame* frames;
	usz frame_count;
	usz frame_capacity;
	char* base64;
	usz base64_capacity;
	ulong[16] objects;
	ushort depth;
	ushort max_depth;
	char syntax;
	char state;
	char binary;
	char cbor_done;
	char peeked;
	Token peeked_token;
	char[64] number;
}

struct Sink
{
	char* buffer;
	usz end;
	usz capacity;
	SinkWriteFn write;
	void* context;
}

struct Buffer
{
	Sink sink;
	ReallocFn realloc_fn;
	void* context;
}

struct WriterOptions
{
	char format;
	char indent;
	char use_tabs;
	char escape_unicode;
	char non_finite;
	ushort line_width;
}

struct LayoutEvent
{
	char kind;
	ushort start;
	ushort length;
}

struct LayoutLevel
{
	char is_object;
	char first;
	char after_key;
}

struct CWriter
{
	Sink* sink;
	WriterOptions options;
	ushort depth;
	char first;
	char awaiting_value;
	char tagged;
	char in_string;
	char pending_len;
	char[4] pending;
	ulong[16] objects;
	usz column;
	usz held_at;
	usz width;
	ushort line_depth;
	ushort event_count;
	ushort text_len;
	ushort level_count;
	char style;
	char line_first;
	char after_key;
	char holding;
	ulong[16] line_objects;
	LayoutEvent[128] events;
	LayoutLevel[129] levels;
	char[256] text;
}

extern fn uint fx_json_abi_version();
extern fn usz fx_json_reader_size();
extern fn usz fx_json_writer_size();

extern fn void fx_json_diagnostics_set_file(Diagnostics* d, char* text, usz length);
extern fn usz fx_json_diagnostics_format(Diagnostics* d, char* out);

extern fn void fx_json_reader_init(CReader* r, char* input, usz length, ReaderOptions* options, ReallocFn realloc_fn, void* context);
extern fn void fx_json_reader_free(CReader* r);
extern fn CInt fx_json_reader_next(CReader* r, Token* token);
extern fn CInt fx_json_reader_peek(CReader* r, char* kind);
extern fn CInt fx_json_reader_skip(CReader* r);
extern fn void fx_json_reader_location(CReader* r, uint* line, uint* column);
extern fn bool fx_json_valid(char* input, usz length, char syntax, char format, ushort max_depth, CborFrame* frames);

extern fn bool fx_json_number_is_integer(char* text, usz length);
extern fn bool fx_json_number_is_json(char* text, usz length);
extern fn bool fx_json_number_to_f64(char* text, usz length, double* value);
extern fn bool fx_json_number_to_f32(char* text, usz length, float* value);
extern fn bool fx_json_number_to_i64(char* text, usz length, long* value);
extern fn bool fx_json_number_to_u64(char* text, usz length, ulong* value);
extern fn usz fx_json_format_f64(double value, char* out);
extern fn usz fx_json_format_f32(float value, char* out);

extern fn void fx_json_buffer_init(Buffer* b, ReallocFn realloc_fn, void* context);
extern fn void fx_json_buffer_free(Buffer* b);
extern fn void fx_json_writer_init(CWriter* w, Sink* sink, WriterOptions* options);
extern fn CInt fx_json_write_begin_object(CWriter* w);
extern fn CInt fx_json_write_end_object(CWriter* w);
extern fn CInt fx_json_write_begin_array(CWriter* w);
extern fn CInt fx_json_write_end_array(CWriter* w);
extern fn CInt fx_json_write_key(CWriter* w, char* name, usz length);
extern fn CInt fx_json_write_null(CWriter* w);
extern fn CInt fx_json_write_bool(CWriter* w, bool value);
extern fn CInt fx_json_write_string(CWriter* w, char* text, usz length);
extern fn CInt fx_json_write_begin_string(CWriter* w);
extern fn CInt fx_json_write_string_part(CWriter* w, char* part, usz length);
extern fn CInt fx_json_write_end_string(CWriter* w);
extern fn CInt fx_json_write_i64(CWriter* w, long value);
extern fn CInt fx_json_write_u64(CWriter* w, ulong value);
extern fn CInt fx_json_write_int128(CWriter* w, bool negative, ulong lo, ulong hi);
extern fn CInt fx_json_write_f64(CWriter* w, double value);
extern fn CInt fx_json_write_f32(CWriter* w, float value);
extern fn CInt fx_json_write_f16(CWriter* w, ushort bits);
extern fn CInt fx_json_write_number(CWriter* w, char* text, usz length);
extern fn CInt fx_json_reformat(char* input, usz length, ReaderOptions* read, WriterOptions* write, Sink* sink, ReallocFn realloc_fn, void* context);

// ------------------------------------------------------------------ status

excuse
{
	SYNTAX_ERROR,
	TOO_DEEP,
	OUT_OF_MEMORY,
	WRITE_FAILED,
	NON_FINITE_NUMBER,
	NOT_A_NUMBER,
}

<*
 The excuse for a non-zero fx_json_status.
*>
fn fault status_fault(CInt status)
{
	switch (status)
	{
		case 1: return SYNTAX_ERROR;
		case 2: return TOO_DEEP;
		case 3: return OUT_OF_MEMORY;
		case 4: return WRITE_FAILED;
		default: return NON_FINITE_NUMBER;
	}
}

macro void? check(CInt status) @local
{
	if (status != 0) return status_fault(status)~;
}

fn uint abi_version() => fx_json_abi_version();

fn void* heap_realloc(void* context, void* ptr, usz old_size, usz new_size) @local
{
	if (new_size == 0)
	{
		libc::free(ptr);
		return null;
	}
	return libc::realloc(ptr, new_size);
}

// ------------------------------------------------------------ diagnostics

fn String Diagnostics.message(&self) => (String)self.message_buf[:self.message_len];
fn String Diagnostics.source_line(&self) => (String)self.snippet_buf[:self.snippet_len];
fn void Diagnostics.set_file(&self, String name) => fx_json_diagnostics_set_file(self, name.ptr, name.len);

<*
 The diagnostics as a person reads them, into `out`:
   settings.json:3:14: expected ',' or '}' after an object member
       "volume": 0.8
                ^
*>
fn String Diagnostics.format(&self, char[MAX_DIAGNOSTICS_TEXT]* out)
{
	usz n = fx_json_diagnostics_format(self, out);
	return (String)(*out)[:n];
}

// ----------------------------------------------------------------- reader

<*
 Tokens of JSON text or CBOR, one at a time. A token's text points into
 the input or the reader, and lasts until the next call.
*>
struct Reader
{
	CReader c;
}

fn void Reader.init(&self, char[] input, char syntax = SYNTAX_JSON, char format = FORMAT_AUTO, ushort max_depth = 512, Diagnostics* diagnostics = null)
{
	ReaderOptions o = { syntax, format, max_depth, diagnostics };
	fx_json_reader_init(&self.c, input.ptr, input.len, &o, &heap_realloc, null);
}

fn void Reader.free(&self) => fx_json_reader_free(&self.c);

<*
 The next token; its kind is END after the last.
*>
fn Token? Reader.next(&self)
{
	Token t;
	check(fx_json_reader_next(&self.c, &t))!;
	return t;
}

<*
 The next token's kind, without taking it.
*>
fn char? Reader.peek(&self)
{
	char kind;
	check(fx_json_reader_peek(&self.c, &kind))!;
	return kind;
}

<*
 Pass over the next value, however deep.
*>
fn void? Reader.skip(&self) => check(fx_json_reader_skip(&self.c));

fn usz Reader.depth(&self) => self.c.depth;
fn usz Reader.token_start(&self) => self.c.token_start;

fn String Token.str(&self) => (String)self.text[:self.length];

<*
 Whether `input` is one value and nothing more.
*>
fn bool valid(char[] input, char syntax = SYNTAX_JSON, char format = FORMAT_AUTO, ushort max_depth = 512)
{
	CborFrame* frames = libc::malloc(MAX_DEPTH_LIMIT * CborFrame::size);
	defer libc::free(frames);
	return fx_json_valid(input.ptr, input.len, syntax, format, max_depth, frames);
}

// ---------------------------------------------------------------- numbers

fn bool is_integer(String text) => fx_json_number_is_integer(text.ptr, text.len);
fn bool is_json(String text) => fx_json_number_is_json(text.ptr, text.len);

<*
 A number's text, in any JSON or JSON5 spelling, as the nearest double.
*>
fn double? to_f64(String text)
{
	double v;
	if (!fx_json_number_to_f64(text.ptr, text.len, &v)) return NOT_A_NUMBER~;
	return v;
}

fn float? to_f32(String text)
{
	float v;
	if (!fx_json_number_to_f32(text.ptr, text.len, &v)) return NOT_A_NUMBER~;
	return v;
}

<*
 As an integer, if it is a whole number that fits: 3, 3.0 and 3e2 are.
*>
fn long? to_i64(String text)
{
	long v;
	if (!fx_json_number_to_i64(text.ptr, text.len, &v)) return NOT_A_NUMBER~;
	return v;
}

fn ulong? to_u64(String text)
{
	ulong v;
	if (!fx_json_number_to_u64(text.ptr, text.len, &v)) return NOT_A_NUMBER~;
	return v;
}

<*
 The shortest text that reads back as `value`, laid out as JavaScript does.
*>
fn String format_f64(double value, char[MAX_FLOAT_LEN]* out) => (String)(*out)[:fx_json_format_f64(value, out)];
fn String format_f32(float value, char[MAX_FLOAT_LEN]* out) => (String)(*out)[:fx_json_format_f32(value, out)];

// ----------------------------------------------------------------- writer

<*
 JSON text or CBOR written a value at a time into memory of its own. It
 points at itself: init it where it stays.
*>
struct Writer
{
	Buffer buffer;
	CWriter c;
}

fn void Writer.init(&self, char format = FORMAT_JSON, char indent = 0, bool use_tabs = false, bool escape_unicode = false, char non_finite = NON_FINITE_NULL, ushort line_width = 80)
{
	WriterOptions o = { format, indent, use_tabs ? 1 : 0, escape_unicode ? 1 : 0, non_finite, line_width };
	fx_json_buffer_init(&self.buffer, &heap_realloc, null);
	fx_json_writer_init(&self.c, &self.buffer.sink, &o);
}

fn void Writer.free(&self) => fx_json_buffer_free(&self.buffer);

fn char[] Writer.written(&self) => self.buffer.sink.buffer[:self.buffer.sink.end];

fn void? Writer.begin_object(&self) => check(fx_json_write_begin_object(&self.c));
fn void? Writer.end_object(&self) => check(fx_json_write_end_object(&self.c));
fn void? Writer.begin_array(&self) => check(fx_json_write_begin_array(&self.c));
fn void? Writer.end_array(&self) => check(fx_json_write_end_array(&self.c));
fn void? Writer.key(&self, String name) => check(fx_json_write_key(&self.c, name.ptr, name.len));
fn void? Writer.write_null(&self) => check(fx_json_write_null(&self.c));
fn void? Writer.write_bool(&self, bool value) => check(fx_json_write_bool(&self.c, value));
fn void? Writer.write_string(&self, String text) => check(fx_json_write_string(&self.c, text.ptr, text.len));
fn void? Writer.begin_string(&self) => check(fx_json_write_begin_string(&self.c));
fn void? Writer.write_string_part(&self, char[] part) => check(fx_json_write_string_part(&self.c, part.ptr, part.len));
fn void? Writer.end_string(&self) => check(fx_json_write_end_string(&self.c));
fn void? Writer.write_i64(&self, long value) => check(fx_json_write_i64(&self.c, value));
fn void? Writer.write_u64(&self, ulong value) => check(fx_json_write_u64(&self.c, value));
fn void? Writer.write_f64(&self, double value) => check(fx_json_write_f64(&self.c, value));
fn void? Writer.write_f32(&self, float value) => check(fx_json_write_f32(&self.c, value));
fn void? Writer.write_f16(&self, ushort bits) => check(fx_json_write_f16(&self.c, bits));

fn void? Writer.write_i128(&self, int128 value)
{
	uint128 magnitude = value < 0 ? (uint128)0 - (uint128)value : (uint128)value;
	return check(fx_json_write_int128(&self.c, value < 0, (ulong)magnitude, (ulong)(magnitude >> 64)));
}

<*
 A number's text from a reader: as written if that is JSON, converted if not.
*>
fn void? Writer.write_number(&self, String text) => check(fx_json_write_number(&self.c, text.ptr, text.len));

<*
 Lay `input` out again without a tree - compact, indented, as CBOR - into
 memory the caller frees with libc::free.
*>
fn char[]? reformat(char[] input, char syntax = SYNTAX_JSON, char from = FORMAT_AUTO, char to = FORMAT_JSON, char indent = 0, Diagnostics* diagnostics = null)
{
	ReaderOptions read = { syntax, from, 512, diagnostics };
	WriterOptions write = { to, indent, 0, 0, NON_FINITE_NULL, 80 };
	Buffer b;
	fx_json_buffer_init(&b, &heap_realloc, null);
	CInt status = fx_json_reformat(input.ptr, input.len, &read, &write, &b.sink, &heap_realloc, null);
	if (status != 0)
	{
		fx_json_buffer_free(&b);
		return status_fault(status)~;
	}
	return b.sink.buffer[:b.sink.end];
}
