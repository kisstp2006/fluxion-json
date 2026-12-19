// SPDX-License-Identifier: MIT OR Apache-2.0
// The C# binding against System.Text.Json, on a scene of 10,000 entities shaped as the Fluxion engine writes one:
// every token read, the document parsed as a JsonDocument (what the engine's scene reader stands on) and walked, and
// the scene written. The best of seven runs, in nanoseconds an entity.
// `dotnet run -c Release`, and `dotnet publish -c Release -r win-x64 -p:PublishAot=true` for NativeAOT.
using System.Buffers;
using System.Diagnostics;
using System.Runtime.CompilerServices;
using System.Text.Json;
using Fluxion.Json;

const int Entities = 10_000, Runs = 7;
var scene = Scene(Entities);
var tokens = Tokens(scene);
Console.WriteLine($"a scene of {Entities} entities, {scene.Length / Entities} bytes and {tokens.Count / Entities} tokens each, "
                  + (RuntimeFeature.IsDynamicCodeSupported ? "on the JIT" : "under NativeAOT"));
double kept = 0;
Report("every token read, fluxion-json:", () => kept += ReadFluxion(scene));
Report("every token read, Utf8JsonReader:", () => kept += ReadSystem(scene));
Report("parsed, JsonDocument:", () =>
{
    using var document = JsonDocument.Parse(scene);
    kept += document.RootElement.ValueKind == JsonValueKind.Object ? 1 : 0;
});
Report("parsed and walked, JsonDocument:", () =>
{
    using var document = JsonDocument.Parse(scene);
    kept += Walk(document.RootElement);
});
Report("written, fluxion-json:", () => kept += WriteFluxion(tokens));
Report("written, Utf8JsonWriter:", () => kept += WriteSystem(tokens));
Console.WriteLine($"({kept:E1} read)");

void Report(string what, Action run)
{
    var best = double.MaxValue;
    for (var round = 0; round <= Runs; round++)
    {
        var began = Stopwatch.GetTimestamp();
        run();
        // The first round warms up.
        if (round > 0) best = Math.Min(best, Stopwatch.GetElapsedTime(began).TotalNanoseconds / Entities);
    }
    Console.WriteLine($"{what,-36}{best,9:F1} ns an entity");
}

static double ReadFluxion(byte[] json)
{
    using var reader = new JsonReader(json);
    double sum = 0;
    while (reader.Next())
    {
        sum += reader.Kind switch
        {
            JsonKind.Number => reader.Double,
            JsonKind.String or JsonKind.Key => reader.Utf8.Length,
            JsonKind.Bool => reader.Bool ? 1 : 0,
            _ => 0,
        };
    }
    return sum;
}

static double ReadSystem(byte[] json)
{
    var reader = new Utf8JsonReader(json);
    double sum = 0;
    while (reader.Read())
    {
        sum += reader.TokenType switch
        {
            JsonTokenType.Number => reader.GetDouble(),
            JsonTokenType.String or JsonTokenType.PropertyName => reader.ValueSpan.Length,
            JsonTokenType.True => 1,
            _ => 0,
        };
    }
    return sum;
}

// As the scene reader takes a document: each member by name, numbers as doubles, text as strings.
static double Walk(JsonElement element)
{
    switch (element.ValueKind)
    {
        case JsonValueKind.Object:
            double members = 0;
            foreach (var member in element.EnumerateObject()) members += member.Name.Length + Walk(member.Value);
            return members;
        case JsonValueKind.Array:
            double items = 0;
            foreach (var item in element.EnumerateArray()) items += Walk(item);
            return items;
        case JsonValueKind.Number:
            return element.GetDouble();
        case JsonValueKind.String:
            return element.GetString()!.Length;
        case JsonValueKind.True:
            return 1;
        default:
            return 0;
    }
}

static double WriteFluxion(List<Token> tokens)
{
    using var writer = new JsonWriter(indent: 2);
    foreach (var token in tokens)
    {
        switch (token.Kind)
        {
            case JsonTokenType.StartObject: writer.BeginObject(); break;
            case JsonTokenType.EndObject: writer.EndObject(); break;
            case JsonTokenType.StartArray: writer.BeginArray(); break;
            case JsonTokenType.EndArray: writer.EndArray(); break;
            case JsonTokenType.PropertyName: writer.Key(token.Text!); break;
            case JsonTokenType.String: writer.String(token.Text!); break;
            case JsonTokenType.Number: writer.Double(token.Number); break;
            case JsonTokenType.True or JsonTokenType.False: writer.Bool(token.Kind == JsonTokenType.True); break;
            default: writer.Null(); break;
        }
    }
    return writer.Written.Length;
}

static double WriteSystem(List<Token> tokens)
{
    var buffer = new ArrayBufferWriter<byte>();
    using (var writer = new Utf8JsonWriter(buffer, new JsonWriterOptions { Indented = true }))
    {
        foreach (var token in tokens)
        {
            switch (token.Kind)
            {
                case JsonTokenType.StartObject: writer.WriteStartObject(); break;
                case JsonTokenType.EndObject: writer.WriteEndObject(); break;
                case JsonTokenType.StartArray: writer.WriteStartArray(); break;
                case JsonTokenType.EndArray: writer.WriteEndArray(); break;
                case JsonTokenType.PropertyName: writer.WritePropertyName(token.Text!); break;
                case JsonTokenType.String: writer.WriteStringValue(token.Text!); break;
                case JsonTokenType.Number: writer.WriteNumberValue(token.Number); break;
                case JsonTokenType.True or JsonTokenType.False: writer.WriteBooleanValue(token.Kind == JsonTokenType.True); break;
                default: writer.WriteNullValue(); break;
            }
        }
    }
    return buffer.WrittenCount;
}

// The scene's tokens, which both writers are given alike, as a scene writer gives them: keys and text as strings.
static List<Token> Tokens(byte[] json)
{
    var tokens = new List<Token>();
    var reader = new Utf8JsonReader(json);
    while (reader.Read())
    {
        tokens.Add(reader.TokenType switch
        {
            JsonTokenType.PropertyName or JsonTokenType.String => new Token(reader.TokenType, reader.GetString(), 0),
            JsonTokenType.Number => new Token(reader.TokenType, null, reader.GetDouble()),
            _ => new Token(reader.TokenType, null, 0),
        });
    }
    return tokens;
}

// What the engine writes for an entity: its UUID and name, a transform, a sprite, and a script with fields.
static byte[] Scene(int count)
{
    var buffer = new ArrayBufferWriter<byte>();
    using (var json = new Utf8JsonWriter(buffer, new JsonWriterOptions { Indented = true }))
    {
        json.WriteStartObject();
        json.WriteNumber("fluxion_scene", 3);
        json.WriteStartArray("entities");
        for (var index = 0; index < count; index++)
        {
            json.WriteStartObject();
            json.WriteString("uuid", Guid.CreateVersion7().ToString());
            json.WriteString("name", $"crate {index}");
            json.WriteStartObject("Transform2D");
            Numbers(json, "position", index * 16.5, -index * 0.25);
            json.WriteNumber("rotation", index * 0.01);
            Numbers(json, "scale", 1, 1);
            json.WriteEndObject();
            json.WriteStartObject("Sprite");
            json.WriteString("texture", "uid://" + Guid.CreateVersion7());
            Numbers(json, "color", 1, 0.5, 0.25, 1);
            json.WriteBoolean("flip_x", index % 2 == 0);
            json.WriteNumber("layer", index % 4);
            json.WriteEndObject();
            json.WriteStartArray("scripts");
            json.WriteStartObject();
            json.WriteString("type", "Game.Guard");
            json.WriteNumber("health", 100 - index % 7);
            json.WriteNumber("speed", 2.5);
            json.WriteString("target", Guid.CreateVersion7().ToString());
            json.WriteStartArray("patrol");
            for (var point = 0; point < 3; point++)
            {
                json.WriteStartArray();
                json.WriteNumberValue(point * 32.0);
                json.WriteNumberValue(index * 8.0);
                json.WriteEndArray();
            }
            json.WriteEndArray();
            json.WriteEndObject();
            json.WriteEndArray();
            json.WriteEndObject();
        }
        json.WriteEndArray();
        json.WriteEndObject();
    }
    return buffer.WrittenSpan.ToArray();
}

static void Numbers(Utf8JsonWriter json, string name, params ReadOnlySpan<double> numbers)
{
    json.WriteStartArray(name);
    foreach (var number in numbers) json.WriteNumberValue(number);
    json.WriteEndArray();
}

internal readonly record struct Token(JsonTokenType Kind, string? Text, double Number);
