#include "sensor_broker.h"
#include "common/logging/logging.h"

namespace ce::hardware_sensors {
namespace {
// One poll drains at most this many queued samples; a longer backlog waits for the next poll.
constexpr int kMaximumSamplesPerPoll = 16;
}  // namespace

bool SensorBrokerBackend::Start() {
    const bool enabled = ce::elevation::ServiceEnabled() && config_.enabled != "off";
    HKEY driver = nullptr;
    const bool driverPresent = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\PawnIO", 0,
                                             KEY_READ, &driver) == ERROR_SUCCESS;
    if (driver)
        RegCloseKey(driver);
    if (driverPresent != driverPresent_) {
        driverPresent_ = driverPresent;
        client_.Disconnect();
        snapshot_.Clear();
        nextAttempt_ = 0;
        LogInfo("[Sensors:LHM] PawnIO installation changed; renewing the service sensor subscription");
    }
    if (enabled != enabled_) {
        nextAttempt_ = 0;
        enabled_ = enabled;
    }
    if (!enabled) {
        client_.Disconnect();
        snapshot_.Clear();
        return false;
    }
    if (client_.Connected())
        return true;
    if (GetTickCount64() < nextAttempt_)
        return false;
    nextAttempt_ = GetTickCount64() + 5000;
    ce::elevation::SensorRequest request;
    request.pollIntervalMs = config_.pollIntervalMs;
    bool requested = false;
    static_assert(ce::elevation::kMetricCount == policy::kSelectorCount);
    for (size_t index = 0; index < policy::kSelectorCount; ++index) {
        const std::string& selector = config_.*kSelectorFields[index];
        if (selector.size() >= request.selectors[index].size())
            return false;
        std::memcpy(request.selectors[index].data(), selector.data(), selector.size());
        requested = requested || selector != "off";
    }
    if (!requested)
        return false;
    const bool connected = client_.Connect(ce::elevation::ControllerPid());
    // An older installed service speaks a narrower sensor request. It is left alone, and the local backend keeps
    // running instead of stopping for every attempt.
    if (connected && !client_.SupportsSensorRequest()) {
        client_.Disconnect();
        if (!failureLogged_)
            LogWarn("[Sensors:LHM] The installed elevation service is older than this build; using the local sensor "
                    "backend");
        failureLogged_ = true;
        return false;
    }
    if (connected)
        stopLocal_();
    // Queue draining is negotiated per connection: the opt-in goes ahead of the subscription, so that every accepted
    // sample is queued from the start, and only to a service that advertises it. An older service drops a connection
    // that sends an operation it does not know, so it never sees the opt-in and keeps answering the latest snapshot.
    const bool subscribed = connected && (!client_.SupportsSensorQueueDrain() || client_.DrainSensorQueue()) &&
                            client_.Subscribe(request);
    if (!subscribed) {
        client_.Disconnect();
        if (!failureLogged_)
            LogWarn("[Sensors:LHM] Elevation service unavailable; using the local sensor backend");
        failureLogged_ = true;
        return false;
    }
    failureLogged_ = false;
    snapshot_.Clear();
    LogInfo(
        "[Sensors:LHM] Switched to the privileged service backend; sensor worker remains at its existing privilege "
        "level");
    return true;
}

void SensorBrokerBackend::Poll() {
    PollSample();
    snapshotDiagnostics_.Report(snapshot_, client_.Connected(), GetTickCount64(), config_.pollIntervalMs,
                                 "privileged");
}

void SensorBrokerBackend::PollSample() {
    if (!Start())
        return;
    // A service that took the queue-drain opt-in answers the oldest sample it has not sent yet and repeats its last
    // one when its queue is empty, so one poll drains every sample that queued while the helper was busy and none of
    // their read times is overwritten unseen. A reply matching the last sample taken, in tick and sequence both, is
    // that repetition and ends the drain. Without the opt-in the service answers the latest snapshot, one per poll.
    const int attempts = client_.SupportsSensorQueueDrain() ? kMaximumSamplesPerPoll : 1;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        ce::elevation::SensorSample sample;
        if (!client_.Sample(sample)) {
            snapshot_.Clear();
            lastSampleTickMs_ = 0;
            lastSampleSequence_ = 0;
            return;
        }
        const char* end = static_cast<const char*>(std::memchr(sample.line.data(), 0, sample.line.size()));
        if (!end || sample.sampledTickMs > GetTickCount64()) {
            client_.Disconnect();
            snapshot_.Clear();
            lastSampleTickMs_ = 0;
            lastSampleSequence_ = 0;
            return;
        }
        if (end == sample.line.data()) {
            snapshot_.Clear();
            return;
        }
        BridgeMessage message;
        if (!ParseBridgeMessage(std::string_view(sample.line.data(), static_cast<size_t>(end - sample.line.data())),
                                message) ||
            message.kind != BridgeMessageKind::Sample) {
            LogWarn("[Sensors:LHM] Rejected malformed service sample");
            client_.Disconnect();
            snapshot_.Clear();
            lastSampleTickMs_ = 0;
            lastSampleSequence_ = 0;
            return;
        }
        if (sample.sampledTickMs == lastSampleTickMs_ && message.snapshot.sequence == lastSampleSequence_)
            break;  // the service repeated its last sample: its queue is drained
        message.snapshot.receivedTickMs = sample.sampledTickMs;
        const char* const limit = sample.line.data() + sample.line.size();
        const char* const times = end + 1;
        const char* const timesEnd =
            times < limit ? static_cast<const char*>(std::memchr(times, 0, static_cast<size_t>(limit - times)))
                          : nullptr;
        BridgeMessage timing;
        if (timesEnd && ParseBridgeMessage(std::string_view(times, static_cast<size_t>(timesEnd - times)), timing) &&
            timing.kind == BridgeMessageKind::ReadTimes)
            message.snapshot.readTimes = timing.snapshot.readTimes;
        if (listener_)
            listener_(message.snapshot);
        lastSampleTickMs_ = sample.sampledTickMs;
        lastSampleSequence_ = message.snapshot.sequence;
        snapshot_.Store(std::move(message.snapshot));
    }
}

HardwareSensorSnapshot SensorBrokerBackend::Snapshot() const {
    return snapshot_.Read(client_.Connected(), GetTickCount64());
}
}  // namespace ce::hardware_sensors
