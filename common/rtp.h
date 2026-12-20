#pragma once
#include "protocol.h"
#include <srtp2/srtp.h>
#include <openssl/ssl.h>
#include <openssl/rand.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <functional>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

static inline void rtp16(unsigned char *p, unsigned v) { p[0] = static_cast<unsigned char>(v >> 8); p[1] = static_cast<unsigned char>(v); }
static inline void rtp32(unsigned char *p, uint32_t v) { rtp16(p, v >> 16); rtp16(p + 2, v); }
static inline unsigned rtp16(const unsigned char *p) { return static_cast<unsigned>(p[0]) << 8 | p[1]; }

constexpr unsigned videoParityType = 99, videoParityMinParts = 8, videoParityMaxBytes = 1006;
constexpr unsigned pyroWaveType = 100;

class SecureRTP {
    srtp_t session = nullptr;
public:
    SecureRTP(SSL *dtls, bool sender) {
        const SRTP_PROTECTION_PROFILE *profile = SSL_get_selected_srtp_profile(dtls);
        if (!profile || profile->id != SRTP_AES128_CM_SHA1_80) throw std::runtime_error("Unsupported DTLS-SRTP protection profile");
        unsigned char material[60], key[30];
        if (!SSL_export_keying_material(dtls, material, sizeof material, "EXTRACTOR-dtls_srtp", 19, nullptr, 0, 0))
            throw std::runtime_error("DTLS-SRTP key export failed");
        // The native service is the DTLS server and media sender (RFC5764).
        std::memcpy(key, material + 16, 16); std::memcpy(key + 16, material + 46, 14);
        srtp_policy_t policy{};
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtp);
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtcp);
        policy.ssrc.type = sender ? ssrc_any_outbound : ssrc_any_inbound;
        policy.key = key; policy.window_size = 128; policy.allow_repeat_tx = 0;
        auto status = srtp_create(&session, &policy);
        OPENSSL_cleanse(key, sizeof key); OPENSSL_cleanse(material, sizeof material);
        if (status != srtp_err_status_ok) throw std::runtime_error("Create SRTP session failed");
    }
    ~SecureRTP() { if (session) srtp_dealloc(session); }
    SecureRTP(const SecureRTP &) = delete;
    bool protect(void *bytes, int &length) { return srtp_protect(session, bytes, &length) == srtp_err_status_ok; }
    bool unprotect(void *bytes, int &length) { return srtp_unprotect(session, bytes, &length) == srtp_err_status_ok; }
};

class RTPSender {
    struct Fragment { unsigned offset, size, prefix, nalHeader; bool start, end; };
    SecureRTP &security;
    uint16_t sequence;
    uint32_t ssrc;
    std::vector<Fragment> fragments;
    bool parity;
public:
    using Datagram = std::array<unsigned char, 1400>;
    explicit RTPSender(SecureRTP &context, bool videoParity=false):security(context),parity(videoParity) {
        if (RAND_bytes(reinterpret_cast<unsigned char *>(&sequence), sizeof sequence) != 1 ||
            RAND_bytes(reinterpret_cast<unsigned char *>(&ssrc), sizeof ssrc) != 1) throw std::runtime_error("Create RTP identity failed");
    }
    bool send(const void *metadata, unsigned metadataSize, const unsigned char *data, unsigned size,
              unsigned codec, uint32_t timestamp, const std::function<bool(const void *, int)> &write) {
        std::array<Datagram, 1> packets;
        return send(metadata, metadataSize, data, size, codec, timestamp, packets,
            [&](const Datagram *ready, const int *lengths, unsigned) { return write(ready[0].data(), lengths[0]); });
    }
    template<size_t N, typename Write>
    bool send(const void *metadata, unsigned metadataSize, const unsigned char *data, unsigned size,
              unsigned codec, uint32_t timestamp, std::array<Datagram, N> &packets, Write write) {
        static_assert(N > 0);
        fragments.clear();
        const bool opaque = !codec || codec == MIOS_CODEC_PYROWAVE;
        if (opaque) {
            for (unsigned at = 0; at < size; at += 1000) fragments.push_back({at, std::min(1000u, size - at), 0, 0, false, false});
        } else {
            unsigned at = 0;
            while (at < size) {
                if (size - at < 5 || std::memcmp(data + at, "\0\0\0\1", 4)) throw std::runtime_error("Invalid Annex B access unit");
                unsigned end = size;
                for (unsigned candidate = at + 4; size - candidate >= 4; ++candidate) {
                    const auto *one = static_cast<const unsigned char *>(std::memchr(data + candidate + 3, 1, size - candidate - 3));
                    if (!one) break;
                    candidate = static_cast<unsigned>(one - data) - 3;
                    if (!one[-3] && !one[-2] && !one[-1]) { end = candidate; break; }
                }
                unsigned count = end - at - 4, header = codec == MIOS_CODEC_HEVC ? 2u : 1u;
                if (count < header) throw std::runtime_error("Truncated video NAL");
                if (count <= 1000) fragments.push_back({at, count, 0, header, true, true});
                else for (unsigned part = header; part < count; part += 1000) {
                    unsigned n = std::min(1000u, count - part);
                    fragments.push_back({part == header ? at : at + 4 + part, n, at + 4, header, part == header, part + n == count});
                }
                at = end;
            }
        }
        if (fragments.empty() || fragments.size() > 65535) throw std::runtime_error("Invalid RTP fragment count");
        std::array<int, N> lengths;
        unsigned queued = 0;
        for (size_t index = 0; index < fragments.size(); ++index) {
            const auto &f = fragments[index];
            // Every transmitted byte is populated below; zeroing the unused tail wastes work per packet.
            auto &packet = packets[queued];
            const unsigned type = opaque ? (codec ? pyroWaveType : 97) : (codec == MIOS_CODEC_HEVC ? 98 : 96);
            packet[0] = 0x90; packet[1] = static_cast<unsigned char>(type | (index + 1 == fragments.size() ? 128 : 0));
            rtp16(packet.data() + 2, sequence++); rtp32(packet.data() + 4, timestamp); rtp32(packet.data() + 8, ssrc);
            rtp16(packet.data() + 12, 0x4d49); rtp16(packet.data() + 14, (metadataSize + 8) / 4);
            std::memcpy(packet.data() + 16, metadata, metadataSize);
            rtp32(packet.data() + 16 + metadataSize, f.offset);
            rtp16(packet.data() + 20 + metadataSize, static_cast<unsigned>(index));
            rtp16(packet.data() + 22 + metadataSize, static_cast<unsigned>(fragments.size()));
            auto *payload = packet.data() + 24 + metadataSize;
            unsigned bytes = f.size;
            if (opaque) std::memcpy(payload, data + f.offset, bytes);
            else if (!f.prefix) std::memcpy(payload, data + f.offset + 4, bytes);
            else {
                const auto *nal = data + f.prefix;
                unsigned position = f.start ? f.prefix + f.nalHeader : f.offset;
                if (f.nalHeader == 1) {
                    payload[0] = (nal[0] & 0xe0) | 28;
                    payload[1] = (f.start ? 128 : 0) | (f.end ? 64 : 0) | (nal[0] & 31);
                } else {
                    payload[0] = (nal[0] & 0x81) | (49 << 1); payload[1] = nal[1];
                    payload[2] = (f.start ? 128 : 0) | (f.end ? 64 : 0) | ((nal[0] >> 1) & 63);
                }
                unsigned fu = f.nalHeader + 1;
                std::memcpy(payload + fu, data + position, bytes); bytes += fu;
            }
            lengths[queued] = static_cast<int>(24 + metadataSize + bytes);
            if (!security.protect(packet.data(), lengths[queued])) return false;
            if (++queued == N || index + 1 == fragments.size()) {
                if (!write(packets.data(), lengths.data(), queued)) return false;
                queued = 0;
            }
        }
        if (parity && codec && metadataSize == sizeof(MIOSWireFrame) && fragments.size() >= videoParityMinParts) {
            auto &packet = packets[0];
            auto *repair = packet.data() + 24 + metadataSize;
            std::memset(repair, 0, videoParityMaxBytes);
            unsigned repairBytes = 0;
            for (const auto &f : fragments) {
                // XOR the exact byte ranges that the ordinary receiver reconstructs.
                const unsigned span = f.size + (opaque ? 0 : !f.prefix ? 4 : f.start ? 4 + f.nalHeader : 0);
                repairBytes = std::max(repairBytes, span);
                for (unsigned i = 0; i < span; ++i) repair[i] ^= data[f.offset + i];
            }
            packet[0] = 0x90; packet[1] = videoParityType;
            rtp16(packet.data() + 2, sequence++); rtp32(packet.data() + 4, timestamp); rtp32(packet.data() + 8, ssrc);
            rtp16(packet.data() + 12, 0x4d49); rtp16(packet.data() + 14, (metadataSize + 8) / 4);
            std::memcpy(packet.data() + 16, metadata, metadataSize);
            rtp32(packet.data() + 16 + metadataSize, 0);
            rtp16(packet.data() + 20 + metadataSize, 0);
            rtp16(packet.data() + 22 + metadataSize, static_cast<unsigned>(fragments.size()));
            int length = static_cast<int>(24 + metadataSize + repairBytes);
            if (security.protect(packet.data(), length)) (void)write(&packet, &length, 1);
        }
        return true;
    }
};

class KeyframeRetry {
    uint64_t next = 0;
    bool idleRetry = true, earlyRetry = true;
public:
    static constexpr uint64_t interval = 100;
    bool due(uint64_t now, bool newLoss = false) const { return now >= next || (newLoss && earlyRetry); }
    uint64_t idleDeadline() const { return idleRetry ? next : 0; }
    void requested(uint64_t now, bool idle = false) {
        if (now >= next) {
            next = now + interval;
            earlyRetry = true;
        } else earlyRetry = false;
        if (idle) idleRetry = false;
    }
    void reset() { next = 0; idleRetry = earlyRetry = true; }
};

class RTPReceiver {
    SecureRTP &security;
    unsigned metadataSize;
    uint64_t sourceSequence = 0;
    std::vector<bool> received;
    std::vector<std::pair<unsigned, unsigned>> ranges;
    bool parity;
    std::array<unsigned char, videoParityMaxBytes> earlyRepair;
    unsigned earlyBytes = 0;
    std::function<unsigned char *(unsigned)> allocate;
    unsigned char *external = nullptr;
    unsigned frameBytes = 0;
    unsigned count = 0;
    bool initialized = false, keyframe = false;
public:
    std::vector<unsigned char> frame;
    uint16_t firstPacket = 0;
    size_t fragments() const { return received.size(); }
    std::optional<uint64_t> incompleteSequence() const {
        return initialized && count < received.size() ? std::optional{sourceSequence} : std::nullopt;
    }
    bool lost = false, lostKeyframe = false;
    explicit RTPReceiver(SecureRTP &context, bool audio, bool videoParity=false):security(context),metadataSize(audio ? sizeof(MIOSWireAudioBlock) : sizeof(MIOSWireFrame)),parity(audio ? false : videoParity) {}
    void setStorage(std::function<unsigned char *(unsigned)> storage) { allocate = std::move(storage); }
    bool hasExternalStorage() const { return static_cast<bool>(allocate); }
    unsigned char *data() { return allocate ? external : frame.data(); }
    bool receive(unsigned char *packet, int length) {
        if (length > 1400 || length < 24 + static_cast<int>(metadataSize) || !security.unprotect(packet, length)) return false;
        if (packet[0] != 0x90 || rtp16(packet + 12) != 0x4d49 || rtp16(packet + 14) * 4 != metadataSize + 8) return false;
        bool audio = metadataSize == sizeof(MIOSWireAudioBlock);
        unsigned header = 24 + metadataSize;
        if (length <= static_cast<int>(header)) return false;
        unsigned type = packet[1] & 127;
        uint64_t seq; uint32_t bytes, magic;
        std::memcpy(&magic, packet + 16, 4); std::memcpy(&bytes, packet + 20, 4); std::memcpy(&seq, packet + 24, 8);
        if (magic != (audio ? MIOS_AUDIO_BLOCK_MAGIC : MIOS_FRAME_MAGIC) || !bytes || bytes > (audio ? 4096 : MIOS_MAX_ACCESS_UNIT)) return false;
        unsigned parts = rtp16(packet + 22 + metadataSize), index = rtp16(packet + 20 + metadataSize);
        auto recover = [&](unsigned char *repair, unsigned repairBytes) {
            const auto missing = static_cast<unsigned>(std::find(received.begin(), received.end(), false) - received.begin());
            const unsigned start = missing ? ranges[missing - 1].second : 0;
            const unsigned end = missing + 1 == parts ? bytes : ranges[missing + 1].first;
            if (end <= start || end - start > repairBytes) return false;
            auto *output = data() + metadataSize;
            unsigned at = 0;
            for (unsigned i = 0; i < parts; ++i) {
                if (i == missing) { at = end; continue; }
                const auto [first, last] = ranges[i];
                if (first != at || last <= first || last - first > repairBytes) return false;
                for (unsigned j = 0; j < last - first; ++j) repair[j] ^= output[first + j];
                at = last;
            }
            if (at != bytes) return false;
            std::memcpy(output + start, repair, end - start);
            received[missing] = true; ranges[missing] = {start, end}; ++count;
            return true;
        };
        if (type == videoParityType) {
            const auto repairBytes = static_cast<unsigned>(length) - header;
            if (!parity || parts < videoParityMinParts || !initialized || seq != sourceSequence ||
                parts != received.size() || count >= parts || frameBytes != metadataSize + bytes ||
                repairBytes > videoParityMaxBytes || std::memcmp(data(), packet + 16, metadataSize)) return false;
            if (count + 1 == parts) return recover(packet + header, repairBytes);
            std::memcpy(earlyRepair.data(), packet + header, repairBytes);
            earlyBytes = repairBytes;
            return false;
        }
        if (!parts || index >= parts || parts > bytes) return false;
        if (!audio) {
            uint32_t codec;
            std::memcpy(&codec, packet + 16 + offsetof(MIOSWireFrame, codec), sizeof codec);
            if ((type == pyroWaveType) != (codec == MIOS_CODEC_PYROWAVE)) return false;
        }
        if (!initialized || seq > sourceSequence) {
            if (initialized && keyframe && count != received.size()) lostKeyframe = true;
            if (initialized && (count != received.size() || seq != sourceSequence + 1)) lost = true;
            sourceSequence = seq; initialized = true; count = earlyBytes = 0;
            received.assign(parts, false); ranges.resize(parts); frameBytes = metadataSize + bytes;
            if (allocate) external = allocate(frameBytes);
            else frame.resize(frameBytes);
            std::memcpy(data(), packet + 16, metadataSize);
            uint32_t key = 0;
            if (!audio) std::memcpy(&key, packet + 16 + offsetof(MIOSWireFrame, keyframe), sizeof key);
            keyframe = key != 0;
        } else if (seq != sourceSequence || parts != received.size() || frameBytes != metadataSize + bytes ||
                   received[index] || std::memcmp(data(), packet + 16, metadataSize)) return false;
        unsigned offset = static_cast<unsigned>(packet[16 + metadataSize]) << 24 | static_cast<unsigned>(packet[17 + metadataSize]) << 16 |
            static_cast<unsigned>(packet[18 + metadataSize]) << 8 | packet[19 + metadataSize];
        const auto *payload = packet + header; unsigned size = static_cast<unsigned>(length) - header;
        const auto *nal = payload;
        unsigned prefixSize = 0;
        if (!audio && type != pyroWaveType) {
            bool hevc = type == 98;
            if (!hevc && type != 96) return false;
            bool fu = hevc ? ((payload[0] >> 1) & 63) == 49 : (payload[0] & 31) == 28;
            unsigned nalHeader = hevc ? 2 : 1;
            if (fu) {
                if (size <= nalHeader + 1) return false;
                if (payload[nalHeader] & 128) prefixSize = 4 + nalHeader;
                payload += nalHeader + 1; size -= nalHeader + 1;
            } else prefixSize = 4;
        } else if (audio && type != 97) return false;
        if (offset > bytes || prefixSize + size > bytes - offset) return false;
        if (audio && index == 0) firstPacket = static_cast<uint16_t>(rtp16(packet + 2));
        auto *destination = data() + metadataSize + offset;
        if (prefixSize) {
            destination[0] = destination[1] = destination[2] = 0; destination[3] = 1;
            if (prefixSize == 5) destination[4] = (nal[0] & 0xe0) | (nal[1] & 31);
            if (prefixSize == 6) {
                destination[4] = (nal[0] & 0x81) | ((nal[2] & 63) << 1);
                destination[5] = nal[1];
            }
        }
        std::memcpy(destination + prefixSize, payload, size);
        received[index] = true; ranges[index] = {offset, offset + prefixSize + size}; ++count;
        if (count != parts)
            return earlyBytes && count + 1 == parts && recover(earlyRepair.data(), std::exchange(earlyBytes, 0u));
        unsigned end = 0;
        for (const auto &range : ranges) { if (range.first != end || range.second <= end) { lost = true; return false; } end = range.second; }
        if (end != bytes) { lost = true; return false; }
        return true;
    }
};
