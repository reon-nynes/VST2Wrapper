#include "Control.h"
#include <sddl.h>
#include <algorithm>
#include <thread>
namespace nytera
{
static DWORD remainingTime(std::chrono::steady_clock::time_point deadline)
{
    auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    return static_cast<DWORD>(std::clamp<int64_t>(milliseconds, 0, MAXDWORD - 1));
}
static bool waitForIo(HANDLE event, std::chrono::steady_clock::time_point deadline)
{
    // Creating a child HWND in another process can synchronously notify its
    // parent. Dispatch sent messages while waiting, without running arbitrary
    // posted UI commands inside a control request.
    for (;;)
    {
        auto result = MsgWaitForMultipleObjectsEx(1, &event, remainingTime(deadline), QS_SENDMESSAGE, MWMO_INPUTAVAILABLE);
        if (result == WAIT_OBJECT_0) return true;
        if (result != WAIT_OBJECT_0 + 1 || std::chrono::steady_clock::now() >= deadline) return false;
        MSG message;
        PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
    }
}
static std::wstring requestEventName(const std::wstring& endpoint)
{
    return L"Local\\" + std::filesystem::path(endpoint).filename().wstring() + L"-request";
}
Result<Control> Control::server(const std::wstring& endpoint)
{
    Control channel;
    auto name = requestEventName(endpoint);
    channel.wake.reset(CreateEventW(nullptr, FALSE, FALSE, name.c_str()));
    channel.notifications.reset(CreateEventW(nullptr, TRUE, FALSE, (name + L"-notifications").c_str()));
    if (!channel.wake.valid() || !channel.notifications.valid()) return Failure{ErrorCode::io, "Cannot create bridge events"};
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr))
        return Failure{ErrorCode::io, "Cannot create pipe security descriptor"};
    SECURITY_ATTRIBUTES attributes {sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
    HANDLE pipe = CreateNamedPipeW(endpoint.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, &attributes);
    LocalFree(descriptor);
    if (pipe == INVALID_HANDLE_VALUE) return Failure{ErrorCode::io, "Cannot create bridge pipe " + std::to_string(GetLastError())};
    channel.pipe.reset(pipe);
    channel.notifyHelper = true;
    return channel;
}
Result<Control> Control::connect(const std::wstring& endpoint, std::chrono::milliseconds timeout, DWORD expectedServerPid)
{
    auto deadline = std::chrono::steady_clock::now() + timeout;
    do
    {
        HANDLE pipe = CreateFileW(endpoint.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe != INVALID_HANDLE_VALUE)
        {
            Control channel(pipe);
            auto name = requestEventName(endpoint);
            channel.wake.reset(OpenEventW(expectedServerPid ? EVENT_MODIFY_STATE : SYNCHRONIZE, FALSE, name.c_str()));
            if (!channel.wake.valid()) return Failure{ErrorCode::io, "Cannot open bridge request event"};
            if (expectedServerPid)
            {
                ULONG serverPid = 0;
                if (!GetNamedPipeServerProcessId(pipe, &serverPid) || serverPid != expectedServerPid)
                    return Failure{ErrorCode::identity, "Unexpected bridge server process"};
                channel.notifyHelper = true;
                return channel;
            }
            channel.notifications.reset(OpenEventW(EVENT_MODIFY_STATE, FALSE, (name + L"-notifications").c_str()));
            if (!channel.notifications.valid()) return Failure{ErrorCode::io, "Cannot open notification event"};
            return channel;
        }
        auto error = GetLastError();
        if (error != ERROR_PIPE_BUSY && error != ERROR_FILE_NOT_FOUND) return Failure{ErrorCode::io, "Cannot connect bridge pipe " + std::to_string(error)};
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < deadline);
    return Failure{ErrorCode::timeout, "Bridge connection timed out"};
}
bool Control::clientIs(DWORD pid) const
{
    ULONG clientPid = 0;
    return GetNamedPipeClientProcessId(pipe.get(), &clientPid) && clientPid == pid;
}
Status Control::accept(std::chrono::milliseconds timeout, HANDLE host, HANDLE shutdown)
{
    if (*cancelled) return Failure{ErrorCode::disconnected, "Helper launch cancelled"};
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    OVERLAPPED operation {};
    operation.hEvent = event.get();
    if (ConnectNamedPipe(pipe.get(), &operation)) return std::monostate{};
    auto error = GetLastError();
    if (error == ERROR_PIPE_CONNECTED) return std::monostate{};
    if (error != ERROR_IO_PENDING) return Failure{ErrorCode::io, "Bridge accept failed"};
    if (*cancelled) CancelIoEx(pipe.get(), &operation);
    // Only the broker has a parent/last-owner wait. Session pipes also dispatch sent HWND messages.
    HANDLE handles[] {event.get(), host, shutdown};
    const auto result = host ? WaitForMultipleObjects(3, handles, FALSE, static_cast<DWORD>(timeout.count()))
                             : waitForIo(event.get(), std::chrono::steady_clock::now() + timeout) ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
    if (result != WAIT_OBJECT_0)
    {
        CancelIoEx(pipe.get(), &operation);
        DWORD ignored;
        GetOverlappedResult(pipe.get(), &operation, &ignored, TRUE);
        if (result != WAIT_TIMEOUT) return Failure{ErrorCode::disconnected, "Bridge owner exited"};
        return Failure{ErrorCode::timeout, "Helper did not connect"};
    }
    DWORD ignored;
    if (!GetOverlappedResult(pipe.get(), &operation, &ignored, FALSE)) return Failure{ErrorCode::disconnected, "Helper connection closed"};
    return std::monostate{};
}
Status Control::transfer(std::span<std::byte> bytes, bool writing, std::chrono::steady_clock::time_point deadline)
{
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.valid()) return Failure{ErrorCode::io, "Cannot create IO event"};
    while (!bytes.empty())
    {
        if (*cancelled) return Failure{ErrorCode::disconnected, "Helper channel cancelled"};
        OVERLAPPED operation {};
        operation.hEvent = event.get();
        ResetEvent(event.get());
        DWORD transferred = 0;
        auto amount = static_cast<DWORD>(std::min<size_t>(bytes.size(), 1024 * 1024));
        BOOL success = writing ? WriteFile(pipe.get(), bytes.data(), amount, &transferred, &operation)
                               : ReadFile(pipe.get(), bytes.data(), amount, &transferred, &operation);
        if (!success && GetLastError() != ERROR_IO_PENDING) return Failure{ErrorCode::disconnected, "Helper pipe disconnected"};
        // A large write may need the helper to read before it can complete.
        if (writing && notifyHelper) SetEvent(wake.get());
        if (!success)
        {
            if (*cancelled) CancelIoEx(pipe.get(), &operation);
            if (!waitForIo(event.get(), deadline))
            {
                CancelIoEx(pipe.get(), &operation);
                GetOverlappedResult(pipe.get(), &operation, &transferred, TRUE);
                return Failure{ErrorCode::timeout, "Helper request timed out"};
            }
            if (!GetOverlappedResult(pipe.get(), &operation, &transferred, FALSE))
                return Failure{ErrorCode::disconnected, "Helper IO failed"};
            // The first wake can arrive before a pending write is visible to PeekNamedPipe.
            if (writing && notifyHelper) SetEvent(wake.get());
        }
        if (transferred == 0) return Failure{ErrorCode::disconnected, "Helper pipe closed"};
        bytes = bytes.subspan(transferred);
    }
    return std::monostate{};
}
Status Control::send(const Frame& frame, std::chrono::milliseconds timeout)
{
    auto data = encodeFrame(frame);
    return transfer(data, true, std::chrono::steady_clock::now() + timeout);
}
Result<Frame> Control::receive(std::chrono::milliseconds timeout)
{
    auto deadline = std::chrono::steady_clock::now() + timeout;
    Bytes bytes(24);
    auto header = transfer(bytes, false, deadline);
    if (auto* failure = std::get_if<Failure>(&header)) return *failure;
    auto size = framePayloadSize(bytes);
    if (auto* failure = std::get_if<Failure>(&size)) return *failure;
    bytes.resize(24 + std::get<uint32_t>(size));
    auto payload = transfer(std::span(bytes).subspan(24), false, deadline);
    if (auto* failure = std::get_if<Failure>(&payload)) return *failure;
    return decodeFrame(bytes);
}
Result<bool> Control::available() const
{
    DWORD available = 0;
    if (!PeekNamedPipe(pipe.get(), nullptr, 0, nullptr, &available, nullptr))
        return Failure{ErrorCode::disconnected, "Helper pipe closed"};
    return available != 0;
}
}
