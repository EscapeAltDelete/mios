#include "../windows/usb.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <memory>
#include <objbase.h>
#include <stdexcept>

static void resetBridge(unsigned short port) {
    SOCKET peer = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (peer == INVALID_SOCKET) throw std::runtime_error("Create USB reset peer failed");
    try {
        sockaddr_in address{}; address.sin_family = AF_INET; address.sin_port = htons(port); address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (connect(peer, reinterpret_cast<sockaddr *>(&address), sizeof address)) throw std::runtime_error("Connect USB reset peer failed");
        // Wait for the actual device's SSH banner so both relay directions exist before the reset.
        char byte;
        do { if (recv(peer, &byte, 1, 0) != 1) throw std::runtime_error("Read actual USB SSH banner failed"); } while (byte != '\n');
        linger abortive{1, 0};
        if (setsockopt(peer, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char *>(&abortive), sizeof abortive))
            throw std::runtime_error("Set abortive USB peer close failed");
    } catch (...) { closesocket(peer); throw; }
    if (closesocket(peer)) throw std::runtime_error("Reset USB peer failed");
}

static std::wstring setting(const wchar_t *path, const wchar_t *key) {
    wchar_t value[32768];
    GetPrivateProfileStringW(L"mios", key, L"", value, static_cast<DWORD>(std::size(value)), path);
    if (!value[0]) throw std::runtime_error("Missing enrolled connection setting");
    return value;
}

int wmain(int argc, wchar_t **argv) {
    if (argc != 4 || (std::wcscmp(argv[2], L"usb") && std::wcscmp(argv[2], L"lan") && std::wcscmp(argv[2], L"usb-reset"))) {
        std::fputs("Usage: mios-transport-test settings.ini usb|lan|usb-reset report.json\n", stderr); return 2;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;
    WSADATA network;
    if (WSAStartup(MAKEWORD(2, 2), &network)) { CoUninitialize(); return 1; }
    int result = 1;
    std::string remoteError;
    std::mutex errorMutex;
    try {
        Connection connection;
        connection.host = setting(argv[1], L"host"); connection.user = setting(argv[1], L"user");
        connection.key = setting(argv[1], L"key"); connection.knownHosts = setting(argv[1], L"known_hosts");
        Handle cancel(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        Handle readFailure(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!cancel.get() || !readFailure.get()) throw std::runtime_error("Create transport acceptance events failed");
        auto errorLine = [&](const std::string &line) {
            std::lock_guard lock(errorMutex); remoteError = line;
            if (line == "Read USB stream: socket error " + std::to_string(WSAECONNRESET)) SetEvent(readFailure.get());
        };
        bool reset = std::wcscmp(argv[2], L"usb-reset") == 0;
        bool usb = reset || std::wcscmp(argv[2], L"usb") == 0;
        std::unique_ptr<USB> bridge;
        if (usb) {
            bridge = std::make_unique<USB>(cancel.get(), errorLine);
            connection.hostKeyAlias = connection.host; connection.host = L"127.0.0.1"; connection.port = bridge->port;
        }
        LARGE_INTEGER frequency; QueryPerformanceFrequency(&frequency);
        auto now = [] { LARGE_INTEGER value; QueryPerformanceCounter(&value); return value.QuadPart; };
        auto setup = now();
        struct Measurement { unsigned bytes, samples; double median, p95, worst, echoMiB; ULONG64 cycles; } measurements[2];
        double setupMS;
        if (reset) {
            resetBridge(bridge->port);
            if (WaitForSingleObject(readFailure.get(), 3000) != WAIT_OBJECT_0)
                throw std::runtime_error("Actual USB bridge did not report the peer read reset");
            setupMS = (now() - setup) * 1000.0 / frequency.QuadPart;
        } else {
            SSH ssh(connection, L"exec cat", cancel.get(), errorLine);
            uint64_t probe = 1, echoed = 0;
            ssh.write(&probe, sizeof probe); ssh.read(&echoed, sizeof echoed);
            if (echoed != probe) throw std::runtime_error("Authenticated transport readiness echo mismatch");
            setupMS = (now() - setup) * 1000.0 / frequency.QuadPart;
            unsigned entry = 0;
            for (DWORD bytes : {8u, 16384u}) {
                unsigned samples = bytes == 8 ? 32 : 16;
                std::vector<unsigned char> sent(bytes), received(bytes);
                for (DWORD i = 0; i < bytes; ++i) sent[i] = static_cast<unsigned char>(i * 29 + i / 251);
                std::vector<double> times; times.reserve(samples);
                ULONG64 before, after;
                if (!QueryProcessCycleTime(GetCurrentProcess(), &before)) throw std::runtime_error("Read transport CPU cycle counter failed");
                auto begin = now();
                for (uint64_t sequence = 0; sequence < samples; ++sequence) {
                    std::memcpy(sent.data(), &sequence, sizeof sequence);
                    auto start = now();
                    ssh.write(sent.data(), bytes); ssh.read(received.data(), bytes);
                    times.push_back((now() - start) * 1000.0 / frequency.QuadPart);
                    if (sent != received) throw std::runtime_error("Authenticated transport payload mismatch");
                }
                double seconds = (now() - begin) / static_cast<double>(frequency.QuadPart);
                if (!QueryProcessCycleTime(GetCurrentProcess(), &after)) throw std::runtime_error("Read transport CPU cycle counter failed");
                std::sort(times.begin(), times.end());
                measurements[entry++] = {static_cast<unsigned>(bytes), samples, (times[samples / 2 - 1] + times[samples / 2]) / 2,
                    times[(samples * 95 + 99) / 100 - 1], times.back(), 2.0 * bytes * samples / (seconds * 1048576), after - before};
            }
            ssh.finishInput();
            if (ssh.wait()) throw std::runtime_error("Authenticated echo command did not exit successfully");
        }
        FILE *report = nullptr;
        if (_wfopen_s(&report, argv[3], L"wb")) throw std::runtime_error("Create transport acceptance report failed");
        if (reset) {
            std::fprintf(report, "{\"transport\":\"usb\",\"peer_reset_reported\":true,\"winsock_error\":%d,\"peer_connect_banner_reset_ms\":%.6f}\n", WSAECONNRESET, setupMS);
        } else {
            std::fprintf(report, "{\"transport\":\"%s\",\"ssh_setup_echo_ms\":%.6f,\"cases\":[", usb ? "usb" : "lan", setupMS);
            for (unsigned i = 0; i < 2; ++i) {
                const auto &m = measurements[i];
                std::fprintf(report, "%s{\"bytes\":%u,\"samples\":%u,\"rtt_median_ms\":%.6f,\"rtt_p95_ms\":%.6f,\"rtt_worst_ms\":%.6f,\"payload_echo_mib_s\":%.6f,\"parent_cpu_cycles\":%llu}",
                    i ? "," : "", m.bytes, m.samples, m.median, m.p95, m.worst, m.echoMiB, static_cast<unsigned long long>(m.cycles));
            }
            std::fprintf(report, "],\"scope\":\"Authenticated echo RTT including remote cat and SSH; echo goodput is not video throughput; parent cycles exclude SSH child and device CPU.\"}\n");
        }
        bool failed = std::ferror(report) != 0;
        int closed = std::fclose(report);
        if (failed || closed) throw std::runtime_error("Write transport acceptance report failed");
        result = 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        if (!remoteError.empty()) std::fprintf(stderr, "%s\n", remoteError.c_str());
    }
    WSACleanup(); CoUninitialize(); return result;
}
