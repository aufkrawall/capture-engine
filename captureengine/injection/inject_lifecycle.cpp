#include "inject_lifecycle.h"

#include "common/logging/logging.h"
#include "common/ipc/session_ipc_security.h"
#include "common/ipc/shared_defs.h"

InjectLifecycleControl::~InjectLifecycleControl() {
    if (hostStoppingEvent_)
        CloseHandle(hostStoppingEvent_);
}

bool InjectLifecycleControl::Initialize() {
    wchar_t eventName[64] = {};
    GenerateInjectHostStoppingEventName(eventName, _countof(eventName));
    hostStoppingEvent_ =
        CreateEventW(ce::session_ipc_security::SharedSecurityAttributes(), TRUE, FALSE, eventName);
    if (hostStoppingEvent_)
        ResetEvent(hostStoppingEvent_);
    else
        LogError("[InjectLifecycle] Failed to create host stopping event (error=%lu)", GetLastError());
    return hostStoppingEvent_ != nullptr;
}

void InjectLifecycleControl::SignalHostStopping() const {
    if (hostStoppingEvent_)
        SetEvent(hostStoppingEvent_);
}
