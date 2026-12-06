// SPDX-License-Identifier: CC0-1.0
using System.Runtime.InteropServices;
using System.Text;
using static Fluxion.Json.Native;

namespace Fluxion.Json;

public enum JsonSyntax : byte { Json, Jsonc, Json5 }
public enum JsonFormat : byte { Json, Cbor, Auto }
public enum JsonKind : byte { ObjectBegin, ObjectEnd, ArrayBegin, ArrayEnd, Key, String, Number, Bool, Null, End }
public enum JsonNonFinite : byte { Null, Literal, Fail }
public enum JsonStatus { Ok, SyntaxError, TooDeep, OutOfMemory, WriteFailed, NonFiniteNumber }

/// <summary>What the C core refused, and for reading, where and why as a person reads it.</summary>
public sealed class JsonException(JsonStatus status, string message) : Exception(message)
{
    public JsonStatus Status { get; } = status;
}

/// <summary>JSON text (strict, JSONC or JSON5) or CBOR, a token at a time, as the Zig library reads it.</summary>
public sealed unsafe class JsonReader : IDisposable
{
    private byte* input;
    private void* reader;
    private fxjs_diagnostics* diagnostics;
    private fxjs_token token;

    public JsonReader(ReadOnlySpan<byte> json, JsonSyntax syntax = JsonSyntax.Json, JsonFormat format = JsonFormat.Auto, int maxDepth = 512, string? file = null)
    {
        // The reader keeps pointing into its input: a copy of its own.
        input = (byte*)NativeMemory.Alloc((nuint)Math.Max(json.Length, 1));
        json.CopyTo(new Span<byte>(input, json.Length));
        diagnostics = (fxjs_diagnostics*)NativeMemory.AllocZeroed((nuint)sizeof(fxjs_diagnostics));
        if (file != null)
        {
            var name = Encoding.UTF8.GetBytes(file);
            diagnostics->file_len = (ushort)Math.Min(name.Length, 240);
            name.AsSpan(0, diagnostics->file_len).CopyTo(new Span<byte>(diagnostics->file_buf, 240));
        }
        reader = NativeMemory.Alloc(fxjs_reader_size());
        var options = new fxjs_reader_options { syntax = (byte)syntax, format = (byte)format, max_depth = (ushort)Math.Min(maxDepth, MaxDepthLimit), diagnostics = diagnostics };
        fxjs_reader_init(reader, input, (nuint)json.Length, &options, Heap, null);
    }

    public JsonReader(string json, JsonSyntax syntax = JsonSyntax.Json) : this(Encoding.UTF8.GetBytes(json), syntax) { }

    /// <summary>Take the next token: false after the last one.</summary>
    public bool Next()
    {
        fixed (fxjs_token* t = &token) Check(fxjs_reader_next(reader, t));
        return Kind != JsonKind.End;
    }

    /// <summary>The next token's kind, without taking it.</summary>
    public JsonKind Peek()
    {
        byte kind;
        Check(fxjs_reader_peek(reader, &kind));
        return (JsonKind)kind;
    }

    /// <summary>Pass over the next value, however deep.</summary>
    public void Skip() => Check(fxjs_reader_skip(reader));

    public JsonKind Kind => (JsonKind)token.kind;
    public bool Bool => token.boolean != 0;
    /// <summary>A key's or string's text with escapes decoded, a number's as written. Valid until the next call.</summary>
    public ReadOnlySpan<byte> Utf8 => new(token.text, (int)token.length);
    public string Text => Encoding.UTF8.GetString(Utf8);
    public double Double => FluxionJson.ParseDouble(Utf8) ?? double.NaN;
    public long? Int64 => FluxionJson.ParseInt64(Utf8);

    /// <summary>Where the last token begins: a byte offset into the input.</summary>
    public long TokenStart => (long)((fxjs_reader_head*)reader)->token_start;

    public (uint Line, uint Column) Location
    {
        get
        {
            uint line, column;
            fxjs_reader_location(reader, &line, &column);
            return (line, column);
        }
    }

    private void Check(int status)
    {
        if (status == 0) return;
        var text = new byte[MaxDiagnosticsText];
        nuint n;
        fixed (byte* p = text) n = fxjs_diagnostics_format(diagnostics, p);
        throw new JsonException((JsonStatus)status, Encoding.UTF8.GetString(text, 0, (int)n));
    }

    public void Dispose()
    {
        if (reader == null) return;
        fxjs_reader_free(reader);
        NativeMemory.Free(reader);
        NativeMemory.Free(diagnostics);
        NativeMemory.Free(input);
        reader = null;
        GC.SuppressFinalize(this);
    }

    ~JsonReader() => Dispose();
}

/// <summary>JSON text or CBOR written a value at a time, byte for byte as the Zig library writes it.</summary>
public sealed unsafe class JsonWriter : IDisposable
{
    private fxjs_buffer* buffer;
    private void* writer;

    public JsonWriter(JsonFormat format = JsonFormat.Json, int indent = 0, bool useTabs = false, bool escapeUnicode = false, JsonNonFinite nonFinite = JsonNonFinite.Null, int lineWidth = 80)
    {
        buffer = (fxjs_buffer*)NativeMemory.Alloc((nuint)sizeof(fxjs_buffer));
        fxjs_buffer_init(buffer, Heap, null);
        writer = NativeMemory.Alloc(fxjs_writer_size());
        var options = new fxjs_writer_options
        {
            format = (byte)format, indent = (byte)indent, use_tabs = (byte)(useTabs ? 1 : 0),
            escape_unicode = (byte)(escapeUnicode ? 1 : 0), non_finite = (byte)nonFinite, line_width = (ushort)lineWidth,
        };
        fxjs_writer_init(writer, &buffer->sink, &options);
    }

    /// <summary>What has been written so far.</summary>
    public ReadOnlySpan<byte> Written => new(buffer->sink.buffer, (int)buffer->sink.end);
    public override string ToString() => Encoding.UTF8.GetString(Written);

    public JsonWriter BeginObject() => Check(fxjs_write_begin_object(writer));
    public JsonWriter EndObject() => Check(fxjs_write_end_object(writer));
    public JsonWriter BeginArray() => Check(fxjs_write_begin_array(writer));
    public JsonWriter EndArray() => Check(fxjs_write_end_array(writer));
    public JsonWriter Null() => Check(fxjs_write_null(writer));
    public JsonWriter Bool(bool value) => Check(fxjs_write_bool(writer, value));
    public JsonWriter Int(long value) => Check(fxjs_write_i64(writer, value));
    public JsonWriter UInt(ulong value) => Check(fxjs_write_u64(writer, value));
    public JsonWriter Double(double value) => Check(fxjs_write_f64(writer, value));
    public JsonWriter Float(float value) => Check(fxjs_write_f32(writer, value));
    public JsonWriter Half(Half value) => Check(fxjs_write_f16(writer, BitConverter.HalfToUInt16Bits(value)));
    public JsonWriter BeginString() => Check(fxjs_write_begin_string(writer));
    public JsonWriter EndString() => Check(fxjs_write_end_string(writer));

    public JsonWriter Int128(Int128 value)
    {
        var magnitude = value < 0 ? (UInt128)(-(value + 1)) + 1 : (UInt128)value;
        return Check(fxjs_write_int128(writer, value < 0, (ulong)magnitude, (ulong)(magnitude >> 64)));
    }

    public JsonWriter Key(string name) => Utf8(name, &fxjs_write_key);
    public JsonWriter String(string text) => Utf8(text, &fxjs_write_string);
    /// <summary>A number's text from a reader: as written if that is JSON, converted if not.</summary>
    public JsonWriter Number(string text) => Utf8(text, &fxjs_write_number);

    /// <summary>A part of a string begun with BeginString; it may end inside a character.</summary>
    public JsonWriter StringPart(ReadOnlySpan<byte> part)
    {
        fixed (byte* p = part) return Check(fxjs_write_string_part(writer, p, (nuint)part.Length));
    }

    private JsonWriter Utf8(string text, delegate*<void*, byte*, nuint, int> call)
    {
        var bytes = Encoding.UTF8.GetBytes(text);
        fixed (byte* p = bytes) return Check(call(writer, p, (nuint)bytes.Length));
    }

    private JsonWriter Check(int status)
    {
        if (status != 0) throw new JsonException((JsonStatus)status, ((JsonStatus)status).ToString());
        return this;
    }

    public void Dispose()
    {
        if (writer == null) return;
        NativeMemory.Free(writer);
        fxjs_buffer_free(buffer);
        NativeMemory.Free(buffer);
        writer = null;
        GC.SuppressFinalize(this);
    }

    ~JsonWriter() => Dispose();
}

public static unsafe class FluxionJson
{
    public static uint AbiVersion => fxjs_abi_version();

    /// <summary>Whether the bytes are one value and nothing more.</summary>
    public static bool Valid(ReadOnlySpan<byte> json, JsonSyntax syntax = JsonSyntax.Json, JsonFormat format = JsonFormat.Auto, int maxDepth = 512)
    {
        void* frames = NativeMemory.Alloc((nuint)MaxDepthLimit, 32);
        try
        {
            fixed (byte* p = json) return fxjs_valid(p, (nuint)json.Length, (byte)syntax, (byte)format, (ushort)Math.Min(maxDepth, MaxDepthLimit), frames);
        }
        finally { NativeMemory.Free(frames); }
    }

    /// <summary>Lay JSON or CBOR out again - compact, indented, as CBOR - without a tree.</summary>
    public static byte[] Reformat(ReadOnlySpan<byte> json, JsonSyntax syntax = JsonSyntax.Json, JsonFormat to = JsonFormat.Json, int indent = 0)
    {
        var diagnostics = new fxjs_diagnostics();
        var read = new fxjs_reader_options { syntax = (byte)syntax, format = (byte)JsonFormat.Auto, max_depth = 512, diagnostics = &diagnostics };
        var write = new fxjs_writer_options { format = (byte)to, indent = (byte)indent, line_width = 80 };
        fxjs_buffer b;
        fxjs_buffer_init(&b, Heap, null);
        try
        {
            int status;
            fixed (byte* p = json) status = fxjs_reformat(p, (nuint)json.Length, &read, &write, &b.sink, Heap, null);
            if (status != 0)
            {
                var text = new byte[MaxDiagnosticsText];
                nuint n;
                fixed (byte* t = text) n = fxjs_diagnostics_format(&diagnostics, t);
                throw new JsonException((JsonStatus)status, Encoding.UTF8.GetString(text, 0, (int)n));
            }
            return new ReadOnlySpan<byte>(b.sink.buffer, (int)b.sink.end).ToArray();
        }
        finally { fxjs_buffer_free(&b); }
    }

    /// <summary>The shortest text that reads back as the value, laid out as JavaScript does (a whole number keeps ".0").</summary>
    public static string FormatDouble(double value)
    {
        byte* buf = stackalloc byte[MaxFloatLen];
        return Encoding.ASCII.GetString(buf, (int)fxjs_format_f64(value, buf));
    }

    public static string FormatSingle(float value)
    {
        byte* buf = stackalloc byte[MaxFloatLen];
        return Encoding.ASCII.GetString(buf, (int)fxjs_format_f32(value, buf));
    }

    /// <summary>A number's text in any JSON or JSON5 spelling as the nearest double; null if it is not one.</summary>
    public static double? ParseDouble(ReadOnlySpan<byte> text)
    {
        double v;
        fixed (byte* p = text) return fxjs_number_to_f64(p, (nuint)text.Length, &v) ? v : null;
    }

    public static float? ParseSingle(ReadOnlySpan<byte> text)
    {
        float v;
        fixed (byte* p = text) return fxjs_number_to_f32(p, (nuint)text.Length, &v) ? v : null;
    }

    /// <summary>As an integer, if it is a whole number that fits: 3, 3.0 and 3e2 are.</summary>
    public static long? ParseInt64(ReadOnlySpan<byte> text)
    {
        long v;
        fixed (byte* p = text) return fxjs_number_to_i64(p, (nuint)text.Length, &v) ? v : null;
    }

    public static ulong? ParseUInt64(ReadOnlySpan<byte> text)
    {
        ulong v;
        fixed (byte* p = text) return fxjs_number_to_u64(p, (nuint)text.Length, &v) ? v : null;
    }

    public static bool IsInteger(ReadOnlySpan<byte> text)
    {
        fixed (byte* p = text) return fxjs_number_is_integer(p, (nuint)text.Length);
    }
}
