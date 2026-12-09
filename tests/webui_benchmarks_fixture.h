// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Benchmarks page's browser fixture: the two report documents a temporary benchmarks folder holds, the folder
// listing and the open the scripted agent answers with, and the one agent class a report read needs.
//
// A document is the text hook/metrics/benchmark_html_report.cpp writes, cut down to three frames: one current report
// with the `ce-benchmark-meta` element, and one written before that element existed (which is the fallback the page's
// extractor parses). Their averages differ by four frames per second, which is the delta a browser step asserts.
// Nothing here walks a real folder: the listing names exactly the files this header writes.
#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <utility>

#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_paths.h"

namespace ce::test_webui_benchmarks {

constexpr const char* kCurrentName = "Benchmark_A_2026-12-01_10-00-00.html";
constexpr const char* kLegacyName = "Benchmark_B_2026-12-02_11-00-00.html";
// A file the folder holds that is not a report: the listing must leave it out, and the page must never show it.
constexpr const char* kNoteName = "notes.txt";

// The fixture's one agent: the scripted FakeAgent, plus the one thing a scripted answer cannot carry - the handle a
// benchmark report is read through. This process opened the file, so the value is a valid handle here exactly as the
// tray's duplicate of the agent's own handle is valid in the tray (frontend/agent/agent_link.h); a route closes it, and
// every open answers a fresh one.
class FixtureAgent final : public ce::frontend::agent::AgentLink {
public:
    ce::frontend::agent::AgentFrame Call(const ce::frontend::agent::AgentFrame& request) override {
        return scripted.Call(request);
    }
    HANDLE DuplicateFileHandle(int64_t value) override {
        return reinterpret_cast<HANDLE>(static_cast<intptr_t>(value));
    }
    void Answer(ce::frontend::agent::AgentOp op, ce::frontend::agent::FakeAgent::Handler handler) {
        scripted.Answer(op, std::move(handler));
    }

    ce::frontend::agent::FakeAgent scripted;
};

// A double as the writer prints it: fixed digits, never a locale's separator.
inline std::string Fixed(double value, int digits) {
    std::ostringstream text;
    text << std::fixed << std::setprecision(digits) << value;
    return text.str();
}

// The current report's header: the API, frame generation, the resolution, the version and the profile, as the writer
// emits them - escaped for the element, so a value can never end it early.
inline const char* CurrentMeta() {
    return R"HTML({
  "graphicsApi": "DX12",
  "frameGeneration": {
    "kind": "DLSS_FG",
    "factor": 3
  },
  "resolution": {
    "width": 2560,
    "height": 1440
  },
  "productVersion": "9.9.9-test",
  "profile": "Benchmark A"
})HTML";
}

// One report's data: three frames on one time axis, and the six statistics of each mode. `onePct` is the null a
// statistic nobody measured is, which the page has to show as an em dash rather than as zero.
inline std::string DataScript(double lowerFps, double higherFps, double avgMs) {
    const double middleFps = (lowerFps + higherFps) / 2.0;
    std::string data = "<script>\nconst DATA = {\n";
    data += "  times: [0.000,1.016,2.032],\n";
    data += "  presFps: [" + Fixed(lowerFps, 1) + "," + Fixed(middleFps, 1) + "," + Fixed(higherFps, 1) + "],\n";
    data += "  dispFps: [" + Fixed(lowerFps - 1.0, 1) + "," + Fixed(middleFps - 1.0, 1) + "," +
            Fixed(higherFps - 1.0, 1) + "],\n";
    data += "  presMs: [" + Fixed(1000.0 / middleFps, 2) + "," + Fixed(avgMs, 2) + "," + Fixed(1000.0 / higherFps, 2) +
            "],\n";
    data += "  dispMs: [" + Fixed(1000.0 / (middleFps - 1.0), 2) + "," + Fixed(1000.0 / (lowerFps - 1.0), 2) + "," +
            Fixed(1000.0 / (higherFps - 1.0), 2) + "],\n";
    data += "  cpu: [40.0,41.0,42.0],\n  cpuMax: [60.0,61.0,62.0],\n  gpu: [90.0,91.0,92.0],\n";
    data += "  ram: [8.00,8.02,8.04],\n  vram: [4.00,4.02,4.04],\n";
    data += "  stats: {\n    pres: {\n";
    data += "      avg: " + Fixed(middleFps, 3) + ",\n";
    data += "      avgMs: " + Fixed(avgMs, 2) + ",\n";
    data += "      onePct: null,\n";
    data += "      zeroOnePct: " + Fixed(lowerFps, 1) + ",\n";
    data += "      max: " + Fixed(higherFps, 1) + ",\n";
    data += "      min: " + Fixed(lowerFps, 1) + "\n";
    data += "    },\n    disp: {\n";
    data += "      avg: " + Fixed(middleFps - 1.0, 3) + ",\n";
    data += "      avgMs: " + Fixed(1000.0 / (middleFps - 1.0), 2) + ",\n";
    data += "      onePct: null,\n";
    data += "      zeroOnePct: " + Fixed(lowerFps - 1.0, 1) + ",\n";
    data += "      max: " + Fixed(higherFps - 1.0, 1) + ",\n";
    data += "      min: " + Fixed(lowerFps - 1.0, 1) + "\n";
    data += "    }\n  }\n};\n</script>\n";
    return data;
}

// A whole document. `meta` empty is a report written before the header existed: the element is simply absent, and the
// page has to fall back to the literal.
inline std::string Document(const std::string& profile, const std::string& meta, double lowerFps, double higherFps,
                            double avgMs) {
    std::string document = "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"UTF-8\">\n<title>";
    document += "CaptureEngine Benchmark - " + profile;
    document += "</title>\n</head>\n<body>\n<div class=\"container\">\n  <div class=\"header\">\n";
    document += "    <h1>" + profile + " Benchmark Report</h1>\n  </div>\n</div>\n";
    if (!meta.empty()) {
        document += "<script type=\"application/json\" id=\"ce-benchmark-meta\">\n" + meta + "\n</script>\n";
    }
    document += DataScript(lowerFps, higherFps, avgMs);
    document += "</body>\n</html>\n";
    return document;
}

// 60.0 to 61.0 frames per second, averaging 60.5: the baseline of the browser step's comparison.
inline std::string CurrentReport() {
    return Document("Benchmark A", CurrentMeta(), 60.0, 61.0, 16.53);
}

// 64.0 to 65.0, averaging 64.5: four frames per second faster than the baseline, and written before the meta element.
inline std::string LegacyReport() {
    return Document("Benchmark B", std::string(), 64.0, 65.0, 15.50);
}

// One record of the agent's folder listing for a file of `size` bytes.
inline std::string ListRecord(const std::string& name, uint64_t size) {
    ce::frontend::agent::AgentListEntry entry;
    entry.name = name;
    entry.size = size;
    entry.file = true;
    return ce::frontend::agent::FormatListEntryRecord(entry);
}

// The fixture's benchmarks folder: this process's own directory under the temp folder, so two runs cannot read each
// other's reports.
inline std::filesystem::path FixtureFolder() {
    return std::filesystem::temp_directory_path() /
           ("ce_webui_fixture_benchmarks." + std::to_string(GetCurrentProcessId()));
}

inline void WriteFixtureFile(const std::filesystem::path& folder, const std::string& name, const std::string& text) {
    std::ofstream file(folder / name, std::ios::binary | std::ios::trunc);
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
}

// Writes the three files and scripts the agent's two answers, and answers the folder as UTF-8 text - the spelling the
// settings and the agent's own wire use. The listing is one page, and a cursor past it ends it, the way the agent's own
// paging answers a folder that holds fewer entries than the page asked for.
inline std::string PrepareFixtureFolder(ce::frontend::agent::FakeAgent& agent) {
    const std::filesystem::path folder = FixtureFolder();
    std::error_code ignored;
    std::filesystem::remove_all(folder, ignored);
    std::filesystem::create_directories(folder, ignored);
    const std::string current = CurrentReport();
    const std::string legacy = LegacyReport();
    const std::string note = "not a report";
    WriteFixtureFile(folder, kCurrentName, current);
    WriteFixtureFile(folder, kLegacyName, legacy);
    WriteFixtureFile(folder, kNoteName, note);

    std::string folder_utf8;
    if (!ce::frontend::agent::WideToUtf8(folder.wstring(), folder_utf8))
        return std::string();
    const size_t current_size = current.size();
    const size_t legacy_size = legacy.size();
    const size_t note_size = note.size();

    agent.Answer(ce::frontend::agent::AgentOp::ListFolder,
                 [folder_utf8, current_size, legacy_size, note_size](const ce::frontend::agent::AgentFrame& request) {
                     ce::frontend::agent::AgentFrame reply;
                     reply.status = ce::frontend::agent::AgentStatus::Ok;
                     const int64_t cursor = request.fields.empty() ? 0 : request.fields[0];
                     if (cursor != 0) {
                         reply.fields = {0, 0, 0};
                         reply.strings = {folder_utf8};
                         return reply;
                     }
                     reply.fields = {0, 3, 0};
                     reply.strings = {folder_utf8, ListRecord(kCurrentName, current_size),
                                      ListRecord(kNoteName, note_size), ListRecord(kLegacyName, legacy_size)};
                     return reply;
                 });
    agent.Answer(ce::frontend::agent::AgentOp::OpenForRead, [](const ce::frontend::agent::AgentFrame& request) {
        ce::frontend::agent::AgentFrame reply;
        const std::string path = request.strings.empty() ? std::string() : request.strings.front();
        const std::wstring wide(path.begin(), path.end());
        const HANDLE file = CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            reply.status = ce::frontend::agent::AgentStatus::Refused;
            reply.strings = {"That report is not in the folder the fixture names."};
            return reply;
        }
        reply.status = ce::frontend::agent::AgentStatus::Ok;
        reply.fields = {static_cast<int64_t>(reinterpret_cast<intptr_t>(file)), 0};
        reply.strings = {path, "text/html"};
        return reply;
    });
    return folder_utf8;
}

inline void RemoveFixtureFolder() {
    std::error_code ignored;
    std::filesystem::remove_all(FixtureFolder(), ignored);
}

}  // namespace ce::test_webui_benchmarks
