// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// Secrets, bootstrap tokens and the request gate (llm-wiki/webui.md, invariant 5.1-5.3). Every rejection path has
// a case here; the socket-level behaviour is covered by tests/test_webui_server.cpp.
#include "frontend/webui/webui_auth.h"

#include "frontend/webui/webui_request_gate.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

using ce::frontend::webui::BootstrapTokens;
using ce::frontend::webui::BuildBootstrapUrl;
using ce::frontend::webui::BuildSessionCookie;
using ce::frontend::webui::ConstantTimeEquals;
using ce::frontend::webui::EvaluateRequestGate;
using ce::frontend::webui::GateConfig;
using ce::frontend::webui::GateInput;
using ce::frontend::webui::GateRejection;
using ce::frontend::webui::GenerateSecrets;
using ce::frontend::webui::ParseCookieValue;
using ce::frontend::webui::RandomBytes;
using ce::frontend::webui::ToHex;
using ce::frontend::webui::WebUiSecrets;

// A deterministic source: the same bytes every call, so a secret is comparable in a test.
RandomBytes CountingSource(uint8_t fill) {
    return [fill](uint8_t* buffer, size_t length) {
        for (size_t index = 0; index < length; ++index)
            buffer[index] = static_cast<uint8_t>(fill + index);
        return true;
    };
}

RandomBytes FailingSource() {
    return [](uint8_t*, size_t) { return false; };
}

TEST(WebUiAuth, GeneratesThreeDistinctSecretsOfTheDocumentedLength) {
    WebUiSecrets secrets;
    ASSERT_TRUE(GenerateSecrets(CountingSource(0), secrets));
    EXPECT_EQ(secrets.session_prefix.size(), 24u);
    EXPECT_EQ(secrets.cookie_value.size(), 64u);
    EXPECT_EQ(secrets.csrf_token.size(), 64u);
    EXPECT_NE(secrets.cookie_value, secrets.csrf_token);
}

TEST(WebUiAuth, AFailingRandomSourceProducesNoSecrets) {
    WebUiSecrets secrets;
    EXPECT_FALSE(GenerateSecrets(FailingSource(), secrets));
    EXPECT_TRUE(secrets.session_prefix.empty());
}

TEST(WebUiAuth, HexRoundTripsAndRejectsJunk) {
    const uint8_t bytes[] = {0x00, 0x0F, 0xA5, 0xFF};
    const std::string hex = ToHex(bytes, sizeof(bytes));
    EXPECT_EQ(hex, "000fa5ff");
    std::vector<uint8_t> back;
    ASSERT_TRUE(ce::frontend::webui::FromHex(hex, back));
    ASSERT_EQ(back.size(), 4u);
    EXPECT_EQ(back[2], 0xA5);
    EXPECT_FALSE(ce::frontend::webui::FromHex("abc", back));
    EXPECT_FALSE(ce::frontend::webui::FromHex("zz", back));
    EXPECT_FALSE(ce::frontend::webui::FromHex("", back));
}

TEST(WebUiAuth, ConstantTimeEqualsMatchesOnlyIdenticalText) {
    EXPECT_TRUE(ConstantTimeEquals("abcd", "abcd"));
    EXPECT_FALSE(ConstantTimeEquals("abcd", "abce"));
    EXPECT_FALSE(ConstantTimeEquals("abcd", "abcde"));
    EXPECT_FALSE(ConstantTimeEquals("", "a"));
    EXPECT_TRUE(ConstantTimeEquals("", ""));
}

TEST(WebUiAuth, BootstrapTokenIsAcceptedExactlyOnce) {
    BootstrapTokens tokens;
    const std::string token = tokens.Issue(CountingSource(1), 1000);
    ASSERT_EQ(token.size(), 64u);
    EXPECT_TRUE(tokens.HasPending(1000));
    EXPECT_EQ(tokens.Consume(token, 1000), BootstrapTokens::ConsumeResult::Accepted);
    EXPECT_EQ(tokens.Consume(token, 1000), BootstrapTokens::ConsumeResult::Unknown);
    EXPECT_FALSE(tokens.HasPending(1000));
}

TEST(WebUiAuth, BootstrapTokenExpiresAfterItsLifetime) {
    BootstrapTokens tokens;
    const std::string token = tokens.Issue(CountingSource(2), 0);
    EXPECT_EQ(tokens.Consume(token, 300000), BootstrapTokens::ConsumeResult::Accepted);
    const std::string second = tokens.Issue(CountingSource(3), 0);
    EXPECT_FALSE(second.empty());
    EXPECT_EQ(tokens.Consume(second, 300001), BootstrapTokens::ConsumeResult::Expired);
}

TEST(WebUiAuth, BootstrapTokenFromTheFutureIsNotAccepted) {
    BootstrapTokens tokens;
    const std::string token = tokens.Issue(CountingSource(4), 5000);
    EXPECT_EQ(tokens.Consume(token, 4000), BootstrapTokens::ConsumeResult::NotYetValid);
}

TEST(WebUiAuth, OnlyFourTokensStayPending) {
    BootstrapTokens tokens(4, 300000);
    std::vector<std::string> issued;
    issued.reserve(6);
    for (uint8_t index = 0; index < 6; ++index)
        issued.push_back(tokens.Issue(CountingSource(index), 0));
    EXPECT_EQ(tokens.pending(), 4u);
    // The two oldest were dropped, so they are simply unknown now.
    EXPECT_EQ(tokens.Consume(issued[0], 1), BootstrapTokens::ConsumeResult::Unknown);
    EXPECT_EQ(tokens.Consume(issued[5], 1), BootstrapTokens::ConsumeResult::Accepted);
}

TEST(WebUiAuth, AnEmptyTokenNeverConsumesAPendingOne) {
    BootstrapTokens tokens;
    tokens.Issue(CountingSource(5), 0);
    EXPECT_EQ(tokens.Consume("", 1), BootstrapTokens::ConsumeResult::Unknown);
    EXPECT_TRUE(tokens.HasPending(1));
}

TEST(WebUiAuth, CookieHeaderParsing) {
    const std::string header = "other=1; ce_sid=abc123; trailing=2";
    EXPECT_EQ(ParseCookieValue(header, "ce_sid"), "abc123");
    EXPECT_EQ(ParseCookieValue("ce_sid=\"quoted\"", "ce_sid"), "quoted");
    EXPECT_EQ(ParseCookieValue("ce_sid2=x", "ce_sid"), "");
    EXPECT_EQ(ParseCookieValue("", "ce_sid"), "");
    EXPECT_EQ(ParseCookieValue("ce_sid=", "ce_sid"), "");
}

TEST(WebUiAuth, SessionCookieIsScopedToTheSessionPath) {
    const std::string cookie = BuildSessionCookie("ce_sid", "value", "abc123");
    EXPECT_EQ(cookie, "ce_sid=value; HttpOnly; SameSite=Strict; Path=/s/abc123/");
}

TEST(WebUiAuth, BootstrapUrlCarriesThePortAndTheToken) {
    const std::string url = BuildBootstrapUrl(4321, "abc123", "ff00");
    EXPECT_EQ(url, "http://127.0.0.1:4321/s/abc123/auth?token=ff00");
}

GateConfig GoodConfig() {
    GateConfig config;
    config.expected_host = "127.0.0.1:4321";
    config.expected_origin = "http://127.0.0.1:4321";
    config.cookie_value = "cookie";
    config.csrf_token = "csrf";
    return config;
}

GateInput GoodInput() {
    GateInput input;
    input.method = "GET";
    input.host = "127.0.0.1:4321";
    input.cookie = "ce_sid=cookie";
    return input;
}

TEST(WebUiRequestGate, AdmitsASameOriginRequest) {
    EXPECT_EQ(EvaluateRequestGate(GoodInput(), GoodConfig()), GateRejection::None);
}

TEST(WebUiRequestGate, RejectsAnUnknownMethod) {
    GateInput input = GoodInput();
    input.method = "OPTIONS";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Method);
    input.method = "TRACE";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Method);
}

TEST(WebUiRequestGate, RejectsAnotherHostEvenWhenItIsLoopback) {
    GateInput input = GoodInput();
    input.host = "localhost:4321";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Host);
    input.host = "127.0.0.1:4322";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Host);
    input.host = "";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Host);
}

TEST(WebUiRequestGate, RejectsACrossSiteOriginButToleratesAMissingOne) {
    GateInput input = GoodInput();
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::None);
    input.origin = "https://evil.example";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Origin);
    input.origin = "http://127.0.0.1:4322";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Origin);
    input.origin = "http://127.0.0.1:4321";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::None);
}

TEST(WebUiRequestGate, RejectsAMissingOrForeignCookie) {
    GateInput input = GoodInput();
    input.cookie = "";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Cookie);
    input.cookie = "ce_sid=other";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Cookie);
    input.cookie = "ce_sid2=cookie";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Cookie);
}

TEST(WebUiRequestGate, MutatingRequestsNeedTheCsrfHeader) {
    GateInput input = GoodInput();
    input.method = "POST";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Csrf);
    input.csrf = "csrf";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::None);
    input.csrf = "csrf2";
    EXPECT_EQ(EvaluateRequestGate(input, GoodConfig()), GateRejection::Csrf);
}

// The bootstrap link carries no cookie, but its Host and Origin are held to the same rule as every other request.
TEST(WebUiRequestGate, TheBootstrapLinkSkipsOnlyTheCookie) {
    GateConfig config = GoodConfig();
    config.require_cookie = false;
    GateInput input = GoodInput();
    input.cookie = "";
    EXPECT_EQ(EvaluateRequestGate(input, config), GateRejection::None);
    input.host = "rebound.example:4321";
    EXPECT_EQ(EvaluateRequestGate(input, config), GateRejection::Host);
    input.host = "127.0.0.1:4321";
    input.origin = "https://evil.example";
    EXPECT_EQ(EvaluateRequestGate(input, config), GateRejection::Origin);
}

TEST(WebUiRequestGate, CsrfCanBeSwitchedOffForTheFixtureServer) {
    GateConfig config = GoodConfig();
    config.require_csrf = false;
    GateInput input = GoodInput();
    input.method = "POST";
    EXPECT_EQ(EvaluateRequestGate(input, config), GateRejection::None);
}

TEST(WebUiRequestGate, EveryRejectionHasAStableName) {
    EXPECT_STREQ(ce::frontend::webui::GateRejectionName(GateRejection::None), "none");
    EXPECT_STREQ(ce::frontend::webui::GateRejectionName(GateRejection::Method), "method");
    EXPECT_STREQ(ce::frontend::webui::GateRejectionName(GateRejection::Host), "host");
    EXPECT_STREQ(ce::frontend::webui::GateRejectionName(GateRejection::Origin), "origin");
    EXPECT_STREQ(ce::frontend::webui::GateRejectionName(GateRejection::Cookie), "cookie");
    EXPECT_STREQ(ce::frontend::webui::GateRejectionName(GateRejection::Csrf), "csrf");
    EXPECT_STREQ(ce::frontend::webui::GateRejectionName(GateRejection::Duplicate), "duplicate");
}

TEST(WebUiRequestGate, MethodClassification) {
    EXPECT_TRUE(ce::frontend::webui::IsMutatingMethod("POST"));
    EXPECT_TRUE(ce::frontend::webui::IsMutatingMethod("PUT"));
    EXPECT_TRUE(ce::frontend::webui::IsMutatingMethod("DELETE"));
    EXPECT_FALSE(ce::frontend::webui::IsMutatingMethod("GET"));
    EXPECT_FALSE(ce::frontend::webui::IsMutatingMethod("HEAD"));
    EXPECT_TRUE(ce::frontend::webui::IsKnownMethod("HEAD"));
    EXPECT_FALSE(ce::frontend::webui::IsKnownMethod("CONNECT"));
}

}  // namespace
