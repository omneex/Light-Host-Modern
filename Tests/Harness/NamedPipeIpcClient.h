#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <juce_core/juce_core.h>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace lightHostModern::tests::harness
{
inline constexpr size_t maxIpcResponseBytes = 4u * 1024u * 1024u;
inline constexpr int defaultProtocolVersion = 5;

class IpcError : public std::runtime_error
{
public:
    explicit IpcError(const std::string& message, DWORD win32Error = 0)
        : std::runtime_error(message), win32Error_(win32Error)
    {
    }

    DWORD errorCode() const noexcept { return win32Error_; }

private:
    DWORD win32Error_ = 0;
};

class PipeTimeoutError : public IpcError
{
public:
    using IpcError::IpcError;
};

class MessageTooLargeError : public IpcError
{
public:
    using IpcError::IpcError;
};

class ProtocolMismatchError : public IpcError
{
public:
    using IpcError::IpcError;
};

class PipeConnection
{
public:
    PipeConnection() noexcept = default;
    explicit PipeConnection(HANDLE handle) noexcept;
    ~PipeConnection() noexcept;

    PipeConnection(const PipeConnection&) = delete;
    PipeConnection& operator=(const PipeConnection&) = delete;
    PipeConnection(PipeConnection&& other) noexcept;
    PipeConnection& operator=(PipeConnection&& other) noexcept;

    static std::wstring normalizePipeName(std::wstring_view pipeName);

    static std::optional<PipeConnection> tryConnect(std::wstring_view pipeName,
                                                    DWORD timeoutMs = 5000,
                                                    DWORD* lastErrorOut = nullptr);

    static PipeConnection connect(std::wstring_view pipeName, DWORD timeoutMs = 5000);

    HANDLE nativeHandle() const noexcept { return handle_; }
    bool isOpen() const noexcept { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }
    void close() noexcept;

    void writeMessage(std::string_view utf8Bytes, DWORD timeoutMs = 5000, bool allowOversized = false);
    std::string readMessage(DWORD timeoutMs = 5000, size_t maxBytes = maxIpcResponseBytes);
    std::string readContinuation(std::string accumulated, ULONGLONG deadlineTickCount, size_t maxBytes = maxIpcResponseBytes);
    void writeReceipt(DWORD timeoutMs = 5000);

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

class PendingMessageRead
{
public:
    PendingMessageRead() noexcept = default;
    ~PendingMessageRead() noexcept;

    PendingMessageRead(const PendingMessageRead&) = delete;
    PendingMessageRead& operator=(const PendingMessageRead&) = delete;
    PendingMessageRead(PendingMessageRead&&) noexcept;
    PendingMessageRead& operator=(PendingMessageRead&&) noexcept;

    static PendingMessageRead start(PipeConnection&& connection);

    bool isActive() const noexcept;
    std::string completeRaw(DWORD timeoutMs = 5000,
                            bool sendReceipt = true,
                            size_t maxBytes = maxIpcResponseBytes);
    juce::var completeJson(DWORD timeoutMs = 5000,
                           bool sendReceipt = true,
                           size_t maxBytes = maxIpcResponseBytes);

private:
    struct Impl;
    explicit PendingMessageRead(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

PendingMessageRead startPendingRead(PipeConnection&& connection);

juce::var makeJsonObject(std::initializer_list<std::pair<const char*, juce::var>> properties = {});
void setJsonProperty(juce::var& object, const juce::Identifier& key, const juce::var& value);
juce::Array<juce::var> makeJsonArray(std::initializer_list<juce::var> items);

struct RequestOptions
{
    juce::String session;
    juce::String requestId;
    DWORD timeoutMs = 5000;
    int protocolVersion = defaultProtocolVersion;
    bool sendReceipt = true;
    bool verifyEnvelope = true;
};

juce::var sendHostRequest(std::wstring_view pipeName,
                          const juce::String& command,
                          const juce::Array<juce::var>& args = {},
                          const RequestOptions& options = {});

juce::var waitHostOperation(std::wstring_view pipeName,
                            const juce::var& accepted,
                            DWORD timeoutMs = 10000,
                            int protocolVersion = defaultProtocolVersion);

class NamedPipeIpcClient
{
public:
    explicit NamedPipeIpcClient(std::wstring pipeName,
                                juce::String session = {},
                                int protocolVersion = defaultProtocolVersion)
        : pipeName_(std::move(pipeName)),
          session_(std::move(session)),
          protocolVersion_(protocolVersion)
    {
    }

    const std::wstring& pipeName() const noexcept { return pipeName_; }
    std::wstring eventsPipeName() const { return pipeName_ + L"-events"; }
    std::wstring metersPipeName() const { return pipeName_ + L"-meters"; }

    const juce::String& session() const noexcept { return session_; }
    void setSession(juce::String session) { session_ = std::move(session); }

    int protocolVersion() const noexcept { return protocolVersion_; }
    void setProtocolVersion(int version) { protocolVersion_ = version; }

    juce::var request(const juce::String& command,
                      const juce::Array<juce::var>& args = {},
                      RequestOptions options = {}) const;

    juce::var waitOperation(const juce::var& accepted, DWORD timeoutMs = 10000) const;

    juce::var mutate(const juce::String& command,
                     const juce::Array<juce::var>& args = {},
                     DWORD operationTimeoutMs = 10000,
                     RequestOptions options = {}) const;

private:
    std::wstring pipeName_;
    juce::String session_;
    int protocolVersion_ = defaultProtocolVersion;
};
}
