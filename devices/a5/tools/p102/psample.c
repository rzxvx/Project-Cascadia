/*
 * psample PID SECONDS [HZ]: poor-man's profiler (the Swift core has no PMU).  PTRACE_SEIZE + INTERRUPT the process
 * HZ times a second; a sample counts only if /proc/PID/stat says the process was runnable (R) just before, so waiting
 * in poll() is not counted.  Histogram of the user PC by mapped file, plus the top PCs inside the biggest ones.
 * Prints the share of runnable samples.  ARM only.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <sys/user.h>
#include <sys/types.h>
#define MAXM 512
struct map { unsigned long lo, hi, off; char name[160]; } maps[MAXM];
static int nmaps;
static void loadmaps(int pid)
{
    char p[64], l[512]; FILE *f; nmaps = 0;
    snprintf(p, sizeof p, "/proc/%d/maps", pid); f = fopen(p, "r"); if (!f) return;
    while (fgets(l, sizeof l, f) && nmaps < MAXM) {
        unsigned long lo, hi, off; char perm[8], rest[256] = "";
        if (sscanf(l, "%lx-%lx %7s %lx %*s %*s %255[^\n]", &lo, &hi, perm, &off, rest) < 4) continue;
        char *n = rest; while (*n == ' ') n++;
        maps[nmaps].lo = lo; maps[nmaps].hi = hi; maps[nmaps].off = off;
        snprintf(maps[nmaps].name, sizeof maps[nmaps].name, "%s", *n ? n : "[anon]");
        nmaps++;
    }
    fclose(f);
}
static int runnable(int pid)
{
    char p[64], l[512]; FILE *f; char st = '?';
    snprintf(p, sizeof p, "/proc/%d/stat", pid); f = fopen(p, "r"); if (!f) return 0;
    if (fgets(l, sizeof l, f)) { char *r = strrchr(l, ')'); if (r) st = r[2]; }
    fclose(f); return st == 'R';
}
struct hist { char name[160]; long n; } h[MAXM];
struct pc { unsigned long pc; long n; } pcs[20000]; static int npc;
int main(int argc, char **argv)
{
    int pid = atoi(argv[1]); double secs = atof(argv[2]); int hz = argc > 3 ? atoi(argv[3]) : 200;
    long total = 0, run = 0, i, j;
    if (ptrace(PTRACE_SEIZE, pid, 0, 0)) { perror("seize"); return 1; }
    loadmaps(pid);
    struct timespec t0, t; clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) * 1e-9 > secs) break;
        usleep(1000000 / hz);
        total++;
        if (!runnable(pid)) continue;
        if (ptrace(PTRACE_INTERRUPT, pid, 0, 0)) continue;
        int st, gotstop = 0, dead = 0;
        for (;;) {
            if (waitpid(pid, &st, __WALL) < 0 || !WIFSTOPPED(st)) { dead = 1; break; }
            if ((st >> 16) == PTRACE_EVENT_STOP) { gotstop = 1; break; }
            /* a real signal arrived first: pass it on, or Xorg loses SIGIO/SIGALRM and its input freezes */
            ptrace(PTRACE_CONT, pid, 0, WSTOPSIG(st));
        }
        if (dead) break;
        struct user_regs regs;
        if (gotstop && ptrace(PTRACE_GETREGS, pid, 0, &regs) == 0) {
            unsigned long pc = regs.uregs[15];
            const char *nm = "[unmapped]"; unsigned long off = pc;
            for (i = 0; i < nmaps; i++) if (pc >= maps[i].lo && pc < maps[i].hi) { nm = maps[i].name; off = pc - maps[i].lo + maps[i].off; break; }
            if (!strcmp(nm, "[unmapped]")) { loadmaps(pid); for (i = 0; i < nmaps; i++) if (pc >= maps[i].lo && pc < maps[i].hi) { nm = maps[i].name; off = pc - maps[i].lo + maps[i].off; break; } }
            for (j = 0; j < MAXM && h[j].name[0]; j++) if (!strcmp(h[j].name, nm)) break;
            if (j < MAXM) { if (!h[j].name[0]) snprintf(h[j].name, sizeof h[j].name, "%s", nm); h[j].n++; }
            unsigned long key = off & ~0xfUL; char tag[200]; (void)tag;
            if (!strstr(nm, "libc") ) {
                for (j = 0; j < npc; j++) if (pcs[j].pc == key + (strlen(nm) * 0)) break; /* key by offset only */
                if (j == npc && npc < 20000) { pcs[npc].pc = key; pcs[npc].n = 0; npc++; }
                if (j < 20000) pcs[j].n++;
            }
            run++;
        }
        ptrace(PTRACE_CONT, pid, 0, 0);
    }
    ptrace(PTRACE_DETACH, pid, 0, 0);
    printf("ticks %ld, runnable samples %ld (%.0f%%)\n", total, run, 100.0 * run / (total ? total : 1));
    for (i = 0; i < MAXM && h[i].name[0]; i++)
        for (j = i + 1; j < MAXM && h[j].name[0]; j++) if (h[j].n > h[i].n) { struct hist t2 = h[i]; h[i] = h[j]; h[j] = t2; }
    for (i = 0; i < MAXM && h[i].name[0] && i < 12; i++) printf("%5.1f%%  %s\n", 100.0 * h[i].n / (run ? run : 1), h[i].name);
    return 0;
}
