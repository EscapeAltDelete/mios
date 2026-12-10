#include "usb.h"
#include "../common/tls.h"
#include <ws2tcpip.h>
#include <xmllite.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <stdexcept>
#include <string_view>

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

static std::wstring message(SOCKET socket, std::vector<uint32_t> *devices = nullptr) {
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
    std::wstring key, element, number, device, transport;
    bool deviceList = false;
    XmlNodeType type;
    HRESULT result;
    while ((result = reader->Read(&type)) == S_OK) {
        const wchar_t *text = nullptr; UINT length = 0;
        UINT depth = 0;
        if (FAILED(reader->GetDepth(&depth))) throw std::runtime_error("Invalid USB property depth");
        if (type == XmlNodeType_Element || type == XmlNodeType_EndElement) {
            if (FAILED(reader->GetLocalName(&text, &length))) throw std::runtime_error("Invalid USB property name");
            if (type == XmlNodeType_Element) {
                element.assign(text, length);
                if (element == L"key") key.clear();
                if (devices && depth == 2 && element == L"array" && key == L"DeviceList") deviceList = true;
            } else if (devices && deviceList && depth == 3 && std::wstring_view(text, length) == L"dict") {
                if (transport == L"USB") {
                    if (device.empty() || device.find_first_not_of(L"0123456789") != std::wstring::npos)
                        throw std::runtime_error("Invalid USB device ID");
                    uint64_t id = std::stoull(device);
                    if (!id || id > UINT32_MAX) throw std::runtime_error("Invalid USB device ID");
                    devices->push_back(static_cast<uint32_t>(id));
                }
                device.clear(); transport.clear();
            }
        } else if (type == XmlNodeType_Text) {
            if (FAILED(reader->GetValue(&text, &length))) throw std::runtime_error("Invalid USB property value");
            if (element == L"key") key.append(text, length);
            else if (depth == 3 && key == L"Number" && element == L"integer") number.append(text, length);
            else if (devices && deviceList && (depth == 5 || depth == 6)) {
                if (key == L"DeviceID" && element == L"integer") device.assign(text, length);
                if (key == L"ConnectionType" && element == L"string") transport.assign(text, length);
            }
        }
    }
    if (FAILED(result)) throw std::runtime_error("Malformed USB mux properties");
    if (devices && !deviceList) throw std::runtime_error("Apple USB device listing failed");
    return number;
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

std::vector<uint32_t> listUSBDevices() {
    SOCKET socket = muxSocket();
    std::vector<uint32_t> devices;
    try {
        request(socket, "<key>MessageType</key><string>ListDevices</string>");
        message(socket, &devices);
    } catch (...) { closesocket(socket); throw; }
    closesocket(socket);
    std::sort(devices.begin(), devices.end());
    devices.erase(std::unique(devices.begin(), devices.end()), devices.end());
    return devices;
}

SOCKET connectUSB(uint32_t device, HANDLE cancellation) {
    if (WaitForSingleObject(cancellation, 0) == WAIT_OBJECT_0) throw std::runtime_error("Connection cancelled");
    if (!device) throw std::runtime_error("Select a USB device before connecting");
    SOCKET remote = muxSocket();
    try {
        request(remote, "<key>MessageType</key><string>Connect</string><key>DeviceID</key><integer>" +
            std::to_string(device) + "</integer><key>PortNumber</key><integer>" + std::to_string(htons(MIOS_SERVICE_PORT)) + "</integer>");
        if (message(remote) != L"0") throw std::runtime_error("The selected USB device is unavailable. Unlock it, check mios is installed, and refresh the USB list.");
        return remote;
    } catch (...) { closesocket(remote); throw; }
}
