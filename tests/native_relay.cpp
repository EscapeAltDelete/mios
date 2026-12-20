#include "../native/relay.h"
#include "../native/peer.h"
#include <cstdlib>
#include <cassert>
#include <cerrno>
#include <csignal>
#include <unistd.h>
#include <vector>

int main() {
    RelayReadiness tls;
    assert(tls.events(true, true) == (POLLIN | POLLOUT));
    tls.readEvent = POLLOUT;
    assert(tls.events(true, false) == POLLOUT);
    tls.readEvent = POLLIN;
    tls.writeEvent = POLLIN;
    assert(tls.events(false, true) == POLLIN && tls.events(true, true) == POLLIN);
    char first[] = "peer-one-XXXXXX", second[] = "peer-two-XXXXXX";
    int a = mkstemp(first), b = mkstemp(second);
    assert(a >= 0 && b >= 0);
    close(a); close(b);
    PeerRecord original(first), independent(second);
    assert(original.linked() && independent.linked());
    assert(PeerRecord::revoke(first) && PeerRecord::revoke(first));
    assert(!original.linked() && independent.linked());
    int replacement = open(first, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(replacement >= 0);
    close(replacement);
    assert(PeerRecord(first).linked() && !original.linked());
    assert(PeerRecord::revoke(first) && PeerRecord::revoke(second));
    int pipeEnds[2];
    assert(pipe(pipeEnds) == 0);
    ServiceRecord record;
    constexpr char payload[] = "READY\n";
    assert(write(pipeEnds[1], payload, sizeof payload) == static_cast<ssize_t>(sizeof payload));
    ssize_t count = read(pipeEnds[0], record.payload(), workerReadSize);
    assert(count == static_cast<ssize_t>(sizeof payload));
    record.finish(MIOS_DATA, static_cast<unsigned>(count));
    MIOSRecord header;
    std::memcpy(&header, record.bytes.data(), sizeof header);
    assert(header.type == MIOS_DATA && header.size == sizeof payload);
    assert(record.size == sizeof header + sizeof payload && !std::memcmp(record.payload(), payload, sizeof payload));
    std::array<unsigned char, relayTimingLineSize> line;
    for (size_t i = 0; i < ServiceRecord::maxTimingLines; ++i) {
        line.fill(static_cast<unsigned char>(i));
        record.appendStatus(line.data(), line.size());
    }
    const size_t firstStatus = sizeof header + sizeof payload;
    assert(!std::memcmp(record.payload(), payload, sizeof payload));
    size_t lineIndex = 0;
    for (size_t at = firstStatus; at < record.size;) {
        std::memcpy(&header, record.bytes.data() + at, sizeof header);
        assert(header.type == MIOS_STATUS && header.size <= workerReadSize && header.size % line.size() == 0);
        at += sizeof header;
        for (size_t j = 0; j < header.size; j += line.size(), ++lineIndex) {
            line.fill(static_cast<unsigned char>(lineIndex));
            assert(!std::memcmp(record.bytes.data() + at + j, line.data(), line.size()));
        }
        at += header.size;
    }
    assert(lineIndex == ServiceRecord::maxTimingLines);

    MIOSWireFrame frame{};
    frame.magic = MIOS_FRAME_MAGIC;
    frame.bytes = 3 * workerReadSize / 4;
    std::vector<unsigned char> data(sizeof frame + frame.bytes);
    std::memcpy(data.data(), &frame, sizeof frame);
    for (size_t i = sizeof frame; i < data.size(); ++i) data[i] = static_cast<unsigned char>(i % 251);
    MediaPipe media(sizeof frame, MIOS_MAX_ACCESS_UNIT);
    auto append = [&](const void *bytes, size_t size) {
        std::memcpy(media.appendBuffer(), bytes, size);
        media.commit(size);
    };
    append(data.data(), 3);
    assert(!media.frameSize());
    struct sigaction action{};
    action.sa_handler = [](int) {};
    sigemptyset(&action.sa_mask);
    assert(sigaction(SIGALRM, &action, nullptr) == 0);
    alarm(1);
    assert(read(pipeEnds[0], media.appendBuffer(), workerReadSize) == -1 && errno == EINTR);
    assert(!media.frameSize());
    append(data.data() + 3, 83);
    assert(!media.frameSize());
    append(data.data() + 86, data.size() - 86);
    assert(media.frameSize() == data.size() && !std::memcmp(media.data(), data.data(), data.size()));
    append(data.data(), 12000);
    media.consume(data.size());
    auto *uncompacted = media.data();
    assert(!media.frameSize());

    MIOSWireFrame boundary{};
    boundary.magic = MIOS_BOUNDARY_MAGIC;
    std::vector<unsigned char> combined(data.begin() + 12000, data.end());
    const auto *boundaryBytes = reinterpret_cast<const unsigned char *>(&boundary);
    combined.insert(combined.end(), boundaryBytes, boundaryBytes + sizeof boundary);
    combined.insert(combined.end(), data.begin(), data.begin() + 64);
    append(combined.data(), combined.size());
    assert(media.data() != uncompacted);
    assert(media.frameSize() == data.size() && !std::memcmp(media.data(), data.data(), data.size()));
    media.consume(media.frameSize());
    assert(media.frameSize() == sizeof boundary && !std::memcmp(media.data(), &boundary, sizeof boundary));
    media.consume(media.frameSize());
    assert(!media.frameSize());
    append(data.data() + 64, data.size() - 64);
    assert(media.frameSize() == data.size() && !std::memcmp(media.data(), data.data(), data.size()));
    media.consume(media.frameSize());
    assert(!media.frameSize());

    frame.bytes = MIOS_MAX_ACCESS_UNIT + 1;
    append(&frame, sizeof frame);
    try { media.frameSize(); } catch (const std::runtime_error &) { return 0; }
    return 1;
}
