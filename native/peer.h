#pragma once
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// Keep the original file open so a subsequent pairing cannot revive an old session.
struct PeerRecord {
    int fd;
    explicit PeerRecord(const char *path) : fd(open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) {}
    PeerRecord(const PeerRecord &) = delete;
    PeerRecord &operator=(const PeerRecord &) = delete;
    ~PeerRecord() { if (fd >= 0) close(fd); }

    bool linked() const {
        struct stat info{};
        return fstat(fd, &info) == 0 && info.st_nlink != 0;
    }

    static bool revoke(const char *path) {
        return unlink(path) == 0 || errno == ENOENT;
    }
};
