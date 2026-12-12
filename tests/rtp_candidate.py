"""Produce a test-only byte-fragment protocol in the runner checkout; never publish it."""
from pathlib import Path
p=Path("common/rtp.h")
s=p.read_text()
a=s.index("class RTPSender {")
b=s.index("class KeyframeRetry",a)
s=s[:a]+'''class RTPSender {
    SecureRTP &security;
    uint16_t sequence;
    uint32_t ssrc;
public:
    using Datagram = std::array<unsigned char, 1400>;
    static constexpr unsigned payloadLimit = 1000;
    explicit RTPSender(SecureRTP &context):security(context) {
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
        return sendFragments(metadata, metadataSize, data, size, codec, timestamp, 0, (size + payloadLimit - 1) / payloadLimit, packets, write);
    }
    template<size_t N, typename Write>
    bool sendFragments(const void *metadata, unsigned metadataSize, const unsigned char *data, unsigned size,
              unsigned codec, uint32_t timestamp, unsigned first, unsigned count, std::array<Datagram, N> &packets, Write write) {
        static_assert(N > 0);
        if (!size || size > MIOS_MAX_ACCESS_UNIT || (codec != 0 && codec != MIOS_CODEC_H264 && codec != MIOS_CODEC_HEVC) ||
            metadataSize != (codec ? sizeof(MIOSWireFrame) : sizeof(MIOSWireAudioBlock))) throw std::runtime_error("Invalid RTP source");
        unsigned parts = (size + payloadLimit - 1) / payloadLimit;
        if (parts > 65535 || first >= parts || !count || count > parts - first) throw std::runtime_error("Invalid RTP fragment count");
        std::array<int, N> lengths;
        unsigned queued = 0;
        for (unsigned index = first; index < first + count; ++index) {
            unsigned offset = index * payloadLimit, bytes = std::min(payloadLimit, size - offset);
            auto &packet = packets[queued];
            packet[0] = 0x90; packet[1] = static_cast<unsigned char>((codec ? 99 : 97) | (index + 1 == parts ? 128 : 0));
            rtp16(packet.data() + 2, sequence++); rtp32(packet.data() + 4, timestamp); rtp32(packet.data() + 8, ssrc);
            rtp16(packet.data() + 12, 0x4d49); rtp16(packet.data() + 14, (metadataSize + 8) / 4);
            std::memcpy(packet.data() + 16, metadata, metadataSize);
            rtp32(packet.data() + 16 + metadataSize, offset);
            rtp16(packet.data() + 20 + metadataSize, index);
            rtp16(packet.data() + 22 + metadataSize, parts);
            std::memcpy(packet.data() + 24 + metadataSize, data + (index - first) * payloadLimit, bytes);
            lengths[queued] = static_cast<int>(24 + metadataSize + bytes);
            if (!security.protect(packet.data(), lengths[queued])) return false;
            if (++queued == N || index + 1 == first + count) {
                if (!write(packets.data(), lengths.data(), queued)) return false;
                queued = 0;
            }
        }
        return true;
    }
};

'''+s[b:]
s=s.replace("    std::vector<std::pair<unsigned, unsigned>> ranges;\\n","".replace("\\n","\n")) if False else s
s=s.replace("    std::vector<std::pair<unsigned, unsigned>> ranges;\n","")
s=s.replace("        if (!parts || index >= parts || parts > bytes) return false;",'''        if (parts != (bytes + RTPSender::payloadLimit - 1) / RTPSender::payloadLimit || index >= parts) return false;
        unsigned offset = static_cast<unsigned>(packet[16 + metadataSize]) << 24 | static_cast<unsigned>(packet[17 + metadataSize]) << 16 |
            static_cast<unsigned>(packet[18 + metadataSize]) << 8 | packet[19 + metadataSize];
        unsigned size = static_cast<unsigned>(length) - header;
        if (offset != index * RTPSender::payloadLimit || size != std::min(RTPSender::payloadLimit, bytes - offset) ||
            (packet[1] & 127) != (audio ? 97 : 99) || ((packet[1] & 128) != 0) != (index + 1 == parts)) return false;
        if (!audio) {
            uint32_t codec;
            std::memcpy(&codec, packet + 16 + offsetof(MIOSWireFrame, codec), sizeof codec);
            if (codec != MIOS_CODEC_H264 && codec != MIOS_CODEC_HEVC) return false;
        }''')
s=s.replace("received.assign(parts, false); ranges.resize(parts);","received.assign(parts, false);")
a=s.index("        unsigned offset =",s.index("if (seq != sourceSequence"))
b=s.index("        return true;",a)
s=s[:a]+'''        if (audio && index == 0) firstPacket = static_cast<uint16_t>(rtp16(packet + 2));
        std::memcpy(data() + metadataSize + offset, packet + header, size);
        received[index] = true;
        if (++count != parts) return false;
'''+s[b:]
p.write_text(s)
