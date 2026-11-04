#include "control.h"
#include <memory>
#include <stdexcept>

void RemoteInput::post(const std::wstring &text) {
    auto message = std::make_unique<std::wstring>(text);
    if (PostMessageW(window, InputStatusMessage, 0, reinterpret_cast<LPARAM>(message.get()))) message.release();
}

RemoteInput::RemoteInput(HWND notify, Connection connection, bool usb):
    cancel(CreateEventW(nullptr, TRUE, FALSE, nullptr)), changed(CreateEventW(nullptr, FALSE, FALSE, nullptr)), window(notify) {
    if (!cancel.get() || !changed.get()) throw std::runtime_error("Create remote input events failed");
    worker = std::thread([this, connection = std::move(connection), usb] { run(connection, usb); });
}

RemoteInput::~RemoteInput() { stop(true); if (worker.joinable()) worker.join(); }

bool RemoteInput::send(MIOSWireInput wire, bool movement) {
    if (!connected.load() || stopping.load()) return false;
    {
        std::lock_guard lock(mutex);
        if (movement && head != tail && queue[(head - 1) % queue.size()].movement) queue[(head - 1) % queue.size()].wire = wire;
        else {
            if (head - tail == queue.size()) throw std::runtime_error("Remote input exceeded its bounded command capacity");
            queue[head++ % queue.size()] = {wire, movement};
        }
    }
    SetEvent(changed.get()); return true;
}

void RemoteInput::stop(bool abort) {
    if (abort || !connected.load()) { aborted = true; SetEvent(cancel.get()); }
    stopping = true; connected = false;
    SetEvent(changed.get());
}

void RemoteInput::run(Connection connection, bool usb) {
    std::mutex errorMutex;
    std::string remoteError;
    try {
        auto status = [&](const std::string &line) { if (!line.empty()) { std::lock_guard lock(errorMutex); remoteError = line; } };
        std::unique_ptr<USB> bridge;
        if (usb) {
            bridge = std::make_unique<USB>(cancel.get(), status);
            connection.hostKeyAlias = connection.host; connection.host = L"127.0.0.1"; connection.port = bridge->port;
        }
        SSH ssh(connection, L"exec \"$HOME/Library/mios/mios-capture\" --input", cancel.get(), status);
        ssh.setTimeout(5000);
        MIOSWireInputFormat format{}; ssh.read(&format, sizeof format);
        if (format.magic != MIOS_INPUT_MAGIC || format.version != 1 || format.point_width < 2 || format.point_height < 2 ||
            format.point_width > 65536 || format.point_height > 65536 || format.contacts != 2 || format.capabilities != 3)
            throw std::runtime_error("Unsupported native remote input capabilities");
        uint64_t sequence = 0;
        connected = !stopping.load(); if (connected.load()) post(L"Control on");
        std::array<MIOSWireInput, 64> batch;
        while (!stopping.load()) {
            HANDLE events[] = {cancel.get(), changed.get(), ssh.processEvent()};
            DWORD event = WaitForMultipleObjects(3, events, FALSE, INFINITE);
            if (event == WAIT_OBJECT_0) throw std::runtime_error("Remote input cancelled");
            if (event == WAIT_OBJECT_0 + 2) { ssh.wait(); throw std::runtime_error("The iPad ended remote input unexpectedly"); }
            if (event != WAIT_OBJECT_0 + 1) throw std::runtime_error("Wait for remote input failed");
            if (stopping.load()) break;
            unsigned count = 0;
            {
                std::lock_guard lock(mutex);
                while (tail != head) { batch[count] = queue[tail++ % queue.size()].wire; batch[count].magic = MIOS_INPUT_MAGIC; batch[count++].sequence = sequence++; }
            }
            if (count) ssh.write(batch.data(), static_cast<DWORD>(count * sizeof batch[0]));
        }
        MIOSWireInput release{}; release.magic = MIOS_INPUT_MAGIC; release.type = MIOS_INPUT_RELEASE; release.sequence = sequence;
        ssh.write(&release, sizeof release); ssh.finishInput();
        HANDLE ended[] = {ssh.processEvent(), cancel.get()};
        if (WaitForMultipleObjects(2, ended, FALSE, 5000) != WAIT_OBJECT_0) throw std::runtime_error("Remote input cleanup did not complete");
        if (ssh.wait()) throw std::runtime_error("The iPad input service exited with an error");
        post(L"Control off");
    } catch (const std::exception &error) {
        if (!aborted.load()) {
            std::lock_guard lock(errorMutex);
            const std::string &text = remoteError.empty() ? std::string(error.what()) : remoteError;
            int count = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
            std::wstring message(static_cast<size_t>(count), 0);
            MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), message.data(), count);
            post(L"Control failed: " + message);
        } else post(L"Control off");
    }
    connected = false;
    PostMessageW(window, InputFinishedMessage, 0, 0);
}
