#include "compositor_fixture.h"
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <unistd.h>

extern char **environ;

int main(int argc,char **argv) {
    if (argc==2 && !strcmp(argv[1],"entry")) { printf("%llu\n",(unsigned long long)fixtureNow()); return 0; }
    if (argc!=3) return 2;
    alarm(12);
    for (unsigned attempt=0;attempt<5;++attempt) {
        int fds[2];
        if (pipe(fds)) return 1;
        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attrs;
        if (posix_spawn_file_actions_init(&actions) || posix_spawnattr_init(&attrs)) return 1;
        if (posix_spawn_file_actions_adddup2(&actions,fds[1],STDOUT_FILENO) ||
            posix_spawnattr_setflags(&attrs,POSIX_SPAWN_CLOEXEC_DEFAULT)) return 1;
        char *arguments[]={argv[1],argv[2],NULL};
        pid_t child;
        uint64_t before=fixtureNow();
        int error=posix_spawn(&child,argv[1],&actions,&attrs,arguments,environ);
        uint64_t returned=fixtureNow();
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attrs);
        close(fds[1]);
        if (error) return 1;
        char line[97]={0};
        ssize_t length=read(fds[0],line,sizeof(line)-1);
        uint64_t readAt=fixtureNow();
        close(fds[0]);
        int status=0;
        struct rusage usage;
        if (wait4(child,&status,0,&usage)!=child || status || length<=0) return 1;
        unsigned long long entry=0;
        if (!strcmp(argv[2],"entry") && sscanf(line,"%llu",&entry)!=1) return 1;
        printf("SPAWN %llu %llu %llu %llu %llu\n",(unsigned long long)(returned-before),
            (unsigned long long)(entry ? entry-before : 0),(unsigned long long)(readAt-before),
            (unsigned long long)usage.ru_utime.tv_sec*1000000+usage.ru_utime.tv_usec,
            (unsigned long long)usage.ru_stime.tv_sec*1000000+usage.ru_stime.tv_usec);
    }
    return 0;
}
