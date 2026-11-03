#import <sys/uio.h>
#import <sys/wait.h>
#import <unistd.h>
#import <errno.h>
#import <signal.h>
#import <stdbool.h>
#import <stdint.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>

extern int writeVectors(struct iovec *, int);
extern int writeAll(const void *, size_t);
extern void cancelOutput(void);

static uint8_t pattern(size_t offset) { return (uint8_t)(offset * 29 + offset / 251); }

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    bool vectors = !strcmp(argv[1], "vectors"), cancel = !strcmp(argv[1], "cancel"), closed = !strcmp(argv[1], "closed");
    if (!vectors && !cancel && !closed) return 2;
    int descriptors[2];
    if (pipe(descriptors)) return 1;
    if (closed) { close(descriptors[0]); descriptors[0] = -1; }
    pid_t child = fork();
    if (child < 0) return 1;
    const size_t prefix = 32769, payload = 1048577, tail = 13, total = prefix + payload + tail;
    if (!child) {
        signal(SIGPIPE, SIG_IGN);
        if (dup2(descriptors[1], STDOUT_FILENO) < 0) _exit(1);
        close(descriptors[1]);
        if (descriptors[0] >= 0) close(descriptors[0]);
        if (cancel) cancelOutput();
        if (!vectors) _exit(writeAll("x", 1) == (cancel ? ECANCELED : EPIPE) ? 0 : 1);
        uint8_t *bytes = malloc(total);
        if (!bytes) _exit(1);
        for (size_t i = 0; i < total; ++i) bytes[i] = pattern(i);
        struct iovec parts[] = {{bytes, 0}, {bytes, prefix}, {bytes, 0}, {bytes + prefix, payload}, {bytes + prefix + payload, tail}};
        int result = writeVectors(parts, 5);
        for (size_t i = 0; i < total; ++i) if (bytes[i] != pattern(i)) result = EINVAL;
        free(bytes);
        _exit(result ? 1 : 0);
    }
    close(descriptors[1]);
    bool valid = true;
    size_t received = 0;
    if (vectors) {
        uint8_t bytes[4093];
        for (;;) {
            ssize_t count = read(descriptors[0], bytes, sizeof bytes);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) { valid = false; break; }
            if (!count) break;
            for (ssize_t i = 0; i < count; ++i) if (bytes[i] != pattern(received + (size_t)i)) valid = false;
            received += (size_t)count;
        }
        if (received != total) valid = false;
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) valid = false;
    if (descriptors[0] >= 0) close(descriptors[0]);
    if (valid) printf("Native output %s: passed (%zu payload bytes verified)\n", argv[1], received);
    return valid ? 0 : 1;
}
