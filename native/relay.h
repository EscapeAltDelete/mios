#pragma once
#include "../common/protocol.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <utility>

constexpr size_t workerReadSize = 16384;

struct ServiceRecord {
    std::array<unsigned char, sizeof(MIOSRecord) + workerReadSize> bytes;
    size_t size = 0;

    unsigned char *payload() { return bytes.data() + sizeof(MIOSRecord); }
    void finish(unsigned type, unsigned count) {
        MIOSRecord header{type, count};
        std::memcpy(bytes.data(), &header, sizeof header);
        size = sizeof header + count;
    }
    void copy(unsigned type, const void *source, unsigned count) {
        if (count) std::memcpy(payload(), source, count);
        finish(type, count);
    }
};

class MediaPipe {
    std::unique_ptr<unsigned char[]> media;
    size_t begin = 0, end = 0, capacity = 0;
    const size_t header, maxPayload;
public:
    MediaPipe(size_t header, size_t maxPayload): header(header), maxPayload(maxPayload) {}
    unsigned char *appendBuffer() {
        if (capacity - end < workerReadSize) {
            size_t pending = end - begin;
            if (capacity - pending >= workerReadSize) {
                std::memmove(media.get(), media.get() + begin, pending);
            } else {
                capacity = std::min(header + maxPayload + workerReadSize, std::max(workerReadSize, capacity * 2));
                std::unique_ptr<unsigned char[]> expanded(new unsigned char[capacity]);
                if (pending) std::memcpy(expanded.get(), data(), pending);
                media = std::move(expanded);
            }
            begin = 0;
            end = pending;
        }
        return media.get() + end;
    }
    void commit(size_t count) { end += count; }
    const unsigned char *data() const { return media.get() + begin; }
    size_t frameSize() const {
        if (end - begin < header) return 0;
        uint32_t payload;
        std::memcpy(&payload, data() + sizeof(uint32_t), sizeof payload);
        if (payload > maxPayload) throw std::runtime_error("Oversized native media frame");
        return end - begin < header + payload ? 0 : header + payload;
    }
    void consume(size_t count) {
        begin += count;
        if (begin == end) begin = end = 0;
    }
};
