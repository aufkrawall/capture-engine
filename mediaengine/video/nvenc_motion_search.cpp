#include "nvenc_motion_search.h"

#include <ffnvcodec/nvEncodeAPI.h>

#include <algorithm>
#include <cstdio>

namespace ce::media {
namespace {

constexpr float kBlockPixels = static_cast<float>(NvencMotionSearch::kBlock * NvencMotionSearch::kBlock);

using CreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

}  // namespace

struct NvencMotionSearch::Session {
    // A texture stays registered while the session is open, and mapped while a search uses it: as the picture of one
    // and the reference of the next at the same time.
    struct Texture {
        ID3D11Texture2D* texture = nullptr;
        NV_ENC_REGISTERED_PTR registered = nullptr;
        NV_ENC_INPUT_PTR mapped = nullptr;
        int uses = 0;
    };
    struct Search {
        NV_ENC_OUTPUT_PTR vectors = nullptr;
        size_t picture = 0;
        size_t reference = 0;
    };

    HMODULE library = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api = {};
    void* encoder = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<Texture> textures;
    std::vector<Search> searches;  // a ring
    size_t started = 0;
    size_t finished = 0;

    size_t IndexOf(ID3D11Texture2D* texture, NVENCSTATUS* status);
    NVENCSTATUS Use(size_t index);
    void Unuse(size_t index);
    ~Session();
};

// The position of `texture` in `textures`, which it joins on its first use.
size_t NvencMotionSearch::Session::IndexOf(ID3D11Texture2D* texture, NVENCSTATUS* status) {
    *status = NV_ENC_SUCCESS;
    for (size_t index = 0; index < textures.size(); ++index) {
        if (textures[index].texture == texture)
            return index;
    }
    NV_ENC_REGISTER_RESOURCE resource = {};
    resource.version = NV_ENC_REGISTER_RESOURCE_VER;
    resource.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    resource.resourceToRegister = texture;
    resource.width = width;
    resource.height = height;
    resource.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    *status = api.nvEncRegisterResource(encoder, &resource);
    if (*status == NV_ENC_SUCCESS) {
        texture->AddRef();  // its address must not come back as another texture
        Texture entry;
        entry.texture = texture;
        entry.registered = resource.registeredResource;
        textures.push_back(entry);
    }
    return textures.size() - 1;
}

NVENCSTATUS NvencMotionSearch::Session::Use(size_t index) {
    Texture& entry = textures[index];
    if (entry.uses == 0) {
        NV_ENC_MAP_INPUT_RESOURCE map = {};
        map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        map.registeredResource = entry.registered;
        const NVENCSTATUS status = api.nvEncMapInputResource(encoder, &map);
        if (status != NV_ENC_SUCCESS)
            return status;
        entry.mapped = map.mappedResource;
    }
    ++entry.uses;
    return NV_ENC_SUCCESS;
}

void NvencMotionSearch::Session::Unuse(size_t index) {
    Texture& entry = textures[index];
    if (--entry.uses == 0) {
        api.nvEncUnmapInputResource(encoder, entry.mapped);
        entry.mapped = nullptr;
    }
}

NvencMotionSearch::Session::~Session() {
    if (encoder) {
        for (Texture& entry : textures) {
            if (entry.mapped)
                api.nvEncUnmapInputResource(encoder, entry.mapped);
            api.nvEncUnregisterResource(encoder, entry.registered);
        }
        for (Search& search : searches) {
            if (search.vectors)
                api.nvEncDestroyMVBuffer(encoder, search.vectors);
        }
        api.nvEncDestroyEncoder(encoder);
    }
    for (Texture& entry : textures)
        entry.texture->Release();
    if (library)
        FreeLibrary(library);
}

NvencMotionSearch::NvencMotionSearch() = default;

NvencMotionSearch::~NvencMotionSearch() {
    Close();
}

bool NvencMotionSearch::Check(int status) {
    if (status != NV_ENC_SUCCESS)
        lastError_ = status;
    return status == NV_ENC_SUCCESS;
}

bool NvencMotionSearch::Open(ID3D11Device* device, int width, int height, size_t atOnce, std::string* error) {
    Close();
    auto fail = [&](const char* step) {
        if (error) {
            char text[96];
            std::snprintf(text, sizeof(text), "motion search: %s (NVENC status %d)", step, lastError_);
            *error = text;
        }
        return false;
    };
    if (!device || width <= 0 || height <= 0) {
        lastError_ = NV_ENC_ERR_INVALID_PARAM;
        return fail("device or size");
    }
    auto session = std::make_unique<Session>();
    session->width = static_cast<uint32_t>(width);
    session->height = static_cast<uint32_t>(height);
    session->library = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto createInstance =
        session->library ? reinterpret_cast<CreateInstance>(
                              GetProcAddress(session->library, "NvEncodeAPICreateInstance"))
                         : nullptr;
    NV_ENCODE_API_FUNCTION_LIST& api = session->api;
    api.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (!Check(createInstance ? createInstance(&api) : NV_ENC_ERR_NO_ENCODE_DEVICE))
        return fail("no NVENC driver");

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open = {};
    open.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    open.device = device;
    open.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    open.apiVersion = NVENCAPI_VERSION;
    const bool opened = Check(api.nvEncOpenEncodeSessionEx(&open, &session->encoder));
    if (!opened)  // the driver wants even a failed session closed, which the destructor does
        return fail("session");

    NV_ENC_CAPS_PARAM query = {};
    query.version = NV_ENC_CAPS_PARAM_VER;
    query.capsToQuery = NV_ENC_CAPS_SUPPORT_MEONLY_MODE;
    int supported = 0;
    if (!Check(api.nvEncGetEncodeCaps(session->encoder, NV_ENC_CODEC_H264_GUID, &query, &supported)))
        return fail("capabilities");
    if (supported <= 0) {
        lastError_ = NV_ENC_ERR_UNSUPPORTED_PARAM;
        return fail("not supported by this GPU");
    }

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - NVENC wants zeroed structures, 0 is its "unset"
    NV_ENC_CONFIG config = {};
    config.version = NV_ENC_CONFIG_VER;
    NV_ENC_INITIALIZE_PARAMS setup = {};
    setup.version = NV_ENC_INITIALIZE_PARAMS_VER;
    setup.encodeGUID = NV_ENC_CODEC_H264_GUID;
    setup.presetGUID = NV_ENC_PRESET_P1_GUID;
    setup.encodeWidth = setup.maxEncodeWidth = setup.darWidth = session->width;
    setup.encodeHeight = setup.maxEncodeHeight = setup.darHeight = session->height;
    setup.frameRateNum = 60;  // of no meaning here, but 0 is refused
    setup.frameRateDen = 1;
    setup.enablePTD = 1;
    setup.enableMEOnlyMode = 1;
    setup.encodeConfig = &config;
    if (!Check(api.nvEncInitializeEncoder(session->encoder, &setup)))
        return fail("setup");

    session->searches.resize(std::max<size_t>(atOnce, 1));
    for (Session::Search& search : session->searches) {
        NV_ENC_CREATE_MV_BUFFER buffer = {};
        buffer.version = NV_ENC_CREATE_MV_BUFFER_VER;
        if (!Check(api.nvEncCreateMVBuffer(session->encoder, &buffer)))
            return fail("result buffer");
        search.vectors = buffer.mvBuffer;
    }
    session_ = std::move(session);
    return true;
}

void NvencMotionSearch::Close() {
    while (session_ && session_->finished != session_->started)
        Finish(nullptr);
    session_.reset();
}

bool NvencMotionSearch::Start(ID3D11Texture2D* picture, ID3D11Texture2D* reference) {
    if (!session_ || !picture || !reference)
        return Check(NV_ENC_ERR_INVALID_PARAM);
    Session& session = *session_;
    if (session.started - session.finished >= session.searches.size())
        return Check(NV_ENC_ERR_NOT_ENOUGH_BUFFER);
    Session::Search& search = session.searches[session.started % session.searches.size()];
    NVENCSTATUS status = NV_ENC_SUCCESS;
    search.picture = session.IndexOf(picture, &status);
    if (!Check(status))
        return false;
    search.reference = session.IndexOf(reference, &status);
    if (!Check(status) || !Check(session.Use(search.picture)))
        return false;
    if (!Check(session.Use(search.reference))) {
        session.Unuse(search.picture);
        return false;
    }
    NV_ENC_MEONLY_PARAMS run = {};
    run.version = NV_ENC_MEONLY_PARAMS_VER;
    run.inputWidth = session.width;
    run.inputHeight = session.height;
    run.inputBuffer = session.textures[search.picture].mapped;
    run.referenceFrame = session.textures[search.reference].mapped;
    run.mvBuffer = search.vectors;
    run.bufferFmt = NV_ENC_BUFFER_FORMAT_NV12;
    if (!Check(session.api.nvEncRunMotionEstimationOnly(session.encoder, &run))) {
        session.Unuse(search.picture);
        session.Unuse(search.reference);
        return false;
    }
    ++session.started;
    return true;
}

bool NvencMotionSearch::Finish(std::vector<float>* costs) {
    if (!session_ || session_->finished == session_->started)
        return Check(NV_ENC_ERR_INVALID_CALL);
    Session& session = *session_;
    Session::Search& search = session.searches[session.finished % session.searches.size()];
    ++session.finished;
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - NVENC fills in the picture structure
    NV_ENC_LOCK_BITSTREAM lock = {};
    lock.version = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = search.vectors;
    const bool locked = Check(session.api.nvEncLockBitstream(session.encoder, &lock));
    bool complete = locked;
    if (locked) {
        const size_t count = static_cast<size_t>(Blocks(static_cast<int>(session.width))) *
                             static_cast<size_t>(Blocks(static_cast<int>(session.height)));
        // A driver that states no size (0) is taken at its word that the search succeeded.
        const bool tooShort =
            lock.bitstreamSizeInBytes != 0 && lock.bitstreamSizeInBytes < count * sizeof(NV_ENC_H264_MV_DATA);
        complete = Check(lock.bitstreamBufferPtr && !tooShort ? NV_ENC_SUCCESS : NV_ENC_ERR_GENERIC);
        if (costs && complete) {
            const auto* blocks = static_cast<const NV_ENC_H264_MV_DATA*>(lock.bitstreamBufferPtr);
            costs->resize(count);
            std::transform(blocks, blocks + costs->size(), costs->begin(), [](const NV_ENC_H264_MV_DATA& block) {
                return static_cast<float>(block.mbCost) / kBlockPixels;
            });
        }
        session.api.nvEncUnlockBitstream(session.encoder, search.vectors);
    }
    session.Unuse(search.picture);
    session.Unuse(search.reference);
    return complete;
}

}  // namespace ce::media
