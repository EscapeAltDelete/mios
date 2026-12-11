#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

bool reuseCapabilitySessions;
extern int exportCapabilities(void);

int writeAll(const void *bytes, size_t count) {
    return fwrite(bytes, 1, count, stdout) == count ? 0 : EIO;
}

static int resources(int daemon) {
    int (*children)(int, void *, int) = dlsym(RTLD_DEFAULT, "proc_listchildpids");
    int (*usage)(int, int, rusage_info_t *) = dlsym(RTLD_DEFAULT, "proc_pid_rusage");
    if (!children || !usage || daemon <= 1) return 1;
    int pids[64];
    int count = children(daemon, pids, sizeof pids);
    if (count < 0 || count >= (int)(sizeof pids / sizeof *pids)) return 1;
    uint64_t cpu = 0, rss = 0;
    for (int i = 0; i < count; ++i) {
        struct rusage_info_v2 stats = {};
        if (usage(pids[i], RUSAGE_INFO_V2, (rusage_info_t *)&stats)) return 1;
        cpu += stats.ri_user_time + stats.ri_system_time;
        rss += stats.ri_resident_size;
    }
    printf("%d %llu %llu\n", count, (unsigned long long)cpu, (unsigned long long)rss);
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 3 && !strcmp(argv[1], "resources")) return resources(atoi(argv[2]));
        if (argc != 2 || (strcmp(argv[1], "fresh") && strcmp(argv[1], "reuse"))) return 2;
        reuseCapabilitySessions = !strcmp(argv[1], "reuse");
        uint64_t begin = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        int status = exportCapabilities();
        printf("\n%llu\n", (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - begin));
        return status;
    }
}
