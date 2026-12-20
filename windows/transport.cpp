#include "transport.h"
#include "usb.h"
#include "runtime.h"
#include "trace.h"
#include "../common/tls.h"
#include <ws2tcpip.h>
#include <wincrypt.h>
#include <filesystem>
#include <array>
#include <stdexcept>

static void require(bool valid, const char *message) { if (!valid) throw std::runtime_error(message); }

static std::vector<unsigned char> protectedFile(const wchar_t *name) {
    auto path = applicationDirectory() / name;
    Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND) return {};
    require(file.get() != INVALID_HANDLE_VALUE, "Open private pairing credentials failed");
    FILE_ATTRIBUTE_TAG_INFO attributes{}; LARGE_INTEGER size{};
    require(GetFileInformationByHandleEx(file.get(), FileAttributeTagInfo, &attributes, sizeof attributes) &&
        !(attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && GetFileSizeEx(file.get(), &size) && size.QuadPart > 0 && size.QuadPart <= 1048576,
        "Invalid private pairing credential file");
    std::vector<unsigned char> bytes(static_cast<size_t>(size.QuadPart)); DWORD count = 0;
    require(ReadFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr) && count == bytes.size(), "Read pairing credentials failed");
    DATA_BLOB input{count, bytes.data()}, output{};
    require(CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output), "Unlock pairing credentials failed");
    bytes.assign(output.pbData, output.pbData + output.cbData); SecureZeroMemory(output.pbData, output.cbData); LocalFree(output.pbData);
    return bytes;
}

static void saveProtected(const wchar_t *name, const unsigned char *bytes, size_t size) {
    DATA_BLOB input{static_cast<DWORD>(size), const_cast<unsigned char *>(bytes)}, output{};
    require(CryptProtectData(&input, L"mios pairing", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output), "Protect pairing credentials failed");
    auto path = applicationDirectory() / name;
    Handle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    DWORD count = 0;
    bool saved = file.get() != INVALID_HANDLE_VALUE && WriteFile(file.get(), output.pbData, output.cbData, &count, nullptr) && count == output.cbData && FlushFileBuffers(file.get());
    SecureZeroMemory(output.pbData, output.cbData); LocalFree(output.pbData);
    if (!saved && file.get() != INVALID_HANDLE_VALUE) { file.reset(); DeleteFileW(path.c_str()); }
    require(saved, "Save private pairing credentials failed");
}

static std::wstring pairedDeviceName(const unsigned char fingerprint[32]) {
    static constexpr wchar_t digits[] = L"0123456789abcdef";
    std::wstring name = L"paired-device-";
    name.reserve(82);
    for (size_t index = 0; index < 32; ++index) {
        name += digits[fingerprint[index] >> 4];
        name += digits[fingerprint[index] & 15];
    }
    name += L".bin";
    return name;
}

static std::vector<unsigned char> identity() {
    static std::mutex lock; std::lock_guard guard(lock);
    auto bytes = protectedFile(L"identity.bin");
    if (!bytes.empty()) return bytes;
    BIO *pem = miosNewIdentity(); require(pem != nullptr, "Generate native pairing identity failed");
    char *data = nullptr; long size = BIO_get_mem_data(pem, &data);
    bytes.assign(data, data + size);
    try { saveProtected(L"identity.bin", bytes.data(), bytes.size()); }
    catch (...) { OPENSSL_cleanse(data, static_cast<size_t>(size)); BIO_free(pem); throw; }
    OPENSSL_cleanse(data, static_cast<size_t>(size)); BIO_free(pem);
    return bytes;
}

void Transport::cleanup() {
    receiver.reset(); security.reset(); SSL_free(dtls); dtls = nullptr; SSL_free(session); session = nullptr;
    SSL_CTX_free(datagramContext); datagramContext = nullptr; SSL_CTX_free(context); context = nullptr;
    if (datagram != INVALID_SOCKET) { closesocket(datagram); datagram = INVALID_SOCKET; }
    if (socket != INVALID_SOCKET) { closesocket(socket); socket = INVALID_SOCKET; }
}
Transport::~Transport() { cleanup(); }

long Transport::socketEvents(bool reading) {
    WSANETWORKEVENTS events{};
    require(WSAEnumNetworkEvents(socket, ready.get(), &events) == 0, "Read native socket readiness failed");
    const long mask = events.lNetworkEvents;
    // Enumeration resets readiness for both directions. Video has a concurrent
    // command writer, so pass any consumed notification to the other waiter.
    if (mask && readWake.get()) {
        if (!reading) SetEvent(readWake.get());
        else {
            std::lock_guard lock(tlsMutex);
            if (mask & (FD_CLOSE | FD_WRITE | (writerWantsRead ? FD_READ : 0))) SetEvent(writeWake.get());
        }
    }
    return mask;
}

void Transport::waitReady(bool output, uint64_t deadline) {
    for (;;) {
        HANDLE waits[5] = {ready.get(), stop}; DWORD count = 2;
        HANDLE wake = output ? readWake.get() : writeWake.get();
        if (wake) waits[count++] = wake;
        DWORD a = MAXDWORD, c = MAXDWORD;
        if (output && activity) { a = count; waits[count++] = activity; }
        if (output && completion) { c = count; waits[count++] = completion; }
        uint64_t now = GetTickCount64(), end = deadline;
        if (output && completion && completionDeadline && (!end || completionDeadline < end)) end = completionDeadline;
        DWORD timeout = end ? static_cast<DWORD>(end > now ? std::min(end - now, uint64_t(MAXDWORD - 1)) : 0) : INFINITE;
        DWORD event = WaitForMultipleObjects(count, waits, FALSE, timeout);
        if (event == WAIT_OBJECT_0) { socketEvents(output); return; }
        if (event == WAIT_OBJECT_0 + 1) throw std::runtime_error("Connection cancelled");
        if (wake && event == WAIT_OBJECT_0 + 2) return;
        if (event == WAIT_OBJECT_0 + a) { onActivity(); return; }
        else if (event == WAIT_OBJECT_0 + c) { onCompletion(); return; }
        else if (event == WAIT_TIMEOUT) {
            if (deadline && GetTickCount64() >= deadline) throw std::runtime_error("Device response timed out");
            if (completion && completionDeadline) { onCompletion(); return; }
        } else throw std::runtime_error("Wait for native connection failed");
    }
}

int Transport::transfer(void *data, int size, bool writing) {
    DWORD configured = responseTimeout ? responseTimeout : writing ? 5000 : 0;
    uint64_t deadline = configured ? GetTickCount64() + configured : 0;
    for (;;) {
        require(WaitForSingleObject(stop, 0) != WAIT_OBJECT_0, "Connection cancelled");
        DWORD requested = responseTimeout ? responseTimeout : writing ? 5000 : 0;
        if (requested != configured) { configured = requested; deadline = configured ? GetTickCount64() + configured : 0; }
        if (deadline && GetTickCount64() >= deadline) throw std::runtime_error("Device response timed out");
        int count, error;
        {
            std::lock_guard lock(tlsMutex);
            ERR_clear_error();
            count = writing ? SSL_write(session, data, size) : SSL_read(session, data, size);
            error = count > 0 ? 0 : SSL_get_error(session, count);
            if (writing) writerWantsRead = error == SSL_ERROR_WANT_READ;
        }
        if (count > 0) return count;
        if (error == SSL_ERROR_ZERO_RETURN) return 0;
        require(error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE, "Native TLS connection closed or authentication failed");
        waitReady(!writing, deadline);
    }
}
void Transport::rawRead(void *data, unsigned size) {
    auto *bytes = static_cast<unsigned char *>(data);
    while (size) { int n = transfer(bytes, static_cast<int>(size), false); require(n > 0, "Native service ended inside a message"); bytes += n; size -= static_cast<unsigned>(n); }
}
void Transport::rawWrite(const void *data, unsigned size) {
    auto *bytes = const_cast<unsigned char *>(static_cast<const unsigned char *>(data));
    while (size) { int n = transfer(bytes, static_cast<int>(size), true); require(n > 0, "Native service write made no progress"); bytes += n; size -= static_cast<unsigned>(n); }
}

Transport::Transport(const Connection &connection, bool usb, unsigned requested, HANDLE cancellation,
    std::function<void(const std::string &)> errorLine, HWND pairingWindow):stop(cancellation),status(std::move(errorLine)),channel(requested) {
    try {
        static std::once_flag once;
        std::call_once(once, [] { require(srtp_init() == srtp_err_status_ok, "Initialize SRTP failed"); });
        ready.reset(WSACreateEvent()); require(ready.get() != WSA_INVALID_EVENT, "Create native readiness event failed");
        socket = usb ? connectUSB(connection.usbDevice, stop) : ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        require(socket != INVALID_SOCKET, "Create native connection failed");
        require(WSAEventSelect(socket, ready.get(), FD_CONNECT | FD_READ | FD_WRITE | FD_CLOSE) == 0, "Watch native connection failed");
        sockaddr_in endpoint{}; endpoint.sin_family = AF_INET; endpoint.sin_port = htons(MIOS_SERVICE_PORT);
        if (!usb) {
            require(InetPtonW(AF_INET, connection.host.c_str(), &endpoint.sin_addr) == 1, "Enter the device's Wi-Fi IPv4 address");
            int result = connect(socket, reinterpret_cast<sockaddr *>(&endpoint), sizeof endpoint);
            if (result) {
                require(WSAGetLastError() == WSAEWOULDBLOCK, "Connect to native iOS service failed");
                waitReady(false, GetTickCount64() + 5000);
                int error = 0, size = sizeof error;
                require(getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &size) == 0 && !error, "Native service is unavailable. Install mios-roothide.deb and check the device address and active jailbreak.");
            }
        }
        int yes = 1; setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&yes), sizeof yes);
        auto credentials = identity(); context = miosContext(0);
        require(context && miosIdentity(context, credentials.data(), static_cast<int>(credentials.size())), "Load pairing identity failed");
        session = SSL_new(context); require(session && SSL_set_fd(session, static_cast<int>(socket)), "Create native TLS session failed");
        uint64_t deadline = GetTickCount64() + 5000;
        for (;;) {
            int result = SSL_connect(session); if (result == 1) break;
            int error = SSL_get_error(session, result); require(error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE, "Native TLS handshake failed");
            waitReady(false, deadline);
        }
        X509 *certificate = SSL_get1_peer_certificate(session); unsigned char fingerprint[32];
        bool valid = miosFingerprint(certificate, fingerprint); X509_free(certificate); require(valid, "The device supplied no identity");
        std::wstring record = pairedDeviceName(fingerprint);
        auto pin = protectedFile(record.c_str());
        if (pin.empty()) {
            require(pairingWindow != nullptr && requested == MIOS_VIDEO, "Pair this device from the video connection first");
            uint32_t pair[] = {MIOS_SERVICE_MAGIC, MIOS_PAIR, 0}; rawWrite(pair, sizeof pair);
            char code[40]; require(miosPairCode(session, code), "Create pairing verification code failed");
            std::wstring message = L"Compare this code with the approval shown on your device:\n\n";
            for (char c : std::string(code)) message += static_cast<wchar_t>(c);
            message += L"\n\nOnly choose Yes if every character matches, then approve on the device. Reject unknown or mismatched requests.";
            bool accepted = MessageBoxW(pairingWindow, message.c_str(), L"Verify mios pairing", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
            unsigned char confirmation = accepted ? 1 : 0; rawWrite(&confirmation, 1);
            require(accepted, "Pairing cancelled"); responseTimeout = 50000;
            rawRead(&confirmation, 1);
            if (confirmation == 2) throw std::runtime_error("The installed iOS environment cannot display a secure pairing approval");
            if (confirmation == 3) throw std::runtime_error("Another pairing request is already awaiting approval on the device");
            if (confirmation == 4) throw std::runtime_error("The iPad could not prepare or save secure pairing credentials");
            require(confirmation == 1, "Pairing was not approved on the device");
            saveProtected(record.c_str(), fingerprint, sizeof fingerprint);
            cleanup(); OPENSSL_cleanse(credentials.data(), credentials.size());
            Transport connected(connection, usb, requested, cancellation, status, nullptr);
            socket = std::exchange(connected.socket, INVALID_SOCKET); datagram = std::exchange(connected.datagram, INVALID_SOCKET);
            context = std::exchange(connected.context, nullptr); datagramContext = std::exchange(connected.datagramContext, nullptr);
            session = std::exchange(connected.session, nullptr); dtls = std::exchange(connected.dtls, nullptr);
            ready = std::move(connected.ready); udpReady = std::move(connected.udpReady);
            readWake = std::move(connected.readWake); writeWake = std::move(connected.writeWake);
            security = std::move(connected.security); receiver = std::move(connected.receiver); responseTimeout = 0;
            return;
        }
        require(pin.size() == 32 && CRYPTO_memcmp(pin.data(), fingerprint, 32) == 0, "Saved device fingerprint mismatch; refusing the connection.");
        bool udp = !usb && (requested == MIOS_VIDEO || requested == MIOS_AUDIO);
        uint32_t request[] = {MIOS_SERVICE_MAGIC, requested, udp ? 1u : 0u}; rawWrite(request, sizeof request);
        if (requested == MIOS_REVOKE) {
            responseTimeout = 8000;
            unsigned char result = 0; rawRead(&result, 1);
            require(result == 1, "Revoke device pairing failed"); ended = true; return;
        }
        if (udp) {
            responseTimeout = 8000;
            uint32_t port = 0; rawRead(&port, sizeof port); require(port > 0 && port <= 65535, "Invalid authenticated DTLS port");
            datagram = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); require(datagram != INVALID_SOCKET, "Create media datagram socket failed");
            if (requested == MIOS_VIDEO) {
                constexpr int receiveBuffer = 512 * 1024;
                if (setsockopt(datagram, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&receiveBuffer), sizeof receiveBuffer) == SOCKET_ERROR)
                    throw std::runtime_error("Set video datagram receive capacity failed: socket error " + std::to_string(WSAGetLastError()));
            }
            endpoint.sin_port = htons(static_cast<u_short>(port)); require(connect(datagram, reinterpret_cast<sockaddr *>(&endpoint), sizeof endpoint) == 0, "Connect DTLS media failed");
            udpReady.reset(WSACreateEvent());
            require(udpReady.get() != WSA_INVALID_EVENT && WSAEventSelect(datagram, udpReady.get(), FD_READ | FD_WRITE | FD_CLOSE) == 0, "Watch media datagrams failed");
            datagramContext = miosDatagramContext(0);
            require(datagramContext && miosIdentity(datagramContext, credentials.data(), static_cast<int>(credentials.size())), "Load DTLS identity failed");
            dtls = SSL_new(datagramContext); require(dtls != nullptr, "Create DTLS media session failed");
            BIO *bio = BIO_new_dgram(static_cast<int>(datagram), BIO_NOCLOSE); require(bio != nullptr, "Create DTLS media BIO failed");
            BIO_ctrl(bio, BIO_CTRL_DGRAM_SET_CONNECTED, 0, &endpoint); SSL_set_bio(dtls, bio, bio); SSL_set_mtu(dtls, 1200);
            uint64_t end = GetTickCount64() + 8000;
            for (;;) {
                int result = SSL_connect(dtls); if (result == 1) break;
                int error = SSL_get_error(dtls, result);
                require(error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE, "Authenticate DTLS media failed");
                uint64_t now = GetTickCount64(); require(now < end, "DTLS authentication timed out");
                DWORD timeout = static_cast<DWORD>(end - now); timeval retry{};
                if (DTLSv1_get_timeout(dtls, &retry)) timeout = std::min(timeout, static_cast<DWORD>(retry.tv_sec * 1000 + (retry.tv_usec + 999) / 1000));
                HANDLE events[] = {udpReady.get(), stop};
                DWORD event = WaitForMultipleObjects(2, events, FALSE, timeout);
                if (event == WAIT_OBJECT_0 + 1) throw std::runtime_error("Connection cancelled");
                if (event == WAIT_TIMEOUT) require(DTLSv1_handle_timeout(dtls) >= 0, "Retransmit DTLS handshake failed");
                else { WSANETWORKEVENTS eventsReady{}; require(event == WAIT_OBJECT_0 && WSAEnumNetworkEvents(datagram, udpReady.get(), &eventsReady) == 0, "Wait for DTLS authentication failed"); }
            }
            certificate = SSL_get1_peer_certificate(dtls); unsigned char actual[32]; valid = miosFingerprint(certificate, actual) && CRYPTO_memcmp(fingerprint, actual, 32) == 0;
            X509_free(certificate); require(valid, "Media identity does not match paired device");
            security = std::make_unique<SecureRTP>(dtls, false);
            receiver = std::make_unique<RTPReceiver>(*security, channel == MIOS_AUDIO, channel == MIOS_VIDEO);
            require(WSAEventSelect(datagram, udpReady.get(), FD_READ | FD_CLOSE) == 0, "Watch authenticated media failed");
        }
        if (requested == MIOS_VIDEO) {
            readWake.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
            writeWake.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
            require(readWake.get() && writeWake.get(), "Create video socket notifications failed");
        }
        OPENSSL_cleanse(credentials.data(), credentials.size()); responseTimeout = 0;
    } catch (...) { cleanup(); throw; }
}

void Transport::requestKeyframe(uint64_t now, bool idle) {
    uint64_t request = MIOS_CONSUMER_KEYFRAME;
    write(&request, sizeof request);
    keyframeRetry.requested(now, idle);
    receiver->lostKeyframe = false;
}

bool Transport::next() {
    unsigned packets = 0;
    std::optional<uint64_t> partialVideo;
    uint64_t partialDeadline = 0;
    for (;;) {
        bool periodic = (++packets & 15) == 0;
        if (!receiver || packets == 1 || periodic)
            require(WaitForSingleObject(stop, 0) != WAIT_OBJECT_0, "Connection cancelled");
        if (ended) return false;
        if (periodic) {
            if (activity && WaitForSingleObject(activity, 0) == WAIT_OBJECT_0) onActivity();
            if (completion && (WaitForSingleObject(completion, 0) == WAIT_OBJECT_0 ||
                (completionDeadline && GetTickCount64() >= completionDeadline))) onCompletion();
        }
        if (receiver) {
            std::array<unsigned char, 1500> packet;
            int length = recv(datagram, reinterpret_cast<char *>(packet.data()), static_cast<int>(packet.size()), 0);
            if (length > 0) {
                if (receiver->receive(packet.data(), length)) {
                    if (channel == MIOS_VIDEO) {
                        require(receiver->hasExternalStorage(), "Wi-Fi video arrived before packet storage was configured");
                        MIOSWireFrame frame; std::memcpy(&frame, receiver->data(), sizeof frame);
                        bool sequenceGap = lastVideo != UINT64_MAX && frame.sequence != lastVideo + 1;
                        if (receiver->lost || sequenceGap) needKeyframe = true;
                        lastVideo = frame.sequence;
                        if (TraceLoggingProviderEnabled(trace, 5, 0))
                            TraceLoggingWrite(trace, "VideoAccessUnit", TraceLoggingLevel(5), TraceLoggingUInt64(frame.sequence, "source_sequence"),
                                TraceLoggingUInt32(frame.bytes, "bytes"), TraceLoggingUInt32(frame.keyframe, "keyframe"),
                                TraceLoggingUInt8(needKeyframe, "recovery_required"), TraceLoggingUInt64(clockNS(), "client_ns"));
                        if (needKeyframe && !frame.keyframe) {
                            uint64_t now = GetTickCount64();
                            if (keyframeRetry.due(now, receiver->lostKeyframe || sequenceGap)) requestKeyframe(now);
                            continue;
                        }
                        bool boundary = needKeyframe && delivered != 0;
                        if (needKeyframe) {
                            needKeyframe = false; keyframeRetry.reset();
                            receiver->lost = receiver->lostKeyframe = false;
                        }
                        frame.sequence = delivered++;
                        pending.resize(boundary ? sizeof frame * 2 : sizeof frame);
                        if (boundary) {
                            MIOSWireFrame reset{}; reset.magic = MIOS_BOUNDARY_MAGIC; reset.sequence = frame.sequence;
                            std::memcpy(pending.data(), &reset, sizeof reset);
                        }
                        std::memcpy(pending.data() + pending.size() - sizeof frame, &frame, sizeof frame);
                    } else {
                        // Includes every fragment of an incomplete block, even fragments that arrived.
                        audioSequenceGap = haveAudioPacket ? static_cast<uint16_t>(receiver->firstPacket - nextAudioPacket) : 0;
                        nextAudioPacket = static_cast<uint16_t>(receiver->firstPacket + receiver->fragments());
                        haveAudioPacket = true;
                        pending.swap(receiver->frame);
                    }
                    offset = 0; return true;
                }
                continue;
            }
            require(length < 0 && WSAGetLastError() == WSAEWOULDBLOCK, "Read authenticated media failed");
            if (channel == MIOS_VIDEO) {
                auto incomplete = receiver->incompleteSequence();
                if (incomplete != partialVideo) {
                    partialVideo = incomplete;
                    partialDeadline = incomplete ? GetTickCount64() + KeyframeRetry::interval : 0;
                }
            }
            bool buffered;
            { std::lock_guard lock(tlsMutex); buffered = SSL_pending(session) != 0; }
            if (!buffered) {
                HANDLE waits[6] = {stop, ready.get(), udpReady.get()}; DWORD count = 3, a = MAXDWORD, c = MAXDWORD;
                if (readWake.get()) waits[count++] = readWake.get();
                if (activity) { a = count; waits[count++] = activity; }
                if (completion) { c = count; waits[count++] = completion; }
                DWORD timeout = responseTimeout ? responseTimeout : INFINITE;
                uint64_t retryDeadline = keyframeRetry.idleDeadline();
                if (completionDeadline || retryDeadline || partialDeadline) {
                    uint64_t now = GetTickCount64();
                    if (completionDeadline) timeout = std::min(timeout, static_cast<DWORD>(completionDeadline > now ? completionDeadline - now : 0));
                    if (retryDeadline) timeout = std::min(timeout, static_cast<DWORD>(retryDeadline > now ? retryDeadline - now : 0));
                    if (partialDeadline) timeout = std::min(timeout, static_cast<DWORD>(partialDeadline > now ? partialDeadline - now : 0));
                }
                DWORD event = WaitForMultipleObjects(count, waits, FALSE, timeout);
                if (event == WAIT_OBJECT_0) throw std::runtime_error("Connection cancelled");
                if (event == WAIT_OBJECT_0 + a) { onActivity(); continue; }
                if (event == WAIT_OBJECT_0 + c) { onCompletion(); continue; }
                if (event == WAIT_TIMEOUT) {
                    uint64_t now = GetTickCount64();
                    if (completionDeadline && now >= completionDeadline) onCompletion();
                    else if ((retryDeadline && now >= retryDeadline) || (partialDeadline && now >= partialDeadline)) {
                        if (partialDeadline && now >= partialDeadline) partialDeadline = 0;
                        if (keyframeRetry.due(now)) requestKeyframe(now, true);
                    }
                    else if (responseTimeout && timeout == responseTimeout) throw std::runtime_error("Device response timed out");
                    continue;
                }
                if (event == WAIT_OBJECT_0 + 2) {
                    WSANETWORKEVENTS events{};
                    require(WSAEnumNetworkEvents(datagram, udpReady.get(), &events) == 0, "Read media readiness failed");
                    continue;
                }
                if (event == WAIT_OBJECT_0 + 1) {
                    if (!(socketEvents(true) & (FD_READ | FD_CLOSE))) continue;
                } else require(readWake.get() && event == WAIT_OBJECT_0 + 3, "Wait for authenticated media failed");
                // A forwarded wake can be stale or refer only to write capacity.
                std::lock_guard lock(tlsMutex);
                unsigned char byte;
                ERR_clear_error();
                int result = SSL_peek(session, &byte, 1);
                if (result <= 0 && SSL_get_error(session, result) == SSL_ERROR_WANT_READ) continue;
            }
        }
        MIOSRecord record{}; rawRead(&record, sizeof record);
        require(record.size <= 16384 && record.type >= MIOS_DATA && record.type <= MIOS_EXIT, "Invalid native service record");
        offset = 0;
        if (record.type == MIOS_DATA) {
            if (!record.size) continue;
            require(!receiver || !receiver->hasExternalStorage(), "Unexpected TLS payload in Wi-Fi video stream");
            pending.clear(); recordRemaining = record.size;
            return true;
        }
        if (record.type == MIOS_EXIT) {
            require(record.size == sizeof exitCode, "Invalid native service exit record");
            rawRead(&exitCode, sizeof exitCode); ended = true; pending.clear(); return false;
        }
        pending.resize(record.size);
        if (record.size) rawRead(pending.data(), record.size);
        for (unsigned char byte : pending) {
            if (byte == '\n') { status(statusLine); statusLine.clear(); }
            else { require(statusLine.size() < 65536, "Oversized native service status"); statusLine += static_cast<char>(byte); }
        }
        pending.clear();
    }
}

void Transport::setVideoStorage(std::function<unsigned char *(unsigned)> storage) {
    require(channel == MIOS_VIDEO && receiver && !recordRemaining && offset == pending.size(), "Configure Wi-Fi video packet storage");
    receiver->setStorage(std::move(storage));
}

bool Transport::read(void *data, DWORD size, bool allowEnd) {
    auto *bytes = static_cast<unsigned char *>(data); DWORD used = 0;
    while (used < size) {
        if (!recordRemaining && offset == pending.size() && !next()) {
            if (!used && allowEnd) return false;
            throw std::runtime_error("Native stream ended inside a message");
        }
        if (recordRemaining) {
            DWORD count = (std::min)(size - used, recordRemaining);
            rawRead(bytes + used, count); recordRemaining -= count; used += count;
            continue;
        }
        size_t count = std::min(size_t(size - used), pending.size() - offset);
        std::memcpy(bytes + used, pending.data() + offset, count); offset += count; used += static_cast<DWORD>(count);
    }
    return true;
}
void Transport::write(const void *data, DWORD size) {
    std::lock_guard lock(writes); auto *bytes = static_cast<const unsigned char *>(data);
    while (size) {
        DWORD count = (std::min)(size, DWORD(16384));
        MIOSRecord header{MIOS_DATA, count};
        std::memcpy(writeRecord.data(), &header, sizeof header);
        std::memcpy(writeRecord.data() + sizeof header, bytes, count);
        rawWrite(writeRecord.data(), static_cast<unsigned>(sizeof header) + count);
        bytes += count; size -= count;
    }
}
void Transport::finishInput() { std::lock_guard lock(writes); MIOSRecord end{4, 0}; rawWrite(&end, sizeof end); }
int Transport::datagramReceiveCapacity() const {
    int bytes = 0, size = sizeof bytes;
    if (datagram != INVALID_SOCKET &&
        getsockopt(datagram, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char *>(&bytes), &size) == SOCKET_ERROR) return -1;
    return bytes;
}
DWORD Transport::wait() {
    while (!ended) {
        offset = pending.size();
        if (recordRemaining) {
            std::array<unsigned char, 16384> discarded;
            rawRead(discarded.data(), std::exchange(recordRemaining, 0));
        }
        if (!next()) break;
    }
    return exitCode;
}
void Transport::forget(const Connection &connection, bool usb, HANDLE cancellation) {
    Transport revoke(connection, usb, MIOS_REVOKE, cancellation, [](const std::string &) {});
    X509 *certificate = SSL_get1_peer_certificate(revoke.session);
    unsigned char peer[32];
    bool valid = miosFingerprint(certificate, peer);
    X509_free(certificate);
    require(valid, "Read device identity to revoke pairing");
    std::wstring name = pairedDeviceName(peer);
    auto path = applicationDirectory() / name;
    if (!DeleteFileW(path.c_str()))
        require(GetLastError() == ERROR_FILE_NOT_FOUND, "Forget device credentials failed");
}
