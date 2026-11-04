#pragma once
#include <windows.h>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <utility>

struct Connection {
    std::wstring host, user, key, knownHosts, hostKeyAlias;
    unsigned short port = 22;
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

class SSH {
    struct Pipe {
        Handle parent, child, event;
        void open(bool input);
    } input, output, errors;
    Handle process, job, errorStop;
    DWORD responseTimeout = 0;
    HANDLE stop;
    std::thread errorReader;
    std::mutex control;
    HANDLE activity = nullptr, completion = nullptr;
    uint64_t completionDeadline = 0;
    std::function<void()> onActivity, onCompletion;
    DWORD transfer(Pipe &, void *, DWORD, bool, HANDLE);
public:
    SSH(const Connection &, const std::wstring &command, HANDLE cancellation,
        std::function<void(const std::string &)> errorLine);
    ~SSH();
    SSH(const SSH &) = delete;
    SSH &operator=(const SSH &) = delete;
    bool read(void *, DWORD, bool allowEnd = false);
    void write(const void *, DWORD);
    void finishInput();
    void setTimeout(DWORD milliseconds) { responseTimeout = milliseconds; }
    void setActivity(HANDLE event, std::function<void()> callback) { activity = event; onActivity = std::move(callback); }
    void setCompletion(HANDLE event, std::function<void()> callback) { completion = event; onCompletion = std::move(callback); }
    void setCompletionDeadline(uint64_t deadline) { completionDeadline = deadline; }
    DWORD wait();
    HANDLE processEvent() const { return process.get(); }
};

std::wstring shellQuote(const std::wstring &);
