#include "../common/tls.h"
#include "../common/rtp.h"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
using SOCKET = int;
static void closesocket(int socket) { close(socket); }
#endif
#include <thread>
#include <cstdio>

static void check(bool valid) { if (!valid) throw std::runtime_error("DTLS-SRTP contract failed"); }

int main() {
    SSL_CTX *server = nullptr, *client = nullptr;
    SSL *a = nullptr, *b = nullptr;
    SOCKET sa = static_cast<SOCKET>(-1), sb = static_cast<SOCKET>(-1);
    try {
#ifdef _WIN32
        WSADATA data; check(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#endif
        check(srtp_init() == srtp_err_status_ok);
        BIO *identity = miosNewIdentity(); check(identity != nullptr); char *pem = nullptr; long size = BIO_get_mem_data(identity, &pem);
        server = miosDatagramContext(1); client = miosDatagramContext(0);
        check(server && client && miosIdentity(server, pem, static_cast<int>(size)) && miosIdentity(client, pem, static_cast<int>(size)));
        BIO_free(identity);
        sa = socket(AF_INET, SOCK_DGRAM, 0); sb = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in aa{}, bb{}; aa.sin_family = bb.sin_family = AF_INET; aa.sin_addr.s_addr = bb.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        check(bind(sa, reinterpret_cast<sockaddr *>(&aa), sizeof aa) == 0 && bind(sb, reinterpret_cast<sockaddr *>(&bb), sizeof bb) == 0);
#ifdef _WIN32
        int length = sizeof aa; DWORD timeout = 1500;
#else
        socklen_t length = sizeof aa; timeval timeout{1, 500000};
#endif
        check(getsockname(sa, reinterpret_cast<sockaddr *>(&aa), &length) == 0 && getsockname(sb, reinterpret_cast<sockaddr *>(&bb), &length) == 0);
        check(connect(sa, reinterpret_cast<sockaddr *>(&bb), sizeof bb) == 0 && connect(sb, reinterpret_cast<sockaddr *>(&aa), sizeof aa) == 0);
        setsockopt(sa, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof timeout);
        setsockopt(sb, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof timeout);
        a = SSL_new(server); b = SSL_new(client); check(a && b);
        BIO *ba = BIO_new_dgram(static_cast<int>(sa), BIO_NOCLOSE), *bbio = BIO_new_dgram(static_cast<int>(sb), BIO_NOCLOSE); check(ba && bbio);
        BIO_ctrl(ba, BIO_CTRL_DGRAM_SET_CONNECTED, 0, &bb); BIO_ctrl(bbio, BIO_CTRL_DGRAM_SET_CONNECTED, 0, &aa);
        SSL_set_bio(a, ba, ba); SSL_set_bio(b, bbio, bbio); SSL_set_mtu(a, 1200); SSL_set_mtu(b, 1200);
        int accepted = 0;
        std::thread listener([&] { accepted = SSL_accept(a); });
        int connected = SSL_connect(b); listener.join(); check(accepted == 1 && connected == 1);
        SecureRTP sender(a, true), receiver(b, false);
        RTPSender rtp(sender);
        for (unsigned codec : {MIOS_CODEC_H264, MIOS_CODEC_HEVC}) {
            RTPReceiver assembly(receiver, false);
            for (uint64_t sequence = 0; sequence < 3; ++sequence) {
                std::vector<unsigned char> source(4500, 0x55); source[0] = source[1] = source[2] = 0; source[3] = 1;
                source[4] = codec == MIOS_CODEC_HEVC ? 0x26 : 0x65;
                if (codec == MIOS_CODEC_HEVC) source[5] = 1;
                MIOSWireFrame frame{}; frame.magic = MIOS_FRAME_MAGIC; frame.sequence = sequence; frame.bytes = static_cast<uint32_t>(source.size()); frame.codec = codec;
                frame.width = frame.visible_width = 1620; frame.height = frame.visible_height = 2160; frame.nominal_fps = 60;
                std::vector<std::vector<unsigned char>> packets;
                check(rtp.send(&frame, sizeof frame, source.data(), frame.bytes, codec, 0, [&](const void *p, int n) {
                    const auto *bytes = static_cast<const unsigned char *>(p); packets.emplace_back(bytes, bytes + n); return true;
                }));
                bool complete = false;
                for (size_t i = packets.size(); i-- > 0;) {
                    if (sequence == 1 && i == 1) continue;
                    auto tampered = packets[i]; tampered.back() ^= 1;
                    check(!assembly.receive(tampered.data(), static_cast<int>(tampered.size())));
                    auto packet = packets[i];
                    complete = assembly.receive(packet.data(), static_cast<int>(packet.size())) || complete;
                    packet = packets[i]; check(!assembly.receive(packet.data(), static_cast<int>(packet.size())));
                }
                check(complete == (sequence != 1));
                if (complete) check(assembly.frame.size() == sizeof frame + source.size() && !std::memcmp(assembly.frame.data() + sizeof frame, source.data(), source.size()));
                if (sequence == 2) check(assembly.lost);
            }
        }
        puts("Real DTLS-SRTP handshake, H264/HEVC reconstruction, reordering, authentication, replay and loss contracts passed");
        SSL_free(a); SSL_free(b); SSL_CTX_free(server); SSL_CTX_free(client); closesocket(sa); closesocket(sb);
        return 0;
    } catch (const std::exception &error) {
        fprintf(stderr, "%s\n", error.what()); SSL_free(a); SSL_free(b); SSL_CTX_free(server); SSL_CTX_free(client);
        if (sa != static_cast<SOCKET>(-1)) closesocket(sa);
        if (sb != static_cast<SOCKET>(-1)) closesocket(sb);
        return 1;
    }
}
