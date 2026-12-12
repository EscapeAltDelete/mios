#include "usb.h"
#include "video.h"
#include "runtime.h"
#include "audio.h"
#include "control.h"
#include "trace.h"
#include <windowsx.h>
#include <ws2tcpip.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <TraceLoggingProvider.h>
#include <cmath>
#include <tuple>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <filesystem>
#include <memory>
#include <list>
#include <set>
#include <optional>
#include <charconv>
#include <utility>

using winrt::Windows::Data::Json::JsonObject;
TRACELOGGING_DEFINE_PROVIDER(trace, "mios", (0x41fc3b76, 0xf98c, 0x4478, 0x9f, 0x92, 0xa8, 0x5e, 0x76, 0xb4, 0xc8, 0x10));
constexpr uint64_t CaptureResourcesKeyword = 1;
constexpr uint64_t CaptureCreditTimingKeyword = 2;
constexpr uint64_t AVTimingKeyword = 4;
constexpr UINT AboutCommand = 0x1ff0, ForgetCommand = 0x1fe0;
constexpr UINT StatusMessage = WM_APP + 1, ModesMessage = WM_APP + 2, FinishedMessage = WM_APP + 3, PerformanceMessage = WM_APP + 4;
constexpr UINT StreamStartedMessage = WM_APP + 5, AudioStatusMessage = WM_APP + 6, AudioFinishedMessage = WM_APP + 7;
constexpr UINT GeometryMessage = WM_APP + 10, ThemeChangedMessage = WM_APP + 11;
constexpr UINT UsbDevicesMessage = WM_APP + 12;
constexpr UINT StreamStatsMessage = WM_APP + 13;
constexpr UINT_PTR WheelReleaseTimer = 1;
constexpr UINT WheelReleaseMs = 100;
enum { ConnectButton = 100, SettingsButton, FullscreenButton, ReconnectButton, PerformanceButton, NewSessionButton, UsbRefreshButton };
enum { QuickTransport = 150, QuickHost, QuickUsb };
enum { CodecField = 205, SizeField,
    FPSField, BitrateField, RotationField, AspectField, ApplyButton };
enum { VolumeField = 215, MuteField, AudioDeviceField, AudioStatusField, SettingsTab };
enum { PerformanceStatus = 230, PerformanceStream, PerformanceCapture };

struct Mode {
    uint32_t codec;
    unsigned width, height, fps, bitrate;
    bool operator==(const Mode &) const = default;
    MIOSWireMode wire() const { return {codec, height, fps, bitrate}; }
    uint64_t dimensions() const { return static_cast<uint64_t>(width) << 32 | height; }
};

struct Preferences {
    Connection connection;
    bool usb = true;
    Mode mode{MIOS_CODEC_H264, 0, 0, 0, 0};
    unsigned rotation = 0;
    bool stretch = false;
    bool mute = false;
    unsigned volume = 100;
    std::wstring audioDevice;
};

static std::wstring widen(const std::string &text) {
    if (text.empty()) return {};
    int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (!size) throw std::runtime_error("Invalid UTF-8 device response");
    std::wstring result(size, 0);
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), size);
    return result;
}

static std::wstring content(HWND field) {
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(field)) + 1, 0);
    text.resize(GetWindowTextW(field, text.data(), static_cast<int>(text.size())));
    return text;
}

static std::wstring configFile() { return (applicationDirectory() / L"settings.ini").wstring(); }

static std::wstring ini(const wchar_t *name, const wchar_t *value = L"") {
    wchar_t text[32768];
    GetPrivateProfileStringW(L"mios", name, value, text, static_cast<DWORD>(std::size(text)), configFile().c_str());
    return text;
}

static Preferences load() {
    Preferences prefs;
    prefs.connection.host = ini(L"host");
    prefs.usb = ini(L"transport", L"usb") == L"usb";
    auto number = [](const wchar_t *name, unsigned value) {
        return GetPrivateProfileIntW(L"mios", name, static_cast<int>(value), configFile().c_str());
    };
    prefs.mode.codec = number(L"codec", prefs.mode.codec);
    prefs.mode.width = number(L"width", prefs.mode.width);
    prefs.mode.height = number(L"height", prefs.mode.height);
    prefs.mode.fps = number(L"fps", prefs.mode.fps);
    prefs.mode.bitrate = number(L"bitrate", prefs.mode.bitrate);
    prefs.rotation = number(L"rotation", 0) % 4;
    prefs.stretch = number(L"stretch", 0) != 0;
    prefs.mute = number(L"audio_mute", 0) != 0;
    prefs.volume = (std::min)(100u, number(L"audio_volume", 100)); prefs.audioDevice = ini(L"audio_device");
    return prefs;
}

static void save(const Preferences &prefs) {
    std::wstring path = configFile();
    auto put = [&](const wchar_t *name, const std::wstring &value) {
        if (!WritePrivateProfileStringW(L"mios", name, value.c_str(), path.c_str())) throw std::runtime_error("Save application preferences failed");
    };
    put(L"host", prefs.connection.host);
    put(L"transport", prefs.usb ? L"usb" : L"lan");
    put(L"codec", std::to_wstring(prefs.mode.codec)); put(L"width", std::to_wstring(prefs.mode.width)); put(L"height", std::to_wstring(prefs.mode.height));
    put(L"fps", std::to_wstring(prefs.mode.fps)); put(L"bitrate", std::to_wstring(prefs.mode.bitrate));
    put(L"rotation", std::to_wstring(prefs.rotation)); put(L"stretch", prefs.stretch ? L"1" : L"0");
    put(L"audio_mute", prefs.mute ? L"1" : L"0");
    put(L"audio_volume", std::to_wstring(prefs.volume)); put(L"audio_device", prefs.audioDevice);
}

// Retain a bounded set of previously connected Wi-Fi devices in local settings.
static std::vector<std::wstring> savedHosts() {
    std::vector<std::wstring> hosts;
    for (unsigned index = 0; index < 8; ++index) {
        std::wstring value = ini((L"device_" + std::to_wstring(index)).c_str());
        IN_ADDR address{};
        if (InetPtonW(AF_INET, value.c_str(), &address) == 1 &&
            std::find(hosts.begin(), hosts.end(), value) == hosts.end())
            hosts.push_back(std::move(value));
    }
    return hosts;
}

static void rememberHost(const std::wstring &host) {
    IN_ADDR address{};
    if (InetPtonW(AF_INET, host.c_str(), &address) != 1) return;
    std::vector<std::wstring> hosts{host};
    for (auto &old : savedHosts()) {
        if (old != host && hosts.size() < 8) hosts.push_back(std::move(old));
    }
    auto path = configFile();
    for (unsigned index = 0; index < 8; ++index) {
        std::wstring key = L"device_" + std::to_wstring(index);
        const wchar_t *value = index < hosts.size() ? hosts[index].c_str() : nullptr;
        if (!WritePrivateProfileStringW(L"mios", key.c_str(), value, path.c_str()))
            throw std::runtime_error("Remember connected device failed");
    }
}

static void refreshHosts(HWND combo, const std::wstring &selected) {
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    for (const auto &host : savedHosts())
        if (SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(host.c_str())) == CB_ERR)
            throw std::runtime_error("Populate saved devices failed");
    SetWindowTextW(combo, selected.c_str());
}

static HFONT windowFont(HWND window) {
    NONCLIENTMETRICSW metrics{sizeof metrics};
    if (!SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof metrics, &metrics, 0, GetDpiForWindow(window)))
        throw std::runtime_error("Read native UI font failed");
    HFONT font = CreateFontIndirectW(&metrics.lfMessageFont);
    if (!font) throw std::runtime_error("Create native UI font failed");
    EnumChildWindows(window, [](HWND child, LPARAM value) -> BOOL { SendMessageW(child, WM_SETFONT, static_cast<WPARAM>(value), TRUE); return TRUE; }, reinterpret_cast<LPARAM>(font));
    return font;
}

static HFONT headingFont(HWND window, HFONT body) {
    LOGFONTW style{};
    if (GetObjectW(body, sizeof style, &style) != sizeof style)
        throw std::runtime_error("Read native application font failed");
    style.lfHeight = -MulDiv(25, static_cast<int>(GetDpiForWindow(window)), 96);
    style.lfWeight = FW_SEMIBOLD;
    HFONT font = CreateFontIndirectW(&style);
    if (!font) throw std::runtime_error("Create application title font failed");
    return font;
}

static std::string line(Transport &stream, size_t limit = 1048576) {
    std::string value;
    char c;
    while (stream.read(&c, 1)) {
        if (c == '\n') return value;
        if (value.size() == limit) throw std::runtime_error("Oversized device response");
        value += c;
    }
    throw std::runtime_error("Device response ended unexpectedly");
}


struct App;
using Sessions = std::list<std::unique_ptr<App>>;
static void openSession(Sessions &, Preferences, bool, int);

struct App {
    Sessions &sessions;
    const size_t sessionNumber;
    const bool saveDefaults;
    HWND window = nullptr, videoWindow = nullptr, status = nullptr, settings = nullptr, performance = nullptr;
    HFONT font = nullptr, settingsFont = nullptr, titleFont = nullptr, performanceFont = nullptr;
    HBRUSH background = nullptr, inputBackground = nullptr;
    bool dark = false, fullscreen = false, closing = false, reconnect = false;
    WINDOWPLACEMENT placement{sizeof placement};
    Preferences preferences;
    DisplaySettings display;
    std::vector<Mode> modes;
    Handle cancel{CreateEventW(nullptr, TRUE, FALSE, nullptr)}, command{CreateEventW(nullptr, FALSE, FALSE, nullptr)},
        workerDone{CreateEventW(nullptr, TRUE, FALSE, nullptr)}, redraw{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    std::thread worker;
    std::thread usbWorker;
    std::vector<uint32_t> usbDevices;
    std::wstring usbError;
    bool usbRefreshPending = false;
    std::mutex mutex;
    std::optional<MIOSWireMode> change;
    std::atomic<bool> disconnect{false};
    std::atomic<bool> streaming{false};
    std::atomic<bool> performanceVisible{false};
    bool running = false;
    Connection sessionConnection;
    bool sessionUSB = false, audioRunning = false, audioRestart = false;
    std::thread audioWorker;
    GUID audioSession{};
    Handle audioCancel, audioCommand;
    std::atomic<bool> audioStopRequested{false}, audioActive{false};
    std::mutex audioMutex;
    std::optional<std::pair<unsigned, bool>> audioChange;
    std::vector<AudioDevice> audioDevices;
    std::wstring audioStatus = L"Audio off";
    std::unique_ptr<RemoteInput> input;
    uint64_t sourceGeometry = 0;
    bool touching = false, homePressed = false, controlRestart = false, controlSuppressed = false;
    enum class Gesture { None, Scroll, Pinch };
    Gesture gesture = Gesture::None;
    POINT gesturePoint{};
    double pinchRadius = 0;
    DWORD zoomDistance = 0;
    uint64_t wheelDeadline = 0;
    unsigned controlRetries = 0, audioRetries = 0;
    std::wstring videoStatus = L"Ready to connect";
    std::wstring controlStatus, streamStats, captureStats;

    App(Sessions &owner, size_t id, Preferences prefs, bool primary):
        sessions(owner), sessionNumber(id), saveDefaults(primary), preferences(std::move(prefs)) {}

    ~App() {
        input.reset();
        if (audioCancel.get()) SetEvent(audioCancel.get());
        SetEvent(cancel.get());
        if (audioWorker.joinable()) audioWorker.join();
        if (worker.joinable()) worker.join();
        if (usbWorker.joinable()) usbWorker.join();
        if (window) closeWindow();
        DeleteObject(font); DeleteObject(settingsFont); DeleteObject(titleFont); DeleteObject(performanceFont);
        DeleteObject(background); DeleteObject(inputBackground);
    }

    HWND field(int id) { return GetDlgItem(settings, id); }
    void post(const std::wstring &text, UINT kind = StatusMessage) {
        auto message = std::make_unique<std::wstring>(text);
        if (PostMessageW(window, kind, 0, reinterpret_cast<LPARAM>(message.get()))) message.release();
    }
    void theme();
    void layout();
    void layoutSettings();
    void showSettings();
    void showPerformance();
    void layoutPerformance();
    void updatePerformance();
    void setStatus(std::wstring text) {
        videoStatus = std::move(text);
        SetWindowTextW(status, videoStatus.c_str());
        updatePerformance();
    }
    void fillModes(bool preserveSelection = false);
    void refreshUSB();
    void showUSBDevices();
    void closeWindow();
    bool readTarget();
    void apply();
    void connect();
    void stream(Preferences);
    void startAudio();
    void stopAudio(bool abort = false);
    void audioStream(Preferences);
    void applyAudio();
    void listAudioDevices();
    void startControl();
    void stopControl(bool abort = false);
    void releaseInput();
    void endGesture(bool release = true);
    RECT touchRect(unsigned &rotation) const;
    bool touch(LONG, LONG, bool down, bool move = false);
    bool gestureInput(POINT, LONG, LONG, double scale = 0);
    void stop() {
        if (!running) return;
        stopAudio(true);
        stopControl(true);
        disconnect = true;
        SetEvent(streaming.load() ? command.get() : cancel.get());
        setStatus(L"Disconnecting…");
    }
    void toggleFullscreen();
};

void App::closeWindow() {
    input.reset();
    if (audioWorker.joinable()) audioWorker.join();
    MSG pending;
    for (UINT id : {StatusMessage, InputStatusMessage, AudioStatusMessage, PerformanceMessage, StreamStatsMessage, ModesMessage}) {
        while (PeekMessageW(&pending, window, id, id, PM_REMOVE)) {
            if (id == ModesMessage) delete reinterpret_cast<std::vector<Mode> *>(pending.lParam);
            else delete reinterpret_cast<std::wstring *>(pending.lParam);
        }
    }
    DestroyWindow(window);
}

static void validate(const MIOSWireFrame &frame, uint64_t sequence) {
    if (frame.sequence != sequence || (frame.magic != MIOS_FRAME_MAGIC && frame.magic != MIOS_BOUNDARY_MAGIC))
        throw std::runtime_error("Invalid frame sequence or stream message");
    if (frame.magic == MIOS_BOUNDARY_MAGIC) { if (frame.bytes) throw std::runtime_error("Invalid stream boundary"); return; }
    if (!frame.bytes || frame.bytes > MIOS_MAX_ACCESS_UNIT || !frame.width || !frame.height ||
        frame.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || frame.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        !frame.visible_width || !frame.visible_height || frame.visible_width > frame.width || frame.visible_height > frame.height ||
        !frame.nominal_fps || frame.nominal_fps > INT32_MAX ||
        (frame.codec != MIOS_CODEC_H264 && frame.codec != MIOS_CODEC_HEVC)) throw std::runtime_error("Invalid encoded frame layout");
}

static uint64_t nativeCounter(const JsonObject &values, const wchar_t *name) {
    double value = values.GetNamedNumber(name);
    if (!(value >= 0 && value < 0x1p64 && value == std::floor(value)))
        throw std::runtime_error("Invalid native capture counter");
    return static_cast<uint64_t>(value);
}

void App::stream(Preferences prefs) {
    bool apartment = false;
    std::thread controller;
    std::string lastError;
    std::mutex errorMutex;
    std::atomic<uint64_t> clockPending{0};
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded); apartment = true;
        auto errorLine = [&](const std::string &text) {
            std::lock_guard lock(errorMutex);
            if (TraceLoggingProviderEnabled(trace, 5, 0)) {
                TraceLoggingWrite(trace, "DeviceStatus", TraceLoggingLevel(5), TraceLoggingString(text.c_str(), "message"), TraceLoggingUInt64(clockNS(), "client_ns"));
            }
            if (TraceLoggingProviderEnabled(trace, 5, CaptureCreditTimingKeyword)) {
                if (text.starts_with("MIOS_ACK ")) {
                    auto values = JsonObject::Parse(widen(text.substr(9)));
                    TraceLoggingWrite(trace, "NativeCreditReturned", TraceLoggingLevel(5), TraceLoggingKeyword(CaptureCreditTimingKeyword),
                        TraceLoggingUInt64(nativeCounter(values, L"sequence"), "source_sequence"),
                        TraceLoggingUInt64(nativeCounter(values, L"native_ns"), "native_ns"),
                        TraceLoggingUInt64(nativeCounter(values, L"inflight"), "inflight"));
                } else if (text.starts_with("MIOS_EXPORT ")) {
                    auto values = JsonObject::Parse(widen(text.substr(12)));
                    TraceLoggingWrite(trace, "NativeAccessUnitExported", TraceLoggingLevel(5), TraceLoggingKeyword(CaptureCreditTimingKeyword),
                        TraceLoggingUInt64(nativeCounter(values, L"sequence"), "source_sequence"),
                        TraceLoggingUInt64(nativeCounter(values, L"begin_ns"), "begin_ns"),
                        TraceLoggingUInt64(nativeCounter(values, L"end_ns"), "end_ns"),
                        TraceLoggingUInt64(nativeCounter(values, L"bytes"), "bytes"));
                } else if (text.starts_with("MIOS_RELAY ")) {
                    auto values = JsonObject::Parse(widen(text.substr(11)));
                    TraceLoggingWrite(trace, "NativeDatagramsSent", TraceLoggingLevel(5), TraceLoggingKeyword(CaptureCreditTimingKeyword),
                        TraceLoggingUInt64(nativeCounter(values, L"sequence"), "source_sequence"),
                        TraceLoggingUInt64(nativeCounter(values, L"begin_ns"), "begin_ns"),
                        TraceLoggingUInt64(nativeCounter(values, L"end_ns"), "end_ns"),
                        TraceLoggingUInt64(nativeCounter(values, L"delivered"), "delivered"));
                }
            }
            constexpr std::string_view phase="MIOS_TRIAL_PHASE ";
            constexpr std::string_view seed="MIOS_TRIAL_SEED ";
            constexpr std::string_view worker="MIOS_TRIAL_WORKER ";
            if (TraceLoggingProviderEnabled(trace,5,AVTimingKeyword)) {
                if (text.starts_with(phase)) {
                    auto v=JsonObject::Parse(widen(text.substr(phase.size())));
                    TraceLoggingWrite(trace,"NativeEncoderPhases",TraceLoggingLevel(5),TraceLoggingKeyword(AVTimingKeyword),
                        TraceLoggingUInt64(nativeCounter(v,L"create"),"create"),
                        TraceLoggingUInt64(nativeCounter(v,L"configure"),"configure"),
                        TraceLoggingUInt64(nativeCounter(v,L"prepare"),"prepare"),
                        TraceLoggingUInt64(nativeCounter(v,L"validate"),"validate"));
                } else if (text.starts_with(seed)) {
                    auto v=JsonObject::Parse(widen(text.substr(seed.size())));
                    TraceLoggingWrite(trace,"NativeSurfaceSeed",TraceLoggingLevel(5),TraceLoggingKeyword(AVTimingKeyword),
                        TraceLoggingUInt64(nativeCounter(v,L"seen"),"seen"),
                        TraceLoggingUInt64(nativeCounter(v,L"same"),"same"),
                        TraceLoggingInt64(static_cast<int64_t>(v.GetNamedNumber(L"clock_delta")),"clock_delta"));
                } else if (text.starts_with(worker)) {
                    auto v=JsonObject::Parse(widen(text.substr(worker.size())));
                    TraceLoggingWrite(trace,"NativeWorkerStartup",TraceLoggingLevel(5),TraceLoggingKeyword(AVTimingKeyword),
                        TraceLoggingUInt64(nativeCounter(v,L"connection"),"connection"),
                        TraceLoggingUInt64(nativeCounter(v,L"worker"),"worker"),
                        TraceLoggingUInt64(nativeCounter(v,L"caps"),"caps"),TraceLoggingUInt32(33,"tag"));
                }
            }
            constexpr std::string_view clockPrefix = "MIOS_CLOCK {\"client_ns\":";
            if (text.starts_with(clockPrefix)) {
                uint64_t echoed = 0;
                auto parsed = std::from_chars(text.data() + clockPrefix.size(), text.data() + text.size(), echoed);
                if (parsed.ec != std::errc{} || parsed.ptr == text.data() + text.size() || *parsed.ptr != ',')
                    throw std::runtime_error("Malformed native heartbeat reply");
                uint64_t sent = echoed;
                if (clockPending.compare_exchange_strong(echoed, 0) && TraceLoggingProviderEnabled(trace, 5, AVTimingKeyword)) {
                    uint64_t received = clockNS();
                    auto values = JsonObject::Parse(widen(text.substr(11)));
                    TraceLoggingWrite(trace, "ClockSync", TraceLoggingLevel(5), TraceLoggingKeyword(AVTimingKeyword),
                        TraceLoggingUInt64(sessionNumber, "session"), TraceLoggingUInt64(sent, "host_send_ns"),
                        TraceLoggingUInt64(received, "host_receive_ns"),
                        TraceLoggingUInt64(nativeCounter(values, L"receive_ns"), "native_receive_ns"),
                        TraceLoggingUInt64(nativeCounter(values, L"send_ns"), "native_send_ns"), TraceLoggingUInt8(prefs.usb, "usb"));
                }
            }
            if (text.rfind("MIOS_BITRATE ", 0) == 0) post(L"Encoder bitrate updated.");
            if (text.rfind("MIOS_RESOURCES ", 0) == 0) {
                auto values = JsonObject::Parse(widen(text.substr(15)));
                auto counter = [&](const wchar_t *name) { return nativeCounter(values, name); };
                TraceLoggingWrite(trace, "CaptureResources", TraceLoggingLevel(5), TraceLoggingKeyword(CaptureResourcesKeyword),
                    TraceLoggingUInt64(counter(L"native_ns"), "native_ns"),
                    TraceLoggingUInt64(counter(L"footprint_bytes"), "footprint_bytes"),
                    TraceLoggingUInt64(counter(L"user_cpu_ns") + counter(L"system_cpu_ns"), "cpu_ns"),
                    TraceLoggingUInt64(counter(L"capture_callbacks"), "capture_callbacks"),
                    TraceLoggingUInt64(counter(L"submitted"), "submitted"),
                    TraceLoggingUInt64(counter(L"completed"), "completed"),
                    TraceLoggingUInt64(counter(L"acknowledged"), "acknowledged"),
                    TraceLoggingUInt64(counter(L"inflight"), "inflight"),
                    TraceLoggingUInt64(counter(L"skipped_credits"), "skipped_credits"),
                    TraceLoggingUInt64(counter(L"skipped_submitting"), "skipped_submitting"),
                    TraceLoggingUInt64(counter(L"encoder_dropped"), "encoder_dropped"));
                if (!performanceVisible.load()) return;
                wchar_t details[768];
                swprintf_s(details, L"Capture process memory: %.1f MiB\nCapture process CPU time: %.3f s\n\nEncoder-session frames submitted: %.0f\nEncoded and exported: %.0f\n%ls: %.0f\nSkipped capture updates (busy): %.0f\nIn flight: %.0f / 2\nSource-delivered callbacks: %.0f\nSkipped (credits / submission): %.0f / %.0f\nEncoder-reported dropped frames: %.0f\n\nFrame counters restart after a stream reconfiguration.\nCPU time excludes the system compositor and encoder service.",
                    values.GetNamedNumber(L"footprint_bytes") / 1048576.0,
                    (values.GetNamedNumber(L"user_cpu_ns") + values.GetNamedNumber(L"system_cpu_ns")) / 1e9,
                    values.GetNamedNumber(L"submitted"), values.GetNamedNumber(L"completed"),
                    prefs.usb ? L"GPU-consumed by Windows" : L"Released by UDP sender", values.GetNamedNumber(L"acknowledged"),
                    values.GetNamedNumber(L"capture_skipped_busy"), values.GetNamedNumber(L"inflight"),
                    values.GetNamedNumber(L"capture_callbacks"), values.GetNamedNumber(L"skipped_credits"),
                    values.GetNamedNumber(L"skipped_submitting"), values.GetNamedNumber(L"encoder_dropped"));
                post(details, PerformanceMessage);
            }
            if (!text.empty() && text.rfind("MIOS_", 0) != 0 &&
                (text.rfind("Encoder run failed:", 0) != 0 || lastError.empty())) lastError = text;
        };
        post(L"Connecting to native mios service…");
        Transport stream(prefs.connection, prefs.usb, MIOS_VIDEO, cancel.get(), errorLine, window);
        stream.setTimeout(15000);
        try {
            if (line(stream, 64) != "READY") throw std::runtime_error("Unexpected native service startup response");
            { std::lock_guard lock(errorMutex); lastError.clear(); }
            Video video(videoWindow, cancel.get(), &display);
            auto capabilities = JsonObject::Parse(widen(line(stream)));
            stream.setTimeout(0);
            if (capabilities.GetNamedNumber(L"protocol_version", 0) != MIOS_CAPTURE_PROTOCOL)
                throw std::runtime_error("Update the iOS mios package to match this application before streaming");
            auto number = [](const JsonObject &object, const wchar_t *name, uint32_t maximum) {
                double value = object.GetNamedNumber(name);
                if (!std::isfinite(value) || value < 1 || value > maximum || value != static_cast<uint32_t>(value))
                    throw std::runtime_error("Device reported an invalid capability value");
                return static_cast<uint32_t>(value);
            };
            auto native = capabilities.GetNamedObject(L"display");
            unsigned maximumFPS = number(native, L"maximum_fps", INT32_MAX);
            unsigned nativeWidth = number(native, L"native_width", UINT16_MAX - 1), nativeHeight = number(native, L"native_height", UINT16_MAX - 1);
            std::vector<Mode> available;
            for (auto entry : capabilities.GetNamedArray(L"encoders")) {
                auto item = entry.GetObject();
                if (!item.GetNamedBoolean(L"available")) continue;
                Mode mode{number(item, L"codec", UINT32_MAX), number(item, L"width", UINT16_MAX - 1), number(item, L"height", UINT16_MAX - 1),
                    number(item, L"fps", maximumFPS), number(item, L"bitrate", UINT32_MAX)};
                if (!MIOSModeIsValid(mode.wire()) || mode.width < 2 || mode.width > nativeWidth || mode.height > nativeHeight ||
                    number(item, L"coded_width", UINT16_MAX - 1) != MIOSCodedDimension(mode.width) ||
                    number(item, L"coded_height", UINT16_MAX - 1) != MIOSCodedDimension(mode.height))
                    throw std::runtime_error("Device reported an invalid encoded geometry or codec");
                available.push_back(mode);
            }
            MIOSWireFrame initial{};
            try {
                std::set<std::tuple<uint32_t, unsigned, unsigned>> supported, rejected;
                for (const auto &mode : available) {
                    auto pair = std::make_tuple(mode.codec, mode.width, mode.height);
                    if (supported.contains(pair) || rejected.contains(pair)) continue;
                    initial.codec = mode.codec; initial.height = static_cast<uint16_t>(MIOSCodedDimension(mode.height)); initial.width = static_cast<uint16_t>(MIOSCodedDimension(mode.width));
                    initial.visible_width = static_cast<uint16_t>(mode.width); initial.visible_height = static_cast<uint16_t>(mode.height); initial.nominal_fps = mode.fps;
                    video.drain();
                    try { video.configure(initial); supported.insert(pair); }
                    catch (const std::exception &) { rejected.insert(pair); }
                }
                std::erase_if(available, [&](const Mode &mode) { return !supported.contains({mode.codec, mode.width, mode.height}); });
                if (available.empty()) throw std::runtime_error("No common hardware decoder and encoder configurations");
                video.drain();
                auto preference = [&](const Mode &mode) {
                    bool saved = mode.codec == prefs.mode.codec && mode.height == prefs.mode.height && mode.fps == prefs.mode.fps &&
                        mode.bitrate == prefs.mode.bitrate && (!prefs.mode.width || mode.width == prefs.mode.width);
                    return std::tuple{saved, mode.codec == prefs.mode.codec, static_cast<uint64_t>(mode.width) * mode.height, mode.fps, mode.bitrate};
                };
                auto best = std::max_element(available.begin(), available.end(), [&](const Mode &a, const Mode &b) { return preference(a) < preference(b); });
                std::iter_swap(available.begin(), best); prefs.mode = available.front();
                auto offered = std::make_unique<std::vector<Mode>>(available);
                if (PostMessageW(window, ModesMessage, 0, reinterpret_cast<LPARAM>(offered.get()))) offered.release();
                uint64_t modeMessage[5] = {MIOS_CONSUMER_MODE, prefs.mode.codec, prefs.mode.height, prefs.mode.fps, prefs.mode.bitrate};
                if (!prefs.usb) stream.setVideoStorage([&video](unsigned size) { return video.input(size); });
                stream.write(modeMessage, sizeof modeMessage);
                const bool live = TraceLoggingProviderEnabled(trace,5,AVTimingKeyword);
                const bool diagnostics = TraceLoggingProviderEnabled(trace, 5, 0);
                video.measure = diagnostics || live;
                if (diagnostics) {
                    uint64_t request = MIOS_CONSUMER_DIAGNOSTICS; stream.write(&request, sizeof request);
                }
                controller = std::thread([&, this] {
                    try {
                        HANDLE waits[] = {workerDone.get(), command.get()};
                        bool stopped = false;
                        unsigned missed = 0;
                        uint64_t nextHeartbeat = GetTickCount64() + (diagnostics ? 0 : 5000);
                        uint64_t nextResources = 0;
                        for (;;) {
                            uint64_t now = GetTickCount64();
                            const uint64_t deadline = !stopped && performanceVisible.load()
                                ? (std::min)(nextHeartbeat, nextResources) : nextHeartbeat;
                            DWORD result = WaitForMultipleObjects(2, waits, FALSE,
                                deadline > now ? static_cast<DWORD>(deadline - now) : 0);
                            if (result == WAIT_OBJECT_0) return;
                            if (result == WAIT_FAILED) throw std::runtime_error("Wait for connection control failed");
                            if (stopped) { SetEvent(cancel.get()); return; }
                            if (disconnect.load()) {
                                uint64_t stop = MIOS_CONSUMER_STOP; stream.write(&stop, sizeof stop); stopped = true; nextHeartbeat = GetTickCount64() + 5000;
                                continue;
                            }
                            std::optional<MIOSWireMode> pending;
                            { std::lock_guard lock(mutex); pending = std::exchange(change, std::nullopt); }
                            if (pending) {
                                const auto &mode = *pending;
                                uint64_t packet[5] = {MIOS_CONSUMER_MODE, mode.codec, mode.height, mode.fps, mode.bitrate};
                                stream.write(packet, sizeof packet);
                            }
                            now = GetTickCount64();
                            const bool showResources = performanceVisible.load();
                            if (!showResources) nextResources = 0;
                            if ((showResources && now >= nextResources) ||
                                (now >= nextHeartbeat && TraceLoggingProviderEnabled(trace, 5, CaptureResourcesKeyword))) {
                                uint64_t request = MIOS_CONSUMER_RESOURCES; stream.write(&request, sizeof request);
                                now = GetTickCount64();
                                if (showResources) nextResources = now + 1000;
                            }
                            if (now >= nextHeartbeat) {
                                if (clockPending.load()) {
                                    if (++missed == 2) throw std::runtime_error("The device capture service did not answer its connection heartbeat");
                                } else {
                                    missed = 0;
                                    uint64_t heartbeat[2] = {MIOS_CONSUMER_CLOCK, clockNS()};
                                    clockPending = heartbeat[1]; stream.write(heartbeat, sizeof heartbeat);
                                }
                                nextHeartbeat = now + 5000;
                            }
                        }
                    } catch (const std::exception &error) { errorLine(error.what()); SetEvent(cancel.get()); }
                });
                streaming = true;
                PostMessageW(window, StreamStartedMessage, 0, 0);
                uint64_t received = 0, decoded = 0, previousDecoded = 0, intervalStart = 0, frames = 0, bits = 0, encodeNS = 0, outputNS = 0, outputFrames = 0, outputBegin = 0;
                MIOSWireFrame pending[2]{};
                bool announceFrame = true, gpuPending = false;
                uint64_t announcedTransform = UINT64_MAX;
                auto finish = [&]() {
                    if (!gpuPending) return;
                    video.waitForGPU();
                    const auto &source = pending[decoded % 2];
                    if (announceFrame || announcedTransform != source.transform_flags) {
                        unsigned rotation = sourceRotation(source.transform_flags);
                        post(L"Connected");
                        announceFrame = false; announcedTransform = source.transform_flags;
                        uint64_t geometry = source.visible_width | static_cast<uint64_t>(source.visible_height) << 16 | static_cast<uint64_t>(rotation) << 32;
                        PostMessageW(window, GeometryMessage, static_cast<WPARAM>(geometry), 0);
                    }
                    TraceLoggingWrite(trace, "FrameConsumed", TraceLoggingLevel(5), TraceLoggingUInt64(decoded, "sequence"),
                        TraceLoggingUInt64(clockNS(), "client_ns"), TraceLoggingUInt64(source.arrival_ns, "native_arrival_ns"),
                        TraceLoggingUInt64(source.encode_start_ns, "native_encode_start_ns"), TraceLoggingUInt64(source.encode_end_ns, "native_encode_end_ns"));
                    if (TraceLoggingProviderEnabled(trace, 5, AVTimingKeyword))
                        TraceLoggingWrite(trace, "VideoTiming", TraceLoggingLevel(5), TraceLoggingKeyword(AVTimingKeyword),
                            TraceLoggingUInt64(sessionNumber, "session"), TraceLoggingUInt64(source.arrival_ns, "source_ns"),
                            TraceLoggingUInt64(clockNS(), "gpu_completed_ns"), TraceLoggingUInt8(prefs.usb, "usb"));
                    uint64_t ackTime = 0;
                    if (prefs.usb && !disconnect.load()) {
                        uint64_t ackBegin = diagnostics || live ? clockNS() : 0;
                        stream.write(&decoded, sizeof decoded);
                        if (ackBegin) ackTime = clockNS()-ackBegin;
                        TraceLoggingWrite(trace, "FrameAcknowledged", TraceLoggingLevel(5), TraceLoggingUInt64(decoded, "sequence"),
                            TraceLoggingUInt64(ackBegin, "begin_ns"), TraceLoggingUInt64(clockNS(), "end_ns"));
                    }
                    if (live) {
                        auto &t=video.timing;
                        DXGI_FRAME_STATISTICS displayStats{};
                        const HRESULT dxgi=video.presentationStatistics(displayStats);
                        UINT presentId=0;
                        if (FAILED(video.lastPresentCount(presentId))) presentId=0;
                        uint64_t begin=0,end=0,frequency=0,gpuNS=0;
                        if (video.gpuTiming(begin,end,frequency)==Video::GpuTimingState::ready)
                            gpuNS=static_cast<uint64_t>((end-begin)*1e9/frequency);
                        TraceLoggingWrite(trace,"LiveTransportTrial",TraceLoggingLevel(5),TraceLoggingKeyword(AVTimingKeyword),
                            TraceLoggingUInt64(source.sequence,"seq"),TraceLoggingInt64(source.presentation_ns,"source_pts"),
                            TraceLoggingUInt64(source.arrival_ns,"capture"),TraceLoggingUInt64(source.encode_end_ns,"encode_end"),
                            TraceLoggingUInt64(t.receiveEnd,"decode"),TraceLoggingUInt64(t.signalEnd,"before_present"),
                            TraceLoggingUInt64(t.presentEnd,"after_present"),TraceLoggingUInt64(t.presentWait,"waitable"),
                            TraceLoggingUInt64(gpuNS,"gpu_blt"),TraceLoggingUInt64(ackTime,"usb_ack"),
                            TraceLoggingUInt32(presentId,"present_id"),
                            TraceLoggingUInt32(SUCCEEDED(dxgi)?displayStats.PresentCount:0,"display_id"),
                            TraceLoggingUInt32(SUCCEEDED(dxgi)?displayStats.PresentRefreshCount:0,"present_refresh"),
                            TraceLoggingUInt32(SUCCEEDED(dxgi)?displayStats.SyncRefreshCount:0,"sync_refresh"),
                            TraceLoggingInt64(SUCCEEDED(dxgi)?displayStats.SyncQPCTime.QuadPart:0,"sync_qpc"),
                            TraceLoggingUInt8(t.rendered,"rendered"));
                    }
                    if (diagnostics) {
                        uint64_t begin = 0, end = 0, frequency = 0;
                        auto state = video.gpuTiming(begin, end, frequency);
                        if (state == Video::GpuTimingState::ready)
                            TraceLoggingWrite(trace, "GpuInterval", TraceLoggingLevel(5), TraceLoggingUInt64(decoded, "sequence"),
                                TraceLoggingUInt64(begin, "begin_ticks"), TraceLoggingUInt64(end, "end_ticks"), TraceLoggingUInt64(frequency, "frequency_hz"));
                        else TraceLoggingWrite(trace, "GpuTimingUnavailable", TraceLoggingLevel(5), TraceLoggingUInt64(decoded, "sequence"),
                            TraceLoggingUInt32(static_cast<unsigned>(state), "reason"));
                    }
                    ++decoded;
                    if (intervalStart && outputBegin) {
                        ++outputFrames;
                        outputNS += clockNS() - outputBegin;
                    }
                    gpuPending = false;
                    stream.setCompletionDeadline(0);
                };
                auto consume = [&]() {
                    while (!gpuPending) {
                        uint64_t begin = intervalStart ? clockNS() : 0;
                        if (!video.present(decoded < received ? &pending[decoded % 2] : nullptr)) break;
                        const auto &timing = video.timing;
                        TraceLoggingWrite(trace, "FrameOutput", TraceLoggingLevel(5), TraceLoggingUInt64(decoded, "sequence"),
                            TraceLoggingUInt64(timing.receiveBegin, "receive_begin_ns"), TraceLoggingUInt64(timing.receiveEnd, "receive_end_ns"),
                            TraceLoggingUInt64(timing.renderBegin, "render_begin_ns"), TraceLoggingUInt64(timing.bltEnd, "blt_end_ns"),
                            TraceLoggingUInt64(timing.signalEnd, "signal_end_ns"), TraceLoggingUInt64(timing.presentEnd, "present_end_ns"), TraceLoggingUInt8(timing.rendered, "rendered"));
                        if (diagnostics) {
                            DXGI_FRAME_STATISTICS statistics{};
                            HRESULT status = video.presentationStatistics(statistics);
                            if (SUCCEEDED(status))
                                TraceLoggingWrite(trace, "PresentationStatistics", TraceLoggingLevel(5),
                                    TraceLoggingUInt32(statistics.PresentCount, "present_count"), TraceLoggingUInt32(statistics.PresentRefreshCount, "present_refresh_count"),
                                    TraceLoggingUInt32(statistics.SyncRefreshCount, "sync_refresh_count"), TraceLoggingInt64(statistics.SyncQPCTime.QuadPart, "sync_qpc_ticks"),
                                    TraceLoggingUInt64(clockNS(), "client_ns"));
                            else TraceLoggingWrite(trace, "PresentationStatisticsUnavailable", TraceLoggingLevel(5), TraceLoggingHResult(status, "status"));
                        }
                        gpuPending = true; outputBegin = begin;
                        stream.setCompletionDeadline(video.completionDeadline());
                        if (video.gpuComplete()) finish();
                    }
                };
                auto finishReady = [&]() { while (gpuPending) { finish(); consume(); } };
                stream.setActivity(redraw.get(), [&] {
                    finish();
                    uint64_t before = decoded;
                    consume();
                    if (!gpuPending && decoded == before) video.redraw();
                });
                stream.setCompletion(video.completionEvent(), [&] { finish(); consume(); });
                MIOSWireFrame frame;
                while (stream.read(&frame, sizeof frame, true)) {
                    uint64_t headerRead = diagnostics ? clockNS() : 0;
                    validate(frame, received);
                    const bool explicitBoundary = frame.magic == MIOS_BOUNDARY_MAGIC;
                    bool modeChanged = false;
                    // Wi-Fi mode changes arrive as keyframes without the worker's pipe boundary.
                    if (!prefs.usb && !explicitBoundary && !announceFrame && received && frame.keyframe) {
                        const auto &previous = pending[(received - 1) % 2];
                        modeChanged = frame.codec != previous.codec || frame.width != previous.width || frame.height != previous.height ||
                            frame.visible_width != previous.visible_width || frame.visible_height != previous.visible_height ||
                            frame.nominal_fps != previous.nominal_fps;
                    }
                    if (explicitBoundary || modeChanged) {
                        finishReady(); video.drain(); consume(); finishReady();
                        if (decoded != received) throw std::runtime_error("Decoder did not consume the complete stream boundary");
                        announceFrame = true;
                        if (explicitBoundary) continue;
                    }
                    if (announceFrame && !std::any_of(available.begin(), available.end(), [&](const Mode &mode) {
                        return mode.codec == frame.codec && mode.width == frame.visible_width && mode.height == frame.visible_height && mode.fps == frame.nominal_fps;
                    })) throw std::runtime_error("Frame does not match a negotiated hardware mode");
                    video.configure(frame);
                    if (prefs.usb) stream.read(video.input(frame.bytes), frame.bytes);
                    else video.useReassembledPacket(frame.bytes);
                    if (!performanceVisible.load()) intervalStart = 0;
                    else if (!intervalStart) {
                        intervalStart = clockNS(); previousDecoded = decoded;
                        frames = bits = encodeNS = outputNS = outputFrames = 0;
                    }
                    uint64_t payloadRead = diagnostics ? clockNS() : 0;
                    uint64_t waitBegin = diagnostics ? clockNS() : 0;
                    if (gpuPending && video.gpuComplete()) finish();
                    if (received - decoded >= 2) finishReady();
                    uint64_t submitBegin = diagnostics ? clockNS() : 0;
                    if (received - decoded >= 2) throw std::runtime_error("Producer exceeded the consumer credit limit");
                    TraceLoggingWrite(trace, "FrameReceived", TraceLoggingLevel(5), TraceLoggingUInt64(frame.sequence, "sequence"),
                        TraceLoggingUInt64(headerRead, "header_ns"), TraceLoggingUInt64(payloadRead, "payload_ns"),
                        TraceLoggingUInt32(frame.bytes, "bytes"), TraceLoggingUInt32(frame.codec, "codec"), TraceLoggingUInt16(frame.height, "height"), TraceLoggingUInt64(frame.transform_flags, "transform"), TraceLoggingInt64(frame.presentation_ns, "source_pts_ns"));
                    // Submission can run with displayed still referenced. Only consume() can replace it after the fence.
                    if (!video.submit(frame)) {
                        finishReady();
                        consume();
                        finishReady();
                        if (!video.submit(frame)) throw std::runtime_error("Decoder still blocked after consuming its output");
                    }
                    pending[received++ % 2] = frame;
                    TraceLoggingWrite(trace, "FrameSubmitted", TraceLoggingLevel(5), TraceLoggingUInt64(frame.sequence, "sequence"),
                        TraceLoggingUInt64(waitBegin, "wait_begin_ns"), TraceLoggingUInt64(submitBegin, "submit_begin_ns"),
                        TraceLoggingUInt64(clockNS(), "submit_end_ns"), TraceLoggingUInt64(received - decoded, "pending"));
                    consume();
                    if (frame.encode_end_ns < frame.encode_start_ns) throw std::runtime_error("Invalid native encode timestamps");
                    if (!intervalStart) continue;
                    ++frames; bits += static_cast<uint64_t>(frame.bytes) * 8;
                    encodeNS += frame.encode_end_ns - frame.encode_start_ns;
                    uint64_t now = clockNS(), elapsed = now - intervalStart;
                    if (elapsed >= 1000000000) {
                        wchar_t stats[256];
                        wchar_t outputDuration[32];
                        if (outputFrames) swprintf_s(outputDuration, L"%.1f ms", outputNS / (outputFrames * 1e6));
                        else wcscpy_s(outputDuration, L"pending");
                        const bool rotated = sourceRotation(frame.transform_flags) % 2 != 0;
                        swprintf_s(stats, L"%s  ·  %s %u × %u\n%.1f decoded fps  ·  %.1f Mbps\nEncode %.1f ms  ·  Output/render/ACK %s",
                            prefs.usb ? L"USB" : L"Wi-Fi", frame.codec == MIOS_CODEC_H264 ? L"H.264" : L"HEVC",
                            rotated ? frame.visible_height : frame.visible_width, rotated ? frame.visible_width : frame.visible_height,
                            (decoded - previousDecoded) * 1e9 / elapsed, bits * 1e3 / elapsed,
                            encodeNS / (frames * 1e6), outputDuration);
                        post(stats, StreamStatsMessage);
                        intervalStart = now; previousDecoded = decoded; frames = bits = encodeNS = outputNS = outputFrames = 0;
                    }
                }
                finishReady(); video.drain(); consume(); finishReady();
                if (decoded != received) throw std::runtime_error("Decoder did not consume all delivered frames");
                SetEvent(workerDone.get()); controller.join();
                stream.setActivity(nullptr, {});
                stream.setCompletion(nullptr, {});
                if (stream.wait()) throw std::runtime_error("The native capture component exited with an error");
                if (!disconnect.load()) throw std::runtime_error("The device ended the stream unexpectedly");
            } catch (...) { video.waitForGPU(); throw; }
        } catch (...) {
            SetEvent(workerDone.get());
            SetEvent(cancel.get());
            if (controller.joinable()) controller.join();
            throw;
        }
    } catch (const winrt::hresult_error &error) { if (!disconnect.load()) post(L"Connection failed: " + (lastError.empty() ? std::wstring(error.message()) : widen(lastError))); }
      catch (const std::exception &error) { if (!disconnect.load()) post(L"Connection failed: " + widen(lastError.empty() ? error.what() : lastError)); }
    SetEvent(workerDone.get());
    streaming = false;
    if (controller.joinable()) controller.join();
    if (apartment) winrt::uninit_apartment();
    PostMessageW(window, FinishedMessage, 0, 0);
}

void App::startControl() {
    if (!streaming.load() || controlSuppressed) return;
    if (input) { controlRestart = true; return; }
    controlRestart = false; controlStatus = L"Connecting control..."; updatePerformance();
    input = std::make_unique<RemoteInput>(window, sessionConnection, sessionUSB);
}

void App::stopControl(bool abort) {
    controlRestart = false; touching = false; homePressed = false;
    endGesture(false);
    if (GetCapture() == videoWindow) ReleaseCapture();
    if (input) input->stop(abort);
}

void App::releaseInput() {
    touching = false; homePressed = false;
    endGesture(false);
    if (input) { MIOSWireInput packet{}; packet.type = MIOS_INPUT_RELEASE; input->send(packet); }
    if (GetCapture() == videoWindow) ReleaseCapture();
}

RECT App::touchRect(unsigned &rotation) const {
    unsigned width = static_cast<unsigned>(sourceGeometry & 0xffff), height = static_cast<unsigned>((sourceGeometry >> 16) & 0xffff);
    rotation = (static_cast<unsigned>(sourceGeometry >> 32) + display.rotation.load()) % 4;
    RECT client;
    if (!GetClientRect(videoWindow, &client)) throw std::runtime_error("Read touch presentation dimensions failed");
    return displayRect(width, height, static_cast<unsigned>(client.right), static_cast<unsigned>(client.bottom), rotation, display.stretch.load());
}

bool App::touch(LONG x, LONG y, bool down, bool move) {
    if (!input || !input->active() || !sourceGeometry) return false;
    unsigned rotation;
    RECT rect = touchRect(rotation);
    MIOSWireInput packet{}; packet.type = MIOS_INPUT_TOUCH;
    if (!displayPoint(rect, rotation, x, y, packet.x0, packet.y0, touching)) return false;
    packet.active = down ? 1 : 0;
    return input->send(packet, move);
}

void App::endGesture(bool release) {
    if (wheelDeadline) { KillTimer(videoWindow, WheelReleaseTimer); wheelDeadline = 0; }
    zoomDistance = 0;
    Gesture previous = std::exchange(gesture, Gesture::None);
    if (previous != Gesture::None && release && input && sourceGeometry) {
        unsigned rotation;
        RECT rect = touchRect(rotation);
        LONG radius = previous == Gesture::Pinch ? std::lround(pinchRadius) : 0;
        MIOSWireInput packet{}; packet.type = MIOS_INPUT_TOUCH;
        displayPoint(rect, rotation, gesturePoint.x - radius, gesturePoint.y, packet.x0, packet.y0, true);
        if (radius) displayPoint(rect, rotation, gesturePoint.x + radius, gesturePoint.y, packet.x1, packet.y1, true);
        input->send(packet);
    }
}

bool App::gestureInput(POINT anchor, LONG dx, LONG dy, double scale) {
    if (!input || !input->active() || !sourceGeometry || touching || homePressed) return false;
    unsigned rotation;
    RECT rect = touchRect(rotation);
    if (rect.right - rect.left < 5 || rect.bottom - rect.top < 5) return false;
    LONG maxX = rect.right - rect.left - 1, maxY = rect.bottom - rect.top - 1;
    dx = (std::clamp)(dx, -maxX, maxX);
    dy = (std::clamp)(dy, -maxY, maxY);
    const Gesture kind = scale ? Gesture::Pinch : Gesture::Scroll;
    if (gesture != Gesture::None && gesture != kind) endGesture();
    bool start = gesture == Gesture::None;
    if (start && !PtInRect(&rect, anchor)) return false;
    auto packetAt = [&](POINT point, LONG radius) {
        MIOSWireInput packet{}; packet.type = MIOS_INPUT_TOUCH; packet.active = radius ? 3 : 1;
        displayPoint(rect, rotation, point.x - radius, point.y, packet.x0, packet.y0, true);
        if (radius) displayPoint(rect, rotation, point.x + radius, point.y, packet.x1, packet.y1, true);
        return packet;
    };
    if (kind == Gesture::Pinch) {
        if (start) gesturePoint = anchor;
        LONG limit = pinchLimit(rect, gesturePoint);
        if (start) {
            pinchRadius = (std::max)(1.0, limit * .4);
            if (!input->send(packetAt(gesturePoint, std::lround(pinchRadius)))) return false;
            gesture = kind;
        }
        pinchRadius = (std::clamp)(pinchRadius * scale, 1.0, static_cast<double>(limit));
        return input->send(packetAt(gesturePoint, std::lround(pinchRadius)), true);
    }
    if (!start && !PtInRect(&rect, {gesturePoint.x + dx, gesturePoint.y + dy})) {
        endGesture();
        start = true;
    }
    if (start) {
        gesturePoint = {(std::clamp)(anchor.x, rect.left - (std::min)(0L, dx), rect.right - 1 - (std::max)(0L, dx)),
            (std::clamp)(anchor.y, rect.top - (std::min)(0L, dy), rect.bottom - 1 - (std::max)(0L, dy))};
        if (!input->send(packetAt(gesturePoint, 0))) return false;
        gesture = kind;
    }
    gesturePoint.x += dx; gesturePoint.y += dy;
    return input->send(packetAt(gesturePoint, 0), true);
}

void App::startAudio() {
    if (audioRunning || !streaming.load()) return;
    if (audioWorker.joinable()) audioWorker.join();
    audioCancel.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    audioCommand.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!audioCancel.get() || !audioCommand.get()) throw std::runtime_error("Create audio connection events failed");
    audioStopRequested = false; audioActive = false; audioRestart = false;
    { std::lock_guard lock(audioMutex); audioChange.reset(); }
    Preferences prefs = preferences; prefs.connection = sessionConnection; prefs.usb = sessionUSB;
    audioRunning = true;
    post(L"Connecting audio...", AudioStatusMessage);
    audioWorker = std::thread([this, prefs] { audioStream(prefs); });
}

void App::stopAudio(bool abort) {
    if (!audioRunning) return;
    audioStopRequested = true;
    SetEvent(audioCommand.get());
    if (abort || !audioActive.load()) SetEvent(audioCancel.get());
}

void App::audioStream(Preferences prefs) {
    bool apartment = false;
    std::string lastError;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded); apartment = true;
        auto errorLine = [&](const std::string &text) {
            constexpr std::string_view prefix = "MIOS_AUDIO_SEND_ERROR ";
            if (text.starts_with(prefix) && TraceLoggingProviderEnabled(trace, 5, AVTimingKeyword)) {
                auto values = JsonObject::Parse(widen(text.substr(prefix.size())));
                TraceLoggingWrite(trace, "AudioSendFailure", TraceLoggingLevel(5), TraceLoggingKeyword(AVTimingKeyword),
                    TraceLoggingUInt64(sessionNumber, "session"), TraceLoggingUInt64(clockNS(), "host_ns"),
                    TraceLoggingUInt64(nativeCounter(values, L"sequence"), "first_source_sequence"),
                    TraceLoggingUInt64(nativeCounter(values, L"failed"), "failed_blocks"),
                    TraceLoggingUInt32(static_cast<uint32_t>(nativeCounter(values, L"socket_error")), "first_socket_error"));
            } else if (!text.empty() && !text.starts_with("MIOS_")) lastError = text;
        };
        Transport stream(prefs.connection, prefs.usb, MIOS_AUDIO, audioCancel.get(), errorLine);
        stream.setTimeout(15000);
        MIOSWireAudioFormat format{}; stream.read(&format, sizeof format);
        AudioOutput output(format, prefs.audioDevice, audioSession); output.setVolume(prefs.volume / 100.f, prefs.mute);
        Microsoft::WRL::ComPtr<IAudioClock> playbackClock;
        uint64_t playbackFrequency = 0;
        bool clockQueried = false;
        bool stopping = false, announced = false;
        uint64_t lastAudioTiming = 0;
        auto commandAudio = [&] {
            if (audioStopRequested.load()) {
                if (!stopping) { stream.finishInput(); stream.setTimeout(5000); stopping = true; output.stop(); }
                return;
            }
            std::optional<std::pair<unsigned, bool>> change;
            { std::lock_guard lock(audioMutex); change = std::exchange(audioChange, std::nullopt); }
            if (change) output.setVolume(change->first / 100.f, change->second);
        };
        stream.setActivity(audioCommand.get(), commandAudio);
        stream.setCompletion(output.event(), [&] { if (!stopping) output.pump(); });
        audioActive = true; commandAudio();
        if (!stopping) {
            if (TraceLoggingProviderEnabled(trace, 5, AVTimingKeyword)) {
                TraceLoggingWrite(trace, "AudioBufferCapacity", TraceLoggingLevel(5), TraceLoggingKeyword(AVTimingKeyword),
                    TraceLoggingUInt64(sessionNumber, "session"), TraceLoggingUInt64(clockNS(), "host_ns"),
                    TraceLoggingInt32(stream.datagramReceiveCapacity(), "udp_receive_bytes"),
                    TraceLoggingUInt32(output.bufferFrames, "endpoint_capacity_frames"),
                    TraceLoggingUInt32(output.defaultPeriodFrames, "endpoint_period_frames"), TraceLoggingUInt8(prefs.usb, "usb"));
                if (!prefs.usb) {
                    uint64_t probe[] = {MIOS_CONSUMER_CLOCK, clockNS()};
                    stream.write(probe, sizeof probe);
                }
            }
            uint64_t start = MIOS_AUDIO_START;
            stream.write(&start, sizeof start);
            // A system-audio tap may be silent indefinitely; the 15-second limit is startup-only.
            stream.setTimeout(0);
            post(L"Audio connected - waiting for device samples", AudioStatusMessage);
        }
        for (;;) {
            if (audioStopRequested.load()) commandAudio();
            MIOSWireAudioBlock block{};
            if (!stream.read(&block, sizeof block, true)) break;
            if (block.magic != MIOS_AUDIO_BLOCK_MAGIC || !block.bytes || block.bytes > 4096 || block.bytes % 8)
                throw std::runtime_error("Invalid system audio packet");
            bool timing = TraceLoggingProviderEnabled(trace, 5, AVTimingKeyword);
            uint64_t waitBegin = 0;
            if (!stopping && !output.available()) output.pump();
            while (!stopping && !output.available()) {
                if (timing && !waitBegin) waitBegin = clockNS();
                HANDLE waits[] = {audioCancel.get(), audioCommand.get(), output.event()};
                DWORD signaled = WaitForMultipleObjects(3, waits, FALSE, 1000);
                if (signaled == WAIT_OBJECT_0 + 1) commandAudio();
                else if (signaled == WAIT_OBJECT_0 + 2) output.pump();
                else if (signaled == WAIT_TIMEOUT) throw std::runtime_error("The audio playback device stopped signaling");
                else throw std::runtime_error("Audio connection cancelled");
            }
            if (waitBegin)
                TraceLoggingWrite(trace, "AudioSlotWait", TraceLoggingLevel(5), TraceLoggingKeyword(AVTimingKeyword),
                    TraceLoggingUInt64(sessionNumber, "session"), TraceLoggingUInt64(waitBegin, "begin_ns"),
                    TraceLoggingUInt64(clockNS(), "end_ns"), TraceLoggingUInt64(block.sequence, "source_sequence"),
                    TraceLoggingUInt8(prefs.usb, "usb"));
            // The playback slot remains owned until all its samples reach WASAPI.
            if (stopping) {
                std::array<std::byte, 4096> discarded;
                stream.read(discarded.data(), block.bytes);
                continue;
            }
            stream.read(output.buffer(), block.bytes);
            if (!stopping) {
                AudioGap gap = output.submit(block, timing);
                if (timing) {
                    uint64_t now = clockNS();
                    if (gap.blocks || gap.samples)
                        TraceLoggingWrite(trace, "AudioGap", TraceLoggingLevel(5), TraceLoggingKeyword(AVTimingKeyword),
                            TraceLoggingUInt64(sessionNumber, "session"), TraceLoggingUInt64(now, "host_ns"),
                            TraceLoggingUInt64(block.sequence, "source_sequence"), TraceLoggingUInt64(gap.blocks, "missing_blocks"),
                            TraceLoggingUInt64(gap.samples, "missing_samples"), TraceLoggingUInt32(stream.audioRtpSequenceGap(), "rtp_sequence_gap"),
                            TraceLoggingUInt8(prefs.usb, "usb"), TraceLoggingUInt32(gap.discarded.endpoint, "discarded_endpoint_frames"),
                            TraceLoggingUInt32(gap.discarded.pending, "discarded_pending_frames"));
                    if (now - lastAudioTiming >= 100000000) {
                        if (!clockQueried) {
                            clockQueried = true;
                            if (SUCCEEDED(output.playbackClock(playbackClock.GetAddressOf())) &&
                                FAILED(playbackClock->GetFrequency(&playbackFrequency))) playbackFrequency = 0;
                        }
                        AudioQueueDepth depth = output.queueDepth();
                        uint64_t position = 0, qpc = 0;
                        uint64_t frequency = playbackFrequency;
                        if (frequency && playbackClock->GetPosition(&position, &qpc) != S_OK) frequency = 0;
                        TraceLoggingWrite(trace, "AudioTiming", TraceLoggingLevel(5), TraceLoggingKeyword(AVTimingKeyword),
                            TraceLoggingUInt64(sessionNumber, "session"), TraceLoggingUInt64(block.host_time_ns, "source_ns"),
                            TraceLoggingUInt64(now, "queued_at_ns"), TraceLoggingUInt32(depth.total(), "queued_frames"),
                            TraceLoggingUInt32(block.bytes / 8, "block_frames"),
                            TraceLoggingUInt64(output.discontinuities, "discontinuities"),
                            TraceLoggingUInt64(output.emptyBufferObservations, "empty_observations"), TraceLoggingUInt8(prefs.usb, "usb"),
                            TraceLoggingUInt64(block.sample_position, "source_sample_position"), TraceLoggingUInt64(position, "playback_position"),
                            TraceLoggingUInt64(qpc, "playback_qpc_100ns"), TraceLoggingUInt64(frequency, "playback_frequency"),
                            TraceLoggingUInt32(depth.endpoint, "endpoint_frames"));
                        lastAudioTiming = now;
                    }
                }
                if (!announced && output.submittedFrames) {
                    post(L"Audio on - stereo 48 kHz PCM", AudioStatusMessage); announced = true;
                }
            }
        }
        stream.setActivity(nullptr, {}); stream.setCompletion(nullptr, {}); output.stop();
        if (stream.wait()) throw std::runtime_error("The device audio service exited with an error");
        if (!audioStopRequested.load()) throw std::runtime_error("The device ended its audio stream unexpectedly");
    } catch (const winrt::hresult_error &error) {
        if (!audioStopRequested.load()) post(L"Audio failed: " + std::wstring(error.message()), AudioStatusMessage);
    } catch (const std::exception &error) {
        if (!audioStopRequested.load())
            post(L"Audio failed: " + widen(lastError.empty() ? error.what() : lastError), AudioStatusMessage);
    }
    if (audioStopRequested.load()) post(L"Audio off", AudioStatusMessage);
    audioActive = false;
    if (apartment) winrt::uninit_apartment();
    PostMessageW(window, AudioFinishedMessage, 0, 0);
}

bool App::readTarget() {
    bool usb = SendMessageW(GetDlgItem(window, QuickTransport), CB_GETCURSEL, 0, 0) == 0;
    Connection target = preferences.connection;
    if (usb) {
        HWND choice = GetDlgItem(window, QuickUsb);
        LRESULT index = SendMessageW(choice, CB_GETCURSEL, 0, 0);
        if (index == CB_ERR) {
            setStatus(SendMessageW(choice, CB_GETCOUNT, 0, 0) > 0 ?
                L"Choose a USB device." : L"Connect an iPhone or iPad by USB, then refresh.");
            SetFocus(choice);
            return false;
        }
        target.usbDevice = static_cast<uint32_t>(SendMessageW(choice, CB_GETITEMDATA, static_cast<WPARAM>(index), 0));
    } else {
        target.host = content(GetDlgItem(window, QuickHost));
        IN_ADDR address{};
        if (InetPtonW(AF_INET, target.host.c_str(), &address) != 1) {
            setStatus(L"Enter the device’s Wi-Fi IPv4 address.");
            SetFocus(GetDlgItem(window, QuickHost));
            return false;
        }
    }
    for (const auto &other : sessions)
        if (other.get() != this && other->running && other->sessionUSB == usb &&
            (usb ? other->sessionConnection.usbDevice == target.usbDevice : other->sessionConnection.host == target.host)) {
            setStatus(L"This device already has a session.");
            ShowWindow(other->window, SW_RESTORE); SetForegroundWindow(other->window);
            return false;
        }
    preferences.usb = usb;
    preferences.connection = std::move(target);
    return true;
}

void App::connect() {
    if (running || closing || !readTarget()) return;
    if (saveDefaults) save(preferences);
    if (worker.joinable()) worker.join();
    sessionConnection = preferences.connection; sessionUSB = preferences.usb;
    if (audioRunning) { audioRestart = true; stopAudio(true); }
    ResetEvent(cancel.get()); ResetEvent(workerDone.get()); ResetEvent(command.get());
    { std::lock_guard lock(mutex); change.reset(); }
    disconnect = false; streaming = false; running = true; modes.clear(); fillModes();
    controlStatus.clear(); streamStats.clear(); captureStats.clear();
    setStatus(L"Connecting…");
    SetWindowTextW(GetDlgItem(window, ConnectButton), L"Disconnect");
    const auto title = L"mios — Session " + std::to_wstring(sessionNumber) + (sessionUSB ? L" · USB" : L" · Wi-Fi");
    SetWindowTextW(window, title.c_str());
    if (settings) SetWindowTextW(settings, (title + L" · Settings").c_str());
    if (performance) SetWindowTextW(performance, (title + L" · Performance").c_str());
    worker = std::thread([this, prefs = preferences] { stream(prefs); });
}

static void addChoice(HWND field, const std::wstring &label, LPARAM value) {
    LRESULT index = SendMessageW(field, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    if (index == CB_ERR || index == CB_ERRSPACE) throw std::runtime_error("Populate settings control failed");
    SendMessageW(field, CB_SETITEMDATA, static_cast<WPARAM>(index), value);
}

static void selectChoice(HWND field, LPARAM value) {
    LRESULT count = SendMessageW(field, CB_GETCOUNT, 0, 0);
    for (LRESULT index = 0; index < count; ++index)
        if (SendMessageW(field, CB_GETITEMDATA, static_cast<WPARAM>(index), 0) == value) { SendMessageW(field, CB_SETCURSEL, static_cast<WPARAM>(index), 0); return; }
    SendMessageW(field, CB_SETCURSEL, static_cast<WPARAM>(-1), 0);
}

static LPARAM selected(HWND field) {
    LRESULT index = SendMessageW(field, CB_GETCURSEL, 0, 0);
    if (index == CB_ERR) throw std::runtime_error("Choose an available stream setting");
    return SendMessageW(field, CB_GETITEMDATA, static_cast<WPARAM>(index), 0);
}

void App::refreshUSB() {
    if (closing) return;
    if (usbWorker.joinable()) { usbRefreshPending = true; return; }
    usbWorker = std::thread([this] {
        try { usbDevices = listUSBDevices(); usbError.clear(); }
        catch (const std::exception &error) { usbDevices.clear(); usbError = widen(error.what()); }
        PostMessageW(window, UsbDevicesMessage, 0, 0);
    });
}

void App::showUSBDevices() {
    HWND choice = GetDlgItem(window, QuickUsb);
    auto index = SendMessageW(choice, CB_GETCURSEL, 0, 0);
    auto previous = index == CB_ERR ? 0 : SendMessageW(choice, CB_GETITEMDATA, static_cast<WPARAM>(index), 0);
    SendMessageW(choice, CB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < usbDevices.size(); ++i)
        addChoice(choice, L"USB device " + std::to_wstring(i + 1), usbDevices[i]);
    if (!previous && usbDevices.size() == 1) previous = usbDevices.front();
    selectChoice(choice, previous);
    if (!running && SendMessageW(GetDlgItem(window, QuickTransport), CB_GETCURSEL, 0, 0) == 0) {
        setStatus(!usbError.empty() ? usbError.c_str() :
            usbDevices.empty() ? L"No USB devices found. Connect a device and refresh." : L"Choose a USB device and connect.");
    }
}

void App::fillModes(bool preserveSelection) {
    if (!settings) return;
    LPARAM current[] = {preferences.mode.codec, static_cast<LPARAM>(preferences.mode.dimensions()), preferences.mode.fps, preferences.mode.bitrate};
    if (preserveSelection) for (int i = 0; i < 4; ++i) {
        LRESULT index = SendMessageW(field(CodecField + i), CB_GETCURSEL, 0, 0);
        current[i] = index == CB_ERR ? -1 : SendMessageW(field(CodecField + i), CB_GETITEMDATA, static_cast<WPARAM>(index), 0);
    }
    for (int id : {CodecField, SizeField, FPSField, BitrateField}) SendMessageW(field(id), CB_RESETCONTENT, 0, 0);
    std::set<uint32_t> codecs; std::set<uint64_t> sizes; std::set<unsigned> rates, bitrates;
    for (const auto &mode : modes) codecs.insert(mode.codec);
    if (!modes.empty() && !codecs.contains(static_cast<uint32_t>(current[0]))) current[0] = modes.front().codec;
    for (auto codec : codecs) addChoice(field(CodecField), codec == MIOS_CODEC_H264 ? L"H.264" : L"HEVC", codec);
    for (const auto &mode : modes) if (mode.codec == current[0]) sizes.insert(mode.dimensions());
    if (!sizes.empty() && !sizes.contains(static_cast<uint64_t>(current[1]))) current[1] = static_cast<LPARAM>(*sizes.rbegin());
    for (auto size : sizes) addChoice(field(SizeField), std::to_wstring(size >> 32) + L" × " + std::to_wstring(size & UINT32_MAX), static_cast<LPARAM>(size));
    for (const auto &mode : modes)
        if (mode.codec == current[0] && mode.dimensions() == static_cast<uint64_t>(current[1])) rates.insert(mode.fps);
    if (!rates.empty() && !rates.contains(static_cast<unsigned>(current[2]))) current[2] = *rates.rbegin();
    for (auto fps : rates) addChoice(field(FPSField), std::to_wstring(fps) + L" fps", fps);
    for (const auto &mode : modes)
        if (mode.codec == current[0] && mode.dimensions() == static_cast<uint64_t>(current[1]) && mode.fps == current[2]) bitrates.insert(mode.bitrate);
    if (!bitrates.empty() && !bitrates.contains(static_cast<unsigned>(current[3]))) current[3] = *bitrates.rbegin();
    for (auto bitrate : bitrates) addChoice(field(BitrateField), std::to_wstring(bitrate / 1000000) + L" Mbps", bitrate);
    for (int i = 0; i < 4; ++i) selectChoice(field(CodecField + i), current[i]);
    for (int id : {CodecField, SizeField, FPSField, BitrateField}) EnableWindow(field(id), !modes.empty());
}

void App::apply() {
    Preferences next = preferences;
    next.rotation = static_cast<unsigned>(selected(field(RotationField)));
    next.stretch = selected(field(AspectField)) != 0;
    if (!modes.empty()) {
        uint64_t size = static_cast<uint64_t>(selected(field(SizeField)));
        next.mode = {static_cast<uint32_t>(selected(field(CodecField))), static_cast<unsigned>(size >> 32), static_cast<unsigned>(size & UINT32_MAX),
            static_cast<unsigned>(selected(field(FPSField))), static_cast<unsigned>(selected(field(BitrateField)))};
        if (std::find(modes.begin(), modes.end(), next.mode) == modes.end()) throw std::runtime_error("This combination is not supported by both devices");
    }
    if (saveDefaults) save(next);
    bool streamChanged = next.mode != preferences.mode;
    if (running && streamChanged) {
        { std::lock_guard lock(mutex); change = next.mode.wire(); }
        SetEvent(command.get());
    }
    display.rotation = next.rotation; display.stretch = next.stretch;
    SetEvent(redraw.get());
    preferences = next;
    if (!running) setStatus(L"Settings saved. Ready to connect.");
    else if (streamChanged) setStatus(L"Applying stream settings…");
}

void App::applyAudio() {
    bool muted = SendMessageW(field(MuteField), BM_GETCHECK, 0, 0) == BST_CHECKED;
    unsigned volume = static_cast<unsigned>(SendMessageW(field(VolumeField), TBM_GETPOS, 0, 0));
    LRESULT index = SendMessageW(field(AudioDeviceField), CB_GETCURSEL, 0, 0);
    std::wstring device;
    if (index > 0 && static_cast<size_t>(index) <= audioDevices.size()) device = audioDevices[static_cast<size_t>(index) - 1].id;
    else if (index == CB_ERR) throw std::runtime_error("Choose an available audio playback device");
    bool deviceChanged = device != preferences.audioDevice;
    preferences.mute = muted; preferences.volume = volume; preferences.audioDevice = device;
    if (saveDefaults) save(preferences);
    if (audioRunning && (deviceChanged || audioStopRequested.load())) {
        audioRestart = true; stopAudio();
    } else if (audioRunning) {
        { std::lock_guard lock(audioMutex); audioChange = std::make_pair(volume, muted); }
        SetEvent(audioCommand.get());
    } else {
        audioRetries = 0; startAudio();
    }
}

void App::listAudioDevices() {
    audioDevices = AudioOutput::devices();
    SendMessageW(field(AudioDeviceField), CB_RESETCONTENT, 0, 0);
    if (!audioDevices.empty()) addChoice(field(AudioDeviceField), L"Windows default playback device", 0);
    for (size_t i = 0; i < audioDevices.size(); ++i) addChoice(field(AudioDeviceField), audioDevices[i].name, static_cast<LPARAM>(i + 1));
    if (preferences.audioDevice.empty()) selectChoice(field(AudioDeviceField), 0);
    else for (size_t i = 0; i < audioDevices.size(); ++i)
        if (audioDevices[i].id == preferences.audioDevice) selectChoice(field(AudioDeviceField), static_cast<LPARAM>(i + 1));
    SetWindowTextW(field(AudioStatusField), audioDevices.empty() ? L"No active Windows playback device" : audioStatus.c_str());
}

void App::toggleFullscreen() {
    if (!fullscreen) {
        if (!GetWindowPlacement(window, &placement)) throw std::runtime_error("Read window placement failed");
        MONITORINFO monitor{sizeof monitor};
        if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) throw std::runtime_error("Read display dimensions failed");
        SetWindowLongPtrW(window, GWL_STYLE, WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN);
        fullscreen = true;
        SetWindowPos(window, HWND_TOP, monitor.rcMonitor.left, monitor.rcMonitor.top,
            monitor.rcMonitor.right - monitor.rcMonitor.left, monitor.rcMonitor.bottom - monitor.rcMonitor.top, SWP_FRAMECHANGED);
    } else {
        fullscreen = false;
        SetWindowLongPtrW(window, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN);
        SetWindowPlacement(window, &placement);
        SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    }
    layout();
}

void App::layout() {
    RECT rect; GetClientRect(window, &rect);
    const int dpi = static_cast<int>(GetDpiForWindow(window));
    auto scale = [dpi](int value) { return MulDiv(value, dpi, 96); };
    const int width = static_cast<int>(rect.right - rect.left);
    const int edge = scale(18);
    const int top = scale(19), actionHeight = scale(30);
    const int row = scale(74), rowHeight = scale(34);
    const bool usb = SendMessageW(GetDlgItem(window, QuickTransport), CB_GETCURSEL, 0, 0) == 0;
    // Connection is the primary action; less frequent controls live above it.
    struct Placement { HWND child; int x, y, width, height; bool visible; };
    const Placement controls[] = {
        {GetDlgItem(window, NewSessionButton), width - scale(456), top, scale(112), actionHeight, !fullscreen},
        {GetDlgItem(window, SettingsButton), width - scale(336), top, scale(92), actionHeight, !fullscreen},
        {GetDlgItem(window, FullscreenButton), width - scale(236), top, scale(94), actionHeight, !fullscreen},
        {GetDlgItem(window, PerformanceButton), width - scale(134), top, scale(116), actionHeight, !fullscreen},
        {GetDlgItem(window, ReconnectButton), width - scale(252), row, scale(108), rowHeight, !fullscreen},
        {GetDlgItem(window, ConnectButton), width - scale(136), row, scale(118), rowHeight, !fullscreen},
        {GetDlgItem(window, UsbRefreshButton), edge + scale(320), row, scale(102), rowHeight, !fullscreen && usb},
        {GetDlgItem(window, QuickTransport), edge, row, scale(118), scale(180), !fullscreen},
        {GetDlgItem(window, QuickHost), edge + scale(128), row, scale(184), scale(210), !fullscreen && !usb},
        {GetDlgItem(window, QuickUsb), edge + scale(128), row, scale(184), scale(210), !fullscreen && usb},
        {status, edge, scale(51), (std::max)(1, width - 2 * edge), scale(20), !fullscreen},
        {videoWindow, 0, fullscreen ? 0 : scale(128), width,
            (std::max)(1, static_cast<int>(rect.bottom) - (fullscreen ? 0 : scale(128))), true}
    };
    HDWP layout = BeginDeferWindowPos(static_cast<int>(std::size(controls)));
    if (!layout) throw std::runtime_error("Begin application layout failed");
    for (const auto &entry : controls) {
        layout = DeferWindowPos(layout, entry.child, nullptr, entry.x, entry.y, entry.width, entry.height,
            SWP_NOZORDER | SWP_NOACTIVATE | (entry.visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
        if (!layout) throw std::runtime_error("Place application control failed");
    }
    if (!EndDeferWindowPos(layout)) throw std::runtime_error("Apply application layout failed");
    InvalidateRect(window, nullptr, TRUE);
    SetEvent(redraw.get());
}

void App::theme() {
    winrt::Windows::UI::ViewManagement::UISettings colors;
    auto foreground = colors.GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::Foreground);
    // Microsoft's documented weighted foreground-lightness check.
    dark = 5 * foreground.G + 2 * foreground.R + foreground.B > 8 * 128;
    BOOL useDark = dark;
    DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    HBRUSH page = CreateSolidBrush(dark ? RGB(29,30,34) : RGB(247,248,250));
    HBRUSH field = CreateSolidBrush(dark ? RGB(44,46,52) : RGB(255,255,255));
    if (!page || !field) {
        if (page) DeleteObject(page);
        if (field) DeleteObject(field);
        throw std::runtime_error("Create application theme brushes failed");
    }
    DeleteObject(background); DeleteObject(inputBackground);
    background = page; inputBackground = field;
    // DarkMode_Explorer is an optional visual style; manually drawn input colors
    // remain readable even when the system has no matching dark common-control style.
    auto apply = [](HWND child, LPARAM darkMode) -> BOOL {
        wchar_t type[32]{};
        GetClassNameW(child, type, static_cast<int>(std::size(type)));
        const bool input = lstrcmpiW(type, L"ComboBox") == 0 || lstrcmpiW(type, L"Edit") == 0;
        SetWindowTheme(child, darkMode ? (input ? L"DarkMode_CFD" : L"DarkMode_Explorer") : nullptr, nullptr);
        InvalidateRect(child, nullptr, TRUE);
        return TRUE;
    };
    for (HWND surface : {window, settings, performance}) {
        if (!surface) continue;
        check(DwmSetWindowAttribute(surface, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDark, sizeof useDark), "Set window appearance");
        DwmSetWindowAttribute(surface, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof corners);
        EnumChildWindows(surface, apply, dark ? 1 : 0);
        InvalidateRect(surface, nullptr, TRUE);
    }
}

static HBRUSH controlColors(const App &app, UINT message, HDC dc) {
    SetTextColor(dc, app.dark ? RGB(231,232,237) : RGB(38,41,48));
    if (message == WM_CTLCOLOREDIT || message == WM_CTLCOLORLISTBOX) {
        SetBkMode(dc, OPAQUE);
        SetBkColor(dc, app.dark ? RGB(44,46,52) : RGB(255,255,255));
        return app.inputBackground;
    }
    SetBkMode(dc, TRANSPARENT);
    SetBkColor(dc, app.dark ? RGB(29,30,34) : RGB(247,248,250));
    return app.background;
}

static HWND control(HWND parent, int id, const wchar_t *type, const wchar_t *label, DWORD style, HFONT font) {
    HWND window = CreateWindowExW(0, type, label, WS_CHILD | WS_VISIBLE | style, 0, 0, 1, 1,
        parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    if (!window) throw std::runtime_error("Create native application control failed");
    SendMessageW(window, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    return window;
}

static LRESULT CALLBACK videoProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    App *app = reinterpret_cast<App *>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) { app = static_cast<App *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams); SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app)); }
    if (app) try {
        if (message == WM_RBUTTONDOWN && app->input && app->input->active()) {
            if (!app->input->home()) { app->post(L"Home button unavailable in the installed device component", InputStatusMessage); return 0; }
            SetFocus(window);
            if (app->touching) app->releaseInput();
            else app->endGesture();
            MIOSWireInput button{}; button.type = MIOS_INPUT_HOME; button.down = 1;
            if (app->input->send(button)) { app->homePressed = true; SetCapture(window); }
            return 0;
        }
        if (message == WM_RBUTTONUP && app->homePressed) {
            MIOSWireInput button{}; button.type = MIOS_INPUT_HOME;
            app->input->send(button); app->homePressed = false; ReleaseCapture(); return 0;
        }
        if (message == WM_LBUTTONDOWN && !app->homePressed && app->input && app->input->active()) {
            app->endGesture();
            if (app->touch(GET_X_LPARAM(l), GET_Y_LPARAM(l), true)) { app->touching = true; SetFocus(window); SetCapture(window); }
            return 0;
        }
        if (message == WM_MOUSEMOVE && app->touching) { app->touch(GET_X_LPARAM(l), GET_Y_LPARAM(l), true, true); return 0; }
        if (message == WM_TIMER && w == WheelReleaseTimer) {
            if (app->wheelDeadline && GetTickCount64() >= app->wheelDeadline) app->endGesture();
            return 0;
        }
        if (message == WM_GESTURENOTIFY) {
            GESTURECONFIG config{GID_ZOOM, GC_ZOOM, 0};
            if (!SetGestureConfig(window, 0, 1, &config, sizeof config))
                throw std::runtime_error("Configure native pinch gesture failed");
        }
        if (message == WM_GESTURE) {
            GESTUREINFO info{sizeof info};
            auto handle = reinterpret_cast<HGESTUREINFO>(l);
            if (GetGestureInfo(handle, &info) && info.dwID == GID_ZOOM && app->input && app->input->active()) {
                CloseGestureInfoHandle(handle);
                POINT center{info.ptsLocation.x, info.ptsLocation.y};
                if (!ScreenToClient(window, &center)) throw std::runtime_error("Map pinch center failed");
                DWORD distance = LODWORD(info.ullArguments);
                if (info.dwFlags & GF_BEGIN) {
                    if (app->touching) {
                        app->touch(center.x, center.y, false);
                        app->touching = false;
                        if (GetCapture() == window) ReleaseCapture();
                    }
                    app->endGesture();
                }
                if (distance) {
                    double scale = app->zoomDistance ? static_cast<double>(distance) / app->zoomDistance : 1;
                    if (app->gestureInput(center, 0, 0, scale)) app->zoomDistance = distance;
                }
                if (info.dwFlags & GF_END) app->endGesture();
                return 0;
            }
        }
        if ((message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) && app->input && app->input->active() &&
            !app->touching && !app->homePressed && !app->zoomDistance) {
            POINT point{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            if (!ScreenToClient(window, &point)) throw std::runtime_error("Map wheel position failed");
            const int delta = GET_WHEEL_DELTA_WPARAM(w);
            if (!delta) return 0;
            const bool horizontal = message == WM_MOUSEHWHEEL;
            // Windows can deliver a touchpad pinch as a wheel message with MK_CONTROL set.
            const bool zoom = !horizontal && (GET_KEYSTATE_WPARAM(w) & MK_CONTROL);
            const int pixels = MulDiv(48, static_cast<int>(GetDpiForWindow(window)), 96);
            LONG movement = MulDiv(delta, pixels, WHEEL_DELTA);
            if (!movement) movement = delta < 0 ? -1 : 1;
            double scale = zoom ? std::exp2(delta / (6.0 * WHEEL_DELTA)) : 0;
            if (app->gestureInput(point, horizontal ? -movement : 0, horizontal ? 0 : movement, scale)) {
                if (!SetTimer(window, WheelReleaseTimer, WheelReleaseMs, nullptr))
                    throw std::runtime_error("Schedule wheel gesture release failed");
                app->wheelDeadline = GetTickCount64() + WheelReleaseMs;
            }
            return 0;
        }
        if (message == WM_LBUTTONUP && app->touching) {
            app->touch(GET_X_LPARAM(l), GET_Y_LPARAM(l), false); app->touching = false; ReleaseCapture(); return 0;
        }
        if (message == WM_KILLFOCUS || message == WM_CANCELMODE || (message == WM_CAPTURECHANGED && (app->touching || app->homePressed))) { app->releaseInput(); return 0; }
    } catch (const std::exception &error) { app->stopControl(); app->post(L"Control failed: " + widen(error.what()), InputStatusMessage); return 0; }
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_PAINT && app) {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(window, &paint);
        if (!app->running) FillRect(dc, &paint.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        EndPaint(window, &paint); SetEvent(app->redraw.get()); return 0;
    }
    return DefWindowProcW(window, message, w, l);
}


static uint16_t keyUsage(LPARAM parameter) {
    unsigned scan = (static_cast<uint32_t>(parameter) >> 16) & 0xff;
    if (static_cast<uint32_t>(parameter) & (1u << 24)) {
        switch (scan) {
        case 0x1c: return 0x58; // Keypad Enter
        case 0x1d: return 0xe4; // Right Control
        case 0x35: return 0x54; // Keypad /
        case 0x37: return 0x46; // Print Screen
        case 0x38: return 0xe6; // Right Alt (AltGr)
        case 0x47: return 0x4a; // Home
        case 0x48: return 0x52; // Up
        case 0x49: return 0x4b; // Page Up
        case 0x4b: return 0x50; // Left
        case 0x4d: return 0x4f; // Right
        case 0x4f: return 0x4d; // End
        case 0x50: return 0x51; // Down
        case 0x51: return 0x4e; // Page Down
        case 0x52: return 0x49; // Insert
        case 0x53: return 0x4c; // Delete
        case 0x5b: return 0xe3; // Left GUI / Command
        case 0x5c: return 0xe7; // Right GUI / Command
        case 0x5d: return 0x65; // Application
        default: return 0;
        }
    }
    // Windows set-1 scancodes, not virtual keys: host and device layouts stay independent.
    static constexpr uint8_t scanToHID[] = {
        0,0x29,0x1e,0x1f,0x20,0x21,0x22,0x23,
        0x24,0x25,0x26,0x27,0x2d,0x2e,0x2a,0x2b,
        0x14,0x1a,0x08,0x15,0x17,0x1c,0x18,0x0c,
        0x12,0x13,0x2f,0x30,0x28,0xe0,0x04,0x16,
        0x07,0x09,0x0a,0x0b,0x0d,0x0e,0x0f,0x33,
        0x34,0x35,0xe1,0x31,0x1d,0x1b,0x06,0x19,
        0x05,0x11,0x10,0x36,0x37,0x38,0xe5,0x55,
        0xe2,0x2c,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,
        0x3f,0x40,0x41,0x42,0x43,0x53,0x47,0x5f,
        0x60,0x61,0x56,0x5c,0x5d,0x5e,0x57,0x59,
        0x5a,0x5b,0x62,0x63,0,0,0x64,0x44,0x45
    };
    return scan < std::size(scanToHID) ? scanToHID[scan] : 0;
}

static LRESULT CALLBACK settingsTabs(HWND tab, UINT message, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data) {
    const auto &app = *reinterpret_cast<App *>(data);
    if (message == WM_NCDESTROY) RemoveWindowSubclass(tab, settingsTabs, id);
    if (!app.dark) return DefSubclassProc(tab, message, w, l);
    if (message == WM_ERASEBKGND) return 1;
    if (message != WM_PAINT && message != WM_PRINTCLIENT) return DefSubclassProc(tab, message, w, l);
    PAINTSTRUCT paint;
    HDC dc = message == WM_PAINT ? BeginPaint(tab, &paint) : reinterpret_cast<HDC>(w);
    RECT rect;
    GetClientRect(tab, &rect);
    FillRect(dc, &rect, app.background);
    SetBkMode(dc, TRANSPARENT);
    auto old = SelectObject(dc, app.settingsFont);
    auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    for (int i = 0; i < TabCtrl_GetItemCount(tab); ++i) {
        wchar_t text[32]{};
        TCITEMW item{TCIF_TEXT}; item.pszText = text; item.cchTextMax = static_cast<int>(std::size(text));
        if (!TabCtrl_GetItem(tab, i, &item) || !TabCtrl_GetItemRect(tab, i, &rect)) continue;
        bool selected = i == TabCtrl_GetCurSel(tab);
        if (selected) {
            FillRect(dc, &rect, app.inputBackground);
            SetDCBrushColor(dc, RGB(90,112,148));
            FrameRect(dc, &rect, brush);
        }
        SetTextColor(dc, selected ? RGB(240,241,245) : RGB(163,166,177));
        DrawTextW(dc, text, -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (GetFocus() == tab && i == TabCtrl_GetCurFocus(tab)) {
            InflateRect(&rect, -2, -2);
            DrawFocusRect(dc, &rect);
        }
    }
    SelectObject(dc, old);
    if (message == WM_PAINT) EndPaint(tab, &paint);
    return 0;
}

static LRESULT CALLBACK settingsProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    App *app = reinterpret_cast<App *>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) { app = static_cast<App *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams); SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app)); }
    if (!app) return DefWindowProcW(window, message, w, l);
    try {
        if (message == WM_DPICHANGED) {
            RECT *rect = reinterpret_cast<RECT *>(l);
            SetWindowPos(window, nullptr, rect->left, rect->top, rect->right - rect->left, rect->bottom - rect->top, SWP_NOZORDER | SWP_NOACTIVATE);
            HFONT old = app->settingsFont; app->settingsFont = windowFont(window);
            DeleteObject(old);
            app->layoutSettings(); RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN); return 0;
        }
        if (message == WM_CLOSE) { ShowWindow(window, SW_HIDE); return 0; }
        if (message == WM_NOTIFY && reinterpret_cast<NMHDR *>(l)->idFrom == SettingsTab && reinterpret_cast<NMHDR *>(l)->code == TCN_SELCHANGE) {
            if (TabCtrl_GetCurSel(app->field(SettingsTab)) == 1) app->listAudioDevices();
            app->layoutSettings(); return 0;
        }
        if (message == WM_NOTIFY && app->dark) {
            const auto *header = reinterpret_cast<NMHDR *>(l);
            if (header->idFrom == VolumeField && header->code == NM_CUSTOMDRAW) {
                const auto &draw = *reinterpret_cast<NMCUSTOMDRAW *>(l);
                if (draw.dwDrawStage == CDDS_PREPAINT) {
                    RECT rect; GetClientRect(header->hwndFrom, &rect);
                    FillRect(draw.hdc, &rect, app->background);
                    return CDRF_NOTIFYITEMDRAW;
                }
                if (draw.dwDrawStage == CDDS_ITEMPREPAINT && (draw.dwItemSpec == TBCD_THUMB || draw.dwItemSpec == TBCD_CHANNEL)) {
                    const bool thumb = draw.dwItemSpec == TBCD_THUMB;
                    auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                    SetDCBrushColor(draw.hdc, thumb ? RGB(161,187,223) : RGB(71,75,84));
                    FillRect(draw.hdc, &draw.rc, brush);
                    if (thumb && GetFocus() == header->hwndFrom) DrawFocusRect(draw.hdc, &draw.rc);
                    return CDRF_SKIPDEFAULT;
                }
            }
        }
        if (message == WM_HSCROLL && reinterpret_cast<HWND>(l) == app->field(VolumeField)) { app->applyAudio(); return 0; }
        if (message == WM_COMMAND) {
            if (LOWORD(w) == MuteField ||
                (LOWORD(w) == AudioDeviceField && HIWORD(w) == CBN_SELCHANGE)) { app->applyAudio(); return 0; }
            if (HIWORD(w) == CBN_SELCHANGE && LOWORD(w) >= CodecField && LOWORD(w) <= FPSField) { app->fillModes(true); return 0; }
            if (LOWORD(w) == ApplyButton) { app->apply(); return 0; }
        }
        if (message == WM_CTLCOLORSTATIC || message == WM_CTLCOLORDLG ||
            message == WM_CTLCOLOREDIT || message == WM_CTLCOLORLISTBOX || message == WM_CTLCOLORBTN)
            return reinterpret_cast<LRESULT>(controlColors(*app, message, reinterpret_cast<HDC>(w)));
        if (message == WM_ERASEBKGND) { RECT rect; GetClientRect(window, &rect); FillRect(reinterpret_cast<HDC>(w), &rect, app->background); return 1; }
    } catch (const std::exception &error) { MessageBoxW(window, widen(error.what()).c_str(), L"mios", MB_OK | MB_ICONERROR); }
    return DefWindowProcW(window, message, w, l);
}

void App::layoutSettings() {
    const int dpi = static_cast<int>(GetDpiForWindow(settings));
    auto scale = [dpi](int value) { return MulDiv(value, dpi, 96); };
    const bool audioPage = TabCtrl_GetCurSel(field(SettingsTab)) == 1;
    HWND tabs = field(SettingsTab);
    TabCtrl_SetItemSize(tabs, scale(94), scale(28));
    MoveWindow(tabs, scale(28), scale(14), scale(208), scale(36), TRUE);
    ShowWindow(GetDlgItem(settings, 420), audioPage ? SW_HIDE : SW_SHOW);
    ShowWindow(GetDlgItem(settings, 421), audioPage ? SW_SHOW : SW_HIDE);
    MoveWindow(GetDlgItem(settings, 420), scale(32), scale(64), scale(590), scale(40), TRUE);
    MoveWindow(GetDlgItem(settings, 421), scale(32), scale(64), scale(590), scale(40), TRUE);
    for (int i = 0; i <= AspectField - CodecField; ++i) {
        const int y = scale(116 + i * 46);
        ShowWindow(field(405 + i), audioPage ? SW_HIDE : SW_SHOW);
        ShowWindow(field(CodecField + i), audioPage ? SW_HIDE : SW_SHOW);
        MoveWindow(field(405 + i), scale(32), y + scale(4), scale(158), scale(26), TRUE);
        MoveWindow(field(CodecField + i), scale(198), y, scale(416), scale(210), TRUE);
    }
    ShowWindow(field(ApplyButton), audioPage ? SW_HIDE : SW_SHOW);
    MoveWindow(field(ApplyButton), scale(510), scale(469), scale(114), scale(32), TRUE);
    for (int id : std::array<int, 6>{VolumeField, MuteField, AudioDeviceField, AudioStatusField, 412, 413})
        ShowWindow(field(id), audioPage ? SW_SHOW : SW_HIDE);
    MoveWindow(GetDlgItem(settings, 412), scale(32), scale(142), scale(128), scale(24), TRUE);
    MoveWindow(field(VolumeField), scale(174), scale(134), scale(318), scale(36), TRUE);
    MoveWindow(field(MuteField), scale(514), scale(134), scale(88), scale(30), TRUE);
    MoveWindow(GetDlgItem(settings, 413), scale(32), scale(205), scale(140), scale(24), TRUE);
    MoveWindow(field(AudioDeviceField), scale(174), scale(197), scale(440), scale(200), TRUE);
    MoveWindow(field(AudioStatusField), scale(32), scale(281), scale(576), scale(52), TRUE);
}

void App::showSettings() {
    if (!settings) {
        int dpi = static_cast<int>(GetDpiForWindow(window)); auto scale = [dpi](int n) { return MulDiv(n, dpi, 96); };
        settings = CreateWindowExW(WS_EX_CONTROLPARENT, L"mios.settings", L"mios  ·  Settings", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
            CW_USEDEFAULT, CW_USEDEFAULT, scale(660), scale(550), window, nullptr, GetModuleHandleW(nullptr), this);
        if (!settings) throw std::runtime_error("Create settings window failed");
        settingsFont = windowFont(settings);
        HWND tabs = control(settings, SettingsTab, WC_TABCONTROLW, L"", WS_TABSTOP | WS_CLIPSIBLINGS | TCS_FIXEDWIDTH, settingsFont);
        if (!SetWindowSubclass(tabs, settingsTabs, 1, reinterpret_cast<DWORD_PTR>(this)))
            throw std::runtime_error("Set settings tab appearance failed");
        TCITEMW tab{}; tab.mask = TCIF_TEXT; tab.pszText = const_cast<wchar_t *>(L"Video");
        TabCtrl_InsertItem(field(SettingsTab), 0, &tab);
        tab.pszText = const_cast<wchar_t *>(L"Audio"); TabCtrl_InsertItem(field(SettingsTab), 1, &tab);
        control(settings, 420, L"STATIC", L"Hardware video  ·  Choose a mode supported by the device and your GPU.", 0, settingsFont);
        control(settings, 421, L"STATIC", L"System audio starts automatically after pairing. Configure volume and output here.", 0, settingsFont);
        const wchar_t *labels[] = {L"Codec", L"Resolution", L"Frame rate", L"Bitrate", L"Orientation", L"Scaling"};
        for (int i = 0; i <= AspectField - CodecField; ++i) {
            control(settings, 405 + i, L"STATIC", labels[i], 0, settingsFont);
            control(settings, CodecField + i, L"COMBOBOX", L"",
                WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, settingsFont);
        }
        control(settings, ApplyButton, L"BUTTON", L"Apply", WS_TABSTOP | BS_DEFPUSHBUTTON, settingsFont);
        control(settings, 412, L"STATIC", L"Audio volume", 0, settingsFont);
        control(settings, VolumeField, TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS, settingsFont);
        control(settings, MuteField, L"BUTTON", L"Mute", WS_TABSTOP | BS_AUTOCHECKBOX, settingsFont);
        control(settings, 413, L"STATIC", L"Playback device", 0, settingsFont);
        control(settings, AudioDeviceField, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, settingsFont);
        control(settings, AudioStatusField, L"STATIC", audioStatus.c_str(), SS_LEFT, settingsFont);
        SendMessageW(field(MuteField), BM_SETCHECK, preferences.mute ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(field(VolumeField), TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        SendMessageW(field(VolumeField), TBM_SETPOS, TRUE, preferences.volume);
        for (unsigned rotation = 0; rotation < 4; ++rotation) addChoice(field(RotationField), std::to_wstring(rotation * 90) + L"°", rotation);
        selectChoice(field(RotationField), preferences.rotation);
        addChoice(field(AspectField), L"Fit — preserve aspect ratio", 0); addChoice(field(AspectField), L"Fill — stretch to window", 1);
        selectChoice(field(AspectField), preferences.stretch ? 1 : 0);
        fillModes(); layoutSettings(); theme();
    }
    SetWindowTextW(settings, (content(window) + L" · Settings").c_str());
    ShowWindow(settings, SW_SHOW); SetForegroundWindow(settings);
}

void App::updatePerformance() {
    if (!performance || !performanceVisible.load()) return;
    std::wstring connection = videoStatus;
    if (!controlStatus.empty()) connection += L"\n" + controlStatus;
    connection += L"\n" + audioStatus;
    SetDlgItemTextW(performance, PerformanceStatus, connection.c_str());
    SetDlgItemTextW(performance, PerformanceStream, (L"Stream\n" + (streamStats.empty()
        ? std::wstring(running ? L"Waiting for stream samples…" : L"Connect to view stream statistics.") : streamStats)).c_str());
    SetDlgItemTextW(performance, PerformanceCapture, (L"Device capture\n" + (captureStats.empty()
        ? std::wstring(running ? L"Waiting for device counters…" : L"Connect to view device counters.") : captureStats)).c_str());
}

void App::layoutPerformance() {
    const int dpi = static_cast<int>(GetDpiForWindow(performance));
    auto scale = [dpi](int value) { return MulDiv(value, dpi, 96); };
    RECT rect;
    GetClientRect(performance, &rect);
    const int margin = scale(20), width = (std::max)(1, static_cast<int>(rect.right) - 2 * margin);
    MoveWindow(GetDlgItem(performance, PerformanceStatus), margin, scale(18), width, scale(68), TRUE);
    MoveWindow(GetDlgItem(performance, PerformanceStream), margin, scale(100), width, scale(86), TRUE);
    MoveWindow(GetDlgItem(performance, PerformanceCapture), margin, scale(204), width,
        (std::max)(1, static_cast<int>(rect.bottom) - scale(222)), TRUE);
}

static LRESULT CALLBACK performanceProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    auto *app = reinterpret_cast<App *>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<App *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    if (!app) return DefWindowProcW(window, message, w, l);
    try {
        switch (message) {
        case WM_SHOWWINDOW:
            app->performanceVisible = w != 0;
            if (w) app->updatePerformance();
            if (app->streaming.load()) SetEvent(app->command.get());
            break;
        case WM_CLOSE:
            ShowWindow(window, SW_HIDE);
            return 0;
        case WM_DPICHANGED: {
            const auto &rect = *reinterpret_cast<RECT *>(l);
            SetWindowPos(window, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            HFONT old = app->performanceFont; app->performanceFont = windowFont(window);
            DeleteObject(old);
            app->layoutPerformance();
            RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
            return 0;
        }
        case WM_CTLCOLORSTATIC:
            return reinterpret_cast<LRESULT>(controlColors(*app, message, reinterpret_cast<HDC>(w)));
        case WM_ERASEBKGND: {
            RECT rect; GetClientRect(window, &rect);
            FillRect(reinterpret_cast<HDC>(w), &rect, app->background);
            return 1;
        }
        }
    } catch (const std::exception &error) { MessageBoxW(window, widen(error.what()).c_str(), L"mios", MB_OK | MB_ICONERROR); }
    return DefWindowProcW(window, message, w, l);
}

void App::showPerformance() {
    if (!performance) {
        const int dpi = static_cast<int>(GetDpiForWindow(window));
        performance = CreateWindowExW(WS_EX_TOOLWINDOW, L"mios.performance", L"", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
            CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(530, dpi, 96), MulDiv(570, dpi, 96), window, nullptr, GetModuleHandleW(nullptr), this);
        if (!performance) throw std::runtime_error("Create performance window failed");
        performanceFont = windowFont(performance);
        for (int id : {PerformanceStatus, PerformanceStream, PerformanceCapture})
            control(performance, id, L"STATIC", L"", SS_LEFT, performanceFont);
        layoutPerformance();
        theme();
    }
    SetWindowTextW(performance, (content(window) + L" · Performance").c_str());
    ShowWindow(performance, SW_SHOWNORMAL);
    SetForegroundWindow(performance);
}

static LRESULT CALLBACK mainProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    App *app = reinterpret_cast<App *>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) { app = static_cast<App *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams); SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app)); app->window = window; }
    if (!app) return DefWindowProcW(window, message, w, l);
    try {
        switch (message) {
        case WM_GETMINMAXINFO: {
            auto limits = reinterpret_cast<MINMAXINFO *>(l);
            limits->ptMinTrackSize = {MulDiv(790, static_cast<int>(GetDpiForWindow(window)), 96), MulDiv(470, static_cast<int>(GetDpiForWindow(window)), 96)};
            return 0;
        }
        case WM_SYSCOMMAND:
            if ((w & 0xfff0) == ForgetCommand) {
                if (app->running) throw std::runtime_error("Disconnect before revoking pairing");
                if (!app->readTarget()) return 0;
                if (app->worker.joinable()) app->worker.join();
                ResetEvent(app->cancel.get()); app->running = true; app->disconnect = false;
                auto connection = app->preferences.connection; bool usb = app->preferences.usb;
                app->sessionConnection = connection; app->sessionUSB = usb;
                app->worker = std::thread([app, connection, usb] {
                    try { Transport::forget(connection, usb, app->cancel.get()); app->post(L"Pairing revoked. Connect to approve a new pairing."); }
                    catch (const std::exception &error) { app->post(L"Pairing revocation failed: " + widen(error.what())); }
                    PostMessageW(app->window, FinishedMessage, 0, 0);
                });
                return 0;
            }
            if ((w & 0xfff0) == AboutCommand) {
                MessageBoxW(window, L"mios native iOS mirroring\nDeveloped by escapealtdelete.\n\nUses FFmpeg libraries under LGPL version 2.1 or later.\nSource, licences and compatible-library replacement instructions:\ngithub.com/EscapeAltDelete/mios", L"About mios", MB_OK | MB_ICONINFORMATION);
                return 0;
            }
            break;
        case WM_COMMAND:
            if (app->closing) return 0;
            if (LOWORD(w) == QuickTransport && HIWORD(w) == CBN_SELCHANGE) {
                app->layout();
                if (SendMessageW(GetDlgItem(window, QuickTransport), CB_GETCURSEL, 0, 0) == 0) app->refreshUSB();
                if (app->running) { app->reconnect = true; app->stop(); }
                return 0;
            }
            if (LOWORD(w) == QuickUsb && HIWORD(w) == CBN_SELCHANGE && app->running) {
                app->reconnect = true; app->stop(); return 0;
            }
            if (LOWORD(w) == QuickHost && HIWORD(w) == CBN_SELCHANGE) {
                HWND combo = GetDlgItem(window, QuickHost);
                LRESULT index = SendMessageW(combo, CB_GETCURSEL, 0, 0);
                if (index != CB_ERR) {
                    wchar_t host[32]{};
                    if (SendMessageW(combo, CB_GETLBTEXTLEN, static_cast<WPARAM>(index), 0) < 32) {
                        SendMessageW(combo, CB_GETLBTEXT, static_cast<WPARAM>(index), reinterpret_cast<LPARAM>(host));
                        SetWindowTextW(combo, host);
                        if (app->running && !app->preferences.usb) {
                            app->reconnect = true;
                            app->stop();
                        }
                    }
                }
                return 0;
            }
            switch (LOWORD(w)) {
            case NewSessionButton: {
                auto preferences = load();
                preferences.connection = {};
                preferences.usb = SendMessageW(GetDlgItem(window, QuickTransport), CB_GETCURSEL, 0, 0) != 0;
                openSession(app->sessions, std::move(preferences), false, SW_SHOWNORMAL);
                break;
            }
            case UsbRefreshButton: app->refreshUSB(); break;
            case ConnectButton: if (app->running) app->stop(); else app->connect(); break;
            case SettingsButton: app->showSettings(); break;
            case FullscreenButton: app->toggleFullscreen(); break;
            case ReconnectButton: if (app->running) { app->reconnect = true; app->stop(); } else app->connect(); break;
            case PerformanceButton: app->showPerformance(); break;
            }
            return 0;
        case WM_DEVICECHANGE:
            if (GetDlgItem(window, QuickUsb) && SendMessageW(GetDlgItem(window, QuickTransport), CB_GETCURSEL, 0, 0) == 0)
                app->refreshUSB();
            return TRUE;
        case UsbDevicesMessage:
            if (app->usbWorker.joinable()) app->usbWorker.join();
            if (app->closing) {
                if (!app->running) app->closeWindow();
                return 0;
            }
            app->showUSBDevices();
            if (std::exchange(app->usbRefreshPending, false)) app->refreshUSB();
            return 0;
        case StreamStartedMessage:
            if (!app->sessionUSB) {
                rememberHost(app->sessionConnection.host);
                refreshHosts(GetDlgItem(window, QuickHost), content(GetDlgItem(window, QuickHost)));
            }
            app->controlSuppressed = false;
            app->controlRetries = 0; app->audioRetries = 0;
            app->startControl(); app->startAudio(); return 0;
        case GeometryMessage:
            if (app->sourceGeometry != w) { app->releaseInput(); app->sourceGeometry = w; }
            return 0;
        case InputStatusMessage: {
            std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring *>(l));
            app->controlStatus = *text; app->updatePerformance(); return 0;
        }
        case InputFinishedMessage:
            app->releaseInput(); app->input.reset();
            if (app->streaming.load() && !app->disconnect.load() && !app->controlSuppressed &&
                (app->controlRestart || app->controlRetries++ == 0))
                app->startControl();
            return 0;
        case AudioStatusMessage: {
            std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring *>(l)); app->audioStatus = *text;
            if (app->settings) SetWindowTextW(app->field(AudioStatusField), text->c_str());
            app->updatePerformance();
            return 0;
        }
        case AudioFinishedMessage:
            if (app->audioWorker.joinable()) app->audioWorker.join();
            app->audioRunning = false;
            if (app->streaming.load() && !app->disconnect.load() && (app->audioRestart ||
                (!app->audioStopRequested.load() && app->audioRetries++ == 0)))
                app->startAudio();
            return 0;
        case WM_SIZE: if (app->videoWindow && w != SIZE_MINIMIZED) app->layout(); return 0;
        case WM_DPICHANGED: {
            RECT *rect = reinterpret_cast<RECT *>(l);
            SetWindowPos(window, nullptr, rect->left, rect->top, rect->right - rect->left, rect->bottom - rect->top, SWP_NOZORDER | SWP_NOACTIVATE);
            HFONT old = app->font; app->font = windowFont(window);
            DeleteObject(old);
            HFONT oldTitle = app->titleFont;
            app->titleFont = headingFont(window, app->font);
            DeleteObject(oldTitle);
            app->layout(); InvalidateRect(window, nullptr, TRUE); return 0;
        }
        case WM_SETTINGCHANGE:
        case WM_SYSCOLORCHANGE:
        case ThemeChangedMessage: app->theme(); return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
        case WM_CTLCOLORBTN:
            return reinterpret_cast<LRESULT>(controlColors(*app, message, reinterpret_cast<HDC>(w)));
        case WM_ERASEBKGND: { RECT rect; GetClientRect(window, &rect); FillRect(reinterpret_cast<HDC>(w), &rect, app->background); return 1; }
        case WM_PAINT: {
            PAINTSTRUCT paint;
            HDC dc = BeginPaint(window, &paint);
            RECT rect; GetClientRect(window, &rect);
            const int dpi = static_cast<int>(GetDpiForWindow(window));
            auto scale = [dpi](int pixels) { return MulDiv(pixels, dpi, 96); };
            if (!app->fullscreen) {
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, app->dark ? RGB(240,241,245) : RGB(29,32,39));
                HFONT old = static_cast<HFONT>(SelectObject(dc, app->titleFont ? app->titleFont : app->font));
                RECT title{scale(20), scale(13), scale(200), scale(49)};
                DrawTextW(dc, L"mios", -1, &title, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                SelectObject(dc, old);
                HPEN separator = CreatePen(PS_SOLID, 1, app->dark ? RGB(58,60,66) : RGB(222,225,231));
                if (separator) {
                    HGDIOBJ previous = SelectObject(dc, separator);
                    MoveToEx(dc, 0, scale(121), nullptr); LineTo(dc, rect.right, scale(121));
                    SelectObject(dc, previous); DeleteObject(separator);
                }
            }
            EndPaint(window, &paint);
            return 0;
        }
        case StatusMessage: {
            std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring *>(l)); app->setStatus(std::move(*text)); return 0;
        }
        case ModesMessage: {
            std::unique_ptr<std::vector<Mode>> modes(reinterpret_cast<std::vector<Mode> *>(l)); app->modes = std::move(*modes);
            app->preferences.mode = app->modes.front();
            if (app->saveDefaults) save(app->preferences);
            app->fillModes(); return 0;
        }
        case StreamStatsMessage:
        case PerformanceMessage: {
            std::unique_ptr<std::wstring> details(reinterpret_cast<std::wstring *>(l));
            (message == StreamStatsMessage ? app->streamStats : app->captureStats) = std::move(*details);
            app->updatePerformance();
            return 0;
        }
        case FinishedMessage:
            app->stopAudio(true);
            app->stopControl(true); app->sourceGeometry = 0;
            if (app->worker.joinable()) app->worker.join();
            app->running = false; SetWindowTextW(GetDlgItem(window, ConnectButton), L"Connect");
            InvalidateRect(app->videoWindow, nullptr, TRUE);
            app->streamStats.clear(); app->captureStats.clear(); app->controlStatus.clear();
            if (app->disconnect.load()) app->setStatus(L"Disconnected");
            else app->updatePerformance();
            if (app->closing) { if (!app->usbWorker.joinable()) app->closeWindow(); }
            else if (app->reconnect) { app->reconnect = false; app->connect(); }
            return 0;
        case WM_CLOSE:
            app->closing = true;
            if (app->running) { app->stop(); SetEvent(app->cancel.get()); }
            else if (!app->usbWorker.joinable()) app->closeWindow();
            return 0;
        case WM_NCDESTROY:
            app->window = nullptr;
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            return DefWindowProcW(window, message, w, l);
        }
    } catch (const winrt::hresult_error &error) { MessageBoxW(window, error.message().c_str(), L"mios", MB_OK | MB_ICONERROR); }
      catch (const std::exception &error) { MessageBoxW(window, widen(error.what()).c_str(), L"mios", MB_OK | MB_ICONERROR); }
    return DefWindowProcW(window, message, w, l);
}

static void openSession(Sessions &sessions, Preferences prefs, bool primary, int show) {
    static size_t nextNumber = 0;
    auto owner = std::make_unique<App>(sessions, ++nextNumber, std::move(prefs), primary);
    auto &app = *owner;
    winrt::check_hresult(CoCreateGuid(&app.audioSession));
    app.display.rotation = app.preferences.rotation;
    app.display.stretch = app.preferences.stretch;
    if (!app.cancel.get() || !app.command.get() || !app.workerDone.get() || !app.redraw.get())
        throw std::runtime_error("Create application completion events failed");
    HINSTANCE instance = GetModuleHandleW(nullptr);
    const auto title = L"mios — Session " + std::to_wstring(app.sessionNumber);
    app.window = CreateWindowExW(WS_EX_CONTROLPARENT, L"mios", title.c_str(), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 1200, 940, nullptr, nullptr, instance, &app);
    if (!app.window) throw std::runtime_error("Create application window failed");
    HMENU systemMenu = GetSystemMenu(app.window, FALSE);
    if (!systemMenu || !AppendMenuW(systemMenu, MF_STRING, ForgetCommand, L"Revoke device pairing") ||
        !AppendMenuW(systemMenu, MF_SEPARATOR, 0, nullptr) || !AppendMenuW(systemMenu, MF_STRING, AboutCommand, L"About mios..."))
        throw std::runtime_error("Create application information menu failed");
    app.font = windowFont(app.window);
    app.titleFont = headingFont(app.window, app.font);
    const wchar_t *labels[] = {L"Connect", L"Settings", L"Fullscreen", L"Reconnect", L"Performance", L"New session", L"Refresh USB"};
    for (int i = 0; i < static_cast<int>(std::size(labels)); ++i) control(app.window, ConnectButton + i, L"BUTTON", labels[i], WS_TABSTOP, app.font);
    HWND transport = control(app.window, QuickTransport, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST, app.font);
    addChoice(transport, L"USB", 0); addChoice(transport, L"Wi-Fi", 1);
    SendMessageW(transport, CB_SETCURSEL, app.preferences.usb ? 0 : 1, 0);
    HWND address = control(app.window, QuickHost, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWN | WS_VSCROLL | CBS_AUTOHSCROLL, app.font);
    SendMessageW(address, CB_LIMITTEXT, 15, 0);
    refreshHosts(address, app.preferences.connection.host);
    COMBOBOXINFO input{sizeof input};
    if (GetComboBoxInfo(address, &input) && input.hwndItem)
        SendMessageW(input.hwndItem, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Device IPv4"));
    control(app.window, QuickUsb, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, app.font);
    app.status = control(app.window, 0, L"STATIC", L"Ready to connect", SS_ENDELLIPSIS, app.font);
    app.videoWindow = CreateWindowExW(0, L"mios.video", L"", WS_CHILD | WS_VISIBLE, 0, 0, 1, 1, app.window, nullptr, instance, &app);
    if (!app.videoWindow) throw std::runtime_error("Create GPU presentation window failed");
    app.theme(); app.layout();
    sessions.push_back(std::move(owner));
    ShowWindow(app.window, show);
    if (app.preferences.usb) app.refreshUSB();
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR arguments, int show) {
    try {
        if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)) throw std::runtime_error("Restrict application DLL lookup failed");
        if (std::wcscmp(arguments, L"--version") == 0) {
            auto [bytes, size] = resource(103); DWORD written;
            return WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), bytes, size, &written, nullptr) && written == size ? 0 : 1;
        }
        RuntimeLibraries libraries;
        int argc = 0; LPWSTR *rawArguments = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (!rawArguments) throw std::runtime_error("Read application arguments failed");
        std::unique_ptr<void, decltype(&LocalFree)> parsedArguments(rawArguments, LocalFree);
        if (argc == 5 && std::wcscmp(rawArguments[1], L"--install-decoder") == 0) {
            libraries.install(rawArguments[2], winrt::to_string(std::wstring_view{rawArguments[3]}), winrt::to_string(std::wstring_view{rawArguments[4]})); return 0;
        }
        if (argc == 2 && std::wcscmp(rawArguments[1], L"--reset-decoder") == 0) { libraries.reset(); return 0; }
        if (argc == 2 && std::wcscmp(rawArguments[1], L"--licenses") == 0) {
            for (unsigned id : {205u, 203u, 204u}) {
                auto [bytes, size] = resource(id); DWORD written;
                if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), bytes, size, &written, nullptr) || written != size) return 1;
            }
            return 0;
        }
        bool traceRequested = argc == 2 && std::wcscmp(rawArguments[1], L"--trace") == 0;
        bool avTraceRequested = argc == 3 && std::wcscmp(rawArguments[1], L"--av-trace") == 0;
        bool runtimeCheck = argc == 2 && std::wcscmp(rawArguments[1], L"--runtime-check") == 0;
        if (argc > 1 && !runtimeCheck && !traceRequested && !avTraceRequested) throw std::runtime_error("Unknown application arguments");
        Handle instanceLock;
        if (!runtimeCheck) {
            instanceLock.reset(CreateMutexW(nullptr, FALSE, L"Local\\mios"));
            if (!instanceLock.get()) throw std::runtime_error("Create application instance lock failed");
            if (GetLastError() == ERROR_ALREADY_EXISTS) {
                if (traceRequested || avTraceRequested) throw std::runtime_error("Close the running instance before starting a private trace");
                HWND existing = FindWindowW(L"mios", nullptr);
                if (existing) { ShowWindow(existing, SW_RESTORE); SetForegroundWindow(existing); }
                return 0;
            }
        }
        libraries.load();
        if (runtimeCheck) {
            if ((avcodec_version() >> 16) != LIBAVCODEC_VERSION_MAJOR || (avutil_version() >> 16) != LIBAVUTIL_VERSION_MAJOR) throw std::runtime_error("Bundled decoder version mismatch");
            std::puts("Private decoder cache, SHA-256, secure loading and required ABI passed"); return 0;
        }
        ULONG tracing = TraceLoggingRegister(trace);
        if (tracing != ERROR_SUCCESS) throw std::runtime_error("Register native application events failed");
        std::optional<TraceSession> recording;
        if (avTraceRequested) {
            std::filesystem::path path(rawArguments[2]);
            if (!path.is_absolute() || path.extension() != L".etl" || std::filesystem::exists(path))
                throw std::runtime_error("Choose a new absolute .etl path for A/V timing");
            recording.emplace(path, TraceLoggingProviderId(trace), AVTimingKeyword);
        } else if (traceRequested) {
            GUID id;
            if (FAILED(CoCreateGuid(&id))) throw std::runtime_error("Create private trace identifier failed");
            wchar_t name[40];
            if (!StringFromGUID2(id, name, static_cast<int>(std::size(name)))) throw std::runtime_error("Format private trace identifier failed");
            recording.emplace(applicationDirectory() / (std::wstring(L"trace-") + name + L".etl"), TraceLoggingProviderId(trace));
        }
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        WSADATA network; if (WSAStartup(MAKEWORD(2, 2), &network)) throw std::runtime_error("Initialize USB network I/O failed");
        INITCOMMONCONTROLSEX controls{sizeof controls, ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_TAB_CLASSES};
        if (!InitCommonControlsEx(&controls)) throw std::runtime_error("Initialize Windows controls failed");
        WNDCLASSW type{}; type.hInstance = instance; type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        type.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(104));
        if (!type.hIcon) throw std::runtime_error("Load application icon failed");
        type.lpfnWndProc = mainProc; type.lpszClassName = L"mios";
        if (!RegisterClassW(&type)) throw std::runtime_error("Register application window failed");
        type.lpfnWndProc = settingsProc; type.lpszClassName = L"mios.settings";
        if (!RegisterClassW(&type)) throw std::runtime_error("Register settings window failed");
        type.lpfnWndProc = performanceProc; type.lpszClassName = L"mios.performance";
        if (!RegisterClassW(&type)) throw std::runtime_error("Register performance window failed");
        type.lpfnWndProc = videoProc; type.lpszClassName = L"mios.video";
        if (!RegisterClassW(&type)) throw std::runtime_error("Register video window failed");
        Sessions sessions;
        openSession(sessions, load(), true, show);
        DWORD guiThread = GetCurrentThreadId();
        // Theme changes arrive asynchronously; marshal only a message to the GUI thread.
        winrt::Windows::UI::ViewManagement::UISettings systemColors;
        auto themeChanges = systemColors.ColorValuesChanged(winrt::auto_revoke,
            [guiThread](auto const &, auto const &) {
                PostThreadMessageW(guiThread, ThemeChangedMessage, 0, 0);
            });
        MSG message; BOOL result;
        while (true) {
            sessions.remove_if([](const auto &session) { return !session->window; });
            if (sessions.empty()) { result = 0; break; }
            if ((result = GetMessageW(&message, nullptr, 0, 0)) <= 0) break;
            if (!message.hwnd && message.message == ThemeChangedMessage) {
                for (const auto &session : sessions) PostMessageW(session->window, ThemeChangedMessage, 0, 0);
                continue;
            }
            if ((message.message == WM_KEYDOWN || message.message == WM_SYSKEYDOWN) && message.wParam == VK_ESCAPE &&
                (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_MENU) & 0x8000)) {
                for (auto &session : sessions) {
                    auto &app = *session;
                    app.controlSuppressed = true; app.stopControl(true);
                    app.controlStatus = L"Control disabled by emergency shortcut until reconnect"; app.updatePerformance();
                }
                continue;
            }
            HWND root = message.hwnd ? GetAncestor(message.hwnd, GA_ROOTOWNER) : nullptr;
            auto session = std::find_if(sessions.begin(), sessions.end(), [root](const auto &owner) { return owner->window == root; });
            if (session != sessions.end()) {
                auto &app = **session;
                if (message.message == WM_KEYDOWN && message.wParam == VK_F11) { app.toggleFullscreen(); continue; }
                if (message.message == WM_KEYDOWN && message.wParam == VK_ESCAPE && app.fullscreen) { app.toggleFullscreen(); continue; }
                if (GetFocus() == app.videoWindow && app.input && app.input->keyboard() &&
                    (message.message == WM_KEYDOWN || message.message == WM_KEYUP ||
                     message.message == WM_SYSKEYDOWN || message.message == WM_SYSKEYUP)) {
                    uint16_t usage = keyUsage(message.lParam);
                    if (usage) {
                        bool down = message.message == WM_KEYDOWN || message.message == WM_SYSKEYDOWN;
                        // iOS owns key repetition; suppress Windows autorepeat reports.
                        if (!down || !(static_cast<uint32_t>(message.lParam) & (1u << 30))) {
                            MIOSWireInput key{}; key.type = MIOS_INPUT_KEY; key.key = usage; key.down = down;
                            try { app.input->send(key); }
                            catch (const std::exception &error) {
                                app.stopControl(true);
                                app.controlStatus = L"Control failed: " + widen(error.what());
                                app.updatePerformance();
                            }
                        }
                        continue;
                    }
                }
                HWND target = GetAncestor(message.hwnd, GA_ROOT);
                if ((target == app.settings || target == app.window) && IsDialogMessageW(target, &message)) continue;
            }
            TranslateMessage(&message); DispatchMessageW(&message);
        }
        sessions.clear();
        themeChanges.revoke();
        systemColors = nullptr;
        if (recording) recording->stop();
        TraceLoggingUnregister(trace);
        WSACleanup(); winrt::uninit_apartment();
        if (result < 0) throw std::runtime_error("Process application messages failed");
        return 0;
    } catch (const winrt::hresult_error &error) { if (*arguments) std::fwprintf(stderr, L"%ls\n", error.message().c_str()); else MessageBoxW(nullptr, error.message().c_str(), L"mios", MB_OK | MB_ICONERROR); }
      catch (const std::exception &error) { if (*arguments) std::fprintf(stderr, "%s\n", error.what()); else MessageBoxW(nullptr, widen(error.what()).c_str(), L"mios", MB_OK | MB_ICONERROR); }
    return 1;
}
