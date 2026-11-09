#include "usb.h"
#include "../common/tls.h"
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
    std::string xml(bytes.begin(), bytes.end());
    const std::string doctype = "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">";
    auto dtd = xml.find(doctype);
    if (dtd != std::string::npos) xml.erase(dtd, doctype.size());
    bytes.assign(xml.begin(), xml.end());
    Microsoft::WRL::ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size())));
    Microsoft::WRL::ComPtr<IXmlReader> reader;
    if (!stream || FAILED(CreateXmlReader(IID_PPV_ARGS(&reader), nullptr)) ||
        FAILED(reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit)) || FAILED(reader->SetInput(stream.Get())))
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

static SOCKET muxSocket() {
    SOCKET value = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    socketCheck(value != INVALID_SOCKET, "Create USBMux socket");
    DWORD timeout = 4000;
    setsockopt(value, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof timeout);
    setsockopt(value, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&timeout), sizeof timeout);
    sockaddr_in endpoint{}; endpoint.sin_family = AF_INET; endpoint.sin_port = htons(27015); endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(value, reinterpret_cast<sockaddr *>(&endpoint), sizeof endpoint)) {
        closesocket(value);
        throw std::runtime_error("Apple USB service is unavailable. Install official Apple Devices or Apple Mobile Device Support from Apple; Wi-Fi works independently.");
    }
    return value;
}

SOCKET connectUSB(HANDLE cancellation) {
    SOCKET discovery = muxSocket(), remote = INVALID_SOCKET;
    try {
        request(discovery, "<key>MessageType</key><string>Listen</string>");
        if (message(discovery)[L"Number"] != L"0") throw std::runtime_error("Apple USB discovery was rejected");
        std::wstring device;
        for (;;) {
            if (WaitForSingleObject(cancellation, 0) == WAIT_OBJECT_0) throw std::runtime_error("Connection cancelled");
            auto attached = message(discovery);
            if (attached[L"MessageType"] == L"Attached" && attached[L"ConnectionType"] == L"USB") { device = attached[L"DeviceID"]; break; }
        }
        if (device.empty() || device.find_first_not_of(L"0123456789") != std::wstring::npos) throw std::runtime_error("Invalid USB device ID");
        remote = muxSocket();
        request(remote, "<key>MessageType</key><string>Connect</string><key>DeviceID</key><integer>" +
            std::to_string(std::stoul(device)) + "</integer><key>PortNumber</key><integer>" + std::to_string(htons(MIOS_SERVICE_PORT)) + "</integer>");
        auto result = message(remote)[L"Number"];
        if (result != L"0") throw std::runtime_error("The USB device has no available mios service. Install mios-roothide.deb, unlock the device and check its jailbreak is active.");
        closesocket(discovery);
        return remote;
    } catch (...) { closesocket(discovery); if (remote != INVALID_SOCKET) closesocket(remote); throw; }
}
