// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Tests for the web UI's bounded JSON reader and writer (frontend/webui/webui_json.h). The suite pins the
// error code of every rejection the reader can produce, each limit at its exact boundary, UTF-8 handling,
// escaping round-trips and the writer's misuse latch. No Windows dependency: the parser is text in, text out.

#include <gtest/gtest.h>

#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/webui/webui_json.h"

namespace {

using ce::frontend::webui::EscapeJsonString;
using ce::frontend::webui::IsJsonNumberLiteral;
using ce::frontend::webui::IsValidUtf8;
using ce::frontend::webui::JsonKind;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonParseError;
using ce::frontend::webui::JsonParseErrorMessage;
using ce::frontend::webui::JsonParseResult;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::JsonWriter;
using ce::frontend::webui::ParseJson;

// Byte strings keep invalid UTF-8 and control characters out of ordinary literals.
std::string Bytes(std::initializer_list<int> values) {
    std::string out;
    for (int value : values) {
        out.push_back(static_cast<char>(value));
    }
    return out;
}

JsonValue ParseGood(std::string_view text, const JsonLimits& limits = JsonLimits{}) {
    JsonValue value;
    const JsonParseResult result = ParseJson(text, value, limits);
    EXPECT_TRUE(result.ok()) << "document: " << text << " error: " << JsonParseErrorMessage(result.error)
                             << " offset: " << result.offset;
    return value;
}

void ExpectParseError(std::string_view text, JsonParseError expected, const JsonLimits& limits = JsonLimits{}) {
    JsonValue value;
    const JsonParseResult result = ParseJson(text, value, limits);
    EXPECT_STREQ(JsonParseErrorMessage(result.error), JsonParseErrorMessage(expected))
        << "document: " << text << " offset: " << result.offset;
}

// `count` nested arrays around nothing: `[[..]]`.
std::string NestedArrays(size_t count) {
    return std::string(count, '[') + std::string(count, ']');
}

TEST(WebuiJsonRead, ParsesScalarDocuments) {
    EXPECT_EQ(ParseGood("null").kind, JsonKind::Null);
    EXPECT_TRUE(ParseGood("null").IsNull());
    EXPECT_EQ(ParseGood(" true ").kind, JsonKind::Bool);
    EXPECT_TRUE(ParseGood("true").boolean);
    EXPECT_FALSE(ParseGood("false").boolean);
    EXPECT_EQ(ParseGood("\"text\"").kind, JsonKind::String);
    EXPECT_EQ(ParseGood("\"text\"").text, "text");
    EXPECT_EQ(ParseGood("42").number, 42.0);
}

TEST(WebuiJsonRead, ParsesNestedDocumentInOrder) {
    const JsonValue document = ParseGood("{\"b\":[1,{\"c\":null}],\"a\":\"x\"}");
    ASSERT_EQ(document.kind, JsonKind::Object);
    ASSERT_EQ(document.members.size(), 2u);
    EXPECT_EQ(document.members[0].first, "b");
    EXPECT_EQ(document.members[1].first, "a");
    const JsonValue* list = document.Member("b");
    ASSERT_NE(list, nullptr);
    ASSERT_EQ(list->kind, JsonKind::Array);
    ASSERT_EQ(list->items.size(), 2u);
    EXPECT_EQ(list->items[0].number, 1.0);
    ASSERT_EQ(list->items[1].members.size(), 1u);
    EXPECT_EQ(list->items[1].members[0].first, "c");
    EXPECT_EQ(list->items[1].members[0].second.kind, JsonKind::Null);
    EXPECT_EQ(document.Member("a")->text, "x");
}

TEST(WebuiJsonRead, ReportsEmptyDocument) {
    ExpectParseError("", JsonParseError::Empty);
    ExpectParseError("   ", JsonParseError::Empty);
    ExpectParseError(" \t\r\n", JsonParseError::Empty);
    JsonValue value;
    const JsonParseResult result = ParseJson("  ", value, JsonLimits{});
    EXPECT_EQ(result.error, JsonParseError::Empty);
    EXPECT_EQ(result.offset, size_t{2});
}

TEST(WebuiJsonRead, ReportsTruncatedDocument) {
    const char* const documents[] = {"{",          "[",     "\"",  "{\"a\"", "{\"a\":", "[1",  "tru",
                                     "nul",        "\"a\\", "-",   "1.",     "1e",      "\"a", "{\"a\":1,"};
    for (const char* document : documents) {
        SCOPED_TRACE(document);
        ExpectParseError(document, JsonParseError::Truncated);
    }
}

TEST(WebuiJsonRead, ReportsUnexpectedToken) {
    const char* const documents[] = {"[1,]", "{\"a\":1,}", "{\"a\" 1}", "trux", "[}",
                                     "}",    "]",          ",",          "{a:1}"};
    for (const char* document : documents) {
        SCOPED_TRACE(document);
        ExpectParseError(document, JsonParseError::UnexpectedToken);
    }
}

TEST(WebuiJsonRead, ReportsTrailingGarbage) {
    const char* const documents[] = {"1 2", "{}{}", "null null", "\"a\"x", "truefalse", "0x10", "[1] []"};
    for (const char* document : documents) {
        SCOPED_TRACE(document);
        ExpectParseError(document, JsonParseError::TrailingGarbage);
    }
}

TEST(WebuiJsonRead, AppliesDepthLimitAtExactBoundary) {
    JsonLimits limits;
    limits.max_depth = 1;
    EXPECT_EQ(ParseGood("1", limits).kind, JsonKind::Number);
    ExpectParseError("[]", JsonParseError::DepthLimit, limits);
    ExpectParseError("{}", JsonParseError::DepthLimit, limits);

    limits.max_depth = 2;
    EXPECT_EQ(ParseGood("[]", limits).kind, JsonKind::Array);
    EXPECT_EQ(ParseGood("{\"a\":1}", limits).kind, JsonKind::Object);
    ExpectParseError("[[1]]", JsonParseError::DepthLimit, limits);
    ExpectParseError("{\"a\":[1]}", JsonParseError::DepthLimit, limits);

    limits.max_depth = 3;
    EXPECT_EQ(ParseGood("[[1]]", limits).kind, JsonKind::Array);
    ExpectParseError("[[[1]]]", JsonParseError::DepthLimit, limits);
}

TEST(WebuiJsonRead, AppliesTheDefaultDepthLimit) {
    JsonLimits limits;
    EXPECT_EQ(ParseGood(NestedArrays(15), limits).kind, JsonKind::Array);
    ExpectParseError(NestedArrays(16), JsonParseError::DepthLimit, limits);
    ExpectParseError(NestedArrays(17), JsonParseError::DepthLimit, limits);
}

TEST(WebuiJsonRead, AppliesValueLimitIncludingKeys) {
    JsonLimits limits;
    limits.max_values = 3;
    EXPECT_EQ(ParseGood("[1,2]", limits).items.size(), 2u);
    EXPECT_EQ(ParseGood("{\"a\":1}", limits).members.size(), 1u);
    ExpectParseError("[1,2,3]", JsonParseError::ValueLimit, limits);
    ExpectParseError("{\"a\":1,\"b\":2}", JsonParseError::ValueLimit, limits);

    limits.max_values = 1;
    ExpectParseError("{\"a\":1}", JsonParseError::ValueLimit, limits);
    ExpectParseError("[1]", JsonParseError::ValueLimit, limits);
    EXPECT_EQ(ParseGood("1", limits).number, 1.0);

    // Members' keys cost budget too: object, "a", object, "b", 1 is five values.
    limits.max_values = 5;
    EXPECT_EQ(ParseGood("{\"a\":{\"b\":1}}", limits).kind, JsonKind::Object);
    limits.max_values = 4;
    ExpectParseError("{\"a\":{\"b\":1}}", JsonParseError::ValueLimit, limits);
}

TEST(WebuiJsonRead, AppliesStringLimitToDecodedText) {
    JsonLimits limits;
    limits.max_string_bytes = 3;
    EXPECT_EQ(ParseGood("\"abc\"", limits).text, "abc");
    ExpectParseError("\"abcd\"", JsonParseError::StringLimit, limits);
    EXPECT_EQ(ParseGood("{\"abc\":1}", limits).members.size(), 1u);
    ExpectParseError("{\"abcd\":1}", JsonParseError::StringLimit, limits);

    limits.max_string_bytes = 2;
    EXPECT_EQ(ParseGood("\"\\u00e9\"", limits).text, Bytes({0xC3, 0xA9}));
    limits.max_string_bytes = 1;
    ExpectParseError("\"\\u00e9\"", JsonParseError::StringLimit, limits);

    limits.max_string_bytes = 0;
    EXPECT_EQ(ParseGood("\"\"", limits).text, std::string());
    ExpectParseError("\"a\"", JsonParseError::StringLimit, limits);
}

TEST(WebuiJsonRead, AppliesStringLimitToNumberLiterals) {
    JsonLimits limits;
    limits.max_string_bytes = 3;
    EXPECT_EQ(ParseGood("123", limits).text, "123");
    ExpectParseError("1234", JsonParseError::StringLimit, limits);
    ExpectParseError("-1234", JsonParseError::StringLimit, limits);
}

TEST(WebuiJsonRead, AppliesByteLimit) {
    JsonLimits limits;
    limits.max_bytes = 5;
    EXPECT_EQ(ParseGood("12345", limits).text, "12345");
    JsonValue value;
    const JsonParseResult result = ParseJson("123456", value, limits);
    EXPECT_EQ(result.error, JsonParseError::ValueLimit);
    EXPECT_EQ(result.offset, size_t{5});
}

TEST(WebuiJsonRead, ReportsInvalidUtf8InsideAndOutsideStrings) {
    ExpectParseError(Bytes({'"', 0xC3, '"'}), JsonParseError::InvalidUtf8);
    ExpectParseError(Bytes({'"', 0xFF, '"'}), JsonParseError::InvalidUtf8);
    ExpectParseError(Bytes({'"', 0xED, 0xA0, 0x80, '"'}), JsonParseError::InvalidUtf8);
    ExpectParseError(Bytes({'"', 0xC0, 0xAF, '"'}), JsonParseError::InvalidUtf8);
    ExpectParseError(Bytes({'"', 0xF4, 0x90, 0x80, 0x80, '"'}), JsonParseError::InvalidUtf8);
    ExpectParseError(Bytes({0x80}), JsonParseError::InvalidUtf8);
    ExpectParseError(Bytes({'"', 'a', '"', 0x80}), JsonParseError::InvalidUtf8);
    EXPECT_EQ(ParseGood(Bytes({'"', 0xC3, 0xA9, '"'})).text, Bytes({0xC3, 0xA9}));
}

TEST(WebuiJsonRead, IsValidUtf8AcceptsWellFormedSequences) {
    const std::vector<std::string> accepted = {
        "", "plain ascii", Bytes({0x7F}), Bytes({0xC2, 0x80}), Bytes({0xDF, 0xBF}), Bytes({0xE0, 0xA0, 0x80}),
        Bytes({0xED, 0x9F, 0xBF}), Bytes({0xEE, 0x80, 0x80}), Bytes({0xEF, 0xBF, 0xBF}),
        Bytes({0xF0, 0x90, 0x80, 0x80}), Bytes({0xF4, 0x8F, 0xBF, 0xBF}),
    };
    for (const std::string& text : accepted) {
        SCOPED_TRACE(text);
        EXPECT_TRUE(IsValidUtf8(text));
    }
}

TEST(WebuiJsonRead, IsValidUtf8RejectsMalformedSequences) {
    // Bare continuation bytes, overlong forms, UTF-16 surrogates, beyond U+10FFFF and truncated sequences.
    const std::vector<std::string> rejected = {
        Bytes({0x80}), Bytes({0xBF}), Bytes({0xC0, 0xAF}), Bytes({0xC1, 0xBF}), Bytes({0xE0, 0x80, 0xAF}),
        Bytes({0xF0, 0x80, 0x80, 0xAF}), Bytes({0xED, 0xA0, 0x80}), Bytes({0xED, 0xBF, 0xBF}),
        Bytes({0xF4, 0x90, 0x80, 0x80}), Bytes({0xF5, 0x80, 0x80, 0x80}), Bytes({0xFE}), Bytes({0xFF}),
        Bytes({0xC3}), Bytes({0xE2, 0x82}), Bytes({0xF0, 0x9F, 0x98}), Bytes({0xC3, 0x28}),
        Bytes({'a', 0xE2, 0x82, 'b'}),
    };
    for (const std::string& text : rejected) {
        SCOPED_TRACE(text);
        EXPECT_FALSE(IsValidUtf8(text));
    }
}

TEST(WebuiJsonRead, RejectsLoneSurrogateEscapes) {
    ExpectParseError("\"\\ud800\"", JsonParseError::InvalidEscape);
    ExpectParseError("\"\\udfff\"", JsonParseError::InvalidEscape);
    ExpectParseError("\"\\ud800\\u0041\"", JsonParseError::InvalidEscape);
    ExpectParseError("\"\\ud800x\"", JsonParseError::InvalidEscape);
    ExpectParseError("\"\\ude00\\ud83d\"", JsonParseError::InvalidEscape);
    ExpectParseError("\"\\ud83d\\", JsonParseError::Truncated);
}

TEST(WebuiJsonRead, CombinesSurrogatePairsIntoUtf8) {
    EXPECT_EQ(ParseGood("\"\\ud83d\\ude00\"").text, Bytes({0xF0, 0x9F, 0x98, 0x80}));
    EXPECT_EQ(ParseGood("\"\\uD834\\uDD1E\"").text, Bytes({0xF0, 0x9D, 0x84, 0x9E}));
}

TEST(WebuiJsonRead, RejectsInvalidEscapes) {
    ExpectParseError("\"\\q\"", JsonParseError::InvalidEscape);
    ExpectParseError("\"\\x41\"", JsonParseError::InvalidEscape);
    ExpectParseError("\"\\U0041\"", JsonParseError::InvalidEscape);
    ExpectParseError("\"\\u12g4\"", JsonParseError::InvalidEscape);
    ExpectParseError("\"\\u12\"", JsonParseError::InvalidEscape);
    ExpectParseError("\"\\u\"", JsonParseError::InvalidEscape);
    ExpectParseError("\"\\'\"", JsonParseError::InvalidEscape);
}

TEST(WebuiJsonRead, AcceptsEscapedSolidusQuoteBackslashAndShortForms) {
    EXPECT_EQ(ParseGood("\"a\\/b\\\"c\\\\d\"").text, "a/b\"c\\d");
    EXPECT_EQ(ParseGood("\"\\b\\f\\n\\r\\t\"").text, "\b\f\n\r\t");
    EXPECT_EQ(ParseGood("\"\\u0041\\u00e9\"").text, Bytes({'A', 0xC3, 0xA9}));
}

TEST(WebuiJsonRead, RejectsRawControlCharactersInStrings) {
    ExpectParseError(Bytes({'"', 'a', 0x01, 'b', '"'}), JsonParseError::InvalidControlCharacter);
    ExpectParseError(Bytes({'"', 0x00, '"'}), JsonParseError::InvalidControlCharacter);
    ExpectParseError(Bytes({'"', 0x1F, '"'}), JsonParseError::InvalidControlCharacter);
    ExpectParseError("\"a\nb\"", JsonParseError::InvalidControlCharacter);
    ExpectParseError("\"a\tb\"", JsonParseError::InvalidControlCharacter);
}

TEST(WebuiJsonRead, RejectsMalformedNumbers) {
    struct NumberCase {
        const char* text;
        JsonParseError error;
    };
    const NumberCase cases[] = {
        {"01", JsonParseError::InvalidNumber},
        {"00", JsonParseError::InvalidNumber},
        {"-01", JsonParseError::InvalidNumber},
        {"--1", JsonParseError::InvalidNumber},
        {"-Infinity", JsonParseError::InvalidNumber},
        {"-", JsonParseError::Truncated},
        {"1.", JsonParseError::Truncated},
        {"1e", JsonParseError::Truncated},
        {"1e+", JsonParseError::Truncated},
        {"1e-", JsonParseError::Truncated},
        {"+1", JsonParseError::UnexpectedToken},
        {".5", JsonParseError::UnexpectedToken},
        {"NaN", JsonParseError::UnexpectedToken},
        {"Infinity", JsonParseError::UnexpectedToken},
        {"0x10", JsonParseError::TrailingGarbage},
        {"1.2.3", JsonParseError::TrailingGarbage},
        {"1e400", JsonParseError::InvalidNumber},
        {"-1e400", JsonParseError::InvalidNumber},
    };
    for (const NumberCase& item : cases) {
        SCOPED_TRACE(item.text);
        ExpectParseError(item.text, item.error);
    }
}

TEST(WebuiJsonRead, KeepsNumberLiteralText) {
    EXPECT_EQ(ParseGood("1").text, "1");
    EXPECT_EQ(ParseGood("1.0").text, "1.0");
    EXPECT_EQ(ParseGood("1.0").number, 1.0);
    EXPECT_EQ(ParseGood("1e2").text, "1e2");
    EXPECT_EQ(ParseGood("1e2").number, 100.0);
    EXPECT_EQ(ParseGood("-0").text, "-0");
    EXPECT_EQ(ParseGood("-0").number, 0.0);
    EXPECT_EQ(ParseGood("9007199254740993").text, "9007199254740993");
}

TEST(WebuiJsonRead, RejectsDuplicateKeys) {
    ExpectParseError("{\"a\":1,\"a\":2}", JsonParseError::DuplicateKey);
    ExpectParseError("{\"\":1,\"\":2}", JsonParseError::DuplicateKey);
    ExpectParseError("{\"a\":1,\"b\":2,\"a\":3}", JsonParseError::DuplicateKey);
    EXPECT_EQ(ParseGood("{\"a\":{\"b\":1},\"c\":{\"b\":2}}").members.size(), 2u);
}

TEST(WebuiJsonRead, RejectsDuplicateKeysNestedDeep) {
    const std::string document = "{\"l1\":{\"l2\":[{\"l3\":{\"x\":1,\"x\":2}}]}}";
    JsonValue value;
    const JsonParseResult result = ParseJson(document, value, JsonLimits{});
    EXPECT_EQ(result.error, JsonParseError::DuplicateKey);
    EXPECT_EQ(result.offset, document.find("\"x\":2"));
}

TEST(WebuiJsonRead, RejectsEveryPrefixOfAValidDocument) {
    const std::vector<std::string> documents = {
        "{\"a\":[1,2],\"b\":\"x\"}",
        "[true,false,null,{\"k\":\"v\"}]",
        "{\"n\":[{\"deep\":[[1.5e3]]}],\"s\":\"\\u00e9\"}",
    };
    for (const std::string& document : documents) {
        SCOPED_TRACE(document);
        JsonValue complete;
        ASSERT_TRUE(ParseJson(document, complete, JsonLimits{}).ok());
        for (size_t length = 0; length < document.size(); ++length) {
            JsonValue partial;
            const std::string_view prefix = std::string_view(document).substr(0, length);
            EXPECT_FALSE(ParseJson(prefix, partial, JsonLimits{}).ok()) << "prefix of " << length << " bytes";
        }
    }
}

TEST(WebuiJsonRead, AccessorsReadMembers) {
    const JsonValue document = ParseGood("{\"name\":\"value\",\"on\":true,\"count\":7,\"ratio\":0.5,\"none\":null}");
    EXPECT_EQ(document.Member("missing"), nullptr);
    EXPECT_TRUE(document.Member("none")->IsNull());

    std::string name;
    EXPECT_TRUE(document.GetString("name", name));
    EXPECT_EQ(name, "value");
    bool on = false;
    EXPECT_TRUE(document.GetBool("on", on));
    EXPECT_TRUE(on);
    int64_t count = 0;
    EXPECT_TRUE(document.GetInt("count", count));
    EXPECT_EQ(count, int64_t{7});
    double ratio = 0.0;
    EXPECT_TRUE(document.GetDouble("ratio", ratio));
    EXPECT_EQ(ratio, 0.5);
}

TEST(WebuiJsonRead, AccessorsRejectWrongKindsAndKeepOut) {
    const JsonValue document = ParseGood("{\"s\":\"x\",\"b\":true,\"n\":1,\"f\":1.5,\"a\":[1]}");
    std::string text = "keep";
    EXPECT_FALSE(document.GetString("b", text));
    EXPECT_EQ(text, "keep");
    bool flag = true;
    EXPECT_FALSE(document.GetBool("s", flag));
    EXPECT_TRUE(flag);
    int64_t integer = 99;
    EXPECT_FALSE(document.GetInt("s", integer));
    EXPECT_EQ(integer, int64_t{99});
    EXPECT_FALSE(document.GetInt("f", integer));
    EXPECT_EQ(integer, int64_t{99});
    double real = 1.0;
    EXPECT_FALSE(document.GetDouble("n2", real));
    EXPECT_EQ(real, 1.0);
    EXPECT_FALSE(document.GetString("n2", text));

    const JsonValue array = ParseGood("[1]");
    EXPECT_FALSE(array.GetString("a", text));
    EXPECT_EQ(array.Member("a"), nullptr);
}

TEST(WebuiJsonRead, GetIntUsesTheLiteralForExactIntegers) {
    const JsonValue document = ParseGood(
        "{\"max\":9223372036854775807,\"min\":-9223372036854775808,\"beyond\":9007199254740993,"
        "\"whole\":4.0,\"exp\":1e3,\"fraction\":1.5,\"huge\":9223372036854775808}");
    int64_t value = 0;
    EXPECT_TRUE(document.GetInt("max", value));
    EXPECT_EQ(value, INT64_MAX);
    EXPECT_TRUE(document.GetInt("min", value));
    EXPECT_EQ(value, INT64_MIN);
    EXPECT_TRUE(document.GetInt("beyond", value));
    EXPECT_EQ(value, int64_t{9007199254740993});
    EXPECT_TRUE(document.GetInt("whole", value));
    EXPECT_EQ(value, int64_t{4});
    EXPECT_TRUE(document.GetInt("exp", value));
    EXPECT_EQ(value, int64_t{1000});
    EXPECT_FALSE(document.GetInt("fraction", value));
    EXPECT_FALSE(document.GetInt("huge", value));
}

TEST(WebuiJsonRead, ParseErrorMessagesAreDistinct) {
    const std::vector<JsonParseError> errors = {
        JsonParseError::None, JsonParseError::Empty, JsonParseError::Truncated, JsonParseError::UnexpectedToken,
        JsonParseError::TrailingGarbage, JsonParseError::DepthLimit, JsonParseError::ValueLimit,
        JsonParseError::StringLimit, JsonParseError::InvalidUtf8, JsonParseError::InvalidEscape,
        JsonParseError::InvalidNumber, JsonParseError::DuplicateKey, JsonParseError::InvalidControlCharacter,
    };
    std::vector<std::string_view> messages;
    for (JsonParseError error : errors) {
        const char* message = JsonParseErrorMessage(error);
        ASSERT_NE(message, nullptr);
        EXPECT_GT(std::string_view(message).size(), size_t{0});
        messages.emplace_back(message);
    }
    ASSERT_EQ(messages.size(), errors.size());
    for (size_t i = 0; i < messages.size(); ++i) {
        for (size_t j = i + 1; j < messages.size(); ++j) {
            EXPECT_NE(messages[i], messages[j]);
        }
    }
}

TEST(WebuiJsonRead, AgreesWithTheNumberLiteralTable) {
    const char* const literals[] = {"0", "-0", "1.5", "1e3", "-0.25", "1E+2"};
    for (const char* literal : literals) {
        SCOPED_TRACE(literal);
        JsonValue value;
        const JsonParseResult result = ParseJson(literal, value, JsonLimits{});
        ASSERT_TRUE(result.ok()) << JsonParseErrorMessage(result.error);
        EXPECT_EQ(value.kind, JsonKind::Number);
        EXPECT_EQ(value.text, literal);
    }
}

TEST(WebuiJsonWrite, WritesObjectWithScalars) {
    JsonWriter writer;
    writer.BeginObject();
    writer.Key("text");
    writer.String("v");
    writer.Key("number");
    writer.Integer(-3);
    writer.Key("flag");
    writer.Bool(true);
    writer.Key("none");
    writer.Null();
    writer.EndObject();
    ASSERT_TRUE(writer.ok());
    EXPECT_EQ(writer.str(), "{\"text\":\"v\",\"number\":-3,\"flag\":true,\"none\":null}");
    EXPECT_EQ(writer.depth(), size_t{0});
    EXPECT_FALSE(writer.in_object());
}

TEST(WebuiJsonWrite, WritesNestedContainers) {
    JsonWriter writer;
    writer.BeginObject();
    EXPECT_TRUE(writer.in_object());
    EXPECT_EQ(writer.depth(), size_t{1});
    writer.Key("items");
    writer.BeginArray();
    EXPECT_FALSE(writer.in_object());
    EXPECT_EQ(writer.depth(), size_t{2});
    writer.Integer(1);
    writer.BeginObject();
    writer.Key("k");
    writer.String("v");
    writer.EndObject();
    writer.Null();
    writer.EndArray();
    writer.EndObject();
    ASSERT_TRUE(writer.ok());
    EXPECT_EQ(writer.str(), "{\"items\":[1,{\"k\":\"v\"},null]}");
}

TEST(WebuiJsonWrite, WritesIntegerAndUnsignedExactly) {
    JsonWriter writer;
    writer.BeginArray();
    writer.Integer(0);
    writer.Integer(-1);
    writer.Integer(INT64_MIN);
    writer.Integer(INT64_MAX);
    writer.Unsigned(UINT64_MAX);
    writer.Unsigned(0);
    writer.EndArray();
    ASSERT_TRUE(writer.ok());
    EXPECT_EQ(writer.str(), "[0,-1,-9223372036854775808,9223372036854775807,18446744073709551615,0]");
}

TEST(WebuiJsonWrite, WritesFiniteDoublesAndNullOtherwise) {
    JsonWriter writer;
    writer.BeginArray();
    writer.Double(0.0);
    writer.Double(1.5);
    writer.Double(-2.25);
    writer.Double(std::numeric_limits<double>::infinity());
    writer.Double(-std::numeric_limits<double>::infinity());
    writer.Double(std::numeric_limits<double>::quiet_NaN());
    writer.EndArray();
    ASSERT_TRUE(writer.ok());
    EXPECT_EQ(writer.str(), "[0,1.5,-2.25,null,null,null]");
}

TEST(WebuiJsonWrite, WritesDoublesThatParseBackExactly) {
    const double values[] = {0.1, 1e-300, 1.7976931348623157e308, 2.2250738585072014e-308, 123456789.0};
    for (double value : values) {
        JsonWriter writer;
        writer.Double(value);
        ASSERT_TRUE(writer.ok());
        JsonValue parsed;
        const JsonParseResult result = ParseJson(writer.str(), parsed, JsonLimits{});
        ASSERT_TRUE(result.ok()) << writer.str();
        EXPECT_EQ(parsed.number, value);
    }
}

TEST(WebuiJsonWrite, EscapesJsonSpecialCharactersOnly) {
    EXPECT_EQ(EscapeJsonString("plain"), "\"plain\"");
    EXPECT_EQ(EscapeJsonString("q\"q"), "\"q\\\"q\"");
    EXPECT_EQ(EscapeJsonString("b\\b"), "\"b\\\\b\"");
    EXPECT_EQ(EscapeJsonString("s/s"), "\"s/s\"");
    EXPECT_EQ(EscapeJsonString("\b\f\n\r\t"), "\"\\b\\f\\n\\r\\t\"");
    EXPECT_EQ(EscapeJsonString(Bytes({0x01})), "\"\\u0001\"");
    EXPECT_EQ(EscapeJsonString(Bytes({0x1F})), "\"\\u001f\"");
    EXPECT_EQ(EscapeJsonString(Bytes({0x7F})), Bytes({'"', 0x7F, '"'}));
    EXPECT_EQ(EscapeJsonString(Bytes({0xC3, 0xA9})), Bytes({'"', 0xC3, 0xA9, '"'}));
}

TEST(WebuiJsonWrite, ReplacesInvalidUtf8BytesWithTheReplacementCharacter) {
    const std::string quote = Bytes({'"'});
    const std::string replacement = Bytes({0xEF, 0xBF, 0xBD});
    EXPECT_EQ(EscapeJsonString(Bytes({0xFF})), quote + replacement + quote);
    EXPECT_EQ(EscapeJsonString(Bytes({0xC3, 0x28})), quote + replacement + "(" + quote);
    EXPECT_EQ(EscapeJsonString(Bytes({0xE2, 0x82})), quote + replacement + replacement + quote);
    EXPECT_EQ(EscapeJsonString(Bytes({0xE2, 0x82, 0xAC, 0xFF})),
              quote + Bytes({0xE2, 0x82, 0xAC}) + replacement + quote);
}

TEST(WebuiJsonWrite, EscapedStringsParseBackToTheOriginal) {
    std::vector<std::string> samples = {
        "",
        "plain ascii",
        "quote \" backslash \\ slash /",
        std::string("\b\f\n\r\t", 5),
        Bytes({0x01, 0x1F}),
        Bytes({0x7F}),
        Bytes({0xC3, 0xA9, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x98, 0x80}),
    };
    for (const std::string& sample : samples) {
        SCOPED_TRACE(sample);
        JsonValue parsed;
        const JsonParseResult result = ParseJson(EscapeJsonString(sample), parsed, JsonLimits{});
        ASSERT_TRUE(result.ok()) << JsonParseErrorMessage(result.error);
        EXPECT_EQ(parsed.text, sample);
    }
}

TEST(WebuiJsonWrite, LatchesKeyOutsideAnObject) {
    JsonWriter root;
    root.Key("a");
    EXPECT_FALSE(root.ok());

    JsonWriter array;
    array.BeginArray();
    array.Key("a");
    EXPECT_FALSE(array.ok());
    EXPECT_EQ(array.str(), "[");
}

TEST(WebuiJsonWrite, LatchesValueWithoutKey) {
    JsonWriter writer;
    writer.BeginObject();
    writer.Null();
    EXPECT_FALSE(writer.ok());
    EXPECT_EQ(writer.str(), "{");
}

TEST(WebuiJsonWrite, LatchesTwoKeysInOneSlot) {
    JsonWriter writer;
    writer.BeginObject();
    writer.Key("a");
    writer.Key("b");
    EXPECT_FALSE(writer.ok());
    EXPECT_EQ(writer.str(), "{\"a\":");
}

TEST(WebuiJsonWrite, LatchesUnbalancedEnd) {
    JsonWriter noFrame;
    noFrame.EndObject();
    EXPECT_FALSE(noFrame.ok());

    JsonWriter mismatched;
    mismatched.BeginObject();
    mismatched.EndArray();
    EXPECT_FALSE(mismatched.ok());
    EXPECT_EQ(mismatched.str(), "{");
}

TEST(WebuiJsonWrite, LatchesKeyWithoutValueAtEnd) {
    JsonWriter writer;
    writer.BeginObject();
    writer.Key("a");
    writer.EndObject();
    EXPECT_FALSE(writer.ok());
    EXPECT_EQ(writer.str(), "{\"a\":");
}

TEST(WebuiJsonWrite, LatchesSecondRootValue) {
    JsonWriter scalars;
    scalars.Null();
    ASSERT_TRUE(scalars.ok());
    scalars.Null();
    EXPECT_FALSE(scalars.ok());
    EXPECT_EQ(scalars.str(), "null");

    JsonWriter containers;
    containers.BeginArray();
    containers.EndArray();
    containers.BeginObject();
    EXPECT_FALSE(containers.ok());
    EXPECT_EQ(containers.str(), "[]");
}

TEST(WebuiJsonWrite, IgnoresEveryCallAfterTheFirstMisuse) {
    JsonWriter writer;
    writer.BeginObject();
    writer.Key("a");
    writer.EndObject();
    ASSERT_FALSE(writer.ok());
    const std::string latched = writer.str();
    writer.String("ignored");
    writer.Integer(1);
    writer.BeginArray();
    writer.EndArray();
    writer.EndObject();
    writer.RawJson("{}");
    writer.RawNumber("1");
    EXPECT_FALSE(writer.ok());
    EXPECT_EQ(writer.str(), latched);
}

TEST(WebuiJsonWrite, RejectsRawNumbersThatAreNotJsonNumbers) {
    JsonWriter good;
    good.BeginArray();
    good.RawNumber("1e3");
    good.RawNumber("-0.5");
    good.EndArray();
    ASSERT_TRUE(good.ok());
    EXPECT_EQ(good.str(), "[1e3,-0.5]");

    JsonWriter bad;
    bad.BeginObject();
    bad.Key("n");
    bad.RawNumber("01");
    EXPECT_FALSE(bad.ok());
    EXPECT_EQ(bad.str(), "{\"n\":");
}

TEST(WebuiJsonWrite, WritesRawJsonVerbatim) {
    JsonWriter writer;
    writer.BeginObject();
    writer.Key("nested");
    writer.RawJson("{\"x\": 1}");
    writer.Key("list");
    writer.BeginArray();
    // RawJson takes exactly one value, so a list is built from one call per element rather than from a fragment.
    writer.RawJson("1");
    writer.RawJson("2");
    writer.EndArray();
    writer.EndObject();
    ASSERT_TRUE(writer.complete());
    EXPECT_EQ(writer.str(), "{\"nested\":{\"x\": 1},\"list\":[1,2]}");

    JsonWriter empty;
    empty.RawJson("");
    EXPECT_FALSE(empty.ok());
    // A fragment or a second value is refused instead of producing a document the reader cannot parse.
    JsonWriter fragment;
    fragment.BeginObject();
    fragment.Key("x");
    fragment.RawJson("1,");
    EXPECT_FALSE(fragment.ok());
}

TEST(WebuiJsonWrite, ProducedDocumentsParseBack) {
    JsonWriter writer;
    writer.BeginObject();
    writer.Key("text");
    writer.String("line\nbreak \"quoted\"");
    writer.Key("numbers");
    writer.BeginArray();
    writer.Integer(INT64_MIN);
    writer.Unsigned(UINT64_MAX);
    writer.Double(0.5);
    writer.Double(std::numeric_limits<double>::quiet_NaN());
    writer.EndArray();
    writer.Key("flag");
    writer.Bool(true);
    writer.EndObject();
    ASSERT_TRUE(writer.ok());

    JsonValue parsed;
    const JsonParseResult result = ParseJson(writer.str(), parsed, JsonLimits{});
    ASSERT_TRUE(result.ok()) << JsonParseErrorMessage(result.error) << " offset: " << result.offset;
    std::string text;
    ASSERT_TRUE(parsed.GetString("text", text));
    EXPECT_EQ(text, "line\nbreak \"quoted\"");
    bool flag = false;
    ASSERT_TRUE(parsed.GetBool("flag", flag));
    EXPECT_TRUE(flag);
    const JsonValue* numbers = parsed.Member("numbers");
    ASSERT_NE(numbers, nullptr);
    ASSERT_EQ(numbers->items.size(), 4u);
    EXPECT_EQ(numbers->items[0].text, "-9223372036854775808");
    EXPECT_EQ(numbers->items[1].text, "18446744073709551615");
    EXPECT_EQ(numbers->items[2].number, 0.5);
    EXPECT_EQ(numbers->items[3].kind, JsonKind::Null);
}

TEST(WebuiJsonWrite, RecognizesJsonNumberLiterals) {
    const char* const valid[] = {"0",    "-0",  "1",  "-1",  "10",  "-42",        "1.0",     "-0.5", "1e3",
                                 "1E3",  "1e+3", "1e-3", "0.5", "1.5e10", "-1.5E-10", "12345678901234567890"};
    for (const char* literal : valid) {
        SCOPED_TRACE(literal);
        EXPECT_TRUE(IsJsonNumberLiteral(literal));
    }
    const char* const invalid[] = {"",     "-",    "+1", "01",   "00",      ".5",   "5.",  "1e",  "1e+",
                                   "1e-",  "1.2.3", "0x10", "NaN", "Infinity", "-Infinity", " 1", "1 ", "1_0",
                                   "-.5",  "1e3.5", "0.0.0", "1..2"};
    for (const char* literal : invalid) {
        SCOPED_TRACE(literal);
        EXPECT_FALSE(IsJsonNumberLiteral(literal));
    }
}

TEST(WebuiJsonWrite, RawJsonAcceptsLargeValidDocumentAndStillRejectsBrokenJson) {
    std::string big = "[";
    for (int i = 0; i < 10000; ++i) {
        if (i != 0)
            big.push_back(',');
        big += "{\"k\":1}";
    }
    big.push_back(']');
    ASSERT_GT(big.size(), JsonLimits{}.max_bytes);

    JsonWriter writer(big.size() + 32);
    writer.BeginObject();
    writer.Key("items");
    writer.RawJson(big);
    writer.EndObject();
    EXPECT_TRUE(writer.complete());

    JsonWriter bad;
    bad.BeginObject();
    bad.Key("items");
    bad.RawJson(big + " trailing");
    bad.EndObject();
    EXPECT_FALSE(bad.ok());
}

}  // namespace
