#pragma once
#include <winsock2.h>
#include <windows.h>
#include <cstdint>
#include <array>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include <utility>
#include <memory>
#include "../common/tls.h"
#include "../common/rtp.h"

struct Connection {
    std::wstring host;
    uint32_t usbDevice = 0;
};

class Handle {
    HANDLE value = nullptr;
public:
    Handle() = default;
    explicit Handle(HANDLE h):value(h) {}
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    Handle(Handle &&other) noexcept:value(std::exchange(other.value, nullptr)) {}
    Handle &operator=(Handle &&other) noexcept { reset(std::exchange(other.value, nullptr)); return *this; }
    HANDLE get() const { return value; }
    void reset(HANDLE h = nullptr) { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); value = h; }
};

class Transport {
    friend struct TransportRecoveryFixture;
    explicit Transport(HANDLE cancellation);
    SOCKET socket = INVALID_SOCKET, datagram = INVALID_SOCKET;
    SSL_CTX *context = nullptr, *datagramContext = nullptr;
    SSL *session = nullptr, *dtls = nullptr;
    std::unique_ptr<SecureRTP> security;
    std::unique_ptr<RTPReceiver> receiver;
    Handle ready, udpReady, readWake, writeWake;
    HANDLE stop, activity = nullptr, completion = nullptr;
    std::function<void()> onActivity, onCompletion;
    std::function<void(const std::string &)> status;
    std::mutex tlsMutex, writes;
    bool writerWantsRead = false;
    std::array<unsigned char, sizeof(MIOSRecord) + 16384> writeRecord;
    DWORD responseTimeout = 0, exitCode = 0;
    uint64_t completionDeadline = 0, delivered = 0, lastVideo = UINT64_MAX;
    KeyframeRetry keyframeRetry;
    unsigned channel;
    bool ended = false, needKeyframe = true;
    bool haveAudioPacket = false;
    uint16_t nextAudioPacket = 0, audioSequenceGap = 0;
    std::vector<unsigned char> pending;
    size_t offset = 0;
    DWORD recordRemaining = 0;
    std::string statusLine;
    void waitReady(bool output, uint64_t deadline);
    long socketEvents(bool reading);
    int transfer(void *, int, bool);
    void rawRead(void *, unsigned);
    void rawWrite(const void *, unsigned);
    void requestKeyframe(uint64_t now, bool idle = false);
    bool next();
    void cleanup();
public:
    Transport(const Connection &, bool usb, unsigned channel, HANDLE cancellation,
              std::function<void(const std::string &)> errorLine, HWND pairingWindow = nullptr);
    ~Transport();
    Transport(const Transport &) = delete;
    bool read(void *, DWORD, bool allowEnd = false);
    void write(const void *, DWORD);
    void finishInput();
    unsigned audioRtpSequenceGap() const { return audioSequenceGap; }
    int datagramReceiveCapacity() const;
    DWORD wait();
    void setVideoStorage(std::function<unsigned char *(unsigned)> storage);
    void setTimeout(DWORD milliseconds) { responseTimeout = milliseconds; }
    void setActivity(HANDLE event, std::function<void()> callback) { activity = event; onActivity = std::move(callback); }
    void setCompletion(HANDLE event, std::function<void()> callback) { completion = event; onCompletion = std::move(callback); }
    void setCompletionDeadline(uint64_t deadline) { completionDeadline = deadline; }
    static void forget(const Connection &, bool usb, HANDLE cancellation);
};
