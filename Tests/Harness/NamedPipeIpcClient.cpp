#include "Harness/NamedPipeIpcClient.h"
#include "BoundedInput.h"
#include <algorithm>
#include <array>
#include <cwctype>
#include <limits>
#include <utility>

namespace lightHostModern::tests::harness
{
namespace
{
struct ScopedWin32Event
{
    HANDLE handle = nullptr;
    ScopedWin32Event() : handle(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~ScopedWin32Event()
    {
        if (handle)
            CloseHandle(handle);
    }
    ScopedWin32Event(const ScopedWin32Event&) = delete;
    ScopedWin32Event& operator=(const ScopedWin32Event&) = delete;
};

void validateProtocolVersion(int version)
{
    if (version < 3 || version > 5)
        throw std::invalid_argument("Protocol version must be 3, 4, or 5.");
}

juce::var parseObjectResponse(const std::string& raw, size_t maxBytes)
{
    const auto text = juce::String::fromUTF8(raw.data(), static_cast<int>(raw.size()));
    juce::var parsed;
    if (maxBytes <= maxIpcResponseBytes)
        parsed = lightHostModern::parseBoundedJson(text, maxBytes);
    else if (juce::JSON::parse(text, parsed).failed())
        parsed = juce::var();

    if (!parsed.isObject())
        throw ProtocolMismatchError("Host returned an invalid JSON object response.");
    return parsed;
}
}

PipeConnection::PipeConnection(HANDLE handle) noexcept
    : handle_(handle)
{
}

PipeConnection::~PipeConnection() noexcept
{
    close();
}

PipeConnection::PipeConnection(PipeConnection&& other) noexcept
    : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE))
{
}

PipeConnection& PipeConnection::operator=(PipeConnection&& other) noexcept
{
    if (this != &other)
    {
        close();
        handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
    }
    return *this;
}

void PipeConnection::close() noexcept
{
    if (isOpen())
    {
        CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }
}

std::wstring PipeConnection::normalizePipeName(std::wstring_view pipeName)
{
    constexpr std::wstring_view prefix = LR"(\\.\pipe\)";
    if (pipeName.size() >= prefix.size())
    {
        bool matches = true;
        for (size_t i = 0; i < prefix.size(); ++i)
        {
            if (std::towlower(pipeName[i]) != std::towlower(prefix[i]))
            {
                matches = false;
                break;
            }
        }
        if (matches)
            return std::wstring(pipeName);
    }
    std::wstring normalized(prefix);
    normalized.append(pipeName);
    return normalized;
}

std::optional<PipeConnection> PipeConnection::tryConnect(std::wstring_view pipeName,
                                                       DWORD timeoutMs,
                                                       DWORD* lastErrorOut)
{
    const auto fullPipeName = normalizePipeName(pipeName);
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    DWORD lastError = ERROR_SUCCESS;

    for (;;)
    {
        HANDLE raw = CreateFileW(fullPipeName.c_str(),
                                 GENERIC_READ | GENERIC_WRITE,
                                 0,
                                 nullptr,
                                 OPEN_EXISTING,
                                 FILE_FLAG_OVERLAPPED,
                                 nullptr);
        if (raw != INVALID_HANDLE_VALUE)
        {
            DWORD mode = PIPE_READMODE_MESSAGE;
            if (!SetNamedPipeHandleState(raw, &mode, nullptr, nullptr))
            {
                lastError = GetLastError();
                CloseHandle(raw);
                if (lastErrorOut)
                    *lastErrorOut = lastError;
                return std::nullopt;
            }
            if (lastErrorOut)
                *lastErrorOut = ERROR_SUCCESS;
            return PipeConnection(raw);
        }

        lastError = GetLastError();
        if (lastErrorOut)
            *lastErrorOut = lastError;

        const ULONGLONG now = GetTickCount64();
        if (now >= deadline)
            return std::nullopt;

        const DWORD remaining = static_cast<DWORD>(deadline - now);
        if (lastError == ERROR_PIPE_BUSY)
        {
            if (!WaitNamedPipeW(fullPipeName.c_str(), (std::min)(remaining, DWORD(25))))
                Sleep((std::min)(remaining, DWORD(5)));
            continue;
        }
        if (lastError == ERROR_FILE_NOT_FOUND)
        {
            // Single-instance host pipes (-events / -meters) reopen briefly between requests.
            Sleep((std::min)(remaining, DWORD(5)));
            continue;
        }
        return std::nullopt;
    }
}

PipeConnection PipeConnection::connect(std::wstring_view pipeName, DWORD timeoutMs)
{
    DWORD lastError = ERROR_SUCCESS;
    if (auto connection = tryConnect(pipeName, timeoutMs, &lastError))
        return std::move(*connection);

    if (lastError == ERROR_PIPE_BUSY || lastError == ERROR_SEM_TIMEOUT
        || lastError == WAIT_TIMEOUT || lastError == ERROR_FILE_NOT_FOUND)
    {
        throw PipeTimeoutError("Timed out connecting to named pipe (" + std::to_string(lastError) + ").", lastError);
    }
    throw IpcError("Failed to connect to named pipe (" + std::to_string(lastError) + ").", lastError);
}

void PipeConnection::writeMessage(std::string_view utf8Bytes, DWORD timeoutMs, bool allowOversized)
{
    if (!isOpen())
        throw IpcError("Named pipe is closed.");
    if (utf8Bytes.empty())
        throw IpcError("Cannot write an empty IPC message.", ERROR_INVALID_PARAMETER);
    if (!allowOversized && utf8Bytes.size() > maxIpcResponseBytes)
        throw MessageTooLargeError("Outgoing IPC message exceeded 4 MiB.", ERROR_BUFFER_OVERFLOW);
    if (utf8Bytes.size() > static_cast<size_t>((std::numeric_limits<DWORD>::max)()))
        throw MessageTooLargeError("Outgoing IPC message exceeded DWORD limit.", ERROR_BUFFER_OVERFLOW);

    ScopedWin32Event event;
    if (!event.handle)
        throw IpcError("Failed to create overlapped write event.", GetLastError());

    OVERLAPPED op{};
    op.hEvent = event.handle;
    DWORD written = 0;
    const BOOL ok = WriteFile(handle_, utf8Bytes.data(), static_cast<DWORD>(utf8Bytes.size()), &written, &op);
    if (!ok)
    {
        const DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING)
            throw IpcError("Named pipe write failed (" + std::to_string(err) + ").", err);

        const DWORD wait = WaitForSingleObject(event.handle, timeoutMs);
        if (wait != WAIT_OBJECT_0)
        {
            CancelIoEx(handle_, &op);
            DWORD cancelledBytes = 0;
            GetOverlappedResult(handle_, &op, &cancelledBytes, TRUE);
            throw PipeTimeoutError("Request write timed out; query the operation ID before retrying.", ERROR_TIMEOUT);
        }
    }

    if (!GetOverlappedResult(handle_, &op, &written, FALSE))
    {
        const DWORD err = GetLastError();
        throw IpcError("Named pipe write completion failed (" + std::to_string(err) + ").", err);
    }
    if (written != utf8Bytes.size())
        throw IpcError("Incomplete named pipe write.", ERROR_WRITE_FAULT);
}

std::string PipeConnection::readMessage(DWORD timeoutMs, size_t maxBytes)
{
    return readContinuation({}, GetTickCount64() + timeoutMs, maxBytes);
}

std::string PipeConnection::readContinuation(std::string accumulated, ULONGLONG deadlineTickCount, size_t maxBytes)
{
    if (!isOpen())
        throw IpcError("Named pipe is closed.");

    std::array<char, 16 * 1024> buffer{};
    for (;;)
    {
        const ULONGLONG now = GetTickCount64();
        const DWORD remaining = now >= deadlineTickCount ? 0 : static_cast<DWORD>(deadlineTickCount - now);

        ScopedWin32Event event;
        if (!event.handle)
            throw IpcError("Failed to create overlapped read event.", GetLastError());

        OVERLAPPED op{};
        op.hEvent = event.handle;
        DWORD ignoredBytes = 0;
        const BOOL ok = ReadFile(handle_, buffer.data(), static_cast<DWORD>(buffer.size()), &ignoredBytes, &op);
        const DWORD err = ok ? ERROR_SUCCESS : GetLastError();

        if (err == ERROR_IO_PENDING)
        {
            const DWORD wait = WaitForSingleObject(event.handle, remaining);
            if (wait != WAIT_OBJECT_0)
            {
                CancelIoEx(handle_, &op);
                DWORD cancelledBytes = 0;
                GetOverlappedResult(handle_, &op, &cancelledBytes, TRUE);
                throw PipeTimeoutError("Response timed out; query the operation ID before retrying.", ERROR_TIMEOUT);
            }
        }
        else if (err != ERROR_SUCCESS && err != ERROR_MORE_DATA)
        {
            close();
            throw IpcError("Host disconnected before completing the response (" + std::to_string(err) + ").", err);
        }

        DWORD chunkBytes = 0;
        const BOOL ovOk = GetOverlappedResult(handle_, &op, &chunkBytes, FALSE);
        const DWORD ovErr = ovOk ? ERROR_SUCCESS : GetLastError();
        if (!ovOk && ovErr != ERROR_MORE_DATA)
        {
            close();
            throw IpcError("Host disconnected before completing the response (" + std::to_string(ovErr) + ").", ovErr);
        }

        if (chunkBytes == 0)
        {
            if (!ovOk)
                continue;
            close();
            throw IpcError("Host disconnected before completing the response.", ERROR_HANDLE_EOF);
        }

        if (chunkBytes > maxBytes || accumulated.size() > maxBytes - chunkBytes)
        {
            close();
            throw MessageTooLargeError("Response exceeded 4 MiB.", ERROR_BUFFER_OVERFLOW);
        }
        accumulated.append(buffer.data(), chunkBytes);

        if (ovOk)
            return accumulated;
    }
}

void PipeConnection::writeReceipt(DWORD timeoutMs)
{
    writeMessage("received", timeoutMs);
}

struct PendingMessageRead::Impl
{
    PipeConnection connection;
    HANDLE event = nullptr;
    OVERLAPPED op{};
    std::array<char, 65536> firstBuffer{};
    bool active = false;
    bool ioPending = false;

    ~Impl() noexcept
    {
        if (active && ioPending && connection.isOpen())
        {
            CancelIoEx(connection.nativeHandle(), &op);
            DWORD cancelledBytes = 0;
            GetOverlappedResult(connection.nativeHandle(), &op, &cancelledBytes, TRUE);
        }
        active = false;
        ioPending = false;
        connection.close();
        if (event)
        {
            CloseHandle(event);
            event = nullptr;
        }
    }
};

PendingMessageRead::PendingMessageRead(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl))
{
}

PendingMessageRead::~PendingMessageRead() noexcept = default;
PendingMessageRead::PendingMessageRead(PendingMessageRead&&) noexcept = default;
PendingMessageRead& PendingMessageRead::operator=(PendingMessageRead&&) noexcept = default;

bool PendingMessageRead::isActive() const noexcept
{
    return impl_ && impl_->active;
}

PendingMessageRead PendingMessageRead::start(PipeConnection&& connection)
{
    if (!connection.isOpen())
        throw IpcError("Cannot start pending read on a closed pipe.");

    auto impl = std::make_unique<Impl>();
    impl->connection = std::move(connection);
    impl->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!impl->event)
        throw IpcError("Failed to create overlapped event for pending read.", GetLastError());
    impl->op.hEvent = impl->event;

    DWORD ignoredBytes = 0;
    const BOOL ok = ReadFile(impl->connection.nativeHandle(),
                             impl->firstBuffer.data(),
                             static_cast<DWORD>(impl->firstBuffer.size()),
                             &ignoredBytes,
                             &impl->op);
    if (ok)
    {
        impl->active = true;
        impl->ioPending = false;
    }
    else
    {
        const DWORD err = GetLastError();
        if (err == ERROR_MORE_DATA)
        {
            impl->active = true;
            impl->ioPending = false;
        }
        else if (err == ERROR_IO_PENDING)
        {
            impl->active = true;
            impl->ioPending = true;
        }
        else
        {
            throw IpcError("Failed to issue pending named pipe read (" + std::to_string(err) + ").", err);
        }
    }

    return PendingMessageRead(std::move(impl));
}

std::string PendingMessageRead::completeRaw(DWORD timeoutMs, bool sendReceipt, size_t maxBytes)
{
    if (!isActive())
        throw IpcError("PendingMessageRead has no active read.");

    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    if (impl_->ioPending)
    {
        const DWORD wait = WaitForSingleObject(impl_->event, timeoutMs);
        if (wait != WAIT_OBJECT_0)
        {
            CancelIoEx(impl_->connection.nativeHandle(), &impl_->op);
            DWORD cancelledBytes = 0;
            GetOverlappedResult(impl_->connection.nativeHandle(), &impl_->op, &cancelledBytes, TRUE);
            impl_->active = false;
            impl_->ioPending = false;
            impl_->connection.close();
            throw PipeTimeoutError("Response timed out; query the operation ID before retrying.", ERROR_TIMEOUT);
        }
        impl_->ioPending = false;
    }

    DWORD firstBytes = 0;
    const BOOL ovOk = GetOverlappedResult(impl_->connection.nativeHandle(), &impl_->op, &firstBytes, FALSE);
    const DWORD ovErr = ovOk ? ERROR_SUCCESS : GetLastError();
    impl_->active = false;

    if (!ovOk && ovErr != ERROR_MORE_DATA)
    {
        impl_->connection.close();
        throw IpcError("Host disconnected before completing the response (" + std::to_string(ovErr) + ").", ovErr);
    }

    if (firstBytes == 0 && ovOk)
    {
        impl_->connection.close();
        throw IpcError("Host disconnected before completing the response.", ERROR_HANDLE_EOF);
    }

    if (firstBytes > maxBytes)
    {
        impl_->connection.close();
        throw MessageTooLargeError("Response exceeded 4 MiB.", ERROR_BUFFER_OVERFLOW);
    }

    std::string accumulated(impl_->firstBuffer.data(), firstBytes);
    if (!ovOk)
        accumulated = impl_->connection.readContinuation(std::move(accumulated), deadline, maxBytes);

    if (sendReceipt)
        impl_->connection.writeReceipt(timeoutMs);

    impl_->connection.close();
    return accumulated;
}

juce::var PendingMessageRead::completeJson(DWORD timeoutMs, bool sendReceipt, size_t maxBytes)
{
    const auto raw = completeRaw(timeoutMs, sendReceipt, maxBytes);
    return parseObjectResponse(raw, maxBytes);
}

PendingMessageRead startPendingRead(PipeConnection&& connection)
{
    return PendingMessageRead::start(std::move(connection));
}

juce::var makeJsonObject(std::initializer_list<std::pair<const char*, juce::var>> properties)
{
    auto* object = new juce::DynamicObject();
    for (const auto& entry : properties)
        object->setProperty(entry.first, entry.second);
    return juce::var(object);
}

void setJsonProperty(juce::var& object, const juce::Identifier& key, const juce::var& value)
{
    if (auto* dynamic = object.getDynamicObject())
        dynamic->setProperty(key, value);
}

juce::Array<juce::var> makeJsonArray(std::initializer_list<juce::var> items)
{
    juce::Array<juce::var> array;
    for (const auto& item : items)
        array.add(item);
    return array;
}

juce::var sendHostRequest(std::wstring_view pipeName,
                          const juce::String& command,
                          const juce::Array<juce::var>& args,
                          const RequestOptions& options)
{
    validateProtocolVersion(options.protocolVersion);

    const juce::String requestId = options.requestId.isNotEmpty() ? options.requestId : juce::Uuid().toString();
    auto* requestObj = new juce::DynamicObject();
    requestObj->setProperty("version", options.protocolVersion);
    requestObj->setProperty("id", requestId);
    requestObj->setProperty("hostSession", options.session);
    requestObj->setProperty("command", command);
    requestObj->setProperty("args", args);
    const auto wire = juce::JSON::toString(juce::var(requestObj), true).toStdString();

    auto connection = PipeConnection::connect(pipeName, options.timeoutMs);
    connection.writeMessage(wire, options.timeoutMs);
    const auto rawResponse = connection.readMessage(options.timeoutMs, maxIpcResponseBytes);
    auto response = parseObjectResponse(rawResponse, maxIpcResponseBytes);

    if (options.sendReceipt)
        connection.writeReceipt(options.timeoutMs);

    if (options.verifyEnvelope)
    {
        const auto versionVar = response["version"];
        const bool versionValid = (versionVar.isInt() || versionVar.isInt64())
            && static_cast<int>(versionVar) == options.protocolVersion;
        if (!versionValid || !response["id"].isString() || response["id"].toString() != requestId)
            throw ProtocolMismatchError("Host response protocol mismatch.");
    }

    return response;
}

juce::var waitHostOperation(std::wstring_view pipeName,
                            const juce::var& accepted,
                            DWORD timeoutMs,
                            int protocolVersion)
{
    validateProtocolVersion(protocolVersion);

    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    juce::var status = accepted;
    const auto operationId = accepted["operationId"].toString();
    const auto hostSession = accepted["hostSession"].toString();

    while (status["status"].toString() == "operation")
    {
        const auto state = status["operationState"].toString();
        if (state == "completed" || state == "failed" || state == "cancelled")
            return status["result"];

        if (GetTickCount64() >= deadline)
        {
            throw PipeTimeoutError(
                "Operation " + operationId.toStdString() + " is still pending; it was not resubmitted.",
                ERROR_TIMEOUT);
        }

        Sleep(25);
        RequestOptions pollOptions;
        pollOptions.protocolVersion = protocolVersion;
        pollOptions.timeoutMs = 5000;
        status = sendHostRequest(pipeName, "operation-status", {operationId, hostSession}, pollOptions);
    }

    return status;
}

juce::var NamedPipeIpcClient::request(const juce::String& command,
                                      const juce::Array<juce::var>& args,
                                      RequestOptions options) const
{
    if (options.session.isEmpty() && session_.isNotEmpty())
        options.session = session_;
    if (options.protocolVersion == defaultProtocolVersion && protocolVersion_ != defaultProtocolVersion)
        options.protocolVersion = protocolVersion_;
    return sendHostRequest(pipeName_, command, args, options);
}

juce::var NamedPipeIpcClient::waitOperation(const juce::var& accepted, DWORD timeoutMs) const
{
    return waitHostOperation(pipeName_, accepted, timeoutMs, protocolVersion_);
}

juce::var NamedPipeIpcClient::mutate(const juce::String& command,
                                     const juce::Array<juce::var>& args,
                                     DWORD operationTimeoutMs,
                                     RequestOptions options) const
{
    const auto accepted = request(command, args, options);
    return waitOperation(accepted, operationTimeoutMs);
}
}
