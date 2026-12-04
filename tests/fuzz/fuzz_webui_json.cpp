// libFuzzer harness for the web UI's JSON reader (llm-wiki/webui.md, invariant 12).
//
// Target: ParseJson. A request body, an agent frame and a preferences file all arrive as bytes a caller did not
// write, and the reader's limits, UTF-8 validation, escape handling and duplicate-key rule are exactly the parts
// that must hold on arbitrary input. The harness also round-trips whatever it accepts: a parsed value written back
// with the writer must parse again, which is the property the routes rely on.
//
// Built and run by build.py --run-fuzz; see llm-wiki/fuzzing.md.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "frontend/webui/webui_json.h"

namespace {

using ce::frontend::webui::JsonKind;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonParseResult;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::JsonWriter;
using ce::frontend::webui::ParseJson;

// Writes a parsed value back so the harness can prove the round trip.
void Emit(JsonWriter& writer, const JsonValue& value) {
    switch (value.kind) {
        case JsonKind::Null:
            writer.Null();
            break;
        case JsonKind::Bool:
            writer.Bool(value.boolean);
            break;
        case JsonKind::Number:
            writer.RawNumber(value.text);
            break;
        case JsonKind::String:
            writer.String(value.text);
            break;
        case JsonKind::Array:
            writer.BeginArray();
            for (const JsonValue& item : value.items)
                Emit(writer, item);
            writer.EndArray();
            break;
        case JsonKind::Object:
            writer.BeginObject();
            for (const auto& member : value.members) {
                writer.Key(member.first);
                Emit(writer, member.second);
            }
            writer.EndObject();
            break;
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    JsonLimits limits;
    // Stay well under the production cap for speed; the cap itself is pinned by the unit tests.
    limits.max_bytes = 8 * 1024;
    limits.max_depth = 16;
    limits.max_values = 1024;
    limits.max_string_bytes = 4 * 1024;

    JsonValue value;
    const JsonParseResult parsed = ParseJson(text, value, limits);
    if (!parsed.ok()) {
        // A rejection must carry a message and an offset inside the input.
        if (ce::frontend::webui::JsonParseErrorMessage(parsed.error) == nullptr || parsed.offset > size)
            __builtin_trap();
        return 0;
    }
    if (parsed.offset > size)
        __builtin_trap();

    JsonWriter writer(256);
    Emit(writer, value);
    if (!writer.complete())
        __builtin_trap();
    JsonValue again;
    if (!ParseJson(writer.str(), again, limits).ok())
        __builtin_trap();
    return 0;
}
