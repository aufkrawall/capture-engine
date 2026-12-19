#include "app_audio_capture_internal.h"


bool AppAudioCapture::GetNextPacket(AudioPacket& packet) {
    FinalizePendingAsyncStart();
    if (!isCapturing.load(std::memory_order_acquire) && !isMonitoring.load(std::memory_order_acquire) &&
        targetPID.load(std::memory_order_acquire) != 0 && !asyncStartInProgress.load(std::memory_order_acquire)) {
        targetPID.store(0, std::memory_order_release);
    }
    return packetQueue.Pop(packet);
}

void AppAudioCapture::DiscardPendingPackets() {
    if (const size_t discarded = packetQueue.Clear(); discarded > 0) {
        DLL_Log("[AppAudioCapture] Discarding %zu queued packets for PID %lu", discarded, targetPID.load());
    }
}

size_t AppAudioCapture::PendingPacketCount() {
    return packetQueue.Size();
}
