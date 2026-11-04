#include "transport.h"
#include <atomic>
#include <stdexcept>

static void required(BOOL success, const char *operation) {
    if (!success) throw std::runtime_error(std::string(operation) + ": Windows error " + std::to_string(GetLastError()));
}

static std::wstring argument(const std::wstring &text) {
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (wchar_t c : text) {
        if (c == L'\\') { ++slashes; continue; }
        result.append(slashes * (c == L'"' ? 2 : 1), L'\\');
        slashes = 0;
        if (c == L'"') result += L'\\';
        result += c;
    }
    result.append(slashes * 2, L'\\');
    return result + L'"';
}

std::wstring shellQuote(const std::wstring &text) {
    std::wstring result = L"'";
    for (wchar_t c : text) result += c == L'\'' ? L"'\\''" : std::wstring(1, c);
    return result + L'\'';
}

void SSH::Pipe::open(bool forInput) {
    static std::atomic<unsigned> sequence{0};
    std::wstring name = L"\\\\.\\pipe\\mios." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++sequence);
    parent.reset(CreateNamedPipeW(name.c_str(), (forInput ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) |
        FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 65536, 65536, 0, nullptr));
    required(parent.get() != INVALID_HANDLE_VALUE, "Create SSH pipe");
    event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    required(event.get() != nullptr, "Create SSH I/O event");
    OVERLAPPED pending{}; pending.hEvent = event.get();
    BOOL connected = ConnectNamedPipe(parent.get(), &pending);
    DWORD status = connected ? ERROR_SUCCESS : GetLastError();
    if (!connected && status != ERROR_IO_PENDING) required(FALSE, "Connect SSH pipe");
    SECURITY_ATTRIBUTES security{sizeof security, nullptr, TRUE};
    child.reset(CreateFileW(name.c_str(), forInput ? GENERIC_READ : GENERIC_WRITE, 0, &security, OPEN_EXISTING, 0, nullptr));
    if (child.get() == INVALID_HANDLE_VALUE) {
        CancelIoEx(parent.get(), &pending);
        DWORD ignored;
        GetOverlappedResult(parent.get(), &pending, &ignored, TRUE);
        required(FALSE, "Open SSH child pipe");
    }
    DWORD ignored;
    if (!connected) required(GetOverlappedResult(parent.get(), &pending, &ignored, TRUE), "Complete SSH pipe connection");
}

DWORD SSH::transfer(Pipe &pipe, void *bytes, DWORD size, bool writing, HANDLE cancellation) {
    OVERLAPPED pending{}; pending.hEvent = pipe.event.get();
    required(ResetEvent(pending.hEvent), "Reset SSH I/O event");
    DWORD transferred = 0;
    BOOL ready = writing ? WriteFile(pipe.parent.get(), bytes, size, &transferred, &pending) :
        ReadFile(pipe.parent.get(), bytes, size, &transferred, &pending);
    if (!ready && GetLastError() == ERROR_IO_PENDING) {
        bool outputEvents = &pipe == &output;
        HANDLE waits[4] = {pending.hEvent, cancellation};
        DWORD count = 2;
        DWORD activityIndex = MAXDWORD, completionIndex = MAXDWORD;
        if (outputEvents && activity) { activityIndex = count; waits[count++] = activity; }
        if (outputEvents && completion) { completionIndex = count; waits[count++] = completion; }
        DWORD result;
        DWORD configuredTimeout = 0;
        uint64_t responseDeadline = 0;
        for (;;) {
            DWORD timeout = INFINITE;
            DWORD requestedTimeout = &pipe == &errors ? 0 : responseTimeout;
            uint64_t now = requestedTimeout || responseDeadline || (outputEvents && completion && completionDeadline) ? GetTickCount64() : 0;
            if (configuredTimeout != requestedTimeout) {
                configuredTimeout = requestedTimeout;
                responseDeadline = configuredTimeout ? now + configuredTimeout : 0;
            }
            bool responseWait = responseDeadline != 0;
            if (responseDeadline) timeout = responseDeadline > now ? static_cast<DWORD>(responseDeadline - now) : 0;
            if (outputEvents && completion && completionDeadline) {
                DWORD gpuTimeout = completionDeadline > now ? static_cast<DWORD>(completionDeadline - now) : 0;
                if (gpuTimeout < timeout) { timeout = gpuTimeout; responseWait = false; }
            }
            result = WaitForMultipleObjects(count, waits, FALSE, timeout);
            if ((result >= WAIT_OBJECT_0 + 2 && result < WAIT_OBJECT_0 + count) || result == WAIT_TIMEOUT) {
                try {
                    if (result == WAIT_TIMEOUT && responseWait)
                        throw std::runtime_error("Device response timed out");
                    if (result == WAIT_OBJECT_0 + activityIndex) onActivity();
                    else if (result == WAIT_OBJECT_0 + completionIndex || result == WAIT_TIMEOUT) onCompletion();
                }
                catch (...) { CancelIoEx(pipe.parent.get(), &pending); GetOverlappedResult(pipe.parent.get(), &pending, &transferred, TRUE); throw; }
            } else break;
        }
        if (result != WAIT_OBJECT_0) {
            // Retire the operation before its stack buffer/event can be destroyed.
            CancelIoEx(pipe.parent.get(), &pending);
            GetOverlappedResult(pipe.parent.get(), &pending, &transferred, TRUE);
            throw std::runtime_error("Connection cancelled");
        }
        ready = GetOverlappedResult(pipe.parent.get(), &pending, &transferred, FALSE);
    }
    if (!ready && !writing && GetLastError() == ERROR_BROKEN_PIPE) return 0;
    required(ready, writing ? "Write SSH stream" : "Read SSH stream");
    return transferred;
}

SSH::SSH(const Connection &connection, const std::wstring &command, HANDLE cancellation,
         std::function<void(const std::string &)> errorLine):stop(cancellation) {
    input.open(true); output.open(false); errors.open(false);
    errorStop.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    required(errorStop.get() != nullptr, "Create SSH cleanup event");
    wchar_t system[MAX_PATH];
    required(GetSystemDirectoryW(system, MAX_PATH) != 0, "Locate Windows OpenSSH");
    std::wstring executable = std::wstring(system) + L"\\OpenSSH\\ssh.exe";
    std::vector<std::wstring> arguments = {executable, L"-F", L"NUL", L"-T", L"-o", L"BatchMode=yes",
        L"-o", L"StrictHostKeyChecking=yes", L"-o", L"IdentitiesOnly=yes", L"-o", L"IdentityAgent=none",
        L"-o", L"PasswordAuthentication=no", L"-o", L"ConnectTimeout=10", L"-o", L"ConnectionAttempts=1",
        L"-o", L"UserKnownHostsFile=" + argument(connection.knownHosts), L"-o", L"GlobalKnownHostsFile=NUL",
        L"-i", connection.key, L"-p", std::to_wstring(connection.port), L"-l", connection.user,
        L"-o", L"HostKeyAlias=" + argument(connection.hostKeyAlias.empty() ? connection.host : connection.hostKeyAlias),
        L"--", connection.host, command};
    std::wstring line;
    for (const auto &item : arguments) { if (!line.empty()) line += L' '; line += argument(item); }
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> storage(size);
    STARTUPINFOEXW startup{}; startup.StartupInfo.cb = sizeof startup;
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    required(InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size), "Create SSH inheritance list");
    HANDLE inherited[] = {input.child.get(), output.child.get(), errors.child.get()};
    BOOL updated = UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        inherited, sizeof inherited, nullptr, nullptr);
    if (!updated) { DeleteProcThreadAttributeList(startup.lpAttributeList); required(FALSE, "Set SSH inheritance list"); }
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = inherited[0]; startup.StartupInfo.hStdOutput = inherited[1]; startup.StartupInfo.hStdError = inherited[2];
    job.reset(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    BOOL limited = job.get() && SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof limits);
    PROCESS_INFORMATION child{};
    BOOL created = limited && CreateProcessW(executable.c_str(), line.data(), nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup.StartupInfo, &child);
    DWORD error = GetLastError();
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    SetLastError(error); required(created, "Start Windows OpenSSH");
    process.reset(child.hProcess); Handle thread(child.hThread);
    if (!AssignProcessToJobObject(job.get(), process.get())) { TerminateProcess(process.get(), 1); required(FALSE, "Own SSH process lifetime"); }
    required(ResumeThread(thread.get()) != static_cast<DWORD>(-1), "Start SSH transport");
    input.child.reset(); output.child.reset(); errors.child.reset();
    errorReader = std::thread([this, lineReceived = std::move(errorLine)] {
        try {
            char bytes[4096]; std::string lineBuffer;
            for (;;) {
                DWORD count = transfer(errors, bytes, sizeof bytes, false, errorStop.get());
                if (!count) break;
                for (DWORD i = 0; i < count; ++i) {
                    if (bytes[i] == '\n') { lineReceived(lineBuffer); lineBuffer.clear(); }
                    else if (lineBuffer.size() < 65536) lineBuffer += bytes[i];
                    else throw std::runtime_error("Oversized device status message");
                }
            }
            if (!lineBuffer.empty()) lineReceived(lineBuffer);
        } catch (const std::exception &e) { if (WaitForSingleObject(errorStop.get(), 0) != WAIT_OBJECT_0) { lineReceived(e.what()); SetEvent(stop); } }
    });
}

SSH::~SSH() {
    job.reset();
    if (process.get()) WaitForSingleObject(process.get(), INFINITE);
    SetEvent(errorStop.get());
    if (errorReader.joinable()) errorReader.join();
}

bool SSH::read(void *data, DWORD size, bool allowEnd) {
    DWORD offset = 0;
    while (offset < size) {
        DWORD count = transfer(output, static_cast<unsigned char *>(data) + offset, size - offset, false, stop);
        if (!count) {
            if (!offset && allowEnd) return false;
            throw std::runtime_error("Device stream ended inside a message");
        }
        offset += count;
    }
    return true;
}

void SSH::write(const void *data, DWORD size) {
    std::lock_guard lock(control);
    DWORD offset = 0;
    while (offset < size) {
        DWORD count = transfer(input, const_cast<unsigned char *>(static_cast<const unsigned char *>(data)) + offset,
            size - offset, true, stop);
        if (!count) throw std::runtime_error("SSH write made no progress");
        offset += count;
    }
}

void SSH::finishInput() { std::lock_guard lock(control); input.parent.reset(); }

DWORD SSH::wait() {
    HANDLE waits[] = {process.get(), stop};
    if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) throw std::runtime_error("Connection cancelled");
    if (errorReader.joinable()) errorReader.join();
    DWORD result;
    required(GetExitCodeProcess(process.get(), &result), "Read SSH exit status");
    return result;
}
