// benchmemtime - the pss method (Linux)
//
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: © 2026 Robert Castelo <robert.castelo@upf.edu>
//
// For when the cgroup method can't be used, e.g., in jobs of SLURM, or with
// cgroup v1, the memory of the command and its descendants is sampled every
// -i milliseconds as the sum of their proportional set size (PSS), from
// /proc/PID/smaps_rollup (Linux 4.14 or later). The PSS of a process charges
// each of its resident pages divided by the number of processes sharing it,
// so that the sum over the processes counts once the pages that forked
// processes share copy-on-write, as cgroups do. Unlike the memory of a
// cgroup, it excludes the page cache of files read but not mapped, and swapped
// pages. The anonymous memory of the samples is the sum of Pss_Anon (Linux
// 5.10 or later; otherwise it is the PSS).
//
// benchmemtime becomes a child subreaper (prctl(PR_SET_CHILD_SUBREAPER)), so
// that descendants whose parent ends, e.g., forked workers of a command that
// was killed, are adopted by it, instead of by init, and remain its
// descendants. The memory limit -M is enforced by killing them all as soon as
// a sample exceeds it, and those left when the command ends are killed.
//
// Reading smaps_rollup walks the page tables of the process, which takes
// longer the more memory it has, e.g., some tens of milliseconds for tens of
// GB, so that very short intervals (-i) slow down the command.

#ifdef __linux__

#define _GNU_SOURCE

#include "benchmemtime.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

// maximum number of processes in the system, and among the descendants
#define MAX_PROCS 65536
#define MAX_PIDS  4096

static pid_t self;

static int pss_setup(const Args *args, bool required)
{
    (void) args;
    (void) required;
    if (access("/proc/self/smaps_rollup", R_OK)) {
        fprintf(stderr, "Can't read /proc/self/smaps_rollup (errno: %d - %s), "
                "requires Linux 4.14 or later\n", errno, strerror(errno));
        return 124;
    }
    if (prctl(PR_SET_CHILD_SUBREAPER, 1) == -1) {
        fprintf(stderr, "Can't become a child subreaper (errno: %d - %s)\n",
                errno, strerror(errno));
        return 123;
    }
    self = getpid();
    return 0;
}

// reads the parent and the state of the process 'pid' from /proc/PID/stat,
// whose second field, the command name in parentheses, can have spaces and
// parentheses, so the fields are read after its last ')'
static int read_stat(pid_t pid, pid_t *ppid, char *state)
{
    char fn[64];
    snprintf(fn, sizeof fn, "/proc/%d/stat", (int) pid);
    FILE *f = fopen(fn, "r");
    if (!f)
        return -1;
    char b[1024];
    size_t l = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    b[l] = 0;
    char *p = strrchr(b, ')');
    int pp = 0;
    if (!p || sscanf(p + 1, " %c %d", state, &pp) != 2)
        return -2;
    *ppid = (pid_t) pp;
    return 0;
}

// stores in 'out' the descendants of benchmemtime that are running, i.e.,
// not zombies, giving their number
static int descendants(pid_t *out)
{
    static pid_t pids[MAX_PROCS], ppids[MAX_PROCS];
    int np = 0;
    DIR *d = opendir("/proc");
    if (!d)
        return 0;
    struct dirent *e;
    while ((e = readdir(d)) && np < MAX_PROCS) {
        if (!isdigit((unsigned char) e->d_name[0]))
            continue;
        pid_t pid = (pid_t) atoi(e->d_name);
        pid_t ppid;
        char state;
        if (read_stat(pid, &ppid, &state) || state == 'Z')
            continue;
        pids[np] = pid;
        ppids[np] = ppid;
        ++np;
    }
    closedir(d);
    // breadth-first from benchmemtime, whose descendants come after their
    // parent in 'out'
    int n = 0;
    for (int k = -1; k < n && n < MAX_PIDS; ++k) {
        pid_t parent = k < 0 ? self : out[k];
        for (int i = 0; i < np && n < MAX_PIDS; ++i)
            if (ppids[i] == parent)
                out[n++] = pids[i];
    }
    return n;
}

// the PSS and Pss_Anon of the process 'pid', in bytes
static int read_pss(pid_t pid, uint64_t *pss, uint64_t *anon)
{
    char fn[64];
    snprintf(fn, sizeof fn, "/proc/%d/smaps_rollup", (int) pid);
    FILE *f = fopen(fn, "r");
    if (!f)
        return -1;
    char line[256];
    bool has_anon = false;
    *pss = *anon = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long kb;
        if (sscanf(line, "Pss: %llu kB", &kb) == 1)
            *pss = kb * 1024;
        else if (sscanf(line, "Pss_Anon: %llu kB", &kb) == 1) {
            *anon = kb * 1024;
            has_anon = true;
        }
    }
    fclose(f);
    if (!has_anon)
        *anon = *pss;
    return 0;
}

static int pss_sample(pid_t pid, Sample *s)
{
    (void) pid;
    pid_t d[MAX_PIDS];
    int n = descendants(d);
    s->mem = s->anon = 0;
    for (int i = 0; i < n; ++i) {
        uint64_t pss, anon;
        if (read_pss(d[i], &pss, &anon))
            continue;
        s->mem += pss;
        s->anon += anon;
    }
    return 0;
}

// kills the descendants of benchmemtime, giving their number
static int kill_descendants(void)
{
    pid_t d[MAX_PIDS];
    int n = descendants(d);
    for (int i = 0; i < n; ++i)
        kill(d[i], SIGKILL);
    return n;
}

static void pss_kill_group(pid_t pid)
{
    kill(pid, SIGKILL);
    kill_descendants();
}

// kills the descendants left after the command ended, also those that they
// fork meanwhile, and reaps them, waiting up to 10 s for them to end
static int pss_finish(const Args *args, pid_t pid, Result *res)
{
    (void) args;
    (void) pid;
    (void) res;
    int n = kill_descendants();
    if (n > 0)
        fprintf(stderr, "Killing %d process%s left after the command ended\n",
                n, n == 1 ? "" : "es");
    for (int i = 0; i < 100 && n > 0; ++i) {
        while (waitpid(-1, 0, WNOHANG) > 0)
            ;
        sleep_ms(100);
        n = kill_descendants();
    }
    while (waitpid(-1, 0, WNOHANG) > 0)
        ;
    if (n > 0)
        fprintf(stderr, "Processes still left after the command ended\n");
    return 0;
}

static int pss_teardown(const Args *args)
{
    (void) args;
    return 0;
}

const Method method_pss = {
    .name = "pss",
    .help = "(Linux) sampled proportional set size (PSS) of the processes",
    .sampled = true,
    .setup = pss_setup,
    .spawn = 0,
    .sample = pss_sample,
    .kill_group = pss_kill_group,
    .finish = pss_finish,
    .teardown = pss_teardown
};

#endif
