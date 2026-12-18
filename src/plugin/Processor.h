#pragma once
#include <juce_audio_processors/juce_audio_processors.h>
#include "ModuleBinding.h"
#include "bridge/BridgeClient.h"
#include <condition_variable>
#include <mutex>
#include <thread>
namespace nytera
{
class Parameter;
class Processor final : public juce::AudioProcessor, private juce::AsyncUpdater, private juce::VST3ClientExtensions
{
public:
    Processor();
    ~Processor() override;
    const juce::String getName() const override { return juce::String::fromUTF8(moduleDisplayName()); }
    void prepareToPlay(double, int) override;
    void releaseResources() override;
    void reset() override { client.resetProcessing(); }
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void processBlock(juce::AudioBuffer<double>&, juce::MidiBuffer&) override;
    void processBlockBypassed(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void processBlockBypassed(juce::AudioBuffer<double>&, juce::MidiBuffer&) override;
    bool supportsDoublePrecisionProcessing() const override { return true; }
    bool isBusesLayoutSupported(const BusesLayout&) const override;
    bool hasEditor() const override { return moduleBinding().hasEditor; }
    juce::AudioProcessorEditor* createEditor() override;
    bool acceptsMidi() const override { return moduleBinding().midiInput; }
    bool producesMidi() const override { return moduleBinding().midiOutput; }
    double getTailLengthSeconds() const override { return tailDuration.load(); }
    int getNumPrograms() override { return static_cast<int>(moduleBinding().programs.names.size()); }
    int getCurrentProgram() override { return currentProgram.load(); }
    void setCurrentProgram(int) override;
    const juce::String getProgramName(int) override;
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock&) override;
    void setStateInformation(const void*, int) override;
    Status ensureStarted();
    void retrySource();
    BridgeClient& bridge() { return client; }
    juce::String diagnostic() const;
    void setPrefetch(bool value) { prefetch = value; }
    juce::VST3ClientExtensions* getVST3ClientExtensions() override { return this; }
private:
    void setIHostApplication(Steinberg::FUnknown*) override;
    static BusesProperties makeBuses();
    template<class Sample> void processBuffer(juce::AudioBuffer<Sample>&, juce::MidiBuffer&, bool bypass = false);
    TransportSnapshot transportSnapshot() const;
    void handleAsyncUpdate() override;
    void runUpdates(std::stop_token);
    Status reload(unsigned attempt);
    void finishRecovery();
    void collectUpdates();
    Status startSource();
    void syncPrograms(const ProgramInfo&, bool mirror);
    void cacheState(const StateEnvelope&);
    std::unique_ptr<struct ExtractedPayload> payload;
    BridgeClient client;
    mutable std::recursive_mutex lifecycleMutex;
    std::vector<MidiEvent> inputMidi;
    juce::MidiBuffer outputMidi;
    int64_t processingPosition = 0;
    bool prefetch = false;
    std::atomic<int (*)()> hostRealtimeQuery {nullptr};
    std::atomic<bool> audioReady {false};
    std::atomic<bool> pendingNotesOff {false};
    std::optional<ProcessConfig> lastConfig;
    juce::String runtimeDiagnostic;
    size_t displayCursor = 0;
    uint64_t cleanDisplaySequence = UINT64_MAX;
    std::atomic<double> tailDuration {moduleBinding().tailSeconds};
    std::atomic<int> currentProgram {static_cast<int>(moduleBinding().programs.current)};
    juce::StringArray programNames;
    juce::SpinLock programNameLock;
    std::vector<HostNotification> notifications;
    std::optional<ProgramInfo> refreshedPrograms;
    std::atomic<uint64_t> sourceRevision {0};
    uint64_t notificationRevision = 0;
    Parameter* displayRequest = nullptr;
    std::atomic<bool> retryClicked {false}, uiPending {false};
    bool recovered = false;
    std::condition_variable_any updateWake;
    std::jthread updateWorker;
};
}
