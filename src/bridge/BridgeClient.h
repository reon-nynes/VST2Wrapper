#pragma once
#include "common/Manifest.h"
#include "common/Processing.h"
#include "common/Wire.h"
#include "common/State.h"
#include <optional>
#include <chrono>
#include <memory>
#include <functional>

namespace nytera
{
enum class BridgePhase { stopped, starting, ready, failed };
struct BridgeStatus { BridgePhase phase = BridgePhase::stopped; std::string diagnostic; };
class BridgeClient
{
public:
    BridgeClient();
    ~BridgeClient();
    BridgeClient(const BridgeClient&) = delete;
    BridgeClient& operator=(const BridgeClient&) = delete;
    Status start(const Manifest&, const std::filesystem::path& helper, const std::filesystem::path& source, std::function<bool()> cancelled = {});
    Result<Bytes> request(ControlCommand, std::span<const std::byte> = {}, std::chrono::milliseconds timeout = std::chrono::seconds(10));
    void stop() noexcept;
    BridgeStatus status() const noexcept;
    Status retry();
    Status retry(const std::optional<ProcessConfig>&, unsigned attempt);
    void wake() noexcept;
    void waitForUpdate(std::chrono::milliseconds timeout, bool awaitingDelivery);
    bool takeRetry(bool clicked);
    void resetRetries();
    bool hasPendingUpdates(bool includeParameters) const noexcept;
    bool hasPendingParameters() const noexcept;
    bool isCurrent(const HostNotification&) const noexcept;
    uint64_t parameterSequence() const noexcept;
    Result<std::vector<HostNotification>> takeNotifications();
    uint32_t processId() const noexcept;
    std::string endpoint() const;
    Status openEditor(uint64_t parentWindow, float scale = 1.0f);
    void closeEditor() noexcept;
    Size editorSize() const noexcept;
    Status prepare(const ProcessConfig&);
    Status releaseAudio();
    void enqueueParameter(const ParameterEvent&) noexcept;
    Result<ParameterDisplay> parameterDisplay(uint32_t index);
    Result<std::vector<float>> parameterValues();
    Status flushParameters(bool deferNew = false);
    Result<StateEnvelope> captureState(std::chrono::milliseconds timeout = std::chrono::seconds(10));
    Status restoreState(const StateEnvelope&);
    std::optional<StateEnvelope> lastState() const;
    Result<ProgramInfo> programInfo();
    double tailLengthSeconds() const noexcept;
    ProcessResult process(AudioBlockView, EventBlockView, const TransportSnapshot&) noexcept;
    ProcessResult process(DoubleAudioBlockView, EventBlockView, const TransportSnapshot&) noexcept;
    uint32_t latencySamples() const noexcept;
    void resetProcessing() noexcept;
private:
    struct Impl;
    Status startSession(const Manifest&, const std::filesystem::path&, const std::filesystem::path&, std::function<bool()>, unsigned attempt);
    Status applyState(const StateEnvelope&, uint64_t sequenceBarrier, std::chrono::milliseconds timeout);
    std::unique_ptr<Impl> impl;
};
}
