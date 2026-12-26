#include "BridgeClient.h"
#include "Control.h"
#include "AudioTransport.h"
#include "common/Codec.h"
#include "common/Deadline.h"
#include "common/BoundedQueue.h"
#include <bcrypt.h>
#include <mutex>
#include <atomic>
#include <cmath>
#include <utility>
namespace nytera
{
struct BridgeClient::Impl
{
    static Id128 newId()
    {
        Id128 id;
        if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(id.data()), static_cast<ULONG>(id.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            throw std::runtime_error("Cannot generate instance ID");
        return id;
    }
    struct Channel
    {
        std::unique_ptr<Control> control;
        uint32_t sequence = 0;
        std::string token;
        explicit Channel(const Id128& id, DWORD brokerPid = 0) : token(hex(id))
        {
            auto endpoint = utf8Path(controlEndpoint(token)).wstring();
            auto server = brokerPid ? Control::connect(endpoint, std::chrono::seconds(5), brokerPid) : Control::server(endpoint);
            if (auto* failure = std::get_if<Failure>(&server)) throw std::runtime_error(failure->message);
            control = std::make_unique<Control>(std::get<Control>(std::move(server)));
        }
    };
    // Each generated VST3 has its own static storage. Share only plain data between
    // modules in this host. Track the owners of each broker generation under the group mutex.
    struct Group
    {
        struct Registry
        {
            DWORD pid, users;
            FILETIME created;
            Id128 token;
            LONG manual, attempt;
        };
        std::wstring name;
        Handle mapping, mutex, retryEvent;
        Registry* registry = nullptr;
        LONG seen = 0;
        Group(const Manifest& manifest, const std::filesystem::path& helper, const std::filesystem::path& source)
        {
            auto entry = std::find_if(manifest.payloads.begin(), manifest.payloads.end(), [](const auto& p) { return p.resourceId == 102; });
            auto hash = entry == manifest.payloads.end() ? sha256(readFile(helper)) : entry->hash;
            name = L"Local\\Nytera-" + std::to_wstring(GetCurrentProcessId()) + L"-" + utf8Path(hex(hash)).wstring();
            if (manifest.shareBridge)
                name += L"-" + utf8Path(hex(sha256(std::as_bytes(std::span(source.native()))))).wstring();
            mutex.reset(CreateMutexW(nullptr, FALSE, (name + L"-lock").c_str()));
            mapping.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Registry), name.c_str()));
            if (!mutex.valid() || !mapping.valid()) throw std::runtime_error("Cannot create shared bridge registry");
            registry = static_cast<Registry*>(MapViewOfFile(mapping.get(), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Registry)));
            if (!registry) throw std::runtime_error("Cannot map shared bridge registry");
            listen(InterlockedCompareExchange(&registry->manual, 0, 0));
        }
        ~Group() { UnmapViewOfFile(registry); }
        void listen(LONG generation)
        {
            seen = generation;
            retryEvent.reset(CreateEventW(nullptr, TRUE, FALSE, (name + L"-retry-" + std::to_wstring(seen)).c_str()));
        }
        bool takeRetry(bool clicked)
        {
            if (clicked && InterlockedCompareExchange(&registry->manual, seen + 1, seen) == seen)
                SetEvent(retryEvent.get());
            auto generation = InterlockedCompareExchange(&registry->manual, 0, 0);
            if (generation == seen) return false;
            listen(generation);
            return true;
        }
    };
    std::shared_ptr<Group> group;
    struct Helper
    {
        Handle process, job, shutdown;
        std::shared_ptr<Group> lease;
        Id128 generation {};
        DWORD pid = 0;
        bool shared = false;
        ~Helper()
        {
            if (shared)
            {
                if (!lease) return;
                auto result = WaitForSingleObject(lease->mutex.get(), INFINITE);
                if (result != WAIT_OBJECT_0 && result != WAIT_ABANDONED) return;
                auto& slot = *lease->registry;
                if (slot.token == generation && --slot.users == 0)
                {
                    slot.pid = 0;
                    SetEvent(shutdown.get());
                }
                ReleaseMutex(lease->mutex.get());
                return;
            }
            if (job.valid()) TerminateJobObject(job.get(), 0);
            if (process.valid()) WaitForSingleObject(process.get(), 300);
        }
        FILETIME creationTime() const
        {
            FILETIME created, exited, kernel, user;
            if (!GetProcessTimes(process.get(), &created, &exited, &kernel, &user))
                throw std::runtime_error("Cannot verify bridge creation time");
            return created;
        }
        void launch(const std::filesystem::path& helper, const std::string& token, bool architecture = false)
        {
            auto name = L"Local\\Nytera-Job-" + utf8Path(token).wstring();
            job.reset(CreateJobObjectW(nullptr, shared ? name.c_str() : nullptr));
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits {};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!job.valid() || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
                throw std::runtime_error("Cannot create helper job");
            std::wstring command = quoteArgument(helper.wstring()) + (architecture ? L" --architecture " : shared ? L" --broker " : L" --serve ")
                + quoteArgument(utf8Path(controlEndpoint(token)).wstring()) + L" " + utf8Path(token).wstring();
            if (shared) command += L" " + std::to_wstring(GetCurrentProcessId());
            STARTUPINFOW startup {sizeof(STARTUPINFOW)};
            PROCESS_INFORMATION information {};
            if (!CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr, FALSE,
                CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &information))
                throw std::runtime_error("Cannot launch helper " + std::to_string(GetLastError()));
            process.reset(information.hProcess);
            Handle thread(information.hThread);
            pid = information.dwProcessId;
            if (!AssignProcessToJobObject(job.get(), process.get()))
            {
                TerminateProcess(process.get(), 1);
                throw std::runtime_error("Cannot attach helper job");
            }
            if (ResumeThread(thread.get()) == static_cast<DWORD>(-1)) throw std::runtime_error("Cannot start helper");
        }
    };
    struct Session : Channel
    {
        using Channel::Channel;
        std::timed_mutex mutex;
        std::shared_ptr<Helper> helper;
        Handle worker;
    };
    std::atomic<std::shared_ptr<Session>> session;
    std::recursive_mutex lifecycle;
    std::atomic<uint64_t> stopEpoch {0};
    std::atomic<BridgePhase> phase {BridgePhase::stopped};
    std::mutex diagnosticMutex;
    std::string diagnostic;
    std::atomic<bool> renderFailed {false}, notesOff {false};
    uint32_t consecutiveUnderruns = 0;
    std::filesystem::path helperPath, sourcePath;
    std::optional<ProcessConfig> preparedConfig;
    uint64_t editorParent = 0;
    float editorScale = 1;
    void fail(const Failure& failure, const std::shared_ptr<Session>& current)
    {
        if (session.load() != current || !current) return;
        ready = false;
        notesOff = true;
        phase = BridgePhase::failed;
        SetEvent(stopEvent.get());
        { std::lock_guard lock(diagnosticMutex); diagnostic = failure.message; }
        current->control->cancel();
        SetEvent(updateEvent.get());
    }
    std::atomic<uint32_t> pid {0};
    std::atomic<uint32_t> editorWidth {480}, editorHeight {320};
    std::atomic<uint32_t> totalLatency {0};
    std::atomic<uint32_t> pipelineLatency {0};
    std::atomic<double> tail {0};
    std::atomic<bool> ready {false}, maintenance {false};
    std::atomic<uint32_t> activeCallbacks {0};
    Handle stopEvent {CreateEventW(nullptr, TRUE, TRUE, nullptr)};
    Handle updateEvent {CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    std::atomic<uint64_t> skippedSamples {0};
    std::timed_mutex stateOperations;
    std::mutex snapshots;
    std::optional<Manifest> binding;
    std::optional<StateEnvelope> completeState, pendingState;
    uint64_t pendingBarrier = 0, stateBarrier = 0, completeBarrier = 0;
    struct Resume
    {
        Impl& owner;
        ~Resume() { owner.maintenance = false; }
    };
    bool pause(std::chrono::milliseconds timeout)
    {
        maintenance = true;
        auto deadline = std::chrono::steady_clock::now() + timeout;
        while (activeCallbacks.load() != 0)
        {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            Sleep(1);
        }
        return true;
    }
    template<class Block> ProcessResult render(Block block, EventBlockView events, const TransportSnapshot& transport) noexcept
    {
        auto silence = [&](ProcessResult result)
        {
            for (auto* output : block.outputs) if (output) std::fill_n(output, block.samples, 0);
            return result;
        };
        if (!ready.load())
        {
            if (block.samples > 0 && events.emit && notesOff.exchange(false))
                for (uint8_t channel = 0; channel < 16; ++channel)
                {
                    std::array<std::byte, 3> off {static_cast<std::byte>(0xb0 | channel), std::byte{123}, std::byte{0}};
                    events.emit(events.context, transport.streamSamples, off);
                }
            return silence(ProcessResult::failed);
        }
        if (maintenance.load()) { skippedSamples.fetch_add(block.samples); return silence(ProcessResult::priming); }
        activeCallbacks.fetch_add(1);
        struct Finish { std::atomic<uint32_t>& count; ~Finish() { count.fetch_sub(1); } } finish {activeCallbacks};
        if (maintenance.load()) { skippedSamples.fetch_add(block.samples); return silence(ProcessResult::priming); }
        if (!audio) return silence(ProcessResult::failed);
        auto skipped = skippedSamples.exchange(0);
        if (skipped) audio->skipSamples(skipped);
        collectParameters(events, block.samples != 0);
        auto result = audio->process(block, events, transport);
        if (result == ProcessResult::underrun) ++consecutiveUnderruns;
        else consecutiveUnderruns = 0;
        if ((result == ProcessResult::failed || consecutiveUnderruns >= 8) && !renderFailed.exchange(true))
            SetEvent(updateEvent.get());
        return result;
    }
    std::unique_ptr<AudioTransport> audio;
    uint32_t audioGeneration = 0;
    using ParameterQueue = BoundedQueue<ParameterEvent, 8192, true>;
    std::unique_ptr<ParameterQueue> parameterQueue = std::make_unique<ParameterQueue>();
    size_t previousParameterEnd = 0;
    std::vector<ParameterEvent> parameterScratch;
    std::atomic<bool> parameterOverflow {false};
    uint32_t parameterCount = 0;
    struct HostParameter
    {
        std::atomic<float> value {0};
        std::atomic<uint64_t> sequence {0};
    };
    std::unique_ptr<HostParameter[]> hostParameters = std::make_unique<HostParameter[]>(65536);
    std::atomic<uint64_t> parameterSequence {0};
    void collectParameters(EventBlockView& events, bool submittingAudio)
    {
        parameterScratch.clear();
        for (auto event : events.parameters)
        {
            if (parameterScratch.size() == 8192) { parameterOverflow = true; break; }
            if (event.sequence == 0) event.sequence = ++parameterSequence;
            parameterScratch.push_back(event);
        }
        ParameterEvent event;
        // Zero-frame calls never submit a slot. Leave queued edits available to
        // the control worker, even if this transport is released before playback.
        if (submittingAudio)
            while (parameterScratch.size() < 8192 && parameterQueue->pop(event)) parameterScratch.push_back(event);
        events.parameters = parameterScratch;
        if (parameterOverflow.load() && audio) InterlockedExchange(&audio->shared().header().error, 1);
    }
    std::string pipeName;
    static Result<Bytes> exchange(const std::shared_ptr<Channel>& current, ControlCommand command, std::span<const std::byte> payload, std::chrono::milliseconds timeout)
    {
        if (!current) return Failure{ErrorCode::disconnected, "Helper is unavailable"};
        Deadline deadline(timeout);
        Frame frame {command, ++current->sequence, false, Bytes(payload.begin(), payload.end())};
        auto sent = current->control->send(frame, deadline.remaining());
        if (auto* failure = std::get_if<Failure>(&sent)) return *failure;
        auto response = current->control->receive(deadline.remaining());
        if (auto* failure = std::get_if<Failure>(&response)) return *failure;
        auto reply = std::get<Frame>(std::move(response));
        if (reply.command != command || reply.requestId != current->sequence) return Failure{ErrorCode::invalidData, "Bridge response ordering mismatch"};
        if (reply.failed)
        {
            Reader reader(reply.payload);
            auto code = static_cast<ErrorCode>(reader.number<uint32_t>());
            return Failure{code, reader.text()};
        }
        return std::move(reply.payload);
    }
    void acquire(Helper& owner, const Manifest& manifest, const std::filesystem::path& helper,
                 const std::filesystem::path& source, Deadline& deadline, unsigned attempt)
    {
        if (!group) group = std::make_shared<Group>(manifest, helper, source);
        auto result = WaitForSingleObject(group->mutex.get(), static_cast<DWORD>(deadline.remaining().count()));
        if (result != WAIT_OBJECT_0 && result != WAIT_ABANDONED) throw std::runtime_error("Shared helper is busy");
        struct Unlock { HANDLE mutex; ~Unlock() { ReleaseMutex(mutex); } } unlock {group->mutex.get()};
        auto& slot = *group->registry;
        owner.shared = true;
        if (slot.pid)
        {
            // A sandbox can acknowledge AssignProcessToJobObject without assigning the process.
            // Check process identity here, then authenticate both pipe endpoints and the worker.
            owner.process.reset(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, slot.pid));
            if (!owner.process.valid() && GetLastError() != ERROR_INVALID_PARAMETER)
                throw std::runtime_error("Cannot verify the current shared bridge");
            if (owner.process.valid() && WaitForSingleObject(owner.process.get(), 0) == WAIT_TIMEOUT)
            {
                auto created = owner.creationTime();
                if (CompareFileTime(&created, &slot.created) == 0)
                {
                    owner.pid = slot.pid;
                    owner.job.reset(OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, (L"Local\\Nytera-Job-" + utf8Path(hex(slot.token)).wstring()).c_str()));
                }
            }
        }
        if (!owner.pid)
        {
            // One launch per automatic attempt, even if a DLL kills the broker during load.
            if (attempt && static_cast<LONG>(attempt) <= InterlockedCompareExchange(&slot.attempt, 0, 0))
                throw std::runtime_error("Shared bridge exited during recovery");
            InterlockedExchange(&slot.attempt, static_cast<LONG>(attempt));
            slot.pid = slot.users = 0;
            slot.token = newId();
        }
        owner.generation = slot.token;
        auto token = hex(slot.token);
        owner.shutdown.reset(CreateEventW(nullptr, TRUE, FALSE, brokerStopName(token).c_str()));
        if (!owner.shutdown.valid()) throw std::runtime_error("Cannot create bridge shutdown event");
        owner.lease = group;
        ++slot.users;
        if (!owner.pid)
        {
            owner.launch(helper, token, manifest.shareArchitecture);
            slot.created = owner.creationTime();
            slot.pid = owner.pid;
        }
    }
    void attach(Session& target, const Id128& id, const Manifest& manifest, const std::filesystem::path& helper,
                const std::filesystem::path& source, Deadline& deadline, unsigned attempt)
    {
        target.helper = std::make_shared<Helper>();
        auto& owner = *target.helper;
        acquire(owner, manifest, helper, source, deadline, attempt);
        auto broker = std::make_shared<Channel>(owner.generation, owner.pid);
        Writer writer;
        writer.text(broker->token);
        writer.raw(id);
        auto reply = exchange(broker, ControlCommand::attach, writer.bytes, deadline.remaining());
        if (auto* failure = std::get_if<Failure>(&reply)) throw std::runtime_error(failure->message);
        Reader reader(std::get<Bytes>(reply));
        auto threadId = reader.number<DWORD>();
        reader.finish();
        target.worker.reset(OpenThread(SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION, FALSE, threadId));
        if (!target.worker.valid() || GetProcessIdOfThread(target.worker.get()) != owner.pid)
            throw std::runtime_error("Cannot monitor shared helper instance");
    }
};
BridgeClient::BridgeClient() : impl(std::make_unique<Impl>()) { impl->parameterScratch.reserve(8192); }
BridgeClient::~BridgeClient() { stop(); }
BridgeStatus BridgeClient::status() const noexcept
{
    try
    {
        auto current = impl->session.load();
        if (current && impl->phase == BridgePhase::ready)
        {
            if (WaitForSingleObject(current->worker.valid() ? current->worker.get() : current->helper->process.get(), 0) == WAIT_OBJECT_0)
                impl->fail({ErrorCode::disconnected, "Source helper exited. Retry to restore the saved instance."}, current);
            else if (impl->renderFailed.exchange(false))
                impl->fail({ErrorCode::plugin, "Source processing failed or repeatedly missed its deadline. Retry the instance."}, current);
        }
        std::lock_guard lock(impl->diagnosticMutex);
        return {impl->phase.load(), impl->diagnostic};
    }
    catch (...) { return {BridgePhase::failed, {}}; }
}
Status BridgeClient::retry()
{
    std::lock_guard lifecycle(impl->lifecycle);
    auto result = retry(impl->preparedConfig, 0);
    if (std::holds_alternative<Failure>(result)) return result;
    if (impl->editorParent && IsWindow(reinterpret_cast<HWND>(impl->editorParent))) return openEditor(impl->editorParent, impl->editorScale);
    return result;
}
Status BridgeClient::retry(const std::optional<ProcessConfig>& config, unsigned attempt)
{
    std::lock_guard lifecycle(impl->lifecycle);
    std::optional<Manifest> binding;
    { std::lock_guard lock(impl->snapshots); binding = impl->binding; }
    if (!binding) return Failure{ErrorCode::identity, "This instance has no bound source"};
    auto saved = lastState();
    stop();
    if (saved) { auto restored = restoreState(*saved); if (auto* failure = std::get_if<Failure>(&restored)) return *failure; }
    auto started = startSession(*binding, impl->helperPath, impl->sourcePath, {}, attempt);
    if (auto* failure = std::get_if<Failure>(&started)) return *failure;
    if (config) { auto prepared = prepare(*config); if (auto* failure = std::get_if<Failure>(&prepared)) return *failure; }
    return std::monostate{};
}
Status BridgeClient::start(const Manifest& manifest, const std::filesystem::path& helper, const std::filesystem::path& source, std::function<bool()> cancelled)
{
    return startSession(manifest, helper, source, std::move(cancelled), 0);
}
Status BridgeClient::startSession(const Manifest& manifest, const std::filesystem::path& helper, const std::filesystem::path& source, std::function<bool()> cancelled, unsigned attempt)
{
    std::lock_guard lifecycle(impl->lifecycle);
    {
        std::lock_guard snapshotLock(impl->snapshots);
        if (impl->binding && (impl->binding->conversionId != manifest.conversionId || impl->binding->sourceHash != manifest.sourceHash))
            return Failure{ErrorCode::identity, "An instance cannot switch its bound source DLL"};
        if (impl->pendingState)
        {
            auto valid = validateStateBinding(*impl->pendingState, manifest);
            if (auto* failure = std::get_if<Failure>(&valid)) return *failure;
        }
        impl->binding = manifest;
    }
    stop();
    auto epoch = impl->stopEpoch.load();
    Deadline deadline(std::chrono::seconds(60));
    std::unique_lock stateOperation(impl->stateOperations, std::defer_lock);
    if (!stateOperation.try_lock_for(deadline.remaining())) return Failure{ErrorCode::timeout, "Previous source operation did not stop"};
    std::shared_ptr<Impl::Session> current;
    impl->phase = BridgePhase::starting;
    impl->helperPath = helper; impl->sourcePath = source;
    impl->renderFailed = false; impl->parameterOverflow = false;
    impl->consecutiveUnderruns = 0;
    { std::lock_guard diagnosticLock(impl->diagnosticMutex); impl->diagnostic.clear(); }
    try
    {
        if (!impl->stopEvent.valid()) throw std::runtime_error("Cannot create source cancellation event");
        if (!impl->pause(deadline.remaining())) throw std::runtime_error("Previous audio callback did not stop");
        impl->maintenance = false;
        ResetEvent(impl->stopEvent.get());
        impl->totalLatency = manifest.initialDelay;
        impl->pipelineLatency = 0;
        impl->tail = manifest.tailSeconds;
        impl->parameterCount = static_cast<uint32_t>(manifest.parameters.size());
        auto id = Impl::newId();
        current = std::make_shared<Impl::Session>(id);
        std::unique_lock lock(current->mutex);
        impl->pipeName = controlEndpoint(current->token);
        auto executable = std::filesystem::absolute(helper);
        auto dll = std::filesystem::absolute(source);
        if (manifest.shareBridge || manifest.shareArchitecture) impl->attach(*current, id, manifest, executable, dll, deadline, attempt);
        else
        {
            current->helper = std::make_shared<Impl::Helper>();
            current->helper->launch(executable, current->token);
        }
        impl->session = current;
        impl->pid = current->helper->pid;
        if (epoch != impl->stopEpoch.load() || (cancelled && cancelled())) throw std::runtime_error("Helper startup cancelled");
        auto connected = current->control->accept(deadline.remaining());
        if (auto* failure = std::get_if<Failure>(&connected)) throw std::runtime_error(failure->message);
        if (!current->control->clientIs(current->helper->pid)) throw std::runtime_error("Unexpected bridge process");
        Writer handshake;
        handshake.text(current->token);
        handshake.text(pathUtf8(dll));
        auto binding = encodeManifest(manifest);
        handshake.number(static_cast<uint32_t>(binding.size()));
        handshake.raw(binding);
        auto response = impl->exchange(current, ControlCommand::hello, handshake.bytes, deadline.remaining());
        if (auto* failure = std::get_if<Failure>(&response)) throw std::runtime_error(failure->message);
        lock.unlock();
        for (int pass = 0; pass < 8; ++pass)
        {
            std::optional<StateEnvelope> pending;
            uint64_t barrier = 0;
            {
                std::lock_guard snapshotLock(impl->snapshots);
                pending = impl->pendingState; barrier = impl->pendingBarrier;
                if (!pending)
                {
                    if (impl->session.load() != current) throw std::runtime_error("Helper startup cancelled");
                    impl->ready = true; impl->phase = BridgePhase::ready; wake(); return std::monostate{};
                }
            }
            auto restored = applyState(*pending, barrier, deadline.remaining());
            if (auto* failure = std::get_if<Failure>(&restored)) throw std::runtime_error(failure->message);
            {
                std::lock_guard snapshotLock(impl->snapshots);
                if (impl->pendingBarrier == barrier) impl->pendingState.reset();
            }
        }
        throw std::runtime_error("State requests did not settle during startup");
    }
    catch (const std::exception& error)
    {
        Failure failure {ErrorCode::plugin, error.what()};
        impl->fail(failure, current);
        if (epoch == impl->stopEpoch.load())
        {
            impl->phase = BridgePhase::failed;
            std::lock_guard diagnosticLock(impl->diagnosticMutex); impl->diagnostic = failure.message;
        }
        impl->session = nullptr;
        impl->pid = 0;
        return failure;
    }
}
Result<Bytes> BridgeClient::request(ControlCommand command, std::span<const std::byte> payload, std::chrono::milliseconds timeout)
{
    Deadline deadline(timeout);
    auto current = impl->session.load();
    if (!current) return Failure{ErrorCode::disconnected, "Helper is unavailable"};
    std::unique_lock lock(current->mutex, std::defer_lock);
    if (!lock.try_lock_for(deadline.remaining())) return Failure{ErrorCode::timeout, "Helper control channel is busy"};
    try
    {
        auto result = impl->exchange(current, command, payload, deadline.remaining());
        if (auto* failure = std::get_if<Failure>(&result)) impl->fail(*failure, current);
        return result;
    }
    catch (const std::exception& error)
    {
        Failure failure {ErrorCode::invalidData, error.what()};
        impl->fail(failure, current); return failure;
    }
}
void BridgeClient::stop() noexcept
{
    ++impl->stopEpoch;
    impl->ready = false;
    if (impl->stopEvent.valid()) SetEvent(impl->stopEvent.get());
    impl->notesOff = true;
    impl->phase = BridgePhase::stopped;
    impl->pid = 0;
    try
    {
        auto current = impl->session.exchange(nullptr);
        wake();
        if (!current) return;
        std::unique_lock lock(current->mutex, std::defer_lock);
        if (lock.try_lock_for(std::chrono::milliseconds(5)))
            impl->exchange(current, ControlCommand::shutdown, {}, std::chrono::milliseconds(100));
        current->control->cancel();
    }
    catch (...) {}
}

void BridgeClient::wake() noexcept { SetEvent(impl->updateEvent.get()); }
void BridgeClient::waitForUpdate(std::chrono::milliseconds timeout, bool awaitingDelivery)
{
    if (awaitingDelivery)
    {
        WaitForSingleObject(impl->updateEvent.get(), INFINITE);
        return;
    }
    auto current = impl->session.load();
    HANDLE handles[4] {impl->updateEvent.get()};
    DWORD count = 1;
    if (current && impl->phase == BridgePhase::ready)
    {
        handles[count++] = current->worker.valid() ? current->worker.get() : current->helper->process.get();
        handles[count++] = current->control->notificationEvent();
    }
    if ((impl->phase == BridgePhase::ready || impl->phase == BridgePhase::failed) && impl->group && impl->group->retryEvent.valid())
        handles[count++] = impl->group->retryEvent.get();
    WaitForMultipleObjects(count, handles, FALSE, timeout == std::chrono::milliseconds::max() ? INFINITE : static_cast<DWORD>(timeout.count()));
}
bool BridgeClient::takeRetry(bool clicked)
{
    return impl->group ? impl->group->takeRetry(clicked) : clicked;
}
void BridgeClient::resetRetries()
{
    if (impl->group) InterlockedExchange(&impl->group->registry->attempt, 0);
}
bool BridgeClient::hasPendingUpdates(bool includeParameters) const noexcept
{
    auto current = impl->session.load();
    return current && ((includeParameters && hasPendingParameters())
        || WaitForSingleObject(current->control->notificationEvent(), 0) == WAIT_OBJECT_0);
}
bool BridgeClient::hasPendingParameters() const noexcept { return !impl->parameterQueue->empty(); }
uint64_t BridgeClient::parameterSequence() const noexcept { return impl->parameterSequence.load(); }
bool BridgeClient::isCurrent(const HostNotification& event) const noexcept
{
    return event.opcode != 0 || event.index < 0 || static_cast<uint32_t>(event.index) >= impl->parameterCount
        || (event.value >= 0 && static_cast<uint64_t>(event.value) >= impl->hostParameters[event.index].sequence.load());
}
Result<std::vector<HostNotification>> BridgeClient::takeNotifications()
{
    try
    {
        auto reply = request(ControlCommand::poll, {}, std::chrono::seconds(2));
        if (auto* failure = std::get_if<Failure>(&reply)) return *failure;
        Reader reader(std::get<Bytes>(reply));
        std::vector<HostNotification> notifications;
        auto count = reader.count(8192);
        for (uint32_t i = 0; i < count; ++i)
        {
            HostNotification event {reader.number<uint32_t>(), reader.number<int32_t>(), reader.number<int64_t>(), reader.real32()};
            if (!isCurrent(event)) continue;
            if (event.opcode == 15 && event.index > 0 && event.value > 0)
            { impl->editorWidth = static_cast<uint32_t>(event.index); impl->editorHeight = static_cast<uint32_t>(event.value); }
            if (event.opcode == 13 && event.value >= 0 && event.value <= INT32_MAX)
                impl->totalLatency = impl->pipelineLatency.load() + static_cast<uint32_t>(event.value);
            notifications.push_back(event);
        }
        reader.finish();
        return notifications;
    }
    catch (const std::exception& error) { return Failure{ErrorCode::invalidData, error.what()}; }
}
uint32_t BridgeClient::processId() const noexcept { return impl->pid.load(); }
std::string BridgeClient::endpoint() const { return impl->pipeName; }
Status BridgeClient::openEditor(uint64_t parentWindow, float scale)
{
    std::lock_guard lifecycle(impl->lifecycle);
    impl->editorParent = parentWindow; impl->editorScale = scale;
    Writer writer;
    writer.number(parentWindow); writer.floating(scale);
    auto reply = request(ControlCommand::openEditor, writer.bytes);
    if (auto* failure = std::get_if<Failure>(&reply)) return *failure;
    try
    {
        Reader reader(std::get<Bytes>(reply));
        impl->editorWidth = reader.number<uint32_t>();
        impl->editorHeight = reader.number<uint32_t>();
        reader.finish();
        return std::monostate{};
    }
    catch (const std::exception& error) { return Failure{ErrorCode::invalidData, error.what()}; }
}
void BridgeClient::closeEditor() noexcept
{
    try
    {
        std::lock_guard lifecycle(impl->lifecycle);
        impl->editorParent = 0;
        if (impl->ready) request(ControlCommand::closeEditor, {}, std::chrono::seconds(2));
    }
    catch (...) {}
}
Size BridgeClient::editorSize() const noexcept { return {impl->editorWidth.load(), impl->editorHeight.load()}; }
Status BridgeClient::prepare(const ProcessConfig& requested)
{
    std::lock_guard lifecycle(impl->lifecycle);
    std::unique_lock operation(impl->stateOperations);
    Impl::Resume resume {*impl};
    if (!impl->pause(std::chrono::seconds(10))) return Failure{ErrorCode::timeout, "Audio did not reach a preparation boundary"};
    auto config = requested;
    config.parameterCount = impl->parameterCount;
    { std::lock_guard lock(impl->snapshots); if (impl->binding) config.programCount = static_cast<uint32_t>(impl->binding->programs.names.size()); }
    if (impl->audio)
        for (auto event : impl->audio->parameterCheckpoint())
            if (!impl->parameterQueue->push(event)) impl->parameterOverflow = true;
    auto name = L"Local\\" + utf8Path(impl->pipeName).filename().wstring() + L"-audio-" + std::to_wstring(++impl->audioGeneration);
    auto created = AudioTransport::create(name, config);
    if (auto* failure = std::get_if<Failure>(&created)) return *failure;
    auto audio = std::get<std::unique_ptr<AudioTransport>>(std::move(created));
    audio->setStopEvent(impl->stopEvent.get());
    auto current = impl->session.load();
    HANDLE worker = nullptr;
    if (!current || !DuplicateHandle(GetCurrentProcess(), current->worker.valid() ? current->worker.get() : current->helper->process.get(),
        GetCurrentProcess(), &worker, SYNCHRONIZE, FALSE, 0))
        return Failure{ErrorCode::disconnected, "Cannot monitor audio worker"};
    audio->setWorker(Handle(worker));
    Writer writer;
    writer.text(pathUtf8(name)); writer.floating(config.sampleRate);
    writer.number(config.maximumBlock); writer.number(config.inputs); writer.number(config.outputs); writer.boolean(config.offline);
    auto connected = request(ControlCommand::connectAudio, writer.bytes);
    if (auto* failure = std::get_if<Failure>(&connected)) return *failure;
    try
    {
        Reader response(std::get<Bytes>(connected));
        auto sourceLatency = response.number<uint32_t>();
        auto tail = response.real64();
        response.finish();
        impl->totalLatency = audio->latency() + sourceLatency;
        impl->pipelineLatency = audio->latency();
        impl->tail = tail;
        impl->audio = std::move(audio);
        impl->preparedConfig = requested;
        {
            std::lock_guard lock(impl->snapshots);
            if (impl->completeState) impl->audio->restoreCheckpoint(impl->completeState->program, impl->completeState->parameters, impl->completeBarrier);
        }
        return std::monostate{};
    }
    catch (const std::exception& error) { return Failure{ErrorCode::invalidData, error.what()}; }
}
ProcessResult BridgeClient::process(AudioBlockView block, EventBlockView events, const TransportSnapshot& transport) noexcept
{
    return impl->render(block, events, transport);
}
ProcessResult BridgeClient::process(DoubleAudioBlockView block, EventBlockView events, const TransportSnapshot& transport) noexcept
{
    return impl->render(block, events, transport);
}
uint32_t BridgeClient::latencySamples() const noexcept { return impl->totalLatency.load(); }
void BridgeClient::enqueueParameter(const ParameterEvent& event) noexcept
{
    auto ordered = event;
    ordered.sequence = ++impl->parameterSequence;
    if (ordered.origin == 1 && ordered.index < 65536)
    {
        impl->hostParameters[ordered.index].value = ordered.normalized;
        impl->hostParameters[ordered.index].sequence = ordered.sequence;
    }
    if (!impl->parameterQueue->push(ordered)) impl->parameterOverflow = true;
    wake();
}
Result<ParameterDisplay> BridgeClient::parameterDisplay(uint32_t index)
{
    Writer writer;
    writer.number(index);
    auto reply = request(ControlCommand::display, writer.bytes, std::chrono::seconds(2));
    if (auto* failure = std::get_if<Failure>(&reply)) return *failure;
    try { Reader reader(std::get<Bytes>(reply)); ParameterDisplay text {reader.real32(), reader.text()}; reader.finish(); return text; }
    catch (const std::exception& error) { return Failure{ErrorCode::invalidData, error.what()}; }
}
Result<std::vector<float>> BridgeClient::parameterValues()
{
    Writer writer; writer.number<uint32_t>(0);
    auto reply = request(ControlCommand::parameter, writer.bytes, std::chrono::seconds(2));
    if (auto* failure = std::get_if<Failure>(&reply)) return *failure;
    try
    {
        Reader reader(std::get<Bytes>(reply));
        auto count = reader.count(65536);
        std::vector<float> values;
        for (uint32_t i = 0; i < count; ++i)
        {
            auto value = reader.real32(); auto sequence = reader.number<uint64_t>();
            const auto& pending = impl->hostParameters[i];
            values.push_back(sequence < pending.sequence.load() ? pending.value.load() : value);
        }
        reader.finish();
        return values;
    }
    catch (const std::exception& error) { return Failure{ErrorCode::invalidData, error.what()}; }
}
Status BridgeClient::flushParameters(bool deferNew)
{
    if (!hasPendingParameters()) return std::monostate{};
    // Give the audio callback first use of each edit. Only flush edits still
    // queued from the previous update tick if the host has prepared audio.
    auto& queue = *impl->parameterQueue;
    auto end = queue.writePosition();
    if (deferNew) end = std::exchange(impl->previousParameterEnd, end);
    auto cursor = queue.readPosition();
    if (static_cast<intptr_t>(end - cursor) <= 0) return std::monostate{};
    Writer writer;
    std::vector<ParameterEvent> pending;
    pending.reserve(end - cursor);
    ParameterEvent event;
    // Playback may start while the helper's UI thread is busy. Keep these edits
    // available to the first audio block until the control request succeeds.
    // The helper ignores repeat deliveries with the same sequence number.
    while (cursor != end && queue.peek(cursor, event))
    {
        pending.push_back(event);
        ++cursor;
    }
    if (pending.empty()) return std::monostate{};
    writer.number(static_cast<uint32_t>(pending.size()));
    for (const auto& parameter : pending)
    {
        writer.number(parameter.index); writer.floating(parameter.normalized);
        writer.number(parameter.origin); writer.number(parameter.sequence);
    }
    auto reply = request(ControlCommand::parameter, writer.bytes, std::chrono::seconds(2));
    if (auto* failure = std::get_if<Failure>(&reply)) return *failure;
    while (queue.pop(event, cursor)) {}
    return std::monostate{};
}
Status BridgeClient::releaseAudio()
{
    std::lock_guard lifecycle(impl->lifecycle);
    std::unique_lock operation(impl->stateOperations);
    Impl::Resume resume {*impl};
    if (!impl->pause(std::chrono::seconds(10))) return Failure{ErrorCode::timeout, "Audio did not reach a release boundary"};
    impl->preparedConfig.reset();
    auto response = request(ControlCommand::releaseAudio);
    if (auto* failure = std::get_if<Failure>(&response)) return *failure;
    impl->audio.reset();
    return std::monostate{};
}
void BridgeClient::resetProcessing() noexcept { if (impl->audio) impl->audio->reset(); }
Result<StateEnvelope> BridgeClient::captureState(std::chrono::milliseconds timeout)
{
    if (!impl->ready)
    {
        if (auto cached = lastState()) return *cached;
        return Failure{ErrorCode::disconnected, "Source state is unavailable before startup"};
    }
    Deadline deadline(timeout);
    std::unique_lock operation(impl->stateOperations, std::defer_lock);
    if (!operation.try_lock_for(deadline.remaining())) return Failure{ErrorCode::timeout, "Another state operation is pending"};
    auto checkpointSequence = ++impl->parameterSequence;
    Impl::Resume resume {*impl};
    if (!impl->pause(deadline.remaining())) return Failure{ErrorCode::timeout, "Audio processing did not reach a state boundary"};
    try
    {
        auto pending = impl->audio ? impl->audio->parameterCheckpoint() : std::vector<ParameterEvent>{};
        ParameterEvent event;
        for (uint32_t i = 0; i < 8192 && impl->parameterQueue->pop(event); ++i) pending.push_back(event);
        Writer writer;
        writer.number(static_cast<uint32_t>(pending.size()));
        for (const auto& parameter : pending)
        {
            writer.number(parameter.index); writer.floating(parameter.normalized);
            writer.number(parameter.origin); writer.number(parameter.sequence);
        }
        auto response = request(ControlCommand::captureState, writer.bytes, deadline.remaining());
        if (auto* failure = std::get_if<Failure>(&response)) return *failure;
        auto decoded = decodeState(std::get<Bytes>(response));
        if (auto* failure = std::get_if<Failure>(&decoded)) return *failure;
        auto state = std::get<StateEnvelope>(std::move(decoded));
        std::lock_guard lock(impl->snapshots);
        auto valid = validateStateBinding(state, *impl->binding);
        if (auto* failure = std::get_if<Failure>(&valid)) return *failure;
        impl->completeState = state;
        impl->completeBarrier = checkpointSequence;
        return state;
    }
    catch (const std::exception& error) { return Failure{ErrorCode::invalidData, error.what()}; }
}
Status BridgeClient::applyState(const StateEnvelope& state, uint64_t barrier, std::chrono::milliseconds timeout)
{
    if (barrier < impl->stateBarrier) return std::monostate{};
    try
    {
        auto bytes = encodeState(state);
        Writer writer;
        writer.number(barrier); writer.number(static_cast<uint32_t>(bytes.size())); writer.raw(bytes);
        auto response = request(ControlCommand::restoreState, writer.bytes, timeout);
        if (auto* failure = std::get_if<Failure>(&response)) return *failure;
        Reader reader(std::get<Bytes>(response));
        auto programs = decodePrograms(reader.raw(reader.count(16 * 1024 * 1024)));
        if (auto* failure = std::get_if<Failure>(&programs)) return *failure;
        auto restored = state;
        restored.program = std::get<ProgramInfo>(programs).current;
        restored.programName = std::get<ProgramInfo>(programs).names[restored.program].substr(0, 23);
        auto count = reader.count(65536);
        if (count != state.parameters.size()) throw std::runtime_error("Restored parameter topology differs from saved state");
        restored.parameters.clear();
        for (uint32_t i = 0; i < count; ++i) restored.parameters.push_back(reader.real32());
        auto latency = reader.number<uint32_t>(); auto tail = reader.real64(); reader.finish();
        validateState(restored);
        impl->totalLatency = impl->pipelineLatency.load() + latency; impl->tail = tail;
        if (impl->audio) impl->audio->restoreCheckpoint(restored.program, restored.parameters, barrier);
        impl->stateBarrier = barrier;
        std::lock_guard lock(impl->snapshots);
        impl->completeState = std::move(restored);
        impl->completeBarrier = barrier;
        return std::monostate{};
    }
    catch (const std::exception& error) { return Failure{ErrorCode::invalidData, error.what()}; }
}
Status BridgeClient::restoreState(const StateEnvelope& state)
{
    try { validateState(state); }
    catch (const std::exception& error) { return Failure{ErrorCode::invalidData, error.what()}; }
    auto barrier = ++impl->parameterSequence;
    {
        std::lock_guard lock(impl->snapshots);
        if (impl->binding)
        {
            auto valid = validateStateBinding(state, *impl->binding);
            if (auto* failure = std::get_if<Failure>(&valid)) return *failure;
        }
        if (!impl->ready)
        {
            impl->pendingState = state; impl->pendingBarrier = barrier;
            return std::monostate{};
        }
    }
    std::unique_lock operation(impl->stateOperations, std::defer_lock);
    Deadline deadline(std::chrono::seconds(10));
    if (!operation.try_lock_for(deadline.remaining())) return Failure{ErrorCode::timeout, "Another state operation is pending"};
    Impl::Resume resume {*impl};
    if (!impl->pause(deadline.remaining())) return Failure{ErrorCode::timeout, "Audio processing did not reach a state boundary"};
    if (impl->audio) impl->audio->reset();
    return applyState(state, barrier, deadline.remaining());
}
std::optional<StateEnvelope> BridgeClient::lastState() const
{
    std::lock_guard lock(impl->snapshots);
    if (impl->pendingState) return impl->pendingState;
    return impl->completeState;
}
Result<ProgramInfo> BridgeClient::programInfo()
{
    auto response = request(ControlCommand::programs, {}, std::chrono::seconds(2));
    if (auto* failure = std::get_if<Failure>(&response)) return *failure;
    return decodePrograms(std::get<Bytes>(response));
}
double BridgeClient::tailLengthSeconds() const noexcept { return impl->tail.load(); }
}
