#include "program_audio_sessions.h"

#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <windows.h>

#include <algorithm>
#include <map>
#include <string_view>

#include "common/config/process_selector.h"
#include "common/platform/process_parent.h"
#include "common/platform/raii_helpers.h"
#include "common/platform/utf8.h"

namespace ce::platform {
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

// One process has a session on every output it ever played on, and is looked at once.
using ProgramLines = std::map<uint32_t, std::vector<ProgramImage>>;

void ReadSessionsOf(IMMDevice* device, bool isDefault, ProgramLines& lines, std::vector<ProgramSession>& sessions) {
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
        const auto [line, first] = lines.try_emplace(processId);
        if (first)
            line->second = ReadProgramLine(processId);
        ProgramSession entry{{}, processId, id, isDefault, state == AudioSessionStateActive};
        if (!line->second.empty()) {
            entry.program = line->second.front().name;
            entry.path = line->second.front().path;
            entry.startedBy.assign(line->second.begin() + 1, line->second.end());
        }
        sessions.push_back(std::move(entry));
    }
}

}  // namespace

std::vector<ProgramImage> ReadProgramLine(uint32_t processId) {
    constexpr size_t kLongest = 16;
    std::vector<ProgramImage> line;
    uint64_t childCreated = 0;
    while (processId != 0 && line.size() < kLongest) {
        const HandleGuard process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId));
        if (!process)
            break;
        const uint64_t created = ce::process_parent::CreationTime(process.get());
        // The parent may have ended, and its PID then belongs to a program that has nothing to do with this one.
        if (!line.empty() && !ce::process_parent::ParentPredatesChild(created, childCreated))
            break;
        childCreated = created;
        const std::string path = Utf8(ce::process_parent::ImagePath(process.get()));
        const size_t separator = path.find_last_of("\\/");
        line.push_back({processId, separator == std::string::npos ? path : path.substr(separator + 1), path});
        DWORD parent = 0;
        processId = ce::process_parent::QueryParentProcessId(process.get(), &parent) ? parent : 0;
    }
    return line;
}

std::vector<ProgramSession> ReadProgramSessions() {
    std::vector<ProgramSession> sessions;
    ProgramLines lines;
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
                    ReadSessionsOf(device.get(), EndpointId(device.get()) == defaultId, lines, sessions);
            }
        }
    }
    if (SUCCEEDED(apartment))
        CoUninitialize();
    return sessions;
}

bool IsSessionOf(const ProgramSession& session, const std::string& selector, uint32_t processId) {
    const std::wstring wanted = ce::utf8::ToWide(selector);
    const auto is = [&](uint32_t id, const std::string& name, const std::string& path) {
        if (selector.empty())
            return processId != 0 && id == processId;
        return !name.empty() &&
               ce::config::ProcessSelectorMatches(std::wstring_view(wanted), std::wstring_view(ce::utf8::ToWide(name)),
                                                  std::wstring_view(ce::utf8::ToWide(path)));
    };
    return is(session.processId, session.program, session.path) ||
           std::any_of(session.startedBy.begin(), session.startedBy.end(),
                       [&](const ProgramImage& image) { return is(image.processId, image.name, image.path); });
}

}  // namespace ce::platform
