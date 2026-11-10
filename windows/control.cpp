#include "control.h"
#include "trace.h"
#include <memory>
#include <cstring>
#include <stdexcept>

void RemoteInput::post(const std::wstring &text) {
    auto message = std::make_unique<std::wstring>(text);
    if (PostMessageW(window, InputStatusMessage, 0, reinterpret_cast<LPARAM>(message.get()))) message.release();
}

RemoteInput::RemoteInput(HWND notify, Connection connection, bool usb):
    cancel(CreateEventW(nullptr, TRUE, FALSE, nullptr)), changed(CreateEventW(nullptr, FALSE, FALSE, nullptr)), window(notify), measure(TraceLoggingProviderEnabled(trace, 5, 0)) {
    if (!cancel.get() || !changed.get()) throw std::runtime_error("Create remote input events failed");
    worker = std::thread([this, connection = std::move(connection), usb] { run(connection, usb); });
}

RemoteInput::~RemoteInput() { stop(true); if (worker.joinable()) worker.join(); }

bool RemoteInput::send(MIOSWireInput wire, bool movement) {
    if (!connected.load() || stopping.load()) return false;
    {
        std::lock_guard lock(mutex);
        if (movement && haveTouch && !std::memcmp(&lastTouch, &wire, sizeof wire)) {
            if (measure) ++duplicateMoves;
            return true;
        }
        if (wire.type == MIOS_INPUT_TOUCH) { lastTouch = wire; haveTouch = true; }
        else haveTouch = false;
        uint64_t queuedNS = measure ? clockNS() : 0;
        if (movement && head != tail && queue[(head - 1) % queue.size()].movement) {
            queue[(head - 1) % queue.size()] = {wire, movement, queuedNS};
            if (measure) ++coalesced;
        }
        else {
            if (head - tail == queue.size()) throw std::runtime_error("Remote input exceeded its bounded command capacity");
            queue[head++ % queue.size()] = {wire, movement, queuedNS};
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
        Transport stream(connection, usb, MIOS_INPUT, cancel.get(), status);
        stream.setTimeout(5000);
        MIOSWireInputFormat format{}; stream.read(&format, sizeof format);
        if (format.magic != MIOS_INPUT_MAGIC || format.version != MIOS_INPUT_VERSION || format.point_width < 2 || format.point_height < 2 ||
            format.point_width > 65536 || format.point_height > 65536 || format.contacts != 2 ||
            !(format.capabilities & MIOS_INPUT_CAP_TOUCH) ||
            (format.capabilities & ~(MIOS_INPUT_CAP_TOUCH | MIOS_INPUT_CAP_KEYBOARD)))
            throw std::runtime_error("Unsupported native remote input capabilities");
        keyboardReady = (format.capabilities & MIOS_INPUT_CAP_KEYBOARD) != 0;
        stream.setTimeout(0);
        uint64_t sequence = 0;
        connected = !stopping.load();
        if (connected.load()) post(keyboardReady.load() ? L"Control on · keyboard on" : L"Control on · keyboard unavailable");
        Handle heartbeat(CreateWaitableTimerW(nullptr, FALSE, nullptr));
        if (!heartbeat.get()) throw std::runtime_error("Create input liveness event failed");
        auto arm = [&] {
            LARGE_INTEGER due; due.QuadPart = -30000000;
            if (!SetWaitableTimer(heartbeat.get(), &due, 0, nullptr, nullptr, FALSE)) throw std::runtime_error("Arm input liveness deadline failed");
        };
        bool finished = false;
        auto flush = [&] {
            if (stopping.load()) {
                if (!finished) {
                    finished = true;
                    MIOSWireInput release{}; release.magic = MIOS_INPUT_MAGIC; release.type = MIOS_INPUT_RELEASE; release.sequence = sequence++;
                    stream.write(&release, sizeof release); stream.finishInput(); stream.setTimeout(5000);
                    stream.setCompletion(nullptr, {}); CancelWaitableTimer(heartbeat.get());
                }
                return;
            }
            std::array<MIOSWireInput, 64> batch;
            unsigned count = 0, merged = 0, duplicates = 0;
            uint64_t oldest = 0, newest = 0;
            {
                std::lock_guard lock(mutex);
                while (tail != head) {
                    const auto &entry = queue[tail++ % queue.size()];
                    if (!count) oldest = entry.queuedNS;
                    newest = entry.queuedNS;
                    batch[count] = entry.wire; batch[count].magic = MIOS_INPUT_MAGIC; batch[count++].sequence = sequence++;
                }
                merged = coalesced; duplicates = duplicateMoves; coalesced = duplicateMoves = 0;
            }
            if (count) {
                uint64_t begin = measure ? clockNS() : 0;
                stream.write(batch.data(), static_cast<DWORD>(count * sizeof batch[0])); arm();
                TraceLoggingWrite(trace, "InputBatch", TraceLoggingLevel(5), TraceLoggingUInt64(batch[0].sequence, "sequence"),
                    TraceLoggingUInt32(count, "count"), TraceLoggingUInt64(oldest, "oldest_queued_ns"), TraceLoggingUInt64(newest, "newest_queued_ns"),
                    TraceLoggingUInt64(begin, "write_begin_ns"), TraceLoggingUInt64(clockNS(), "write_end_ns"),
                    TraceLoggingUInt32(merged, "coalesced_moves"), TraceLoggingUInt32(duplicates, "duplicate_moves"));
            }
        };
        stream.setActivity(changed.get(), flush);
        stream.setCompletion(heartbeat.get(), [&] {
            MIOSWireInput keepalive{}; keepalive.magic = MIOS_INPUT_MAGIC; keepalive.type = MIOS_INPUT_KEEPALIVE; keepalive.sequence = sequence++;
            stream.write(&keepalive, sizeof keepalive); arm();
        });
        arm(); flush();
        unsigned char unexpected;
        if (stream.read(&unexpected, 1, true)) throw std::runtime_error("Unexpected input service payload");
        if (stream.wait()) throw std::runtime_error("The device input service exited with an error");
        if (!stopping.load()) throw std::runtime_error("The device input service ended unexpectedly");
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
