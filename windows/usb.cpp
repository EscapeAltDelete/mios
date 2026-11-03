#include "usb.h"
#include <ws2tcpip.h>
#include <xmllite.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <map>
#include <stdexcept>

static void socketCheck(bool valid, const char *operation) {
    if (!valid) throw std::runtime_error(std::string(operation) + ": socket error " + std::to_string(WSAGetLastError()));
}

static void sendBytes(SOCKET socket, const void *data, int length) {
    const char *bytes = static_cast<const char *>(data);
    while (length) {
        int count = send(socket, bytes, length, 0);
        socketCheck(count > 0, "Write USB mux");
        bytes += count; length -= count;
    }
}

static void readBytes(SOCKET socket, void *data, int length) {
    char *bytes = static_cast<char *>(data);
    while (length) {
        int count = recv(socket, bytes, length, 0);
        socketCheck(count > 0, "Read USB mux");
        bytes += count; length -= count;
    }
}

static void request(SOCKET socket, const std::string &fields) {
    const std::string xml = "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>ClientVersionString</key><string>mios</string><key>ProgName</key><string>mios</string>"
        "<key>kLibUSBMuxVersion</key><integer>3</integer>" + fields + "</dict></plist>";
    uint32_t header[] = {static_cast<uint32_t>(16 + xml.size()), 1, 8, 1};
    sendBytes(socket, header, sizeof header); sendBytes(socket, xml.data(), static_cast<int>(xml.size()));
}

static std::map<std::wstring, std::wstring> message(SOCKET socket) {
    uint32_t header[4]; readBytes(socket, header, sizeof header);
    if (header[0] < 16 || header[0] > 1048576 || header[1] != 1 || header[2] != 8) throw std::runtime_error("Invalid USB mux message");
    std::vector<BYTE> bytes(header[0] - 16); readBytes(socket, bytes.data(), static_cast<int>(bytes.size()));
    Microsoft::WRL::ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size())));
    Microsoft::WRL::ComPtr<IXmlReader> reader;
    if (!stream || FAILED(CreateXmlReader(IID_PPV_ARGS(&reader), nullptr)) ||
        FAILED(reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Parse)) || FAILED(reader->SetInput(stream.Get())))
        throw std::runtime_error("Initialize USB property reader failed");
    std::map<std::wstring, std::wstring> values;
    std::wstring key, element;
    XmlNodeType type;
    HRESULT result;
    while ((result = reader->Read(&type)) == S_OK) {
        const wchar_t *text = nullptr; UINT length = 0;
        if (type == XmlNodeType_Element) {
            if (FAILED(reader->GetLocalName(&text, &length))) throw std::runtime_error("Invalid USB property name");
            element.assign(text, length);
        } else if (type == XmlNodeType_Text) {
            if (FAILED(reader->GetValue(&text, &length))) throw std::runtime_error("Invalid USB property value");
            if (element == L"key") { key.assign(text, length); values[key].clear(); }
            else if ((element == L"string" || element == L"integer") && !key.empty()) { values[key].append(text, length); }
        }
    }
    if (FAILED(result)) throw std::runtime_error("Malformed USB mux properties");
    return values;
}

SOCKET USB::own(SOCKET socket) {
    socketCheck(socket != INVALID_SOCKET, "Create USB socket");
    std::lock_guard lock(mutex);
    sockets.push_back(socket);
    if (WaitForSingleObject(cancellation, 0) == WAIT_OBJECT_0 || WaitForSingleObject(finished.get(), 0) == WAIT_OBJECT_0)
        shutdown(socket, SD_BOTH);
    return socket;
}

SOCKET USB::mux() {
    SOCKET socket = own(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    sockaddr_in endpoint{}; endpoint.sin_family = AF_INET; endpoint.sin_port = htons(27015); endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socketCheck(connect(socket, reinterpret_cast<sockaddr *>(&endpoint), sizeof endpoint) == 0, "Connect Apple USB service");
    if (WaitForSingleObject(cancellation, 0) == WAIT_OBJECT_0) throw std::runtime_error("Connection cancelled");
    return socket;
}

USB::USB(HANDLE stop, std::function<void(const std::string &)> failure):cancellation(stop),finished(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
    if (!finished.get()) throw std::runtime_error("Create USB cancellation event failed");
    monitor = std::thread([this] {
        HANDLE waits[] = {cancellation, finished.get()};
        WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        std::lock_guard lock(mutex);
        for (SOCKET socket : sockets) shutdown(socket, SD_BOTH);
    });
    try {
        SOCKET discovery = mux();
        request(discovery, "<key>MessageType</key><string>Listen</string>");
        auto response = message(discovery);
        if (response[L"Number"] != L"0") throw std::runtime_error("Apple USB discovery was rejected");
        std::wstring device;
        for (;;) {
            auto attached = message(discovery);
            if (attached[L"MessageType"] == L"Attached" && attached[L"ConnectionType"] == L"USB") { device = attached[L"DeviceID"]; break; }
        }
        if (device.empty() || device.find_first_not_of(L"0123456789") != std::wstring::npos) throw std::runtime_error("Invalid USB device ID");
        SOCKET remote = mux();
        request(remote, "<key>MessageType</key><string>Connect</string><key>DeviceID</key><integer>" +
            std::to_string(std::stoul(device)) + "</integer><key>PortNumber</key><integer>" + std::to_string(htons(22)) + "</integer>");
        auto result = message(remote)[L"Number"];
        if (result != L"0") throw std::runtime_error("The USB device rejected SSH: mux status " + std::to_string(std::stoul(result)));
        SOCKET listener = own(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        sockaddr_in endpoint{}; endpoint.sin_family = AF_INET; endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socketCheck(bind(listener, reinterpret_cast<sockaddr *>(&endpoint), sizeof endpoint) == 0 && listen(listener, 1) == 0, "Open local USB bridge");
        int size = sizeof endpoint;
        socketCheck(getsockname(listener, reinterpret_cast<sockaddr *>(&endpoint), &size) == 0, "Read USB bridge endpoint");
        port = ntohs(endpoint.sin_port);
        bridge = std::thread([this, listener, remote, failed = std::move(failure)] {
            try {
                WSAEVENT ready = WSACreateEvent();
                if (ready == WSA_INVALID_EVENT) throw std::runtime_error("Create USB accept event failed");
                Handle accepted(ready);
                socketCheck(WSAEventSelect(listener, ready, FD_ACCEPT | FD_CLOSE) == 0, "Watch USB bridge connection");
                HANDLE waits[] = {ready, cancellation, finished.get()};
                if (WaitForMultipleObjects(3, waits, FALSE, INFINITE) != WAIT_OBJECT_0) return;
                SOCKET local = own(accept(listener, nullptr, nullptr));
                socketCheck(WSAEventSelect(local, nullptr, 0) == 0, "Detach USB accept notification");
                u_long blocking = 0;
                socketCheck(ioctlsocket(local, FIONBIO, &blocking) == 0, "Set USB stream socket mode");
                auto relay = [this](SOCKET from, SOCKET to) {
                    char bytes[65536]; int count;
                    while ((count = recv(from, bytes, sizeof bytes, 0)) > 0) sendBytes(to, bytes, count);
                    int error = count == SOCKET_ERROR ? WSAGetLastError() : 0;
                    if (error && WaitForSingleObject(cancellation, 0) != WAIT_OBJECT_0 && WaitForSingleObject(finished.get(), 0) != WAIT_OBJECT_0)
                        throw std::runtime_error("Read USB stream: socket error " + std::to_string(error));
                    shutdown(to, SD_SEND);
                };
                std::thread upload([&, local, remote] { try { relay(local, remote); } catch (const std::exception &e) { failed(e.what()); shutdown(remote, SD_BOTH); shutdown(local, SD_BOTH); } });
                try { relay(remote, local); } catch (const std::exception &e) { failed(e.what()); shutdown(remote, SD_BOTH); shutdown(local, SD_BOTH); }
                upload.join();
            } catch (const std::exception &e) { if (WaitForSingleObject(finished.get(), 0) != WAIT_OBJECT_0 && WaitForSingleObject(cancellation, 0) != WAIT_OBJECT_0) failed(e.what()); }
        });
    } catch (...) { close(); throw; }
}

void USB::close() {
    SetEvent(finished.get());
    if (monitor.joinable()) monitor.join();
    if (bridge.joinable()) bridge.join();
    for (SOCKET socket : sockets) closesocket(socket);
    sockets.clear();
}
USB::~USB() { close(); }
