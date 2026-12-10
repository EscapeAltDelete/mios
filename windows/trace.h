#pragma once
#include <windows.h>
#include <evntrace.h>
#include <TraceLoggingProvider.h>
#include <filesystem>
#include <vector>
#include <cstring>
#include <stdexcept>

TRACELOGGING_DECLARE_PROVIDER(trace);

inline uint64_t clockNS() {
    static const auto frequency = [] { LARGE_INTEGER value; QueryPerformanceFrequency(&value); return value.QuadPart; }();
    LARGE_INTEGER counter; QueryPerformanceCounter(&counter);
    return static_cast<uint64_t>(counter.QuadPart / frequency) * 1000000000 +
        static_cast<uint64_t>(counter.QuadPart % frequency) * 1000000000 / frequency;
}

class TraceSession {
    TRACEHANDLE session = 0;
    std::vector<unsigned char> storage;
    EVENT_TRACE_PROPERTIES *properties() { return reinterpret_cast<EVENT_TRACE_PROPERTIES *>(storage.data()); }
    static void check(ULONG status, const char *operation) {
        if (status) throw std::runtime_error(std::string(operation) + ": Windows error " + std::to_string(status));
    }
public:
    TraceSession(const std::filesystem::path &file, const GUID &provider, ULONGLONG keyword = 0) {
        std::wstring name = L"mios-" + std::to_wstring(GetCurrentProcessId());
        size_t bytes = sizeof(EVENT_TRACE_PROPERTIES) + (name.size() + file.native().size() + 2) * sizeof(wchar_t);
        if (bytes > MAXDWORD) throw std::runtime_error("Trace path is too long");
        storage.resize(bytes);
        auto *config = properties();
        config->Wnode.BufferSize = static_cast<ULONG>(bytes);
        config->Wnode.Guid = provider; config->Wnode.Flags = WNODE_FLAG_TRACED_GUID; config->Wnode.ClientContext = 1;
        config->BufferSize = 32; config->MinimumBuffers = 2; config->MaximumBuffers = 4; config->MaximumFileSize = 32;
        config->LogFileMode = EVENT_TRACE_FILE_MODE_SEQUENTIAL | EVENT_TRACE_PRIVATE_LOGGER_MODE | EVENT_TRACE_PRIVATE_IN_PROC;
        config->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        config->LogFileNameOffset = static_cast<ULONG>(sizeof(EVENT_TRACE_PROPERTIES) + (name.size() + 1) * sizeof(wchar_t));
        std::memcpy(storage.data() + config->LoggerNameOffset, name.c_str(), (name.size() + 1) * sizeof(wchar_t));
        std::memcpy(storage.data() + config->LogFileNameOffset, file.c_str(), (file.native().size() + 1) * sizeof(wchar_t));
        check(StartTraceW(&session, name.c_str(), config), "Start private application trace");
        ENABLE_TRACE_PARAMETERS parameters{};
        parameters.Version = ENABLE_TRACE_PARAMETERS_VERSION_2;
        // The Windows SDK does not expose EVENT_ENABLE_PROPERTY_IGNORE_KEYWORD_0.
        constexpr ULONG IgnoreKeywordZero = 0x00000010;
        if (keyword) parameters.EnableProperty = IgnoreKeywordZero;
        ULONG status = EnableTraceEx2(session, &provider, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_VERBOSE,
            keyword, 0, 0, &parameters);
        if (status) { ControlTraceW(session, nullptr, config, EVENT_TRACE_CONTROL_STOP); session = 0; }
        check(status, "Enable private application events");
    }
    TraceSession(const TraceSession &) = delete;
    TraceSession &operator=(const TraceSession &) = delete;
    ~TraceSession() { if (session) ControlTraceW(session, nullptr, properties(), EVENT_TRACE_CONTROL_STOP); }
    void stop() {
        if (!session) return;
        check(ControlTraceW(session, nullptr, properties(), EVENT_TRACE_CONTROL_STOP), "Stop private application trace");
        session = 0;
        if (properties()->EventsLost || properties()->LogBuffersLost) throw std::runtime_error("Private application trace lost events");
    }
};
