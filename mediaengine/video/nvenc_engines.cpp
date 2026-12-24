#include "nvenc_engines.h"

#include <ffnvcodec/nvEncodeAPI.h>

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace ce::media {
namespace {

using CreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

struct Session {
    HMODULE library = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api = {};
    void* encoder = nullptr;

    ~Session() {
        if (encoder)  // also after a failed open, the driver wants that
            api.nvEncDestroyEncoder(encoder);
        if (library)
            FreeLibrary(library);
    }
};

int AskForEngines(ID3D11Device* device, std::string* error) {
    const auto fail = [&](const char* step, NVENCSTATUS status) {
        char text[96];
        std::snprintf(text, sizeof(text), "%s (NVENC status %d)", step, static_cast<int>(status));
        *error = text;
        return 0;
    };
    if (!device)
        return fail("no device", NV_ENC_ERR_INVALID_PARAM);
    Session session;
    session.library = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto createInstance =
        session.library ? reinterpret_cast<CreateInstance>(
                              reinterpret_cast<void*>(GetProcAddress(session.library, "NvEncodeAPICreateInstance")))
                        : nullptr;
    session.api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    NVENCSTATUS status = createInstance ? createInstance(&session.api) : NV_ENC_ERR_NO_ENCODE_DEVICE;
    if (status != NV_ENC_SUCCESS)
        return fail("no NVENC driver", status);

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open = {};
    open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    open.device = device;
    open.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    open.apiVersion = NVENCAPI_VERSION;
    status = session.api.nvEncOpenEncodeSessionEx(&open, &session.encoder);
    if (status != NV_ENC_SUCCESS)
        return fail("no session", status);

    // The answer is the GPU's, but the question needs a codec. Every GPU that can split has HEVC.
    NV_ENC_CAPS_PARAM query = {};
    query.version = NV_ENC_CAPS_PARAM_VER;
    query.capsToQuery = NV_ENC_CAPS_NUM_ENCODER_ENGINES;
    int count = 0;
    status = session.api.nvEncGetEncodeCaps(session.encoder, NV_ENC_CODEC_HEVC_GUID, &query, &count);
    if (status != NV_ENC_SUCCESS || count <= 0)
        return fail("no answer", status);
    return count;
}

std::string DescribeSplit(int64_t mode, int engines) {
    if (mode == NV_ENC_SPLIT_DISABLE_MODE)
        return "off";
    if (engines == 1)
        return "without effect, there is only one";
    std::string text;
    if (mode == NV_ENC_SPLIT_AUTO_MODE) {
        text = "left to the driver";
    } else if (mode == NV_ENC_SPLIT_AUTO_FORCED_MODE) {
        text = "forced, the driver picks the strips";
    } else {
        // More strips than engines are as many as there are engines.
        const int64_t strips = engines > 0 ? std::min<int64_t>(mode, engines) : mode;
        text = "forced, " + std::to_string(strips) + " strips";
    }
    return engines > 0 ? text : text + " if there is more than one";
}

}  // namespace

NvencEngines QueryNvencEngines(ID3D11Device* device) {
    NvencEngines engines;
    const auto start = std::chrono::steady_clock::now();
    engines.count = AskForEngines(device, &engines.error);
    engines.askedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return engines;
}

std::string DescribeNvencEngines(const NvencEngines& engines, int64_t splitMode) {
    char asked[32];
    std::snprintf(asked, sizeof(asked), " (asked in %.1f ms)", engines.askedMs);
    return "engines=" + (engines.count > 0 ? std::to_string(engines.count) : "unknown, " + engines.error) +
           " split_encoding: " + DescribeSplit(splitMode, engines.count) + asked;
}

}  // namespace ce::media
