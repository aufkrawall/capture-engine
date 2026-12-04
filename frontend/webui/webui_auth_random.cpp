// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_auth.h"

#include <windows.h>

#include <bcrypt.h>

#include <algorithm>

namespace ce::frontend::webui {

// The only place in the frontend that touches the system random generator. BCRYPT_USE_SYSTEM_PREFERRED_RNG
// needs no algorithm handle and no cleanup; the process links bcrypt.lib already for the crash handler path.
bool SystemRandomBytes(uint8_t* buffer, size_t length) {
    if (!buffer || length == 0)
        return false;
    size_t done = 0;
    while (done < length) {
        const ULONG chunk = static_cast<ULONG>((std::min)(length - done, static_cast<size_t>(1u << 16)));
        const NTSTATUS status = BCryptGenRandom(nullptr, buffer + done, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        if (status < 0)
            return false;
        done += chunk;
    }
    return true;
}

}  // namespace ce::frontend::webui
