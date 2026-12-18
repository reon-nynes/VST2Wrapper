#pragma once
#include "common/Native.h"
#include "common/Processing.h"
#include <memory>
#include <array>
#include <optional>

namespace nytera
{
// Synchronous rendering needs one block and room for a previous generation finishing after reset.
constexpr uint32_t audioSlotCount = 2;
constexpr uint32_t midiCapacity = 4096;
constexpr uint32_t midiByteCapacity = 1024 * 1024;

struct MidiDescriptor { int64_t sample; uint32_t offset, length; };
struct SharedMidi
{
    uint32_t count = 0, used = 0;
    std::array<MidiDescriptor, midiCapacity> events;
    std::array<std::byte, midiByteCapacity> bytes;
    bool push(int64_t sample, std::span<const std::byte>) noexcept;
    bool valid() const noexcept;
};
struct TransportMarker { uint32_t offset, reserved; TransportSnapshot snapshot; };
struct SharedTransport
{
    uint32_t count = 0, reserved = 0;
    std::array<TransportMarker, 4096> markers;
    bool valid(uint32_t quantum, int64_t start) const noexcept;
};
struct SharedParameters
{
    uint32_t count = 0, reserved = 0;
    std::array<ParameterEvent, 8192> events;
    bool push(ParameterEvent) noexcept;
    bool valid(uint32_t quantum) const noexcept;
};
static_assert(sizeof(TransportMarker) == 80);
struct alignas(64) SharedAudioHeader
{
    uint32_t magic, version, quantum, inputs, outputs, slots;
    volatile LONG generation, error, underruns;
    uint32_t parameterCount, programCount, reserved;
    volatile LONG64 programSequence;
    uint32_t padding[2];
};
struct alignas(64) AudioSlotHeader
{
    volatile LONG state;
    uint32_t generation;
    uint64_t sequence;
    TransportSnapshot transport;
    uint32_t frames, error;
    std::byte reserved[32];
};
static_assert(sizeof(SharedAudioHeader) == 64);
static_assert(offsetof(SharedAudioHeader, programSequence) == 48);
static_assert(sizeof(AudioSlotHeader) == 128);
static_assert(offsetof(AudioSlotHeader, transport) == 16);
static_assert(sizeof(MidiDescriptor) == 16);

class SharedAudio
{
public:
    static Result<std::unique_ptr<SharedAudio>> create(const std::wstring&, const ProcessConfig&);
    static Result<std::unique_ptr<SharedAudio>> open(const std::wstring&, const ProcessConfig&);
    ~SharedAudio();
    SharedAudioHeader& header() const { return *static_cast<SharedAudioHeader*>(view); }
    AudioSlotHeader& slot(uint32_t index) const;
    float* input(uint32_t slot, uint32_t channel) const;
    float* output(uint32_t slot, uint32_t channel) const;
    SharedMidi& inputMidi(uint32_t slot) const;
    SharedMidi& outputMidi(uint32_t slot) const;
    SharedTransport& transportMarkers(uint32_t slot) const;
    SharedParameters& parameters(uint32_t slot) const;
    uint64_t parameterSequence(uint32_t index) const;
    uint64_t programSequence() const;
    void acknowledge(const ParameterEvent&) const;
    void acknowledgeState(uint64_t sequence) const;
    HANDLE readyEvent() const { return ready.get(); }
    HANDLE doneEvent() const { return done.get(); }
    const ProcessConfig config;
    const uint32_t quantum;
    const std::wstring name;
private:
    SharedAudio(std::wstring, ProcessConfig);
    static Result<std::unique_ptr<SharedAudio>> map(const std::wstring&, const ProcessConfig&, bool create);
    void* view = nullptr;
    Handle mapping, ready, done;
    size_t inputOffset, outputOffset, inputMidiOffset, outputMidiOffset, transportOffset, parameterOffset, slotOffset, slotBytes, totalBytes;
};

class AudioTransport
{
public:
    static Result<std::unique_ptr<AudioTransport>> create(const std::wstring&, const ProcessConfig&);
    ProcessResult process(AudioBlockView, EventBlockView, const TransportSnapshot&) noexcept;
    ProcessResult process(DoubleAudioBlockView, EventBlockView, const TransportSnapshot&) noexcept;
    void reset() noexcept;
    void setStopEvent(HANDLE event) noexcept { stopEvent = event; }
    void setWorker(Handle handle) noexcept { worker = std::move(handle); }
    uint32_t latency() const noexcept { return 0; }
    const std::wstring& name() const { return memory->name; }
    SharedAudio& shared() { return *memory; }
    std::vector<ParameterEvent> parameterCheckpoint() const;
    void skipSamples(uint64_t count) noexcept;
    void restoreCheckpoint(uint32_t program, std::span<const float> values, uint64_t sequence);
private:
    explicit AudioTransport(std::unique_ptr<SharedAudio>);
    void resetTransport() noexcept;
    int submit(AudioBlockView, const TransportSnapshot&) noexcept;
    bool waitForOutput(uint32_t slot, uint64_t sequence, uint32_t frames, bool offline) noexcept;
    void reap() noexcept;
    std::unique_ptr<SharedAudio> memory;
    HANDLE stopEvent = nullptr;
    Handle worker;
    std::vector<float> precisionInput, precisionOutput;
    std::unique_ptr<SharedMidi> midiScratch;
    std::unique_ptr<SharedParameters> parameterScratch;
    std::vector<float> parameterValues;
    std::vector<uint8_t> parameterSeen;
    std::vector<uint64_t> parameterSequences;
    std::optional<ParameterEvent> programEvent;
    int64_t clock = 0, expectedProject = 0;
    uint64_t nextSequence = 0;
    uint32_t generation = 1;
    bool hadTransport = false, wasPlaying = false, pendingNotesOff = false;
};
}
