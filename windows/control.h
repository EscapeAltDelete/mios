#pragma once
#include "usb.h"
#include "../common/protocol.h"
#include <array>
#include <atomic>

constexpr UINT InputStatusMessage = WM_APP + 8, InputFinishedMessage = WM_APP + 9;

class RemoteInput {
    struct Command { MIOSWireInput wire; bool movement; uint64_t queuedNS; };
    std::array<Command, 64> queue;
    unsigned head = 0, tail = 0;
    std::mutex mutex;
    Handle cancel, changed;
    std::thread worker;
    std::atomic<bool> stopping{false}, connected{false}, aborted{false};
    std::atomic<uint32_t> capabilities{0};
    HWND window;
    bool measure, haveTouch = false;
    MIOSWireInput lastTouch{};
    unsigned coalesced = 0, duplicateMoves = 0;
    void run(Connection, bool usb);
    void post(const std::wstring &);
public:
    RemoteInput(HWND, Connection, bool usb);
    ~RemoteInput();
    bool active() const { return connected.load(); }
    bool keyboard() const { return connected.load() && (capabilities.load() & MIOS_INPUT_CAP_KEYBOARD); }
    bool home() const { return connected.load() && (capabilities.load() & MIOS_INPUT_CAP_HOME); }
    bool send(MIOSWireInput, bool movement = false);
    void stop(bool abort = false);
};
