#pragma once
#include "usb.h"
#include "../common/protocol.h"
#include <array>
#include <atomic>

constexpr UINT InputStatusMessage = WM_APP + 8, InputFinishedMessage = WM_APP + 9;

class RemoteInput {
    struct Command { MIOSWireInput wire; bool movement; };
    std::array<Command, 64> queue;
    unsigned head = 0, tail = 0;
    std::mutex mutex;
    Handle cancel, changed;
    std::thread worker;
    std::atomic<bool> stopping{false}, connected{false}, aborted{false};
    HWND window;
    void run(Connection, bool usb);
    void post(const std::wstring &);
public:
    RemoteInput(HWND, Connection, bool usb);
    ~RemoteInput();
    bool active() const { return connected.load(); }
    bool send(MIOSWireInput, bool movement = false);
    void stop(bool abort = false);
};
