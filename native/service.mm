#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#include "../common/tls.h"
#include "../common/rtp.h"
#include "relay.h"
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <unistd.h>
#include <dlfcn.h>
#include <os/log.h>
#include <sys/un.h>
#include <pwd.h>
#include <limits.h>
#include <stddef.h>
#include <set>
#include <memory>
#include <chrono>
#include <cstdio>
#include <time.h>
extern char **environ;

static volatile sig_atomic_t terminateService, reloadClients, reapClients;
static volatile sig_atomic_t signalWrite = -1;
static int signalRead = -1;
static void serviceSignal(int value) {
    int saved = errno;
    if (value == SIGCHLD) reapClients = 1;
    else if (value == SIGHUP) reloadClients = 1;
    else terminateService = 1;
    if (signalWrite >= 0) { unsigned char byte = 1; ssize_t ignored = write(signalWrite, &byte, 1); (void)ignored; }
    errno = saved;
}
static bool prepareSignals(void) {
    int descriptors[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, descriptors)) return false;
    signalRead = descriptors[0]; signalWrite = descriptors[1];
    for (int fd : descriptors) if (fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) return false;
    struct sigaction action{}; action.sa_handler = serviceSignal; sigemptyset(&action.sa_mask);
    for (int value : {SIGTERM, SIGINT, SIGHUP, SIGCHLD}) if (sigaction(value, &action, nullptr)) return false;
    return true;
}
static void closeSignals(void) {
    int output = signalWrite; signalWrite = -1;
    if (signalRead >= 0) { close(signalRead); signalRead = -1; }
    if (output >= 0) close(output);
}
static void require(bool valid, const char *message) { if (!valid) throw std::runtime_error(message); }
static void nonblocking(int fd) { require(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) == 0, "Configure nonblocking service I/O"); }
static bool waitSocket(int fd, short events, int milliseconds) {
    require(!terminateService, "Native service is shutting down");
    pollfd ready[] = {{fd, events, 0}, {signalRead, POLLIN, 0}};
    int result = poll(ready, 2, milliseconds);
    if (result < 0 && errno == EINTR) return false;
    require(result >= 0, "Wait for native network I/O");
    if (ready[1].revents) { unsigned char signals[32]; while (read(signalRead, signals, sizeof signals) > 0) {} }
    require(!terminateService, "Native service is shutting down");
    return ready[0].revents != 0;
}
static void waitTLS(SSL *tls, int error, std::chrono::steady_clock::time_point deadline) {
    require(error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE, "Native TLS protocol or connection error");
    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    require(remaining > 0, "Native authentication or control request timed out");
    int wait = static_cast<int>(remaining); timeval retry{};
    if (SSL_is_dtls(tls) && DTLSv1_get_timeout(tls, &retry)) wait = std::min(wait, static_cast<int>(retry.tv_sec * 1000 + (retry.tv_usec + 999) / 1000));
    if (!waitSocket(SSL_get_fd(tls), error == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN, wait) && SSL_is_dtls(tls))
        require(DTLSv1_handle_timeout(tls) >= 0, "Retransmit DTLS handshake");
}
static void tlsWrite(SSL *tls, const void *data, size_t size) {
    auto *bytes = static_cast<const unsigned char *>(data);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (size) {
        int count = SSL_write(tls, bytes, static_cast<int>(std::min(size, size_t(16384))));
        if (count > 0) { bytes += count; size -= count; }
        else waitTLS(tls, SSL_get_error(tls, count), deadline);
    }
}
static void tlsRead(SSL *tls, void *data, size_t size) {
    auto *bytes = static_cast<unsigned char *>(data);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (size) {
        int count = SSL_read(tls, bytes, static_cast<int>(size));
        if (count > 0) { bytes += count; size -= count; }
        else waitTLS(tls, SSL_get_error(tls, count), deadline);
    }
}

// Foreground UIKit pairing: the service creates this short-lived local socket
// only while a first-time TLS enrollment is pending. No idle background UI,
// SpringBoard hooks, polling loops or unauthenticated remote approval.
static bool pairingAppPeer(int socket, NSString *directory) {
    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;
    struct passwd *mobile = getpwnam("mobile");
    if (!mobile || getpeereid(socket, &uid, &gid) || uid != mobile->pw_uid) return false;
    pid_t pid = -1;
    socklen_t size = sizeof(pid);
    if (getsockopt(socket, SOL_LOCAL, LOCAL_PEERPID, &pid, &size) || size != sizeof(pid) || pid <= 0) return false;
    NSString *bootstrap = [[[directory stringByDeletingLastPathComponent]
        stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];
    NSString *expected = [bootstrap stringByAppendingPathComponent:@"Applications/MiosPair.app/MiosPair"];
    char installed[PATH_MAX] = {0}, actual[PATH_MAX] = {0}, observed[PATH_MAX] = {0};
    struct stat binary;
    using ProcessPath = int (*)(int, void *, uint32_t);
    auto processPath = reinterpret_cast<ProcessPath>(dlsym(RTLD_DEFAULT, "proc_pidpath"));
    if (!processPath ||
        !realpath(expected.fileSystemRepresentation, installed) ||
        stat(installed, &binary) || binary.st_uid != 0 || !S_ISREG(binary.st_mode) ||
        (binary.st_mode & 0022) ||
        processPath(pid, observed, sizeof(observed)) <= 0 ||
        !realpath(observed, actual)) return false;
    return strcmp(installed, actual) == 0;
}

// Each authorized computer has its own immutable certificate fingerprint record.
static NSString *pairedPeerPath(NSString *directory, const unsigned char peer[32]) {
    static const char hex[] = "0123456789abcdef";
    char name[65];
    for (unsigned index = 0; index < 32; ++index) {
        name[index * 2] = hex[peer[index] >> 4];
        name[index * 2 + 1] = hex[peer[index] & 15];
    }
    name[64] = '\0';
    return [[directory stringByAppendingPathComponent:@"peers"]
        stringByAppendingPathComponent:[NSString stringWithUTF8String:name]];
}

static bool trustedPeer(NSString *directory, const unsigned char peer[32]) {
    NSData *record = [NSData dataWithContentsOfFile:pairedPeerPath(directory, peer)];
    return record.length == 32 && CRYPTO_memcmp(record.bytes, peer, 32) == 0;
}

static unsigned char approvePair(SSL *tls, NSString *directory, const unsigned char peer[32]) {
    if (![directory hasSuffix:@"/var/lib/mios"]) return 4;
    NSString *bootstrap = [[[directory stringByDeletingLastPathComponent]
        stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];
    NSString *socketDirectory = [bootstrap stringByAppendingPathComponent:@"var/mp"];
    NSString *socketPath = [socketDirectory stringByAppendingPathComponent:@"s"];
    NSString *lockPath = [directory stringByAppendingPathComponent:@"pair.lock"];
    int ownership = open(lockPath.fileSystemRepresentation, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (ownership < 0) return 4;
    if (flock(ownership, LOCK_EX | LOCK_NB)) { close(ownership); return 3; }

    unsigned char result = 2; // No independently verified on-device approval.
    int listener = -1, local = -1;
    bool bound = false;
    @try {
        // Reject directory tampering and avoid exposing private pairing state.
        struct stat directoryInfo;
        if (lstat(socketDirectory.fileSystemRepresentation, &directoryInfo) ||
            !S_ISDIR(directoryInfo.st_mode) || directoryInfo.st_uid != 0 ||
            (directoryInfo.st_mode & 0022)) { result = 4; return result; }
        const char *path = socketPath.fileSystemRepresentation;
        if (strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) { result = 4; return result; }
        struct passwd *mobile = getpwnam("mobile");
        if (!mobile) { result = 4; return result; }
        struct stat stale;
        if (!lstat(path, &stale)) {
            if (!S_ISSOCK(stale.st_mode) || stale.st_uid != mobile->pw_uid || unlink(path)) {
                result = 4; return result;
            }
        } else if (errno != ENOENT) { result = 4; return result; }
        listener = socket(AF_UNIX, SOCK_STREAM, 0);
        if (listener < 0) { result = 4; return result; }
        struct sockaddr_un address{};
        address.sun_family = AF_UNIX;
        memcpy(address.sun_path, path, strlen(path) + 1);
        address.sun_len = (uint8_t)(offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1);
        if (bind(listener, reinterpret_cast<const struct sockaddr *>(&address), address.sun_len)) {
            result = 4; return result;
        }
        bound = true;
        if (chown(path, mobile->pw_uid, 0) || chmod(path, 0600) || listen(listener, 1)) {
            result = 4; return result;
        }
        char code[40] = {};
        if (!miosPairCode(tls, code)) { result = 4; return result; }
        bool windowsConfirmed = false, ipadApproved = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
        // Wait only for incoming connection, approval or TLS confirmation.
        while (!terminateService && !(windowsConfirmed && ipadApproved)) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                std::chrono::steady_clock::now()).count();
            if (ms <= 0) break;
            if (!windowsConfirmed && SSL_pending(tls)) {
                unsigned char answer = 0;
                int count = SSL_read(tls, &answer, 1);
                if (count == 1) { if (answer != 1) break; windowsConfirmed = true; continue; }
                int error = SSL_get_error(tls, count);
                if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) break;
            }
            pollfd fds[] = {{listener, (short)(local < 0 ? POLLIN : 0), 0},
                {local, (short)(local >= 0 && !ipadApproved ? POLLIN : 0), 0},
                {SSL_get_fd(tls), (short)(windowsConfirmed ? 0 : SSL_want_write(tls) ? POLLOUT : POLLIN), 0},
                {signalRead, POLLIN, 0}};
            int ready = poll(fds, 4, static_cast<int>(ms));
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0 || fds[3].revents) break;
            if (fds[0].revents) {
                int candidate = accept(listener, nullptr, nullptr);
                if (candidate >= 0) {
                    if (local < 0 && pairingAppPeer(candidate, directory)) {
                        local = candidate;
                        size_t written = 0;
                        while (written < sizeof(code)) {
                            ssize_t count = send(local, code + written, sizeof(code) - written, 0);
                            if (count < 0 && errno == EINTR) continue;
                            if (count <= 0) break;
                            written += static_cast<size_t>(count);
                        }
                        if (written != sizeof(code)) break;
                    } else close(candidate);
                }
            }
            if (fds[1].revents) {
                unsigned char answer = 0;
                int count = recv(local, &answer, 1, 0);
                if (count != 1 || answer != 1) break;
                ipadApproved = true;
            }
            if (fds[2].revents) {
                unsigned char answer = 0;
                int count = SSL_read(tls, &answer, 1);
                if (count == 1) { if (answer != 1) break; windowsConfirmed = true; }
                else {
                    int error = SSL_get_error(tls, count);
                    if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) break;
                }
            }
        }
        if (windowsConfirmed && ipadApproved && !terminateService) {
            NSData *pin = [NSData dataWithBytes:peer length:32];
            result = [pin writeToFile:pairedPeerPath(directory, peer)
                options:NSDataWritingAtomic error:NULL] ? 1 : 4;
        }
        if (local >= 0) { unsigned char answer = result == 1 ? 1 : 0; send(local, &answer, 1, 0); }
        return result;
    } @finally {
        if (local >= 0) close(local);
        if (listener >= 0) close(listener);
        if (bound) unlink(socketPath.fileSystemRepresentation);
        close(ownership);
    }
}

static SSL *datagramSession(SSL *control, SSL_CTX *context, int &socket, const unsigned char peer[32]) {
    sockaddr_in address{}; socklen_t length = sizeof address;
    require(getpeername(SSL_get_fd(control), reinterpret_cast<sockaddr *>(&address), &length) == 0, "Read authenticated network peer");
    socket = ::socket(AF_INET, SOCK_DGRAM, 0); require(socket >= 0, "Create DTLS socket");
    sockaddr_in local{}; local.sin_family = AF_INET;
    require(bind(socket, reinterpret_cast<sockaddr *>(&local), sizeof local) == 0, "Bind DTLS service");
    length = sizeof local; require(getsockname(socket, reinterpret_cast<sockaddr *>(&local), &length) == 0, "Read DTLS service port");
    uint32_t port = ntohs(local.sin_port); tlsWrite(control, &port, sizeof port);
    timeval timeout{5, 0}; setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    unsigned char first[1500]; sockaddr_in source{}; length = sizeof source;
    nonblocking(socket);
    require(waitSocket(socket, POLLIN, 5000), "DTLS peer did not arrive");
    ssize_t count = recvfrom(socket, first, sizeof first, MSG_PEEK, reinterpret_cast<sockaddr *>(&source), &length);
    require(count > 0 && source.sin_addr.s_addr == address.sin_addr.s_addr, "DTLS peer did not match authenticated connection");
    require(connect(socket, reinterpret_cast<sockaddr *>(&source), sizeof source) == 0, "Connect DTLS peer");
    SSL *tls = SSL_new(context); require(tls != nullptr, "Create DTLS session");
    BIO *bio = BIO_new_dgram(socket, BIO_NOCLOSE);
    if (!bio) { SSL_free(tls); throw std::runtime_error("Create DTLS datagram BIO"); }
    BIO_ctrl(bio, BIO_CTRL_DGRAM_SET_CONNECTED, 0, &source); BIO_ctrl(bio, BIO_CTRL_DGRAM_SET_RECV_TIMEOUT, 0, &timeout);
    SSL_set_bio(tls, bio, bio); SSL_set_mtu(tls, 1200); nonblocking(socket);
    try {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        for (;;) { int result = SSL_accept(tls); if (result == 1) break; waitTLS(tls, SSL_get_error(tls, result), deadline); }
    } catch (...) { SSL_free(tls); throw; }
    X509 *certificate = SSL_get1_peer_certificate(tls); unsigned char actual[32];
    bool valid = miosFingerprint(certificate, actual) && CRYPTO_memcmp(peer, actual, 32) == 0;
    X509_free(certificate);
    if (!valid) { SSL_free(tls); throw std::runtime_error("DTLS identity differs from paired control identity"); }
    return tls;
}

// The private Darwin socket ABI describes one connected UDP datagram per entry.
struct UDPMessage {
    void *name;
    socklen_t nameLength;
    iovec *vectors;
    int vectorCount;
    void *control;
    socklen_t controlLength;
    int flags;
    size_t dataLength;
};
static_assert(sizeof(UDPMessage) == 56);
using SendUDPBatch = ssize_t (*)(int, const UDPMessage *, unsigned, int);
constexpr unsigned udpBatchSize = 16;

struct VideoDatagrams {
    std::array<RTPSender::Datagram, udpBatchSize> packets;
    std::array<iovec, udpBatchSize> vectors;
    std::array<UDPMessage, udpBatchSize> messages{};
    VideoDatagrams() {
        for (unsigned i = 0; i < udpBatchSize; ++i) {
            vectors[i].iov_base = packets[i].data();
            messages[i].vectors = &vectors[i];
            messages[i].vectorCount = 1;
        }
    }
    bool send(int udp, SendUDPBatch sendBatch, const int *lengths, unsigned count) {
        for (unsigned i = 0; i < count; ++i) vectors[i].iov_len = static_cast<size_t>(lengths[i]);
        for (unsigned next = 0; next < count;) {
            const ssize_t sent = sendBatch(udp, messages.data() + next, count - next, 0);
            if (sent <= 0 || sent > static_cast<ssize_t>(count - next)) return false;
            next += static_cast<unsigned>(sent);
        }
        return true;
    }
};

struct UsbProbeTiming {
    uint64_t ssl = 0, socket = 0, writable = 0, other = 0, started = 0;
    unsigned calls = 0;
};
static uint64_t usbProbeNow() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static long usbProbeSocket(BIO *bio, int operation, const char *, size_t, int, long, int result, size_t *) {
    if ((operation & ~BIO_CB_RETURN) == BIO_CB_WRITE) {
        const int saved = errno;
        auto *timing = reinterpret_cast<UsbProbeTiming *>(BIO_get_callback_arg(bio));
        if (operation & BIO_CB_RETURN) timing->socket += usbProbeNow() - timing->started;
        else timing->started = usbProbeNow();
        errno = saved;
    }
    return result;
}

static void bridge(SSL *tls, int network, const char *executable, unsigned channel, int udp, SSL *dtls, NSString *state) {
    int pipes[3][2];
    for (auto &p : pipes) require(pipe(p) == 0, "Create isolated native worker pipe");
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    require(posix_spawn_file_actions_init(&actions) == 0 && posix_spawnattr_init(&attributes) == 0, "Prepare native worker launch");
    int error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    for (int index = 0; index < 3 && !error; ++index)
        error = posix_spawn_file_actions_adddup2(&actions, pipes[index][index ? 1 : 0], index);
    const char *mode = channel == MIOS_VIDEO ? "--stream" : channel == MIOS_AUDIO ? "--audio" : "--input";
    __attribute__((objc_precise_lifetime)) NSString *cache = channel == MIOS_VIDEO ? [state stringByAppendingPathComponent:@"encoder-capabilities.plist"] : nil;
    char *arguments[] = {const_cast<char *>(executable), const_cast<char *>(mode),
        const_cast<char *>(cache.fileSystemRepresentation), NULL};
    pid_t child = 0;
    if (!error) error = posix_spawn(&child, executable, &actions, &attributes, arguments, environ);
    posix_spawn_file_actions_destroy(&actions); posix_spawnattr_destroy(&attributes);
    require(error == 0, "Start isolated native worker");
    close(pipes[0][0]); close(pipes[1][1]); close(pipes[2][1]);
    int input = pipes[0][1], output = pipes[1][0], errors = pipes[2][0];
    std::vector<unsigned char> incoming, workerControl, requests;
    ServiceRecord outgoing;
    const size_t mediaHeader = channel == MIOS_VIDEO ? sizeof(MIOSWireFrame) : sizeof(MIOSWireAudioBlock);
    MediaPipe media(mediaHeader, channel == MIOS_VIDEO ? MIOS_MAX_ACCESS_UNIT : 4096);
    size_t sent = 0, written = 0;
    bool outputOpen = true, errorsOpen = true, networkOpen = true;
    bool finishInput = false, relayDiagnostics = false, statusLineOpen = false;
    NSString *usbProbe = channel == MIOS_VIDEO && !dtls ?
        [NSString stringWithContentsOfFile:[state stringByAppendingPathComponent:@"targeted-benchmark"] encoding:NSASCIIStringEncoding error:NULL] : nil;
    const bool directProbe = usbProbe.intValue == 1;
    UsbProbeTiming probeTiming;
    bool benchmark = false;
    std::array<char, 192> benchmarkStatus{};
    unsigned benchmarkStatusLength = 0;
    auto writeRecord = [&] {
        uint64_t begin = benchmark ? usbProbeNow() : 0;
        int count = SSL_write(tls, outgoing.bytes.data() + sent, static_cast<int>(outgoing.size - sent));
        if (count > 0) sent += static_cast<size_t>(count);
        else require(SSL_get_error(tls, count) == SSL_ERROR_WANT_READ || SSL_get_error(tls, count) == SSL_ERROR_WANT_WRITE, "Write native service record");
        if (benchmark) { probeTiming.ssl += usbProbeNow() - begin; ++probeTiming.calls; }
    };
    unsigned formatRemaining = channel == MIOS_VIDEO ? sizeof MIOS_CAPTURE_READY - 1 + sizeof(MIOSWireCapabilities) :
        channel == MIOS_AUDIO ? sizeof(MIOSWireAudioFormat) : 0;
    std::unique_ptr<SecureRTP> security;
    std::unique_ptr<RTPSender> sender;
    if (dtls) { security = std::make_unique<SecureRTP>(dtls, true); sender = std::make_unique<RTPSender>(*security); }
    const auto sendBatch = dtls && channel == MIOS_VIDEO ?
        reinterpret_cast<SendUDPBatch>(dlsym(RTLD_DEFAULT, "sendmsg_x")) : nullptr;
    std::unique_ptr<VideoDatagrams> datagrams(sendBatch ? new VideoDatagrams : nullptr);
    nonblocking(network); nonblocking(input); nonblocking(output); nonblocking(errors);
    auto command = [&](uint64_t value) {
        auto *p = reinterpret_cast<unsigned char *>(&value); incoming.insert(incoming.end(), p, p + sizeof value);
    };
    try {
        while (!terminateService && (outputOpen || errorsOpen || sent < outgoing.size)) {
            pollfd fds[] = {{network, static_cast<short>((incoming.size() == written ? POLLIN : 0) | (sent < outgoing.size ? POLLOUT : 0)), 0},
                {input, static_cast<short>(written < incoming.size() ? POLLOUT : 0), 0},
                {outputOpen ? output : -1, static_cast<short>(sent == outgoing.size ? POLLIN : 0), 0},
                {errorsOpen ? errors : -1, static_cast<short>(sent == outgoing.size ? POLLIN : 0), 0}, {signalRead, POLLIN, 0}};
            uint64_t waitBegin = benchmark ? usbProbeNow() : 0;
            int ready = SSL_pending(tls) && incoming.size() == written ? 1 : poll(fds, 5, -1);
            if (benchmark && ready >= 0)
                (sent < outgoing.size ? probeTiming.writable : probeTiming.other) += usbProbeNow() - waitBegin;
            if (ready < 0 && errno == EINTR) { if (terminateService) { networkOpen = false; break; } continue; }
            require(ready >= 0, "Wait for native service I/O");
            if (fds[4].revents) {
                unsigned char signals[32]; while (read(signalRead, signals, sizeof signals) > 0) {}
                if (terminateService) { networkOpen = false; break; }
            }
            if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) || (SSL_pending(tls) && incoming.size() == written)) {
                unsigned char bytes[16384]; int count = SSL_read(tls, bytes, sizeof bytes);
                if (count > 0) {
                    requests.insert(requests.end(), bytes, bytes + count);
                    while (requests.size() >= sizeof(MIOSRecord)) {
                        MIOSRecord request; std::memcpy(&request, requests.data(), sizeof request);
                        require(request.size <= 16384 && (request.type == MIOS_DATA || (request.type == 4 && !request.size)), "Invalid client service record");
                        if (requests.size() < sizeof request + request.size) break;
                        if (request.type == 4) finishInput = true;
                        else {
                            require(!finishInput, "Input after service shutdown");
                            auto begin = requests.begin() + sizeof request;
                            if (usbProbe && !benchmark && request.size == 5 * sizeof(uint64_t)) {
                                uint64_t command, sentinel;
                                std::memcpy(&command, &*begin, sizeof command);
                                std::memcpy(&sentinel, &*(begin + 4 * sizeof(uint64_t)), sizeof sentinel);
                                if (command == MIOS_CONSUMER_MODE && sentinel == UINT32_MAX) {
                                    benchmark = true;
                                    BIO *socketBio = SSL_get_wbio(tls);
                                    BIO_set_callback_arg(socketBio, reinterpret_cast<char *>(&probeTiming));
                                    BIO_set_callback_ex(socketBio, usbProbeSocket);
                                }
                            } else if (benchmark && request.size == sizeof(uint64_t)) {
                                uint64_t index;
                                std::memcpy(&index, &*begin, sizeof index);
                                require(index < 20 && !benchmarkStatusLength, "Invalid probe frame receipt");
                                int length = std::snprintf(benchmarkStatus.data(), benchmarkStatus.size(),
                                    "MIOS_USB_RELAY %u %u %llu %llu %llu %llu %u\n",
                                    static_cast<unsigned>(index), static_cast<unsigned>(directProbe),
                                    static_cast<unsigned long long>(probeTiming.ssl), static_cast<unsigned long long>(probeTiming.socket),
                                    static_cast<unsigned long long>(probeTiming.writable), static_cast<unsigned long long>(probeTiming.other), probeTiming.calls);
                                require(length > 0 && static_cast<size_t>(length) < benchmarkStatus.size(), "Format probe telemetry");
                                benchmarkStatusLength = static_cast<unsigned>(length);
                                probeTiming = {};
                            }
                            if (dtls && channel == MIOS_VIDEO) workerControl.insert(workerControl.end(), begin, begin + request.size);
                            else {
                                // The existing audio clock request also opts in to relay diagnostics.
                                if (dtls && channel == MIOS_AUDIO && request.size == 2 * sizeof(uint64_t)) {
                                    uint64_t value; std::memcpy(&value, requests.data() + sizeof request, sizeof value);
                                    if (value == MIOS_CONSUMER_CLOCK) relayDiagnostics = true;
                                }
                                incoming.insert(incoming.end(), begin, begin + request.size);
                            }
                        }
                        requests.erase(requests.begin(), requests.begin() + sizeof request + request.size);
                    }
                    if (dtls && channel == MIOS_VIDEO) {
                        while (workerControl.size() >= 8) {
                            uint64_t value; std::memcpy(&value, workerControl.data(), 8);
                            size_t length = value == MIOS_CONSUMER_MODE ? 40 : value == MIOS_CONSUMER_CLOCK ? 16 : 8;
                            if (workerControl.size() < length) break;
                            if (value == MIOS_CONSUMER_DIAGNOSTICS) relayDiagnostics = true;
                            if (value > UINT64_MAX - 16) incoming.insert(incoming.end(), workerControl.begin(), workerControl.begin() + length);
                            workerControl.erase(workerControl.begin(), workerControl.begin() + length);
                        }
                    }
                } else if (SSL_get_error(tls, count) != SSL_ERROR_WANT_READ && SSL_get_error(tls, count) != SSL_ERROR_WANT_WRITE) { networkOpen = false; break; }
            }
            if (sent < outgoing.size) writeRecord();
            if (sent == outgoing.size && benchmarkStatusLength && !statusLineOpen) {
                outgoing.copy(MIOS_STATUS, benchmarkStatus.data(), benchmarkStatusLength);
                sent = 0; benchmarkStatusLength = 0;
            }
            if (fds[1].revents & (POLLOUT | POLLERR)) {
                ssize_t count = write(input, incoming.data() + written, incoming.size() - written);
                if (count > 0) { written += static_cast<size_t>(count); if (written == incoming.size()) { incoming.clear(); written = 0; } }
                else require(errno == EINTR || errno == EAGAIN, "Write native worker command");
            }
            if (finishInput && incoming.empty() && input >= 0) { close(input); input = -1; }
            for (unsigned index = 2; index < 4 && sent == outgoing.size; ++index) {
                bool &open = index == 2 ? outputOpen : errorsOpen;
                if (!open || !(fds[index].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                const bool assemble = index == 2 && dtls;
                auto *bytes = assemble ? media.appendBuffer() : outgoing.payload();
                ssize_t count = read(fds[index].fd, bytes, workerReadSize);
                if (!count) { open = false; continue; }
                if (count < 0) { require(errno == EINTR || errno == EAGAIN, "Read native worker output"); continue; }
                outgoing.reset(); sent = 0;
                if (!assemble) {
                    if (index == 3) statusLineOpen = bytes[count - 1] != '\n';
                    outgoing.finish(index == 3 ? MIOS_STATUS : MIOS_DATA, static_cast<unsigned>(count));
                    if (index == 2 && benchmark && directProbe) writeRecord();
                    continue;
                }
                unsigned at = 0;
                if (formatRemaining) {
                    at = std::min(formatRemaining, static_cast<unsigned>(count)); formatRemaining -= at;
                    outgoing.copy(MIOS_DATA, bytes, at);
                }
                media.commit(static_cast<size_t>(count));
                media.consume(at);
                uint64_t firstAudioFailure = 0;
                unsigned audioFailures = 0;
                int firstAudioError = 0;
                while (!formatRemaining) {
                    size_t frameSize = media.frameSize();
                    if (!frameSize) break;
                    const auto *frameData = media.data();
                    uint32_t magic; std::memcpy(&magic, frameData, sizeof magic);
                    if (magic != MIOS_BOUNDARY_MAGIC) {
                        uint32_t timestamp; uint64_t seq; std::memcpy(&seq, frameData + 8, 8);
                        unsigned codec = 0;
                        if (channel == MIOS_VIDEO) {
                            MIOSWireFrame frame; std::memcpy(&frame, frameData, sizeof frame); codec = frame.codec;
                            timestamp = static_cast<uint32_t>(frame.presentation_ns / 100000 * 9);
                        } else {
                            MIOSWireAudioBlock block; std::memcpy(&block, frameData, sizeof block); timestamp = static_cast<uint32_t>(block.sample_position);
                        }
                        uint64_t sendBegin = relayDiagnostics && channel == MIOS_VIDEO ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
                        int socketError = 0;
                        const auto metadataSize = static_cast<unsigned>(mediaHeader);
                        const auto payloadSize = static_cast<unsigned>(frameSize - mediaHeader);
                        const auto *payload = frameData + mediaHeader;
                        bool delivered;
                        if (datagrams) {
                            delivered = sender->send(frameData, metadataSize, payload, payloadSize, codec, timestamp, datagrams->packets,
                                [&](RTPSender::Datagram *, const int *lengths, unsigned count) {
                                    return datagrams->send(udp, sendBatch, lengths, count);
                                });
                        } else {
                            delivered = sender->send(frameData, metadataSize, payload, payloadSize, codec, timestamp, [&](const void *p, int n) {
                                ssize_t result = send(udp, p, static_cast<size_t>(n), 0);
                                if (result == n) return true;
                                socketError = result < 0 ? errno : EIO;
                                return false;
                            });
                        }
                        if (channel == MIOS_VIDEO) {
                            uint64_t sendEnd = relayDiagnostics ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
                            command(seq);
                            if (!delivered) command(MIOS_CONSUMER_KEYFRAME);
                            // Relay lines must not split an in-progress worker status line.
                            if (relayDiagnostics && !statusLineOpen) {
                                char timing[relayTimingLineSize];
                                int length = std::snprintf(timing, sizeof timing,
                                    "MIOS_RELAY {\"sequence\":%llu,\"begin_ns\":%llu,\"end_ns\":%llu,\"delivered\":%u}\n",
                                    static_cast<unsigned long long>(seq), static_cast<unsigned long long>(sendBegin),
                                    static_cast<unsigned long long>(sendEnd), static_cast<unsigned>(delivered));
                                require(length > 0 && static_cast<size_t>(length) < sizeof timing, "Format media relay timing failed");
                                outgoing.appendStatus(timing, static_cast<unsigned>(length));
                            }
                        } else if (relayDiagnostics && !delivered) {
                            if (!audioFailures) { firstAudioFailure = seq; firstAudioError = socketError; }
                            ++audioFailures;
                        }
                    }
                    media.consume(frameSize);
                }
                if (audioFailures && !statusLineOpen) {
                    char timing[relayTimingLineSize];
                    int length = std::snprintf(timing, sizeof timing,
                        "MIOS_AUDIO_SEND_ERROR {\"sequence\":%llu,\"failed\":%u,\"socket_error\":%d}\n",
                        static_cast<unsigned long long>(firstAudioFailure), audioFailures, firstAudioError);
                    require(length > 0 && static_cast<size_t>(length) < sizeof timing, "Format audio relay failure failed");
                    outgoing.appendStatus(timing, static_cast<unsigned>(length));
                }
            }
        }
    } catch (...) { networkOpen = false; }
    if (benchmark) {
        BIO_set_callback_ex(SSL_get_wbio(tls), nullptr);
        BIO_set_callback_arg(SSL_get_wbio(tls), nullptr);
    }
    if (terminateService) networkOpen = false;
    if (input >= 0) close(input);
    close(output); close(errors);
    if (!networkOpen) kill(child, SIGTERM);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (networkOpen) {
        uint32_t code = WIFEXITED(status) ? static_cast<uint32_t>(WEXITSTATUS(status)) : 1;
        MIOSRecord end{MIOS_EXIT, sizeof code}; tlsWrite(tls, &end, sizeof end); tlsWrite(tls, &code, sizeof code);
    }
}

static void connection(int socket, SSL_CTX *context, SSL_CTX *datagram, NSString *state, const char *executable) {
    SSL *tls = SSL_new(context), *dtls = nullptr; int udp = -1;
    try {
        require(tls != nullptr && SSL_set_fd(tls, socket), "Create secure service connection");
        timeval timeout{8, 0}; setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout); setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
        nonblocking(socket);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        for (;;) { int result = SSL_accept(tls); if (result == 1) break; waitTLS(tls, SSL_get_error(tls, result), deadline); }
        X509 *certificate = SSL_get1_peer_certificate(tls); unsigned char peer[32];
        bool valid = miosFingerprint(certificate, peer); X509_free(certificate); require(valid, "Missing client identity");
        uint32_t request[3]; tlsRead(tls, request, sizeof request);
        require(request[0] == MIOS_SERVICE_MAGIC && request[1] >= MIOS_VIDEO && request[1] <= MIOS_REVOKE && request[2] <= 1, "Unsupported native service request");
        bool authorized = trustedPeer(state, peer);
        if (request[1] == MIOS_PAIR) {
            timeout.tv_sec = 50; setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
            unsigned char result = approvePair(tls, state, peer);
            tlsWrite(tls, &result, 1);
        } else {
            require(authorized, "Computer is not paired");
            if (request[1] == MIOS_REVOKE) {
                NSString *record = pairedPeerPath(state, peer);
                if (unlink(record.fileSystemRepresentation) != 0)
                    require(errno == ENOENT, "Revoke paired computer");
                unsigned char result = 1; tlsWrite(tls, &result, 1); kill(getppid(), SIGHUP);
            } else {
                if (request[2]) { require(request[1] != MIOS_INPUT, "Input requires its ordered channel"); dtls = datagramSession(tls, datagram, udp, peer); }
                bridge(tls, socket, executable, request[1], udp, dtls, state);
            }
        }
    } catch (const std::exception &) { /* No private peer data or credentials enter persistent logs. */ }
    SSL_free(dtls); SSL_free(tls); if (udp >= 0) close(udp); close(socket);
}

extern "C" int serveConnection(const char *directory, const char *executable) {
    @autoreleasepool {
        SSL_CTX *context = miosContext(1), *datagram = miosDatagramContext(1);
        NSData *identity = [NSData dataWithContentsOfFile:[[NSString stringWithUTF8String:directory] stringByAppendingPathComponent:@"identity.pem"]];
        bool valid = identity && context && datagram && miosIdentity(context, identity.bytes, static_cast<int>(identity.length)) &&
            miosIdentity(datagram, identity.bytes, static_cast<int>(identity.length)) && srtp_init() == srtp_err_status_ok;
        if (valid) {
            valid = prepareSignals();
            if (valid) connection(3, context, datagram, [NSString stringWithUTF8String:directory], executable);
        }
        closeSignals(); SSL_CTX_free(datagram); SSL_CTX_free(context);
        return valid ? 0 : 1;
    }
}

extern "C" int serveDaemon(const char *directory, const char *executable) {
    @autoreleasepool {
        umask(0077);
        SSL_CTX *context = nullptr, *datagram = nullptr; int listener = -1, ownership = -1;
        std::set<pid_t> clients;
        int exitCode = 0;
        try {
            NSString *state = [NSString stringWithUTF8String:directory];
            require([[NSFileManager defaultManager] createDirectoryAtPath:state withIntermediateDirectories:YES attributes:@{NSFilePosixPermissions:@0700} error:NULL], "Create native service state");
            struct stat privateState{};
            require(lstat(state.fileSystemRepresentation, &privateState) == 0 &&
                S_ISDIR(privateState.st_mode) && privateState.st_uid == 0 &&
                (privateState.st_mode & 077) == 0,
                "The native service identity directory must be root-owned and private");
            NSString *peersPath = [state stringByAppendingPathComponent:@"peers"];
            require([[NSFileManager defaultManager] createDirectoryAtPath:peersPath withIntermediateDirectories:YES
                attributes:@{NSFilePosixPermissions:@0700} error:NULL], "Create per-computer pairing directory");
            struct stat peersInfo{};
            require(lstat(peersPath.fileSystemRepresentation, &peersInfo) == 0 &&
                S_ISDIR(peersInfo.st_mode) && peersInfo.st_uid == 0 &&
                (peersInfo.st_mode & 077) == 0, "Verify private per-computer pairing directory");
            ownership = open([[state stringByAppendingPathComponent:@"service.lock"] fileSystemRepresentation], O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
            require(ownership >= 0 && flock(ownership, LOCK_EX | LOCK_NB) == 0, "Another mios service owns this identity");
            fcntl(ownership, F_SETFD, FD_CLOEXEC);
            NSString *identityPath = [state stringByAppendingPathComponent:@"identity.pem"];
            NSData *identity = [NSData dataWithContentsOfFile:identityPath];
            if (!identity) {
                BIO *pem = miosNewIdentity(); require(pem != nullptr, "Create service identity"); char *bytes = nullptr; long size = BIO_get_mem_data(pem, &bytes);
                identity = [NSData dataWithBytes:bytes length:static_cast<NSUInteger>(size)];
                bool saved = [identity writeToFile:identityPath options:NSDataWritingAtomic error:NULL]; BIO_free(pem); require(saved, "Save service identity");
            }
            context = miosContext(1); datagram = miosDatagramContext(1);
            require(context && datagram && miosIdentity(context, identity.bytes, static_cast<int>(identity.length)) &&
                miosIdentity(datagram, identity.bytes, static_cast<int>(identity.length)) && srtp_init() == srtp_err_status_ok, "Initialize native transport security");
            listener = socket(AF_INET, SOCK_STREAM, 0); require(listener >= 0, "Create native service listener");
            int yes = 1; setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
            sockaddr_in address{}; address.sin_family = AF_INET; address.sin_port = htons(MIOS_SERVICE_PORT);
            require(bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0 && listen(listener, 8) == 0, "Listen on native service port");
            require(prepareSignals(), "Prepare native service lifecycle events");
            puts("mios service ready"); fflush(stdout);
            while (!terminateService) {
                if (reloadClients) { for (pid_t pid : clients) kill(pid, SIGTERM); reloadClients = 0; }
                if (reapClients) { reapClients = 0; int status; pid_t pid; while ((pid = waitpid(-1, &status, WNOHANG)) > 0) clients.erase(pid); }
                pollfd ready[] = {{listener, POLLIN, 0}, {signalRead, POLLIN, 0}}; int result = poll(ready, 2, -1);
                if (result < 0 && errno == EINTR) continue;
                require(result > 0, "Wait for service connection");
                if (ready[1].revents) { unsigned char signals[32]; while (read(signalRead, signals, sizeof signals) > 0) {} continue; }
                int socket = accept(listener, nullptr, nullptr);
                if (socket < 0 && errno == EINTR) continue;
                require(socket >= 0, "Accept native connection");
                if (clients.size() >= 12) { close(socket); continue; }
                setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
                posix_spawn_file_actions_t actions; posix_spawnattr_t attributes;
                require(posix_spawn_file_actions_init(&actions) == 0 && posix_spawnattr_init(&attributes) == 0, "Prepare native connection launch");
                int error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
                if (!error) error = posix_spawn_file_actions_adddup2(&actions, socket, 3);
                for (int fd = 0; fd < 3 && !error; ++fd) error = posix_spawn_file_actions_addopen(&actions, fd, "/dev/null", O_RDWR, 0);
                char *arguments[] = {const_cast<char *>(executable), const_cast<char *>("--connection"), const_cast<char *>(directory), NULL};
                pid_t child = 0;
                if (!error) error = posix_spawn(&child, executable, &actions, &attributes, arguments, environ);
                posix_spawn_file_actions_destroy(&actions); posix_spawnattr_destroy(&attributes);
                close(socket); require(error == 0, "Start native connection"); clients.insert(child);
            }
        } catch (const std::exception &error) {
            fprintf(stderr, "mios service: %s\n", error.what());
            os_log_error(OS_LOG_DEFAULT, "mios daemon startup failed: %{public}s", error.what());
            exitCode = 1;
        }
        if (listener >= 0) close(listener);
        for (pid_t pid : clients) kill(pid, SIGTERM);
        for (pid_t pid : clients) { while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {} }
        closeSignals();
        SSL_CTX_free(datagram); SSL_CTX_free(context);
        if (ownership >= 0) close(ownership);
        return exitCode;
    }
}
