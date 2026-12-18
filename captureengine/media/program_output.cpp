#include "program_output.h"

#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <windows.h>

#include <algorithm>

#include "common/logging/logging.h"
#include "common/platform/process_parent.h"
#include "common/platform/raii_helpers.h"

namespace ce::media {
namespace {

std::string Utf8(const std::wstring& wide) {
    const int length = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr,
                                           nullptr);
    std::string text(static_cast<size_t>(std::max(0, length)), '\0');
    if (length > 0)
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), text.data(), length, nullptr, nullptr);
    return text;
}

std::string EndpointId(IMMDevice* device) {
    LPWSTR id = nullptr;
    if (!device || FAILED(device->GetId(&id)) || !id)
        return {};
    std::string text = Utf8(id);
    CoTaskMemFree(id);
    return text;
}

std::string ProgramName(uint32_t processId) {
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process)
        return {};
    std::string name = Utf8(ce::process_parent::ImageBaseName(process));
    CloseHandle(process);
    return name;
}

bool IsProgramOf(const ProgramSession& session, const AudioConfig& source) {
    if (source.processName.empty())
        return source.processId != 0 && session.processId == source.processId;
    return _stricmp(session.program.c_str(), source.processName.c_str()) == 0;
}

void ReadSessionsOf(IMMDevice* device, bool isDefault, std::vector<ProgramSession>& sessions) {
    ce::ComGuard<IAudioSessionManager2> manager;
    ce::ComGuard<IAudioSessionEnumerator> list;
    int count = 0;
    if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(manager.put()))) ||
        !manager || FAILED(manager->GetSessionEnumerator(list.put())) || !list || FAILED(list->GetCount(&count)))
        return;
    const std::string id = EndpointId(device);
    for (int index = 0; index < count; ++index) {
        ce::ComGuard<IAudioSessionControl> session;
        ce::ComGuard<IAudioSessionControl2> details;
        DWORD processId = 0;
        AudioSessionState state = AudioSessionStateInactive;
        if (FAILED(list->GetSession(index, session.put())) || !session ||
            FAILED(session->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(details.put()))) ||
            !details || FAILED(details->GetProcessId(&processId)) || processId == 0 ||
            FAILED(session->GetState(&state)) || state == AudioSessionStateExpired)
            continue;
        sessions.push_back({ProgramName(processId), processId, id, isDefault, state == AudioSessionStateActive});
    }
}

}  // namespace

std::vector<ProgramSession> ReadProgramSessions() {
    std::vector<ProgramSession> sessions;
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        ce::ComGuard<IMMDeviceEnumerator> enumerator;
        ce::ComGuard<IMMDeviceCollection> outputs;
        ce::ComGuard<IMMDevice> standard;
        UINT count = 0;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                       reinterpret_cast<void**>(enumerator.put()))) &&
            enumerator && SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, outputs.put())) &&
            outputs && SUCCEEDED(outputs->GetCount(&count))) {
            std::string defaultId;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, standard.put())))
                defaultId = EndpointId(standard.get());
            for (UINT index = 0; index < count; ++index) {
                ce::ComGuard<IMMDevice> device;
                if (SUCCEEDED(outputs->Item(index, device.put())) && device)
                    ReadSessionsOf(device.get(), EndpointId(device.get()) == defaultId, sessions);
            }
        }
    }
    if (SUCCEEDED(apartment))
        CoUninitialize();
    return sessions;
}

std::string ChooseProgramOutput(const AudioConfig& source, const std::vector<ProgramSession>& sessions) {
    const ProgramSession* best = nullptr;
    const auto rank = [](const ProgramSession& session) { return (session.playing ? 2 : 0) + (session.defaultOutput ? 1 : 0); };
    for (const ProgramSession& session : sessions) {
        if (IsProgramOf(session, source) && (!best || rank(session) > rank(*best)))
            best = &session;
    }
    return best && !best->defaultOutput ? best->outputId : std::string();
}

void FindProgramOutputs(std::vector<AudioConfig>& sources) {
    const auto records = [](const AudioConfig& source) {
        return source.enabled && source.sourceType == AudioConfig::AppAudio;
    };
    if (std::none_of(sources.begin(), sources.end(), records))
        return;
    const std::vector<ProgramSession> sessions = ReadProgramSessions();
    for (AudioConfig& source : sources) {
        if (!records(source))
            continue;
        source.device = ChooseProgramOutput(source, sessions);
        if (!source.device.empty())
            LogInfo("[ProgramAudio] %s does not play on the default output but on %s", source.processName.c_str(),
                    source.device.c_str());
    }
}

}  // namespace ce::media
