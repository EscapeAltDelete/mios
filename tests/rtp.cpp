#include "../common/tls.h"
#include "../common/rtp.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <thread>
#include <cstdio>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
extern "C" {
#include <libavcodec/avcodec.h>
}
#include <psapi.h>
#include "../windows/transport.h"
#include "../windows/trace.h"

static void check(bool valid, const char *operation = "DTLS-SRTP contract failed") { if (!valid) throw std::runtime_error(operation); }

TRACELOGGING_DEFINE_PROVIDER(trace, "mios.transport.acceptance", (0x6f663886, 0xc162, 0x4e29, 0xbd, 0x96, 0xa2, 0xe9, 0x8e, 0x36, 0x5e, 0xf3));
const std::filesystem::path &applicationDirectory() { throw std::runtime_error("Recovery fixture cannot use stored credentials"); }
Transport::Transport(HANDLE cancellation): stop(cancellation), channel(MIOS_VIDEO) {}

struct TransportRecoveryFixture {
    static void run(RTPSender &sender, SSL *datagramTLS, SOCKET source, SOCKET &destination) {
        std::unique_ptr<BIO, decltype(&BIO_free)> identity(miosNewIdentity(), BIO_free);
        std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> server(miosContext(1), SSL_CTX_free), client(miosContext(0), SSL_CTX_free);
        char *pem = nullptr;
        check(identity && server && client);
        auto identitySize = static_cast<int>(BIO_get_mem_data(identity.get(), &pem));
        check(identitySize > 0 && miosIdentity(server.get(), pem, identitySize) && miosIdentity(client.get(), pem, identitySize));
        std::unique_ptr<SSL, decltype(&SSL_free)> peer(SSL_new(server.get()), SSL_free), local(SSL_new(client.get()), SSL_free);
        BIO *left = nullptr, *right = nullptr;
        check(peer && local && BIO_new_bio_pair(&left, 0, &right, 0) == 1);
        SSL_set_bio(peer.get(), left, left); SSL_set_bio(local.get(), right, right);
        SSL_set_accept_state(peer.get()); SSL_set_connect_state(local.get());
        for (unsigned i = 0; i < 32 && (!SSL_is_init_finished(peer.get()) || !SSL_is_init_finished(local.get())); ++i)
            for (auto *endpoint : {local.get(), peer.get()}) {
                if (SSL_is_init_finished(endpoint)) continue;
                int result = SSL_do_handshake(endpoint);
                check(result == 1 || SSL_get_error(endpoint, result) == SSL_ERROR_WANT_READ, "Loopback control handshake");
            }
        check(SSL_is_init_finished(peer.get()) && SSL_is_init_finished(local.get()), "Loopback TLS did not authenticate");
        char serverCode[40]{}, clientCode[40]{};
        check(miosPairCode(peer.get(), serverCode) && miosPairCode(local.get(), clientCode) &&
            !std::strcmp(serverCode, clientCode), "Pairing verification codes must match on the authenticated session");

        Handle stop(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        check(stop.get() != nullptr);
        Transport stream(stop.get());
        stream.session = local.release();
        stream.ready.reset(WSACreateEvent()); stream.udpReady.reset(WSACreateEvent());
        stream.readWake.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        stream.writeWake.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        check(stream.readWake.get() && stream.writeWake.get());
        // Force each waiter to consume the other direction's notification.
        stream.socket = std::exchange(destination, INVALID_SOCKET);
        check(WSAEventSelect(stream.socket, stream.ready.get(), FD_READ) == 0);
        for (bool reader : {false, true}) {
            stream.writerWantsRead = reader;
            check(send(source, "x", 1, 0) == 1);
            check(WaitForSingleObject(stream.ready.get(), 500) == WAIT_OBJECT_0);
            check((stream.socketEvents(reader) & FD_READ) != 0);
            check(WaitForSingleObject(reader ? stream.writeWake.get() : stream.readWake.get(), 0) == WAIT_OBJECT_0);
            char byte;
            check(recv(stream.socket, &byte, 1, 0) == 1 && byte == 'x');
        }
        stream.writerWantsRead = false;
        stream.datagram = std::exchange(stream.socket, INVALID_SOCKET);
        stream.ready.reset(WSACreateEvent());
        check(stream.ready.get() && stream.udpReady.get() &&
            WSAEventSelect(stream.datagram, stream.udpReady.get(), FD_READ | FD_CLOSE) == 0);
        stream.security = std::make_unique<SecureRTP>(datagramTLS, false);
        stream.receiver = std::make_unique<RTPReceiver>(*stream.security, false);
        std::vector<unsigned char> storage;
        stream.setVideoStorage([&](unsigned size) { storage.resize(size); return storage.data(); });
        auto emit = [&](uint64_t seq, bool key, bool omitFragment = false, std::vector<unsigned char> *held = nullptr) {
            std::vector<unsigned char> payload(3500, 0x55);
            payload[0] = payload[1] = payload[2] = 0; payload[3] = 1; payload[4] = key ? 0x65 : 0x41;
            MIOSWireFrame frame{};
            frame.magic = MIOS_FRAME_MAGIC; frame.bytes = static_cast<uint32_t>(payload.size());
            frame.sequence = seq; frame.codec = MIOS_CODEC_H264; frame.keyframe = key;
            unsigned fragments = 0;
            check(sender.send(&frame, sizeof frame, payload.data(), frame.bytes, frame.codec, 0,
                [&](const void *bytes, int size) {
                    if (++fragments == 2 && omitFragment) {
                        if (held) {
                            const auto *packet = static_cast<const unsigned char *>(bytes);
                            held->assign(packet, packet + size);
                        }
                        return true;
                    }
                    return send(source, static_cast<const char *>(bytes), size, 0) == size;
                }), "Send generated RTP access unit");
        };
        auto read = [&] {
            MIOSWireFrame frame{};
            check(stream.read(&frame, sizeof frame));
            return frame;
        };
        auto timeout = [&](DWORD ms, const char *expected = "Device response timed out") {
            stream.setTimeout(ms);
            try { read(); } catch (const std::runtime_error &error) {
                check(!std::strcmp(error.what(), expected), error.what());
                return;
            }
            throw std::runtime_error("Unexpected frame during recovery or cancellation");
        };
        auto request = [&](bool expected) {
            MIOSRecord header{};
            int count = SSL_read(peer.get(), &header, sizeof header);
            if (!expected) {
                check(count < 0 && SSL_get_error(peer.get(), count) == SSL_ERROR_WANT_READ, "Excess keyframe request");
                return;
            }
            uint64_t value = 0;
            check(count == static_cast<int>(sizeof header) && header.type == MIOS_DATA && header.size == sizeof value &&
                SSL_read(peer.get(), &value, sizeof value) == static_cast<int>(sizeof value) && value == MIOS_CONSUMER_KEYFRAME,
                "Missing authenticated keyframe request");
        };
        stream.setTimeout(500);
        emit(0, true); check(read().sequence == 0);
        emit(2, false); timeout(12); request(true);
        emit(3, true, true); emit(4, false); timeout(12); request(true);
        emit(6, false); timeout(12); request(false);
        timeout(160); request(true); request(false);
        emit(7, true); check(read().magic == MIOS_BOUNDARY_MAGIC);
        auto first = read(); check(first.sequence == 1 && first.keyframe);
        emit(9, false); timeout(12); request(true);
        emit(11, false); timeout(12); request(true);
        emit(12, true); check(read().magic == MIOS_BOUNDARY_MAGIC);
        check(read().sequence == 2);
        std::vector<unsigned char> late;
        emit(13, false, true, &late);
        timeout(260); request(true); request(false);
        check(send(source, reinterpret_cast<const char *>(late.data()), static_cast<int>(late.size()), 0) ==
            static_cast<int>(late.size()), "Send final fragment after the idle request");
        check(read().sequence == 3, "The idle request must not invalidate a late complete access unit");
        std::jthread cancel([&] { Sleep(15); SetEvent(stop.get()); });
        timeout(500, "Connection cancelled");
        puts("Production transport passed partial loss, whole loss, repeated loss, idle retry, timeout and cancellation");
    }
};

static void recovery(RTPSender &sender, SecureRTP &receiver) {
    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        bool stationary = scenario == 1, wholeKeyframeLost = scenario == 2;
        unsigned resumed = 0, requests = 0;
        RTPReceiver assembly(receiver, false);
        KeyframeRetry retry;
        bool force = false, recovering = false;
        unsigned last = 0;
        for (unsigned sequence = 0; sequence < 20; ++sequence) {
            uint64_t now = sequence * 17;
            bool paused = stationary && sequence >= 4 && sequence < 15;
            if (paused) {
                if (retry.idleDeadline() && now >= retry.idleDeadline()) {
                    retry.requested(now, true);
                    check(!retry.idleDeadline(), "Idle keyframe retry rearmed without an arriving frame");
                    force = true; ++requests;
                }
                continue;
            }
            bool keyframe = !sequence || std::exchange(force, false);
            std::vector<unsigned char> source(3500, 0x55);
            source[0] = source[1] = source[2] = 0; source[3] = 1; source[4] = keyframe ? 0x65 : 0x41;
            MIOSWireFrame frame{};
            frame.magic = MIOS_FRAME_MAGIC; frame.bytes = static_cast<uint32_t>(source.size());
            frame.sequence = sequence; frame.codec = MIOS_CODEC_H264; frame.keyframe = keyframe;
            unsigned fragment = 0;
            bool complete = false;
            check(sender.send(&frame, sizeof frame, source.data(), frame.bytes, frame.codec, 0, [&](const void *bytes, int length) {
                ++fragment;
                if (sequence == 1 || (sequence == 3 && (wholeKeyframeLost || fragment == 2))) return true;
                const auto *first = static_cast<const unsigned char *>(bytes);
                std::vector<unsigned char> packet(first, first + length);
                complete = assembly.receive(packet.data(), length) || complete;
                return true;
            }));
            check(complete == (sequence != 1 && sequence != 3), "Unexpected completion during controlled media loss");
            if (!complete) continue;
            bool sequenceGap = sequence && sequence != last + 1;
            last = sequence;
            if (assembly.lost) recovering = true;
            if (sequence == 4 && !stationary)
                check(assembly.lostKeyframe != wholeKeyframeLost, "Incorrect keyframe loss classification");
            if (recovering && keyframe) {
                resumed = static_cast<unsigned>(now);
                retry.reset();
                check(!retry.idleDeadline() && retry.due(now));
                break;
            }
            if (recovering && retry.due(now, assembly.lostKeyframe || sequenceGap)) {
                retry.requested(now);
                assembly.lostKeyframe = false;
                force = true; ++requests;
            }
        }
        check(requests == 2, "Recovery sent an unexpected number of requests");
        check(resumed == (stationary ? 255u : 85u), "Keyframe recovery exceeded the expected fixture interval");
        std::printf("RTP recovery %s: last-good-to-recovered ms=%u\n",
            stationary ? "stationary source" : wholeKeyframeLost ? "all keyframe packets lost" : "missing keyframe fragment", resumed);
    }
}


static void statistics(const char *name, std::vector<double> values) {
    std::sort(values.begin(), values.end());
    auto percentile = [&](double q) { return values[static_cast<size_t>(std::ceil(q * values.size())) - 1]; };
    std::printf("%s: n=%zu median_ms=%.4f p95_ms=%.4f p99_ms=%.4f worst_ms=%.4f\n",
        name, values.size(), percentile(.5), percentile(.95), percentile(.99), values.back());
}

static void media(SecureRTP &sender, SecureRTP &receiver, const std::filesystem::path &root) {
    std::ifstream stream(root / "stream.mios", std::ios::binary), golden(root / "reference.yuv", std::ios::binary), original(root / "source.yuv", std::ios::binary);
    check(stream.good() && golden.good() && original.good());
    MIOSWireFrame header{}; check(static_cast<bool>(stream.read(reinterpret_cast<char *>(&header), sizeof header)));
    check(header.width >= 2 && header.height >= 2 && header.width <= 4096 && header.height <= 4096 && !(header.width % 2) && !(header.height % 2));
    check(header.codec == MIOS_CODEC_H264 || header.codec == MIOS_CODEC_HEVC);
    unsigned width = header.width, height = header.height, codec = header.codec;
    const AVCodec *implementation = avcodec_find_decoder(codec == MIOS_CODEC_H264 ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC);
    check(implementation != nullptr);
    AVCodecContext *decoder = avcodec_alloc_context3(implementation);
    AVFrame *image = av_frame_alloc(); AVPacket *packet = av_packet_alloc();
    try {
        check(decoder && image && packet);
        decoder->thread_count = 1; decoder->thread_type = 0; decoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
        decoder->pkt_timebase = {1, 1000000000};
        decoder->get_format = [](AVCodecContext *, const AVPixelFormat *formats) {
            for (; *formats != AV_PIX_FMT_NONE; ++formats) if (*formats == AV_PIX_FMT_YUV420P) return *formats;
            return AV_PIX_FMT_NONE;
        };
        check(avcodec_open2(decoder, implementation, nullptr) >= 0, "Open bundled software decoder");
        RTPSender rtp(sender, true); RTPReceiver assembly(receiver, false, true);
        assembly.setStorage([&](unsigned size) {
            check(av_new_packet(packet, static_cast<int>(size)) == 0, "Allocate reference-counted RTP input");
            return packet->data;
        });
        std::array<RTPSender::Datagram, 16> datagrams;
        std::vector<unsigned char> payload, expected(width * height * 3 / 2), source(expected.size());
        std::vector<double> packetize, reassemble, decode;
        uint64_t frames = 0, totalBytes = 0, totalPackets = 0, squareError = 0, recovered = 0;
        using Clock = std::chrono::steady_clock;
        auto milliseconds = [](auto begin, auto end) { return std::chrono::duration<double, std::milli>(end - begin).count(); };
        for (;;) {
            check(header.magic == MIOS_FRAME_MAGIC && header.sequence == frames && header.codec == codec && header.width == width && header.height == height);
            check(header.visible_width == width && header.visible_height == height && header.nominal_fps && header.bytes && header.bytes <= MIOS_MAX_ACCESS_UNIT);
            check(header.color_primaries == 1 && header.transfer_function == 1 && header.ycbcr_matrix == 1 && !header.full_range);
            payload.resize(header.bytes); check(static_cast<bool>(stream.read(reinterpret_cast<char *>(payload.data()), header.bytes)));
            std::vector<std::vector<unsigned char>> packets;
            auto begin = Clock::now();
            size_t previousBatch = datagrams.size();
            check(rtp.send(&header, sizeof header, payload.data(), header.bytes, codec,
                static_cast<uint32_t>(header.presentation_ns / 100000 * 9), datagrams,
                [&](const RTPSender::Datagram *data, const int *lengths, unsigned count) {
                    check(count && count <= datagrams.size());
                    check(previousBatch == datagrams.size() || (count == 1 && (data[0][1] & 127) == videoParityType));
                    for (unsigned i = 0; i < count; ++i)
                        packets.emplace_back(data[i].data(), data[i].data() + lengths[i]);
                    previousBatch = count;
                    return true;
                }));
            auto packed = Clock::now();
            const bool parity = (packets.back()[1] & 127) == videoParityType;
            if (parity) {
                packets.erase(packets.begin() + frames % (packets.size() - 1));
                ++recovered;
            }
            const size_t originals = packets.size() - parity;
            if (frames % 2) for (size_t i = 0; i < originals; i += 8)
                std::reverse(packets.begin() + i, packets.begin() + std::min(i + 8, originals));
            auto receiveBegin = Clock::now();
            unsigned complete = 0;
            for (auto &bytes : packets) complete += assembly.receive(bytes.data(), static_cast<int>(bytes.size())) ? 1u : 0u;
            auto received = Clock::now();
            check(complete == 1 && !assembly.lost && assembly.frame.empty() && assembly.data() == packet->data);
            check(static_cast<size_t>(packet->size) == sizeof header + header.bytes);
            check(!std::memcmp(packet->data, &header, sizeof header) && !std::memcmp(packet->data + sizeof header, payload.data(), payload.size()));
            for (unsigned i = 0; i < AV_INPUT_BUFFER_PADDING_SIZE; ++i)
                check(packet->data[packet->size + i] == 0, "RTP input padding was overwritten");
            packet->data += sizeof header; packet->size = static_cast<int>(header.bytes);
            packet->pts = packet->dts = header.presentation_ns;
            auto decodeBegin = Clock::now();
            check(avcodec_send_packet(decoder, packet) >= 0, "Submit complete generated access unit");
            check(avcodec_receive_frame(decoder, image) == 0, "Software low-delay decoder did not output the current frame");
            auto decoded = Clock::now();
            check(image->format == AV_PIX_FMT_YUV420P && image->width == static_cast<int>(width) && image->height == static_cast<int>(height) && image->pts == header.presentation_ns);
            check(image->color_primaries == AVCOL_PRI_BT709 && image->color_trc == AVCOL_TRC_BT709 && image->colorspace == AVCOL_SPC_BT709 && image->color_range == AVCOL_RANGE_MPEG);
            check(static_cast<bool>(golden.read(reinterpret_cast<char *>(expected.data()), static_cast<std::streamsize>(expected.size()))));
            check(static_cast<bool>(original.read(reinterpret_cast<char *>(source.data()), static_cast<std::streamsize>(source.size()))));
            size_t at = 0;
            for (unsigned plane = 0; plane < 3; ++plane) {
                unsigned columns = width >> (plane ? 1 : 0), rows = height >> (plane ? 1 : 0);
                for (unsigned y = 0; y < rows; ++y) {
                    const auto *row = image->data[plane] + static_cast<size_t>(y) * image->linesize[plane];
                    check(!std::memcmp(row, expected.data() + at, columns), "Decoded pixels differ from the independent reference");
                    for (unsigned x = 0; x < columns; ++x) { int difference = row[x] - source[at + x]; squareError += static_cast<unsigned>(difference * difference); }
                    at += columns;
                }
            }
            av_frame_unref(image); av_packet_unref(packet);
            packetize.push_back(milliseconds(begin, packed)); reassemble.push_back(milliseconds(receiveBegin, received)); decode.push_back(milliseconds(decodeBegin, decoded));
            totalBytes += header.bytes; totalPackets += packets.size(); ++frames;
            if (!stream.read(reinterpret_cast<char *>(&header), sizeof header)) { check(stream.eof() && !stream.gcount()); break; }
        }
        check(frames >= 100 && golden.peek() == std::char_traits<char>::eof() && original.peek() == std::char_traits<char>::eof());
        check(avcodec_send_packet(decoder, nullptr) >= 0 && avcodec_receive_frame(decoder, image) == AVERROR_EOF);
        std::printf("scope=generated_software_media codec=%s frames=%llu packets=%llu encoded_bytes=%llu pixel_mismatches=0 missing_frames=0\n",
            codec == MIOS_CODEC_H264 ? "h264" : "hevc", static_cast<unsigned long long>(frames), static_cast<unsigned long long>(totalPackets), static_cast<unsigned long long>(totalBytes));
        check(recovered > 0, "Generated motion fixture did not exercise parity recovery");
        std::printf("single_packet_losses_recovered=%llu\n", static_cast<unsigned long long>(recovered));
        statistics("in_process_packetize_cpu", packetize); statistics("in_process_reassembly_cpu", reassemble); statistics("software_decode_cpu", decode);
        double samples = static_cast<double>(frames) * width * height * 1.5;
        std::printf("generated_clip_psnr_db=%.4f (software fixture encoding; not device quality)\n", squareError ? 10 * std::log10(255.0 * 255 * samples / static_cast<double>(squareError)) : INFINITY);
    } catch (...) { av_packet_free(&packet); av_frame_free(&image); avcodec_free_context(&decoder); throw; }
    av_packet_free(&packet); av_frame_free(&image); avcodec_free_context(&decoder);
    PROCESS_MEMORY_COUNTERS_EX memory{}; check(GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&memory), sizeof memory) != FALSE);
    std::printf("software_test_process_private_bytes=%llu peak_working_set_bytes=%llu\n", static_cast<unsigned long long>(memory.PrivateUsage), static_cast<unsigned long long>(memory.PeakWorkingSetSize));
}

static void pyroTransport(SecureRTP &sender, SecureRTP &receiver) {
    std::ifstream input("native-runtime/pyrowave.mios", std::ios::binary);
    std::ofstream output("native-runtime/recovered.mios", std::ios::binary);
    RTPSender packets(sender, true);
    RTPReceiver assembly(receiver, false, true);
    for (unsigned seq = 0; seq < 2; ++seq) {
        MIOSWireFrame frame{};
        check(static_cast<bool>(input.read(reinterpret_cast<char *>(&frame), sizeof frame)));
        check(frame.codec == MIOS_CODEC_PYROWAVE && frame.sequence == seq && frame.keyframe && frame.bytes <= MIOS_MAX_ACCESS_UNIT);
        std::vector<unsigned char> bytes(frame.bytes);
        check(static_cast<bool>(input.read(reinterpret_cast<char *>(bytes.data()), frame.bytes)));
        unsigned index = 0, delivered = 0;
        check(packets.send(&frame, sizeof frame, bytes.data(), frame.bytes, frame.codec, 0, [&](const void *p, int length) {
            const auto *data = static_cast<const unsigned char *>(p);
            if (index++ == seq) return true;
            std::vector<unsigned char> copy(data, data + length);
            delivered += assembly.receive(copy.data(), length);
            return true;
        }));
        check(delivered == 1 && !std::memcmp(assembly.data(), &frame, sizeof frame) &&
            !std::memcmp(assembly.data() + sizeof frame, bytes.data(), frame.bytes), "PyroWave FEC reconstruction failed");
        check(static_cast<bool>(output.write(reinterpret_cast<const char *>(assembly.data()), sizeof frame + frame.bytes)));
    }
    output.close();
    check(output.good());
    std::puts("PyroWave: recovered both Metal frames byte-for-byte after one SRTP fragment loss each");
}

int main(int argc, char **argv) {
    SSL_CTX *server = nullptr, *client = nullptr;
    SSL *a = nullptr, *b = nullptr;
    SOCKET sa = static_cast<SOCKET>(-1), sb = static_cast<SOCKET>(-1);
    try {
        WSADATA data; check(WSAStartup(MAKEWORD(2, 2), &data) == 0);
        check(srtp_init() == srtp_err_status_ok);
        BIO *identity = miosNewIdentity(); check(identity != nullptr); char *pem = nullptr; long size = BIO_get_mem_data(identity, &pem);
        server = miosDatagramContext(1); client = miosDatagramContext(0);
        check(server && client && miosIdentity(server, pem, static_cast<int>(size)) && miosIdentity(client, pem, static_cast<int>(size)));
        BIO_free(identity);
        sa = socket(AF_INET, SOCK_DGRAM, 0); sb = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in aa{}, bb{}; aa.sin_family = bb.sin_family = AF_INET; aa.sin_addr.s_addr = bb.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        check(bind(sa, reinterpret_cast<sockaddr *>(&aa), sizeof aa) == 0 && bind(sb, reinterpret_cast<sockaddr *>(&bb), sizeof bb) == 0);
        int length = sizeof aa; DWORD timeout = 1500;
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
        if (argc == 3 && !std::strcmp(argv[1], "--media")) media(sender, receiver, argv[2]);
        else {
        check(argc == 1 || (argc == 2 && !std::strcmp(argv[1], "--self-test")));
        pyroTransport(sender, receiver);
        RTPSender rtp(sender);
        for (unsigned codec : {MIOS_CODEC_H264, MIOS_CODEC_HEVC, MIOS_CODEC_PYROWAVE}) {
            RTPReceiver assembly(receiver, false);
            std::vector<unsigned char> pending;
            const unsigned char *firstStorage = nullptr;
            for (uint64_t sequence = 0; sequence < 4; ++sequence) {
                std::vector<unsigned char> source(4500, 0x55); source[0] = source[1] = source[2] = 0; source[3] = 1;
                source[4] = codec == MIOS_CODEC_HEVC ? 0x26 : 0x65;
                if (codec == MIOS_CODEC_HEVC) source[5] = 1;
                std::memcpy(source.data() + 17, "\0\0\3\1", 4);
                std::memcpy(source.data() + 3400, source.data(), 6);
                MIOSWireFrame frame{}; frame.magic = MIOS_FRAME_MAGIC; frame.sequence = sequence; frame.bytes = static_cast<uint32_t>(source.size()); frame.codec = codec;
                frame.width = frame.visible_width = 320; frame.height = frame.visible_height = 192; frame.nominal_fps = 60;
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
                if (complete) {
                    if (sequence == 2) { check(assembly.lost); assembly.lost = false; }
                    pending.swap(assembly.frame);
                    check(pending.size() == sizeof frame + source.size() &&
                          !std::memcmp(pending.data() + sizeof frame, source.data(), source.size()));
                    if (!sequence) firstStorage = pending.data();
                    if (sequence == 3) check(pending.data() == firstStorage && !assembly.lost, "Reuse RTP storage after frame loss");
                    auto replay = packets.back(); check(!assembly.receive(replay.data(), static_cast<int>(replay.size())));
                }
            }
        }
        {
            RTPSender protectedVideo(sender, true);
            RTPReceiver assembly(receiver, false, true);
            SecureRTP baselineSecurity(b, false);
            RTPReceiver baseline(baselineSecurity, false);
            std::vector<unsigned char> source(8301, 0x55);
            std::memcpy(source.data(), "\0\0\0\1\x65", 5);
            for (uint64_t seq = 0; seq < 6; ++seq) {
                MIOSWireFrame frame{};
                frame.magic = MIOS_FRAME_MAGIC; frame.bytes = static_cast<uint32_t>(source.size());
                frame.sequence = seq; frame.codec = seq == 5 ? MIOS_CODEC_PYROWAVE : MIOS_CODEC_H264; frame.keyframe = seq == 3 || seq == 5;
                if (seq == 5) source[0] = 0xfa;
                std::vector<std::vector<unsigned char>> packets;
                const bool sent = protectedVideo.send(&frame, sizeof frame, source.data(), frame.bytes, frame.codec, 0, [&](const void *p, int n) {
                    const auto *packet = static_cast<const unsigned char *>(p);
                    packets.emplace_back(packet, packet + n);
                    return seq != 0 || (packet[1] & 127) != videoParityType;
                });
                check(sent, "Failing to send optional parity must not fail the video send");
                check(packets.size() == 10 && (packets.back()[1] & 127) == videoParityType);
                auto receive = [&](size_t i, bool corrupt = false) {
                    auto packet = packets[i];
                    if (corrupt) packet.back() ^= 1;
                    return assembly.receive(packet.data(), static_cast<int>(packet.size()));
                };
                const size_t parityIndex = packets.size() - 1;
                if (seq == 5) {
                    check(!receive(0) && !receive(parityIndex));
                    for (size_t i = 2; i < parityIndex; ++i)
                        check(receive(i) == (i + 1 == parityIndex), "Early parity must recover on the last surviving fragment");
                    check(!receive(1) && !receive(parityIndex) && !assembly.incompleteSequence());
                    check(!std::memcmp(assembly.data() + sizeof frame, source.data(), source.size()));
                    continue;
                }
                unsigned delivered = 0;
                for (size_t i = 0; i < parityIndex; ++i) {
                    if ((seq == 1 || seq == 2) && i == 0) continue;
                    if (seq == 3 && (i == 0 || i == 1)) continue;
                    if (seq == 4 && i + 1 == parityIndex) check(!delivered, "Previous parity must expire on frame change");
                    delivered += receive(i);
                }
                check(delivered == (seq == 0 || seq == 4 ? 1u : 0u), "Complete frames must never wait for parity");
                if (seq == 1) {
                    for (size_t i = 1; i < parityIndex; ++i) {
                        auto packet = packets[i];
                        check(!baseline.receive(packet.data(), static_cast<int>(packet.size())));
                    }
                    check(baseline.incompleteSequence() == seq,
                        "Without repair the same one-fragment loss must remain incomplete");
                    check(receive(parityIndex) && !receive(0) && !receive(parityIndex),
                        "Parity must recover exactly one frame; late originals and repeated parity must not redeliver it");
                }
                if (seq == 2) {
                    check(!receive(parityIndex, true) && assembly.incompleteSequence() == seq,
                        "A failed SRTP check must not drive parity recovery");
                    check(receive(0), "Ordinary late media still completes the frame");
                }
                if (seq == 3) check(!receive(parityIndex) && assembly.incompleteSequence() == seq,
                    "Two missing fragments must remain incomplete");
                if (seq == 4) check(assembly.lost && assembly.lostKeyframe && !receive(parityIndex),
                    "Unrecoverable frames must still trigger the existing keyframe recovery");
                if (seq != 3) check(!std::memcmp(assembly.data() + sizeof frame, source.data(), source.size()),
                    "Parity must preserve exact access-unit bytes");
            }
        }
        recovery(rtp, receiver);
        {
            RTPReceiver assembly(receiver, true);
            std::array<unsigned char, 4096> source{};
            std::array<std::vector<std::vector<unsigned char>>, 2> blocks;
            for (uint64_t seq = 0; seq < blocks.size(); ++seq) {
                MIOSWireAudioBlock block{MIOS_AUDIO_BLOCK_MAGIC, static_cast<uint32_t>(source.size()), seq, 0, seq * 512};
                check(rtp.send(&block, sizeof block, source.data(), block.bytes, 0, 0, [&](const void *bytes, int size) {
                    const auto *packet = static_cast<const unsigned char *>(bytes);
                    blocks[seq].emplace_back(packet, packet + size);
                    return true;
                }));
            }
            auto receive = [&](std::vector<unsigned char> &packet) {
                return assembly.receive(packet.data(), static_cast<int>(packet.size()));
            };
            const auto &first = blocks[0];
            check(first.size() > 1 && blocks[1].size() == first.size());
            for (size_t i = 0; i + 1 < first.size(); ++i) check(!receive(blocks[0][i]));
            check(!receive(blocks[1].front()));
            check(!receive(blocks[0].back()), "A newer block supersedes an incomplete block");
            unsigned completed = 0;
            for (size_t i = 1; i < blocks[1].size(); ++i) completed += receive(blocks[1][i]) ? 1u : 0u;
            check(completed == 1 && assembly.lost, "Cross-block reordering loses one block without withholding packets");
            puts("RTP cross-block reorder fixture: one complete block delivered, one abandoned, all packets supplied");
        }
        RTPReceiver audio(receiver, true);
        std::vector<unsigned char> pendingAudio;
        const unsigned char *firstAudioStorage = nullptr;
        uint16_t nextAudioPacket = 0;
        size_t incompleteBlockSpan = 0;
        for (uint64_t sequence : {0ull, 2ull, 3ull, 4ull}) {
            std::array<unsigned char, 4096> source;
            source.fill(static_cast<unsigned char>(sequence + 1));
            MIOSWireAudioBlock block{MIOS_AUDIO_BLOCK_MAGIC, static_cast<uint32_t>(source.size()), sequence, 0, sequence * 512};
            unsigned completed = 0, fragments = 0;
            check(rtp.send(&block, sizeof block, source.data(), block.bytes, 0, static_cast<uint32_t>(block.sample_position),
                [&](const void *bytes, int length) {
                    if (++fragments == 2 && sequence == 3) return true;
                    const auto *first = static_cast<const unsigned char *>(bytes);
                    std::vector<unsigned char> packet(first, first + length);
                    completed += audio.receive(packet.data(), length) ? 1u : 0u;
                    return true;
                }));
            if (sequence == 3) {
                check(completed == 0, "Audio with a missing fragment was delivered");
                check(fragments > 1, "The fixture must deliver the other fragments of the incomplete block");
                incompleteBlockSpan = fragments;
                continue;
            }
            check(completed == 1 && audio.lost == (sequence != 0));
            if (sequence)
                check(static_cast<uint16_t>(audio.firstPacket - nextAudioPacket) == incompleteBlockSpan,
                    "The RTP sequence gap spans the entire undelivered block even if just one fragment was withheld");
            nextAudioPacket = static_cast<uint16_t>(audio.firstPacket + audio.fragments());
            audio.lost = false;
            pendingAudio.swap(audio.frame);
            check(pendingAudio.size() == sizeof block + source.size() &&
                !std::memcmp(pendingAudio.data(), &block, sizeof block) &&
                !std::memcmp(pendingAudio.data() + sizeof block, source.data(), source.size()));
            if (!sequence) firstAudioStorage = pendingAudio.data();
            if (sequence == 4) check(pendingAudio.data() == firstAudioStorage, "Reuse RTP audio storage");
        }
        puts("Audio RTP sequence gap spans the incomplete block and stays zero for a source block omission");
        puts("Real DTLS-SRTP handshake, H264/HEVC reconstruction, reordering, authentication, replay and loss contracts passed");
        TransportRecoveryFixture::run(rtp, b, sa, sb);
        }
        SSL_free(a); SSL_free(b); SSL_CTX_free(server); SSL_CTX_free(client); closesocket(sa); closesocket(sb);
        return 0;
    } catch (const std::exception &error) {
        fprintf(stderr, "%s\n", error.what()); SSL_free(a); SSL_free(b); SSL_CTX_free(server); SSL_CTX_free(client);
        if (sa != static_cast<SOCKET>(-1)) closesocket(sa);
        if (sb != static_cast<SOCKET>(-1)) closesocket(sb);
        return 1;
    }
}
