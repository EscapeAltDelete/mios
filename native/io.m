#import <dispatch/dispatch.h>
#import <sys/event.h>
#import <stdatomic.h>
#import <stdbool.h>
#import <stdint.h>
#import <stdio.h>
#import <errno.h>
#import <fcntl.h>
#import <unistd.h>
#import <sys/uio.h>
#import <CoreFoundation/CFByteOrder.h>
#import "../common/protocol.h"

int readInitialMode(MIOSWireMode *mode) {
    int queue = kqueue();
    if (queue < 0) return errno;
    struct kevent events[2];
    EV_SET(&events[0], STDIN_FILENO, EVFILT_READ, EV_ADD, 0, 0, NULL);
    EV_SET(&events[1], 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS, (intptr_t)MIOS_CONTROL_TIMEOUT_NS, NULL);
    int ready;
    do { ready = kevent(queue, events, 2, NULL, 0, NULL); } while (ready < 0 && errno == EINTR);
    int error = ready < 0 ? errno : 0;
    uint64_t words[5];
    size_t used = 0;
    while (!error && used < sizeof words) {
        struct kevent event;
        do { ready = kevent(queue, NULL, 0, &event, 1, NULL); } while (ready < 0 && errno == EINTR);
        if (ready < 0) { error = errno; break; }
        if (event.flags & EV_ERROR) { error = (int)event.data; break; }
        if (event.filter == EVFILT_TIMER) { error = ETIMEDOUT; break; }
        ssize_t count = read(STDIN_FILENO, (uint8_t *)words + used, sizeof words - used);
        if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (count <= 0) { error = count < 0 ? errno : used ? EPROTO : EPIPE; break; }
        used += (size_t)count;
        if (used >= sizeof words[0] && CFSwapInt64LittleToHost(words[0]) != MIOS_CONSUMER_MODE) error = EPROTO;
    }
    close(queue);
    if (error) return error;
    *mode = (MIOSWireMode){CFSwapInt64LittleToHost(words[1]), CFSwapInt64LittleToHost(words[2]),
        CFSwapInt64LittleToHost(words[3]), CFSwapInt64LittleToHost(words[4])};
    return MIOSModeIsValid(*mode) ? 0 : EPROTO;
}

static int readiness = -1, initializationError;
static atomic_bool cancelled = false;

static void initializeOutput(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        int flags = fcntl(STDOUT_FILENO, F_GETFL);
        if (flags < 0 || fcntl(STDOUT_FILENO, F_SETFL, flags | O_NONBLOCK)) { initializationError = errno; return; }
        readiness = kqueue();
        if (readiness < 0) { initializationError = errno; return; }
        struct kevent events[2];
        EV_SET(&events[0], STDOUT_FILENO, EVFILT_WRITE, EV_ADD, 0, 0, NULL);
        EV_SET(&events[1], 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
        if (kevent(readiness, events, 2, NULL, 0, NULL) < 0) {
            initializationError = errno;
            close(readiness); readiness = -1;
        }
    });
}

void cancelOutput(void) {
    atomic_store_explicit(&cancelled, true, memory_order_relaxed);
    initializeOutput();
    if (initializationError) return;
    struct kevent event;
    EV_SET(&event, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    int result;
    do { result = kevent(readiness, &event, 1, NULL, 0, NULL); } while (result < 0 && errno == EINTR);
    if (result < 0) perror("Cancel host output");
}

int writeVectors(struct iovec *vectors, int count) {
    initializeOutput();
    if (initializationError) return initializationError;
    while (count) {
        if (!vectors->iov_len) { ++vectors; --count; continue; }
        if (atomic_load_explicit(&cancelled, memory_order_relaxed)) return ECANCELED;
        ssize_t written = writev(STDOUT_FILENO, vectors, count);
        if (written > 0) {
            size_t remaining = (size_t)written;
            while (count && remaining >= vectors->iov_len) { remaining -= vectors->iov_len; ++vectors; --count; }
            if (remaining) { vectors->iov_base = (uint8_t *)vectors->iov_base + remaining; vectors->iov_len -= remaining; }
            continue;
        }
        if (written < 0 && errno == EINTR) continue;
        if (written >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) return written < 0 ? errno : EIO;
        struct kevent event;
        int ready;
        do { ready = kevent(readiness, NULL, 0, &event, 1, NULL); } while (ready < 0 && errno == EINTR);
        if (ready < 0) return errno;
        if (event.filter == EVFILT_USER) return ECANCELED;
        if (event.flags & EV_ERROR) return (int)event.data;
        if (event.flags & EV_EOF) return EPIPE;
    }
    return 0;
}

int writeAll(const void *bytes, size_t length) {
    struct iovec vector = {(void *)bytes, length};
    return writeVectors(&vector, 1);
}
