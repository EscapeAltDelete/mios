#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

namespace {
// Darwin's private socket ABI. Each entry describes one connected UDP datagram.
struct BatchMessage {
    void *name;
    socklen_t nameLength;
    iovec *vectors;
    int vectorCount;
    void *control;
    socklen_t controlLength;
    int flags;
    size_t dataLength;
};
static_assert(sizeof(BatchMessage) == 56);
using SendBatch = ssize_t (*)(int, const BatchMessage *, unsigned, int);
constexpr unsigned capacity = 32, packetCapacity = 1140, samples = 32;

struct Socket {
    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    Socket() { if (fd < 0) throw std::runtime_error("Open loopback socket"); }
    ~Socket() { close(fd); }
};

uint64_t clockNs(clockid_t clock) {
    timespec stamp{};
    if (clock_gettime(clock, &stamp)) throw std::runtime_error("Read benchmark clock");
    return static_cast<uint64_t>(stamp.tv_sec) * 1000000000 + stamp.tv_nsec;
}

void check(bool valid, const char *operation) {
    if (!valid) throw std::runtime_error(operation);
}

struct Sample {
    uint64_t wall = 0, cpu = 0;
    unsigned calls = 0;
};
}

int main(int argc, char **argv) {
    try {
        auto sendBatch = reinterpret_cast<SendBatch>(dlsym(RTLD_DEFAULT, "sendmsg_x"));
        if (!sendBatch) { std::puts("sendmsg_x=unavailable"); return 0; }
        const bool wifi = argc == 2;
        check(argc <= 2, "Invalid probe arguments");
        Socket receiver, sender;
        sockaddr_in local{};
        local.sin_len = sizeof local;
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof local;
        int buffer = 256 * 1024;
        if (wifi) {
            in_addr expected{};
            check(inet_pton(AF_INET, argv[1], &expected) == 1, "Invalid fixture peer address");
            local.sin_addr.s_addr = htonl(INADDR_ANY);
            timeval receiveTimeout{0, 400000};
            check(setsockopt(sender.fd, SOL_SOCKET, SO_RCVTIMEO, &receiveTimeout, sizeof receiveTimeout) == 0 &&
                bind(sender.fd, reinterpret_cast<sockaddr *>(&local), length) == 0 &&
                getsockname(sender.fd, reinterpret_cast<sockaddr *>(&local), &length) == 0, "Bind scoped UDP fixture");
            std::printf("ready_port=%u\n", ntohs(local.sin_port));
            std::fflush(stdout);
            sockaddr_in peer{};
            unsigned char marker = 0;
            length = sizeof peer;
            check(recvfrom(sender.fd, &marker, sizeof marker, 0, reinterpret_cast<sockaddr *>(&peer), &length) == 1 &&
                marker == 1 && peer.sin_addr.s_addr == expected.s_addr &&
                connect(sender.fd, reinterpret_cast<sockaddr *>(&peer), length) == 0, "Authenticate fixture source address");
        } else {
            check(setsockopt(receiver.fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof buffer) == 0, "Set fixture receive buffer");
            check(bind(receiver.fd, reinterpret_cast<sockaddr *>(&local), length) == 0 &&
                getsockname(receiver.fd, reinterpret_cast<sockaddr *>(&local), &length) == 0 &&
                connect(sender.fd, reinterpret_cast<sockaddr *>(&local), length) == 0, "Connect benchmark UDP loopback");
        }
        std::array<std::array<unsigned char, packetCapacity>, capacity> packets;
        std::array<iovec, capacity> vectors{};
        std::array<BatchMessage, capacity> messages{};
        for (size_t i = 0; i < capacity; ++i) {
            for (size_t j = 0; j < packetCapacity; ++j) packets[i][j] = static_cast<unsigned char>(i * 43 + j * 13);
            vectors[i] = {packets[i].data(), packetCapacity - i % 7};
            messages[i].vectors = &vectors[i];
            messages[i].vectorCount = 1;
        }
        auto receive = [&](unsigned count) {
            if (wifi) {
                unsigned char received = 0;
                check(recv(sender.fd, &received, sizeof received, 0) == 1 && received == count, "Remote fixture did not verify every datagram");
                return;
            }
            std::array<unsigned char, packetCapacity> packet;
            for (unsigned i = 0; i < count; ++i) {
                ssize_t size = recv(receiver.fd, packet.data(), packet.size(), MSG_DONTWAIT);
                if (size < 0 && errno == EAGAIN) {
                    pollfd ready{receiver.fd, POLLIN, 0};
                    check(poll(&ready, 1, 150) == 1, "Wait for benchmark UDP datagram");
                    size = recv(receiver.fd, packet.data(), packet.size(), MSG_DONTWAIT);
                }
                check(size == static_cast<ssize_t>(vectors[i].iov_len) &&
                    !std::memcmp(packet.data(), packets[i].data(), static_cast<size_t>(size)), "Datagram size, order or payload changed");
            }
        };
        auto sample = [&](unsigned fragments, unsigned batch, bool batched) {
            Sample total;
            for (unsigned offset = 0; offset < fragments; offset += batch) {
                unsigned count = std::min(batch, fragments - offset);
                const auto wall = clockNs(CLOCK_MONOTONIC), cpu = clockNs(CLOCK_THREAD_CPUTIME_ID);
                if (batched) {
                    for (unsigned sent = 0; sent < count;) {
                        ssize_t accepted = sendBatch(sender.fd, messages.data() + sent, count - sent, MSG_DONTWAIT);
                        check(accepted > 0 && accepted <= static_cast<ssize_t>(count - sent), "Batch send did not make bounded progress");
                        sent += static_cast<unsigned>(accepted);
                        ++total.calls;
                    }
                } else {
                    for (unsigned i = 0; i < count; ++i)
                        check(send(sender.fd, vectors[i].iov_base, vectors[i].iov_len, MSG_DONTWAIT) ==
                              static_cast<ssize_t>(vectors[i].iov_len), "Send fixture datagram");
                    total.calls += count;
                }
                total.cpu += clockNs(CLOCK_THREAD_CPUTIME_ID) - cpu;
                total.wall += clockNs(CLOCK_MONOTONIC) - wall;
                receive(count);
            }
            return total;
        };
        sample(32, 32, true);
        const unsigned trials = wifi ? 12 : samples;
        for (unsigned fragments : {96u, 469u}) {
            for (unsigned batch : {8u, 16u, 32u}) {
                std::array<Sample, samples> control{}, trial{};
                for (unsigned i = 0; i < trials; ++i) {
                    if (i % 2) trial[i] = sample(fragments, batch, true);
                    control[i] = sample(fragments, batch, false);
                    if (!(i % 2)) trial[i] = sample(fragments, batch, true);
                }
                for (bool batched : {false, true}) {
                    auto &results = batched ? trial : control;
                    std::array<uint64_t, samples> cpu{}, wall{};
                    unsigned calls = 0;
                    for (unsigned i = 0; i < trials; ++i) {
                        cpu[i] = results[i].cpu;
                        wall[i] = results[i].wall;
                        calls += results[i].calls;
                    }
                    std::sort(cpu.begin(), cpu.begin() + trials);
                    std::sort(wall.begin(), wall.begin() + trials);
                    unsigned median = (trials - 1) / 2, tail = (trials * 95 + 99) / 100 - 1;
                    std::printf("fragments=%u batch=%u mode=%s n=%u calls=%u cpu_p50_ns=%llu cpu_p95_ns=%llu wall_p50_ns=%llu wall_p95_ns=%llu\n",
                        fragments, batch, batched ? "batch" : "send", trials, calls,
                        static_cast<unsigned long long>(cpu[median]), static_cast<unsigned long long>(cpu[tail]),
                        static_cast<unsigned long long>(wall[median]), static_cast<unsigned long long>(wall[tail]));
                }
            }
        }
        std::puts("datagram_integrity=verified");
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s (errno=%d)\n", error.what(), errno);
        return 1;
    }
}
