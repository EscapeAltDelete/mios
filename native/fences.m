#import <Foundation/Foundation.h>
#import <spawn.h>
#import <sys/wait.h>
#import <errno.h>
#import <limits.h>
#import <sys/sysctl.h>

extern int posix_spawnattr_set_persona_np(const posix_spawnattr_t *, uid_t, uint32_t);
extern int posix_spawnattr_set_persona_uid_np(const posix_spawnattr_t *, uid_t);
extern int posix_spawnattr_set_persona_gid_np(const posix_spawnattr_t *, gid_t);

int inspectFenceTrace(const char *tool, const char *output) {
    char path[PATH_MAX];
    if (!realpath(tool, path)) { perror("Native trace tool"); return 1; }
    if (output) {
        int state = 0;
        size_t size = sizeof state;
        if (sysctlbyname("ktrace.state", &state, &size, NULL, 0)) { perror("Tracing state"); return 1; }
        if (state == 1) { fprintf(stderr, "A foreground tracing session already owns the facility\n"); return 1; }
    }
    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (error) { fprintf(stderr, "Trace spawn attributes: %s\n", strerror(error)); return 1; }
    error = posix_spawnattr_set_persona_np(&attributes, 99, 1);
    if (!error) error = posix_spawnattr_set_persona_uid_np(&attributes, 0);
    if (!error) error = posix_spawnattr_set_persona_gid_np(&attributes, 0);
    char *arguments[] = {path, "-g", NULL};
    char *recordArguments[] = {path, "-L", (char *)output, "-S", "3", "-c", "0x85", "-s", "0x21", "-b", "32768", NULL};
    pid_t child = 0;
    if (!error) error = posix_spawn(&child, path, NULL, &attributes, output ? recordArguments : arguments, NULL);
    posix_spawnattr_destroy(&attributes);
    if (error) { fprintf(stderr, "Native trace spawn: %s\n", strerror(error)); return 1; }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR) { perror("Native trace wait"); return 1; }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
