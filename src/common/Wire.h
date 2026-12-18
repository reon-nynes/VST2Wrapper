#pragma once
#include "Types.h"
namespace nytera
{
enum class ControlCommand : uint32_t
{
    hello = 1, inspect, poll, shutdown, openEditor, closeEditor, prepare,
    captureState, restoreState, connectAudio, parameter, display, fixture, releaseAudio, programs, attach
};
inline std::string controlEndpoint(const std::string& token) { return "\\\\.\\pipe\\Nytera-" + token; }
inline std::wstring brokerStopName(const std::string& token) { return L"Local\\Nytera-Stop-" + std::wstring(token.begin(), token.end()); }
struct Frame
{
    ControlCommand command = ControlCommand::hello;
    uint32_t requestId = 0;
    bool failed = false;
    Bytes payload;
};
Bytes encodeFrame(const Frame&);
Result<Frame> decodeFrame(std::span<const std::byte>);
Result<uint32_t> framePayloadSize(std::span<const std::byte> header);
}
