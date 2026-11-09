#import <Foundation/Foundation.h>
#import <CoreFoundation/CoreFoundation.h>
#include "../common/tls.h"
#include "../common/rtp.h"
#include <sys/socket.h>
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
#include <set>
#include <memory>
#include <chrono>
extern char **environ;

static volatile sig_atomic_t terminateService, reloadClients, reapClients;
static volatile sig_atomic_t pairingWake = -1;
static void serviceSignal(int value) {
    int saved = errno;
    if (value == SIGCHLD) reapClients = 1;
    else if (value == SIGHUP) reloadClients = 1;
    else { terminateService = 1; if (pairingWake >= 0) { unsigned char byte = 1; ssize_t ignored = write(pairingWake, &byte, 1); (void)ignored; } }
    errno = saved;
}
static void require(bool valid, const char *message) { if (!valid) throw std::runtime_error(message); }
static void nonblocking(int fd) { require(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) == 0, "Configure nonblocking service I/O"); }
static void tlsWrite(SSL *tls, const void *data, size_t size) {
    auto *bytes = static_cast<const unsigned char *>(data);
    while (size) { int count = SSL_write(tls, bytes, static_cast<int>(std::min(size, size_t(16384)))); require(count > 0, "Write secure service message"); bytes += count; size -= count; }
}
static void tlsRead(SSL *tls, void *data, size_t size) {
    auto *bytes = static_cast<unsigned char *>(data);
    while (size) { int count = SSL_read(tls, bytes, static_cast<int>(size)); require(count > 0, "Read secure service request"); bytes += count; size -= count; }
}
static void record(std::vector<unsigned char> &output, unsigned type, const void *bytes, unsigned size) {
    MIOSRecord header{type, size};
    output.resize(sizeof header + size); std::memcpy(output.data(), &header, sizeof header);
    if (size) std::memcpy(output.data() + sizeof header, bytes, size);
}

struct PairApproval {
    SSL *tls;
    bool approved = false, responded = false, confirmed = false, cancelled = false;
};
static PairApproval *pendingApproval;
static void approvalResponse(CFTypeRef notification, CFOptionFlags response) {
    (void)notification;
    pendingApproval->responded = true; pendingApproval->approved = (response & 3) == 1;
    if (!pendingApproval->approved || pendingApproval->confirmed) CFRunLoopStop(CFRunLoopGetCurrent());
}
static void approvalNetwork(CFSocketRef socket, CFSocketCallBackType type, CFDataRef address, const void *data, void *info) {
    (void)type; (void)address; (void)data;
    auto *approval = static_cast<PairApproval *>(info);
    if (CFSocketGetNative(socket) != SSL_get_fd(approval->tls)) approval->cancelled = true;
    else {
        unsigned char confirmation = 0;
        int result = SSL_read(approval->tls, &confirmation, 1);
        if (result == 1) { approval->confirmed = confirmation == 1; approval->cancelled = !approval->confirmed; }
        else {
            int error = SSL_get_error(approval->tls, result);
            if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) approval->cancelled = true;
        }
    }
    if (approval->cancelled || (approval->confirmed && approval->responded)) CFRunLoopStop(CFRunLoopGetCurrent());
}

static unsigned char approvePair(SSL *tls, NSString *directory, const unsigned char peer[32]) {
    using Create = CFTypeRef (*)(CFAllocatorRef, CFTimeInterval, CFOptionFlags, SInt32 *, CFDictionaryRef);
    using Source = CFRunLoopSourceRef (*)(CFAllocatorRef, CFTypeRef, void (*)(CFTypeRef, CFOptionFlags), CFIndex);
    using Cancel = SInt32 (*)(CFTypeRef);
    auto create = reinterpret_cast<Create>(dlsym(RTLD_DEFAULT, "CFUserNotificationCreate"));
    auto source = reinterpret_cast<Source>(dlsym(RTLD_DEFAULT, "CFUserNotificationCreateRunLoopSource"));
    auto cancel = reinterpret_cast<Cancel>(dlsym(RTLD_DEFAULT, "CFUserNotificationCancel"));
    const char *names[] = {"kCFUserNotificationAlertHeaderKey", "kCFUserNotificationAlertMessageKey",
        "kCFUserNotificationDefaultButtonTitleKey", "kCFUserNotificationAlternateButtonTitleKey"};
    CFStringRef keys[4];
    for (unsigned i = 0; i < 4; ++i) {
        auto key = static_cast<CFStringRef *>(dlsym(RTLD_DEFAULT, names[i]));
        if (!key || !*key) return 2;
        keys[i] = *key;
    }
    if (!create || !source || !cancel) return 2;
    NSString *lockPath = [directory stringByAppendingPathComponent:@"pair.lock"];
    int lock = open(lockPath.fileSystemRepresentation, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (lock < 0) return 4;
    if (flock(lock, LOCK_EX | LOCK_NB)) { close(lock); return 3; }
    unsigned char accepted = 0;
    CFTypeRef notification = NULL;
    CFRunLoopSourceRef alertSource = NULL, networkSource = NULL, stopSource = NULL;
    CFSocketRef network = NULL, stop = NULL;
    int wake[2] = {-1, -1};
    int descriptor = SSL_get_fd(tls), flags = fcntl(descriptor, F_GETFL);
    PairApproval approval{tls};
    @try {
        char code[40];
        if (!miosPairCode(tls, code)) return 4;
        NSString *message = [NSString stringWithFormat:@"Only approve if Windows shows exactly this code:\n\n%s\n\nApproving replaces the previously paired computer and permits screen, audio and touch access.", code];
        NSDictionary *content = @{(__bridge id)keys[0]:@"Pair mios with this computer?", (__bridge id)keys[1]:message,
            (__bridge id)keys[2]:@"Reject", (__bridge id)keys[3]:@"Approve"};
        SInt32 error = 0;
        notification = create(kCFAllocatorDefault, 45, 3, &error, (__bridge CFDictionaryRef)content);
        if (!notification || error) return 2;
        pendingApproval = &approval;
        CFSocketContext context{0, &approval, NULL, NULL, NULL};
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, wake)) return 4;
        nonblocking(wake[1]); pairingWake = wake[1]; nonblocking(descriptor);
        network = CFSocketCreateWithNative(kCFAllocatorDefault, descriptor, kCFSocketReadCallBack, approvalNetwork, &context);
        stop = CFSocketCreateWithNative(kCFAllocatorDefault, wake[0], kCFSocketReadCallBack, approvalNetwork, &context);
        if (network) CFSocketSetSocketFlags(network, CFSocketGetSocketFlags(network) & ~kCFSocketCloseOnInvalidate);
        if (stop) CFSocketSetSocketFlags(stop, CFSocketGetSocketFlags(stop) & ~kCFSocketCloseOnInvalidate);
        if (!network || !stop) return 4;
        networkSource = CFSocketCreateRunLoopSource(kCFAllocatorDefault, network, 0);
        stopSource = CFSocketCreateRunLoopSource(kCFAllocatorDefault, stop, 0);
        alertSource = source(kCFAllocatorDefault, notification, approvalResponse, 0);
        if (!networkSource || !stopSource || !alertSource) return 4;
        CFRunLoopAddSource(CFRunLoopGetCurrent(), networkSource, kCFRunLoopDefaultMode);
        CFRunLoopAddSource(CFRunLoopGetCurrent(), stopSource, kCFRunLoopDefaultMode);
        CFRunLoopAddSource(CFRunLoopGetCurrent(), alertSource, kCFRunLoopDefaultMode);
        if (SSL_pending(tls)) approvalNetwork(network, kCFSocketReadCallBack, NULL, NULL, &approval);
        if (!approval.cancelled && !(approval.confirmed && approval.responded)) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 45, false);
        if (!terminateService && !approval.cancelled && approval.confirmed && approval.responded && approval.approved) {
            NSData *pin = [NSData dataWithBytes:peer length:32];
            accepted = [pin writeToFile:[directory stringByAppendingPathComponent:@"peer"] options:NSDataWritingAtomic error:NULL] ? 1 : 4;
        }
    } @finally {
        pairingWake = -1;
        if (notification) cancel(notification);
        for (CFRunLoopSourceRef item : {alertSource, networkSource, stopSource}) if (item) { CFRunLoopSourceInvalidate(item); CFRelease(item); }
        if (network) { CFSocketInvalidate(network); CFRelease(network); }
        if (stop) { CFSocketInvalidate(stop); CFRelease(stop); }
        if (notification) CFRelease(notification);
        pendingApproval = nullptr;
        for (int fd : wake) if (fd >= 0) close(fd);
        fcntl(descriptor, F_SETFL, flags); close(lock);
    }
    return accepted;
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
        for (;;) {
            int result = SSL_accept(tls); if (result == 1) break;
            int error = SSL_get_error(tls, result);
            require(error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE, "Authenticate DTLS session");
            auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            require(remaining > 0 && !terminateService, "DTLS authentication timed out or was cancelled");
            timeval retry{}; int wait = static_cast<int>(remaining);
            if (DTLSv1_get_timeout(tls, &retry)) wait = std::min(wait, static_cast<int>(retry.tv_sec * 1000 + (retry.tv_usec + 999) / 1000));
            pollfd ready{socket, static_cast<short>(error == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN), 0};
            int event = poll(&ready, 1, wait);
            if (event < 0 && errno == EINTR) continue;
            require(event >= 0, "Wait for DTLS authentication");
            if (!event) require(DTLSv1_handle_timeout(tls) >= 0, "Retransmit DTLS handshake");
        }
    } catch (...) { SSL_free(tls); throw; }
    X509 *certificate = SSL_get1_peer_certificate(tls); unsigned char actual[32];
    bool valid = miosFingerprint(certificate, actual) && CRYPTO_memcmp(peer, actual, 32) == 0;
    X509_free(certificate);
    if (!valid) { SSL_free(tls); throw std::runtime_error("DTLS identity differs from paired control identity"); }
    return tls;
}

static void bridge(SSL *tls, int network, const char *executable, unsigned channel, int udp, SSL *dtls) {
    int pipes[3][2];
    for (auto &p : pipes) require(pipe(p) == 0, "Create isolated native worker pipe");
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    require(posix_spawn_file_actions_init(&actions) == 0 && posix_spawnattr_init(&attributes) == 0, "Prepare native worker launch");
    int error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    for (int index = 0; index < 3 && !error; ++index)
        error = posix_spawn_file_actions_adddup2(&actions, pipes[index][index ? 1 : 0], index);
    const char *mode = channel == MIOS_VIDEO ? "--stream" : channel == MIOS_AUDIO ? "--audio" : "--input";
    char *arguments[] = {const_cast<char *>(executable), const_cast<char *>(mode), NULL};
    pid_t child = 0;
    if (!error) error = posix_spawn(&child, executable, &actions, &attributes, arguments, environ);
    posix_spawn_file_actions_destroy(&actions); posix_spawnattr_destroy(&attributes);
    require(error == 0, "Start isolated native worker");
    close(pipes[0][0]); close(pipes[1][1]); close(pipes[2][1]);
    int input = pipes[0][1], output = pipes[1][0], errors = pipes[2][0];
    std::vector<unsigned char> outgoing, incoming, media, workerControl, requests;
    size_t sent = 0, written = 0;
    bool outputOpen = true, errorsOpen = true, networkOpen = true;
    bool finishInput = false;
    unsigned startup = channel == MIOS_VIDEO ? 2u : 0u;
    unsigned formatRemaining = channel == MIOS_AUDIO ? sizeof(MIOSWireAudioFormat) : 0;
    std::unique_ptr<SecureRTP> security;
    std::unique_ptr<RTPSender> sender;
    if (dtls) { security = std::make_unique<SecureRTP>(dtls, true); sender = std::make_unique<RTPSender>(*security); }
    nonblocking(network); nonblocking(input); nonblocking(output); nonblocking(errors);
    auto command = [&](uint64_t value) {
        auto *p = reinterpret_cast<unsigned char *>(&value); incoming.insert(incoming.end(), p, p + sizeof value);
    };
    try {
        while (!terminateService && (outputOpen || errorsOpen || sent < outgoing.size())) {
            pollfd fds[] = {{network, static_cast<short>((incoming.size() == written ? POLLIN : 0) | (sent < outgoing.size() ? POLLOUT : 0)), 0},
                {input, static_cast<short>(written < incoming.size() ? POLLOUT : 0), 0},
                {outputOpen ? output : -1, static_cast<short>(sent == outgoing.size() ? POLLIN : 0), 0},
                {errorsOpen ? errors : -1, static_cast<short>(sent == outgoing.size() ? POLLIN : 0), 0}};
            int ready = SSL_pending(tls) && incoming.size() == written ? 1 : poll(fds, 4, -1);
            if (ready < 0 && errno == EINTR) { if (terminateService) { networkOpen = false; break; } continue; }
            require(ready >= 0, "Wait for native service I/O");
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
                            if (dtls && channel == MIOS_VIDEO) workerControl.insert(workerControl.end(), begin, begin + request.size);
                            else incoming.insert(incoming.end(), begin, begin + request.size);
                        }
                        requests.erase(requests.begin(), requests.begin() + sizeof request + request.size);
                    }
                    if (dtls && channel == MIOS_VIDEO) {
                        while (workerControl.size() >= 8) {
                            uint64_t value; std::memcpy(&value, workerControl.data(), 8);
                            size_t length = value == MIOS_CONSUMER_MODE ? 40 : value == MIOS_CONSUMER_CLOCK || value == MIOS_CONSUMER_BITRATE ? 16 : 8;
                            if (workerControl.size() < length) break;
                            if (value > UINT64_MAX - 16) incoming.insert(incoming.end(), workerControl.begin(), workerControl.begin() + length);
                            workerControl.erase(workerControl.begin(), workerControl.begin() + length);
                        }
                    }
                } else if (SSL_get_error(tls, count) != SSL_ERROR_WANT_READ && SSL_get_error(tls, count) != SSL_ERROR_WANT_WRITE) { networkOpen = false; break; }
            }
            if (sent < outgoing.size()) {
                int count = SSL_write(tls, outgoing.data() + sent, static_cast<int>(outgoing.size() - sent));
                if (count > 0) sent += static_cast<size_t>(count);
                else require(SSL_get_error(tls, count) == SSL_ERROR_WANT_READ || SSL_get_error(tls, count) == SSL_ERROR_WANT_WRITE, "Write native service record");
            }
            if (fds[1].revents & (POLLOUT | POLLERR)) {
                ssize_t count = write(input, incoming.data() + written, incoming.size() - written);
                if (count > 0) { written += static_cast<size_t>(count); if (written == incoming.size()) { incoming.clear(); written = 0; } }
                else require(errno == EINTR || errno == EAGAIN, "Write native worker command");
            }
            if (finishInput && incoming.empty() && input >= 0) { close(input); input = -1; }
            for (unsigned index = 2; index < 4 && sent == outgoing.size(); ++index) {
                bool &open = index == 2 ? outputOpen : errorsOpen;
                if (!open || !(fds[index].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                unsigned char bytes[16384]; ssize_t count = read(fds[index].fd, bytes, sizeof bytes);
                if (!count) { open = false; continue; }
                if (count < 0) { require(errno == EINTR || errno == EAGAIN, "Read native worker output"); continue; }
                sent = 0;
                if (index == 3 || !dtls) { record(outgoing, index == 3 ? MIOS_STATUS : MIOS_DATA, bytes, static_cast<unsigned>(count)); continue; }
                unsigned at = 0;
                if (startup) {
                    while (at < static_cast<unsigned>(count) && startup) if (bytes[at++] == '\n') --startup;
                    record(outgoing, MIOS_DATA, bytes, at);
                } else if (formatRemaining) {
                    at = std::min(formatRemaining, static_cast<unsigned>(count)); formatRemaining -= at;
                    record(outgoing, MIOS_DATA, bytes, at);
                }
                media.insert(media.end(), bytes + at, bytes + count);
                size_t header = channel == MIOS_VIDEO ? sizeof(MIOSWireFrame) : sizeof(MIOSWireAudioBlock);
                while (!startup && !formatRemaining && media.size() >= header) {
                    uint32_t size, magic; std::memcpy(&magic, media.data(), 4); std::memcpy(&size, media.data() + 4, 4);
                    require(size <= (channel == MIOS_VIDEO ? MIOS_MAX_ACCESS_UNIT : 4096), "Oversized native media frame");
                    if (media.size() < header + size) break;
                    if (magic != MIOS_BOUNDARY_MAGIC) {
                        uint32_t timestamp; uint64_t seq; std::memcpy(&seq, media.data() + 8, 8);
                        unsigned codec = 0;
                        if (channel == MIOS_VIDEO) {
                            MIOSWireFrame frame; std::memcpy(&frame, media.data(), sizeof frame); codec = frame.codec;
                            timestamp = static_cast<uint32_t>(frame.presentation_ns / 100000 * 9);
                        } else {
                            MIOSWireAudioBlock block; std::memcpy(&block, media.data(), sizeof block); timestamp = static_cast<uint32_t>(block.sample_position);
                        }
                        bool delivered = sender->send(media.data(), static_cast<unsigned>(header), media.data() + header, size, codec, timestamp,
                            [&](const void *p, int n) { return send(udp, p, static_cast<size_t>(n), 0) == n; });
                        if (channel == MIOS_VIDEO) { command(seq); if (!delivered) command(MIOS_CONSUMER_KEYFRAME); }
                    }
                    media.erase(media.begin(), media.begin() + header + size);
                }
            }
        }
    } catch (...) { networkOpen = false; }
    if (terminateService) networkOpen = false;
    if (input >= 0) close(input);
    close(output); close(errors);
    if (!networkOpen) kill(child, SIGTERM);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (networkOpen) {
        int flags = fcntl(network, F_GETFL); fcntl(network, F_SETFL, flags & ~O_NONBLOCK);
        uint32_t code = WIFEXITED(status) ? static_cast<uint32_t>(WEXITSTATUS(status)) : 1;
        MIOSRecord end{MIOS_EXIT, sizeof code}; tlsWrite(tls, &end, sizeof end); tlsWrite(tls, &code, sizeof code);
    }
}

static void connection(int socket, SSL_CTX *context, SSL_CTX *datagram, NSString *state, const char *executable) {
    SSL *tls = SSL_new(context), *dtls = nullptr; int udp = -1;
    try {
        require(tls != nullptr && SSL_set_fd(tls, socket), "Create secure service connection");
        timeval timeout{8, 0}; setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout); setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
        require(SSL_accept(tls) == 1, "Authenticate service handshake");
        X509 *certificate = SSL_get1_peer_certificate(tls); unsigned char peer[32];
        bool valid = miosFingerprint(certificate, peer); X509_free(certificate); require(valid, "Missing client identity");
        uint32_t request[3]; tlsRead(tls, request, sizeof request);
        require(request[0] == MIOS_SERVICE_MAGIC && request[1] >= MIOS_VIDEO && request[1] <= MIOS_REVOKE && request[2] <= 1, "Unsupported native service request");
        NSData *pin = [NSData dataWithContentsOfFile:[state stringByAppendingPathComponent:@"peer"]];
        bool authorized = pin.length == 32 && CRYPTO_memcmp(pin.bytes, peer, 32) == 0;
        if (request[1] == MIOS_PAIR) {
            timeout.tv_sec = 50; setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
            unsigned char result = approvePair(tls, state, peer); bool approved = result == 1;
            tlsWrite(tls, &result, 1); if (approved) kill(getppid(), SIGHUP);
        } else {
            require(authorized, "Computer is not paired");
            if (request[1] == MIOS_REVOKE) {
                require(unlink([[state stringByAppendingPathComponent:@"peer"] fileSystemRepresentation]) == 0, "Revoke paired computer");
                unsigned char result = 1; tlsWrite(tls, &result, 1); kill(getppid(), SIGHUP);
            } else {
                if (request[2]) { require(request[1] != MIOS_INPUT, "Input requires its ordered channel"); dtls = datagramSession(tls, datagram, udp, peer); }
                bridge(tls, socket, executable, request[1], udp, dtls);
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
            struct sigaction action{}; action.sa_handler = serviceSignal; sigemptyset(&action.sa_mask);
            sigaction(SIGTERM, &action, nullptr); sigaction(SIGINT, &action, nullptr);
            connection(3, context, datagram, [NSString stringWithUTF8String:directory], executable);
        }
        SSL_CTX_free(datagram); SSL_CTX_free(context);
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
            struct sigaction action{}; action.sa_handler = serviceSignal; sigemptyset(&action.sa_mask);
            for (int value : {SIGTERM, SIGINT, SIGHUP, SIGCHLD}) sigaction(value, &action, nullptr);
            puts("mios service ready"); fflush(stdout);
            while (!terminateService) {
                if (reloadClients) { for (pid_t pid : clients) kill(pid, SIGTERM); reloadClients = 0; }
                if (reapClients) { int status; pid_t pid; while ((pid = waitpid(-1, &status, WNOHANG)) > 0) clients.erase(pid); reapClients = 0; }
                pollfd ready{listener, POLLIN, 0}; int result = poll(&ready, 1, -1);
                if (result < 0 && errno == EINTR) continue;
                require(result > 0, "Wait for service connection");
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
        } catch (const std::exception &error) { fprintf(stderr, "mios service: %s\n", error.what()); exitCode = 1; }
        if (listener >= 0) close(listener);
        for (pid_t pid : clients) kill(pid, SIGTERM);
        SSL_CTX_free(datagram); SSL_CTX_free(context);
        if (ownership >= 0) close(ownership);
        return exitCode;
    }
}
