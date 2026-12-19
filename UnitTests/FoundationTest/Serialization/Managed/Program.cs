// SPDX-License-Identifier: MIT OR Apache-2.0
// The C# binding against what the Zig library reads and writes. Run with
// `zig build test-managed`.
using System.Text;
using Fluxion.Json;

static class Program
{
    static int checks;

    static void Check(bool condition, string what)
    {
        checks++;
        if (!condition) throw new Exception("check failed: " + what);
    }

    static void Expect(JsonStatus status, Action action, string what, string? message = null)
    {
        try { action(); }
        catch (JsonException e)
        {
            Check(e.Status == status, $"{what}: {e.Status} != {status}");
            if (message != null) Check(e.Message == message, $"{what}: {e.Message}");
            return;
        }
        throw new Exception($"expected {status}: {what}");
    }

    static void Main()
    {
        Check(FluxionJson.AbiVersion == 1, "abi version");

        // Tokens, JSON5.
        using (var r = new JsonReader("{name: 'Ada', \"tags\": [0x1F, +1.5, true, null,], // trailing\n}", JsonSyntax.Json5))
        {
            var seen = new StringBuilder();
            while (r.Next())
            {
                seen.Append(r.Kind).Append(' ');
                if (r.Kind is JsonKind.Key or JsonKind.String or JsonKind.Number) seen.Append(r.Text).Append(' ');
            }
            Check(seen.ToString() == "ObjectBegin Key name String Ada Key tags ArrayBegin Number 0x1F Number +1.5 Bool Null ArrayEnd ObjectEnd ", seen.ToString());
        }

        // CBOR: {"a": [1, -2, 1.5, h'fbff']} after the self-described tag.
        using (var r = new JsonReader(Convert.FromHexString("d9d9f7a161618401" + "21f93e0042fbff")))
        {
            Check(r.Peek() == JsonKind.ObjectBegin && r.Next(), "map");
            Check(r.Next() && r.Text == "a", "key");
            r.Next();
            Check(r.Next() && r.Int64 == 1, "1");
            Check(r.Next() && r.Text == "-2", "-2");
            Check(r.Next() && r.Double == 1.5, "1.5");
            Check(r.Next() && r.Text == "-_8", "base64url");
        }

        // Skip, location.
        using (var r = new JsonReader("{\"skip\": {\"deep\": [1, {\"x\": \"\\n\"}]},\n \"keep\": 7}"))
        {
            r.Next();
            r.Next();
            r.Skip();
            Check(r.Next() && r.Text == "keep" && r.Location == (2u, 2u) && r.TokenStart == 38, "after skip");
        }

        // Mistakes, said as the Zig library says them.
        using (var r = new JsonReader(Encoding.UTF8.GetBytes("[01]"), file: "settings.json"))
        {
            r.Next();
            Expect(JsonStatus.SyntaxError, () => r.Next(), "leading zero",
                "settings.json:1:2: JSON numbers cannot have leading zeros: write 1\n    [01]\n     ^");
        }
        using (var r = new JsonReader(Encoding.UTF8.GetBytes("[[[1]]]"), maxDepth: 2))
        {
            r.Next();
            r.Next();
            Expect(JsonStatus.TooDeep, () => r.Next(), "too deep");
        }
        Check(FluxionJson.Valid("[1, 2]"u8) && !FluxionJson.Valid("[1, 2,]"u8) && FluxionJson.Valid("[1, 2,]"u8, JsonSyntax.Jsonc), "valid");

        // Writing, indented.
        using (var w = new JsonWriter(indent: 2))
        {
            w.BeginObject().Key("name").String("Ada").Key("pos").BeginArray()
                .Double(1.5).Float(0.1f).Int(-7).Int128(Int128.MinValue).EndArray()
                .Key("note").BeginString().StringPart([(byte)'c', (byte)'a', (byte)'f', 0xC3]).StringPart([0xA9]).EndString()
                .EndObject();
            Check(w.ToString() == "{\n  \"name\": \"Ada\",\n  \"pos\": [1.5, 0.1, -7, -170141183460469231731687303715884105728],\n  \"note\": \"café\"\n}", w.ToString());
        }

        // CBOR, and back.
        using (var w = new JsonWriter(JsonFormat.Cbor))
        {
            w.BeginArray().UInt(1000).Double(1.1).Half((Half)1.5).Null().EndArray();
            Check(Convert.ToHexString(w.Written).ToLowerInvariant() == "d9d9f79f1903e8fb3ff199999999999af93e00f6ff", "cbor");
            Check(Encoding.UTF8.GetString(FluxionJson.Reformat(w.Written)) == "[1000,1.1,1.5,null]", "reformat");
        }
        Check(Encoding.UTF8.GetString(FluxionJson.Reformat("{a: [1, 2,],}"u8, JsonSyntax.Json5, indent: 2)) == "{ \"a\": [1, 2] }", "reformat JSON5");
        Expect(JsonStatus.SyntaxError, () => FluxionJson.Reformat("[1,"u8), "reformat refuses",
            "line 1, column 4: the text ends before the array opened at line 1, column 1 is closed\n    [1,\n       ^");
        using (var w = new JsonWriter(nonFinite: JsonNonFinite.Fail))
            Expect(JsonStatus.NonFiniteNumber, () => w.Double(double.PositiveInfinity), "non-finite");

        // Numbers both ways.
        Check(FluxionJson.FormatDouble(0.1 + 0.2) == "0.30000000000000004", "0.1 + 0.2");
        Check(FluxionJson.FormatDouble(1e21) == "1e+21" && FluxionJson.FormatDouble(100) == "100.0", "layout");
        Check(FluxionJson.FormatSingle(0.1f) == "0.1", "f32");
        Check(FluxionJson.ParseDouble("0x1F"u8) == 31 && FluxionJson.ParseDouble("1e"u8) == null, "parse double");
        Check(FluxionJson.ParseSingle("1.5"u8) == 1.5f, "parse single");
        Check(FluxionJson.ParseInt64("3e2"u8) == 300 && FluxionJson.ParseInt64("3.5"u8) == null, "parse int");
        Check(FluxionJson.ParseUInt64("18446744073709551615"u8) == ulong.MaxValue, "u64 max");
        Check(FluxionJson.IsInteger("-0x10"u8) && !FluxionJson.IsInteger("1e3"u8), "is integer");

        Console.WriteLine($"Fluxion.Json: {checks} checks passed");
    }
}
