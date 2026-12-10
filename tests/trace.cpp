#include "../windows/trace.h"
#include <TraceLoggingProvider.h>
#include <evntcons.h>
#include <cstdio>

TRACELOGGING_DEFINE_PROVIDER(provider, "mios.trace.acceptance", (0xa064c3ab, 0x8d36, 0x4080, 0xbb, 0xac, 0xad, 0x34, 0x0d, 0x12, 0x19, 0xaa));

int wmain(int argc, wchar_t **argv) {
    if (argc != 2) return 2;
    bool registered = false;
    TRACEHANDLE input = INVALID_PROCESSTRACE_HANDLE;
    try {
        if (TraceLoggingRegister(provider)) throw std::runtime_error("Register trace acceptance provider failed");
        registered = true;
        TraceSession session(argv[1], TraceLoggingProviderId(provider), 4);
        TraceLoggingWrite(provider, "Integrity", TraceLoggingKeyword(4), TraceLoggingUInt32(0x324f494d, "value"));
        TraceLoggingWrite(provider, "IgnoredOtherKeyword", TraceLoggingKeyword(2), TraceLoggingUInt32(1, "value"));
        TraceLoggingWrite(provider, "IgnoredDefaultKeyword", TraceLoggingUInt32(2, "value"));
        session.stop();
        TraceLoggingUnregister(provider); registered = false;
        struct Result { unsigned events = 0; bool valid = false; } result;
        EVENT_TRACE_LOGFILEW file{}; file.LogFileName = argv[1]; file.ProcessTraceMode = PROCESS_TRACE_MODE_EVENT_RECORD;
        file.Context = &result;
        file.EventRecordCallback = [](EVENT_RECORD *event) {
            if (event->EventHeader.ProviderId != TraceLoggingProviderId(provider)) return;
            auto *result = static_cast<Result *>(event->UserContext);
            ++result->events;
            uint32_t value = 0;
            if (event->UserDataLength == sizeof value) {
                std::memcpy(&value, event->UserData, sizeof value); result->valid = value == 0x324f494d;
            }
        };
        input = OpenTraceW(&file);
        if (input == INVALID_PROCESSTRACE_HANDLE) throw std::runtime_error("Open private trace output failed");
        ULONG status = ProcessTrace(&input, 1, nullptr, nullptr);
        CloseTrace(input); input = INVALID_PROCESSTRACE_HANDLE;
        if (status || result.events != 1 || !result.valid) throw std::runtime_error("Private trace event integrity failed");
        std::puts("Private in-process trace event integrity and session cleanup passed"); return 0;
    } catch (const std::exception &error) {
        if (input != INVALID_PROCESSTRACE_HANDLE) CloseTrace(input);
        if (registered) TraceLoggingUnregister(provider);
        std::fprintf(stderr, "%s\n", error.what()); return 1;
    }
}
