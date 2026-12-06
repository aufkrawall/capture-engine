// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The overlay preview route of webui_overlay_api.h (see webui_overlay_routes.h for what it owns).
#include "frontend/webui/webui_overlay_routes.h"

#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_overlay_api.h"
#include "frontend/webui/webui_router.h"

#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace ce::frontend::webui {
namespace {

// The path as the router hands it over: relative to the session prefix and without the leading '/'.
constexpr std::string_view kPreviewPath = overlay_api::kPreviewPath.substr(1);

// One query parameter, or nullptr when the request does not name it. ParseQuery keeps the first occurrence of a
// repeated name and drops what it cannot decode, so this cannot see two answers for one question.
const std::string* FindParameter(const std::vector<std::pair<std::string, std::string>>& pairs,
                                 std::string_view name) {
    for (const auto& pair : pairs) {
        if (pair.first == name)
            return &pair.second;
    }
    return nullptr;
}

// A decimal number and nothing else: no sign, no blank, no exponent. The query decoder already removed the control
// bytes, so the remaining question is whether the text is a number at all.
bool ReadDecimal(std::string_view text, uint32_t& out) {
    if (text.empty() || text.size() > 9)
        return false;
    uint32_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9')
            return false;
        value = value * 10 + static_cast<uint32_t>(character - '0');
    }
    out = value;
    return true;
}

// One canvas edge: present and inside the route's own bounds, or the answer is a refusal rather than a clamp the page
// never learns about. The runtime clamps at its own ceiling, which is why the answer carries the rendered size.
bool ReadEdge(const std::string& text, uint32_t& out) {
    uint32_t value = 0;
    if (!ReadDecimal(text, value))
        return false;
    if (value < overlay_api::kMinEdge || value > overlay_api::kMaxEdge)
        return false;
    out = value;
    return true;
}

// The open edit a page wants previewed: a flat object of "Section.key" to the text it would store, which is the
// `values` member of a settings draft body. Only string members: a value the page could not have written is a
// refusal, not a number to convert. The text is part of the query string, so the request line the parser already
// bounded at 8 KiB is what bounds it here too.
bool ReadDraft(std::string_view text, std::vector<SettingEdit>& out) {
    JsonLimits limits;
    limits.max_bytes = text.size() + 1;
    limits.max_depth = 4;
    limits.max_values = overlay_api::kMaxDraftEntries + 1;
    JsonValue document;
    if (!ParseJson(text, document, limits).ok())
        return false;
    if (document.kind != JsonKind::Object || document.members.size() > overlay_api::kMaxDraftEntries)
        return false;
    for (const auto& member : document.members) {
        if (member.second.kind != JsonKind::String)
            return false;
        out.push_back(SettingEdit{member.first, member.second.text});
    }
    return true;
}

// The runtime's rows written out as width * 4 bytes each. ce_image_t rows are 16-byte aligned, and the page must not
// have to know: a stride is a second layout rule for a picture the pane only ever shows.
bool PackRows(const PreviewImage& image, std::string& out) {
    const size_t row = static_cast<size_t>(image.width) * 4;
    const size_t needed = static_cast<size_t>(image.stride) * image.height;
    if (image.stride < row || image.height == 0 || image.pixels.size() < needed)
        return false;
    out.assign(row * image.height, '\0');
    for (uint32_t y = 0; y < image.height; ++y) {
        std::memcpy(out.data() + row * y, image.pixels.data() + static_cast<size_t>(image.stride) * y, row);
    }
    return true;
}

}  // namespace

WebUiOverlayRoutes::WebUiOverlayRoutes(RuntimeFacade& runtime) : runtime_(runtime) {}

bool WebUiOverlayRoutes::Handle(const HttpRequest& request, std::string_view path, HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    if (path != kPreviewPath)
        return false;
    // GET only, as webui_overlay_api.h says: the pane is a read, and a preview that wrote anything would be a second
    // edit path beside the settings routes.
    if (request.method != "GET" && request.method != "HEAD") {
        WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
        return true;
    }
    const std::vector<std::pair<std::string, std::string>> pairs = ParseQuery(request.query);
    const std::string* sample_text = FindParameter(pairs, "sample");
    uint32_t sample = 0;
    if (!sample_text || !ReadDecimal(*sample_text, sample) ||
        sample > static_cast<uint32_t>(overlay_api::kSampleEncoderOverload)) {
        WebUiRouter::WriteError(out, 400, "invalid_sample",
                                "Name one of the preview samples: 0 normal, 1 frame generation, "
                                "2 encoder overload.");
        return true;
    }
    uint32_t width = overlay_api::kDefaultWidth;
    uint32_t height = overlay_api::kDefaultHeight;
    if (const std::string* text = FindParameter(pairs, "width")) {
        if (!ReadEdge(*text, width)) {
            WebUiRouter::WriteError(out, 400, "invalid_size", "The preview width must be 16 to 4096 pixels.");
            return true;
        }
    }
    if (const std::string* text = FindParameter(pairs, "height")) {
        if (!ReadEdge(*text, height)) {
            WebUiRouter::WriteError(out, 400, "invalid_size", "The preview height must be 16 to 4096 pixels.");
            return true;
        }
    }
    std::vector<SettingEdit> draft;
    if (const std::string* text = FindParameter(pairs, "draft")) {
        if (!ReadDraft(*text, draft)) {
            WebUiRouter::WriteError(out, 400, "invalid_draft",
                                    "The preview draft must be an object of settings addresses to text.");
            return true;
        }
    }
    const PreviewImage image = runtime_.RenderOverlayPreview(sample, width, height, draft);
    if (!image.available) {
        WebUiRouter::WriteError(out, 503, "unavailable",
                                image.message.empty() ? "The preview is not available right now." : image.message);
        return true;
    }
    std::string body;
    if (!PackRows(image, body)) {
        WebUiRouter::WriteError(out, 500, "internal", "The server could not build the answer.");
        return true;
    }
    out.status = 200;
    out.SetHeader("Content-Type", overlay_api::kPixelContentType);
    out.SetHeader(overlay_api::kWidthHeader, std::to_string(image.width));
    out.SetHeader(overlay_api::kHeightHeader, std::to_string(image.height));
    out.body = std::move(body);
    return true;
}

}  // namespace ce::frontend::webui
