// SPDX-License-Identifier: MIT OR Apache-2.0
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Fluxion.Json;

/// <summary>Code/Foundation/Serialization/fluxion_json.h, as much of it as the binding uses.</summary>
internal static unsafe partial class Native
{
    private const string Lib = "fluxion_json";

    internal const int MaxFloatLen = 64;
    internal const int MaxDiagnosticsText = 1200;
    internal const int MaxDepthLimit = 1024;

    [StructLayout(LayoutKind.Sequential)]
    internal struct fx_json_diagnostics
    {
        internal uint line;
        internal uint column;
        internal nuint offset;
        internal byte binary;
        internal ushort message_len;
        internal ushort path_len;
        internal ushort file_len;
        internal ushort snippet_len;
        internal ushort caret;
        internal fixed byte message_buf[240];
        internal fixed byte path_buf[240];
        internal fixed byte file_buf[240];
        internal fixed byte snippet_buf[120];
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct fx_json_reader_options
    {
        internal byte syntax;
        internal byte format;
        internal ushort max_depth;
        internal fx_json_diagnostics* diagnostics;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct fx_json_token
    {
        internal byte* text;
        internal nuint length;
        internal byte kind;
        internal byte boolean;
    }

    /// <summary>The first fields of fx_json_reader, which a binding may read; the rest is the C core's.</summary>
    [StructLayout(LayoutKind.Sequential)]
    internal struct fx_json_reader_head
    {
        internal byte* input;
        internal nuint length;
        internal nuint pos;
        internal nuint token_start;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct fx_json_sink
    {
        internal byte* buffer;
        internal nuint end;
        internal nuint capacity;
        internal delegate* unmanaged[Cdecl]<fx_json_sink*, byte*, nuint, int> write;
        internal void* context;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct fx_json_buffer
    {
        internal fx_json_sink sink;
        internal delegate* unmanaged[Cdecl]<void*, void*, nuint, nuint, void*> realloc_fn;
        internal void* context;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct fx_json_writer_options
    {
        internal byte format;
        internal byte indent;
        internal byte use_tabs;
        internal byte escape_unicode;
        internal byte non_finite;
        internal ushort line_width;
    }

    /// <summary>Blocks for the C core, from the C heap.</summary>
    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    internal static void* Realloc(void* context, void* ptr, nuint oldSize, nuint newSize)
    {
        if (newSize == 0)
        {
            NativeMemory.Free(ptr);
            return null;
        }
        return NativeMemory.Realloc(ptr, newSize);
    }

    internal static delegate* unmanaged[Cdecl]<void*, void*, nuint, nuint, void*> Heap => &Realloc;

    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial uint fx_json_abi_version();
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial nuint fx_json_reader_size();
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial nuint fx_json_writer_size();

    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial nuint fx_json_diagnostics_format(fx_json_diagnostics* d, byte* output);

    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial void fx_json_reader_init(void* r, byte* input, nuint length, fx_json_reader_options* options, delegate* unmanaged[Cdecl]<void*, void*, nuint, nuint, void*> realloc, void* context);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial void fx_json_reader_free(void* r);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_reader_next(void* r, fx_json_token* token);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_reader_peek(void* r, byte* kind);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_reader_skip(void* r);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial void fx_json_reader_location(void* r, uint* line, uint* column);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])][return: MarshalAs(UnmanagedType.U1)] internal static partial bool fx_json_valid(byte* input, nuint length, byte syntax, byte format, ushort maxDepth, void* frames);

    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])][return: MarshalAs(UnmanagedType.U1)] internal static partial bool fx_json_number_is_integer(byte* text, nuint length);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])][return: MarshalAs(UnmanagedType.U1)] internal static partial bool fx_json_number_is_json(byte* text, nuint length);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])][return: MarshalAs(UnmanagedType.U1)] internal static partial bool fx_json_number_to_f64(byte* text, nuint length, double* value);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])][return: MarshalAs(UnmanagedType.U1)] internal static partial bool fx_json_number_to_f32(byte* text, nuint length, float* value);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])][return: MarshalAs(UnmanagedType.U1)] internal static partial bool fx_json_number_to_i64(byte* text, nuint length, long* value);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])][return: MarshalAs(UnmanagedType.U1)] internal static partial bool fx_json_number_to_u64(byte* text, nuint length, ulong* value);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial nuint fx_json_format_f64(double value, byte* output);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial nuint fx_json_format_f32(float value, byte* output);

    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial void fx_json_buffer_init(fx_json_buffer* b, delegate* unmanaged[Cdecl]<void*, void*, nuint, nuint, void*> realloc, void* context);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial void fx_json_buffer_free(fx_json_buffer* b);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial void fx_json_writer_init(void* w, fx_json_sink* sink, fx_json_writer_options* options);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_begin_object(void* w);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_end_object(void* w);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_begin_array(void* w);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_end_array(void* w);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_key(void* w, byte* name, nuint length);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_null(void* w);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_bool(void* w, [MarshalAs(UnmanagedType.U1)] bool value);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_string(void* w, byte* text, nuint length);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_begin_string(void* w);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_string_part(void* w, byte* part, nuint length);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_end_string(void* w);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_i64(void* w, long value);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_u64(void* w, ulong value);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_int128(void* w, [MarshalAs(UnmanagedType.U1)] bool negative, ulong lo, ulong hi);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_f64(void* w, double value);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_f32(void* w, float value);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_f16(void* w, ushort bits);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_write_number(void* w, byte* text, nuint length);
    [LibraryImport(Lib)][UnmanagedCallConv(CallConvs = [typeof(CallConvCdecl)])] internal static partial int fx_json_reformat(byte* input, nuint length, fx_json_reader_options* read, fx_json_writer_options* write, fx_json_sink* sink, delegate* unmanaged[Cdecl]<void*, void*, nuint, nuint, void*> realloc, void* context);
}
