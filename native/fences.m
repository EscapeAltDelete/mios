#import <Foundation/Foundation.h>
#import <spawn.h>
#import <sys/wait.h>
#import <errno.h>
#import <limits.h>
#import <mach-o/dyld.h>
#import <unistd.h>

extern char **environ;
extern int posix_spawnattr_set_persona_np(const posix_spawnattr_t *, uid_t, uint32_t);
extern int posix_spawnattr_set_persona_uid_np(const posix_spawnattr_t *, uid_t);
extern int posix_spawnattr_set_persona_gid_np(const posix_spawnattr_t *, gid_t);

int inspectFenceTrace(const char *tool, bool rootChild) {
    char path[PATH_MAX];
    if (!realpath(tool, path)) { perror("Native trace tool"); return 1; }
    if (rootChild && geteuid() != 0) {
        fprintf(stderr, "Native tracing requires real root credentials\n"); return 1;
    }
    char executable[PATH_MAX];
    uint32_t length = sizeof executable;
    if (!rootChild && _NSGetExecutablePath(executable, &length)) {
        fprintf(stderr, "Trace helper executable path is too long\n"); return 1;
    }
    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (error) { fprintf(stderr, "Trace spawn attributes: %s\n", strerror(error)); return 1; }
    if (!rootChild) {
        error = posix_spawnattr_set_persona_np(&attributes, 99, 1);
        if (!error) error = posix_spawnattr_set_persona_uid_np(&attributes, 0);
        if (!error) error = posix_spawnattr_set_persona_gid_np(&attributes, 0);
    }
    char *arguments[] = {path, "-g", NULL};
    char *rootArguments[] = {executable, "--trace-status-root", path, NULL};
    pid_t child = 0;
    if (!error) error = posix_spawn(&child, rootChild ? path : executable, NULL, &attributes,
        rootChild ? arguments : rootArguments, environ);
    posix_spawnattr_destroy(&attributes);
    if (error) { fprintf(stderr, "Native trace spawn: %s\n", strerror(error)); return 1; }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) { perror("Native trace wait"); return 1; }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
