#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>
#include <sched.h>
#include <sys/wait.h>
int main(void){ int a[2], b[2]; char c = 'x'; if (pipe(a) || pipe(b)) return 1; cpu_set_t s; CPU_ZERO(&s); CPU_SET(0, &s); sched_setaffinity(0, sizeof s, &s);
 pid_t p = fork(); if (!p) { for (int i = 0; i < 150000; i++) { if (read(a[0], &c, 1) < 0 || write(b[1], &c, 1) < 0) return 1; } return 0; }
 for (int i = 0; i < 150000; i++) { if (write(a[1], &c, 1) < 0 || read(b[0], &c, 1) < 0) return 1; } waitpid(p, 0, 0); return 0; }
