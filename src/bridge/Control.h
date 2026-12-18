#pragma once
#include "common/Native.h"
#include "common/Wire.h"
#include <chrono>
#include <atomic>
#include <memory>
namespace nytera
{
class Control
{
public:
    Control() = default;
    Control(Control&&) noexcept = default;
    ~Control()
    {
        // A worker with its editor closed waits indefinitely on the request event.
        pipe.reset();
        if (notifyHelper && wake.valid()) SetEvent(wake.get());
    }
    static Result<Control> server(const std::wstring& endpoint);
    static Result<Control> connect(const std::wstring& endpoint, std::chrono::milliseconds, DWORD expectedServerPid = 0);
    Status accept(std::chrono::milliseconds, HANDLE host = nullptr, HANDLE shutdown = nullptr);
    bool clientIs(DWORD pid) const;
    bool disconnect() { return DisconnectNamedPipe(pipe.get()) != FALSE; }
    Status send(const Frame&, std::chrono::milliseconds);
    Result<Frame> receive(std::chrono::milliseconds);
    Result<bool> available() const;
    HANDLE requestEvent() const { return wake.get(); }
    HANDLE notificationEvent() const { return notifications.get(); }
    void cancel() noexcept { if (cancelled) *cancelled = true; if (pipe.valid()) CancelIoEx(pipe.get(), nullptr); }
private:
    explicit Control(HANDLE handle) : pipe(handle) {}
    Status transfer(std::span<std::byte>, bool writing, std::chrono::steady_clock::time_point deadline);
    Handle pipe, wake, notifications;
    bool notifyHelper = false;
    std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
};
}
