// benchmemtime - the footprint method (macOS)
//
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: © 2026 Robert Castelo <robert.castelo@upf.edu>
//
// macOS has no cgroups, so the memory of the command and its descendants is
// sampled every -i milliseconds: the process tree rooted at the command is
// traversed (proc_listchildpids()) and the physical footprint
// (proc_pid_rusage(), ri_phys_footprint) of all its processes is summed up.
// The physical footprint is the metric shown by Activity Monitor and includes
// compressed and swapped memory. It excludes the page cache, but the anonymous
// pages that a forked process shares copy-on-write with its parent, and has
// not written to, are charged to both once the forked process reads them,
// e.g., the footprint of each of four workers forked by parallel::mclapply()
// that only read a vector of 2 GB includes the 2 GB. To count those pages
// once, as cgroups do on Linux, every process but the command counts at most
// its anonymous pages not shared with other processes, resident or
// compressed, from its memory regions (proc_pidinfo(), PROC_PIDREGIONPATHINFO),
// which include the pages that it has copied by writing to them. Pages that a
// worker still shares with its parent after the parent released them are then
// not counted. Since the footprint excludes the page cache, the anonymous
// memory of the samples is the memory itself.
//
// macOS has no hard memory limit for a process tree either, so the memory
// limit -M is enforced by killing (SIGKILL) the whole process tree as soon as
// a sample of its footprint exceeds it, as a workload manager, such as SLURM,
// would do.
//
// A process whose parent ends is adopted by launchd and leaves the tree, e.g.,
// a forked worker of a command that was killed, so the processes seen in the
// tree are remembered, by their pid and start time, and those still running
// are counted, and killed by -M, also after leaving it, as cgroups do on
// Linux. Those still running when the command ends are killed, because they
// would otherwise keep running, and holding the output of benchmemtime open.
// Since processes forked since the last sample are not seen, e.g., the
// workers that parallel::mclapply() forks for each call, the command runs in
// a process group of its own, which its descendants keep after leaving the
// tree, and the processes of this group are killed too. A command in a
// process group of its own is not in the foreground process group of the
// terminal, so it can't read from it, and the front end forwards to it the
// signals that the terminal sends, e.g., Ctrl+C.

#ifdef __APPLE__

#include "benchmemtime.h"

#include <errno.h>
#include <libproc.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/resource.h>
#include <unistd.h>

#define MAX_PIDS 4096

// a process seen in the tree, identified by its pid and start time, because
// pids are reused
struct Seen {
    pid_t pid;
    uint64_t start_sec, start_usec;
};
typedef struct Seen Seen;

static Seen seen[MAX_PIDS];
static int nseen = 0;

static int fp_setup(const Args *args, bool required)
{
    (void) args;
    (void) required;
    return 0;
}

// runs the command in a process group of its own, whose id is its pid
static pid_t fp_spawn(const Args *args)
{
    pid_t pid = fork();
    if (pid == -1) {
        fprintf(stderr, "fork failed: %d - %s\n", errno, strerror(errno));
        return -1;
    }
    if (!pid) { // child
        setpgid(0, 0);
        execvp(*args->child_argv, args->child_argv);
        fprintf(stderr, "execvp failed: %d - %s\n", errno, strerror(errno));
        _exit(errno == ENOENT ? 127 : 126);
    }
    // also in the parent, so that the group exists before the first sample;
    // it fails harmlessly when the child already ran execvp()
    setpgid(pid, pid);
    return pid;
}

// stores in 'tree' pid and all its descendants, returning their number
static int process_tree(pid_t pid, pid_t *tree)
{
    pid_t stack[MAX_PIDS];
    pid_t kids[MAX_PIDS];
    int n = 0, nt = 0;

    stack[n++] = pid;
    while (n > 0 && nt < MAX_PIDS) {
        pid_t p = stack[--n];
        tree[nt++] = p;
        int nb = proc_listchildpids(p, kids, sizeof kids);
        if (nb <= 0)
            continue;
        // depending on the macOS version, the return value is either the
        // number of pids or the number of bytes
        int nk = nb;
        if (nk > MAX_PIDS)
            nk = nb / (int) sizeof(pid_t);
        for (int i = 0; i < nk && n < MAX_PIDS; i++)
            if (kids[i] > 0)
                stack[n++] = kids[i];
    }
    return nt;
}

// start time of the process 'pid', returning -1 when it is not running
static int start_time(pid_t pid, uint64_t *sec, uint64_t *usec)
{
    struct proc_bsdinfo bi;
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, sizeof bi) != sizeof bi)
        return -1;
    *sec = bi.pbi_start_tvsec;
    *usec = bi.pbi_start_tvusec;
    return 0;
}

// whether the process seen 's' is still running
static int still_running(const Seen *s)
{
    uint64_t sec, usec;
    return start_time(s->pid, &sec, &usec) == 0 && sec == s->start_sec &&
           usec == s->start_usec;
}

// adds to the processes seen those of 'tree' not among them, after removing
// those no longer running
static void add_seen(const pid_t *tree, int nt)
{
    int k = 0;
    for (int j = 0; j < nseen; j++)
        if (still_running(&seen[j]))
            seen[k++] = seen[j];
    nseen = k;
    for (int i = 0; i < nt && nseen < MAX_PIDS; i++) {
        Seen s = { .pid = tree[i] };
        if (start_time(s.pid, &s.start_sec, &s.start_usec))
            continue;
        int known = 0;
        for (int j = 0; j < nseen && !known; j++)
            known = seen[j].pid == s.pid && seen[j].start_sec == s.start_sec &&
                    seen[j].start_usec == s.start_usec;
        if (!known)
            seen[nseen++] = s;
    }
}

// anonymous pages (bytes) of the process 'pid', i.e., not backed by a file,
// that it does not share with other processes, either resident or compressed
static uint64_t private_anon(pid_t pid)
{
    static long pagesize = 0;
    if (!pagesize)
        pagesize = sysconf(_SC_PAGESIZE);
    uint64_t pages = 0, addr = 0;
    struct proc_regionwithpathinfo r;
    while (proc_pidinfo(pid, PROC_PIDREGIONPATHINFO, addr, &r, sizeof r) ==
           sizeof r) {
        if (!r.prp_vip.vip_path[0])
            pages += r.prp_prinfo.pri_private_pages_resident +
                     r.prp_prinfo.pri_pages_swapped_out;
        addr = r.prp_prinfo.pri_address + r.prp_prinfo.pri_size;
    }
    return pages * (uint64_t) pagesize;
}

// sum of the physical footprint of the processes seen that are still
// running, counting the pages that they share copy-on-write only in the
// command 'pid'
static int fp_sample(pid_t pid, Sample *s)
{
    pid_t tree[MAX_PIDS];
    int nt = process_tree(pid, tree);
    add_seen(tree, nt);
    uint64_t total = 0;
    for (int i = 0; i < nseen; i++) {
        struct rusage_info_v4 ri;
        if (still_running(&seen[i]) &&
            proc_pid_rusage(seen[i].pid, RUSAGE_INFO_V4,
                            (rusage_info_t *) &ri) == 0) {
            uint64_t m = ri.ri_phys_footprint;
            if (seen[i].pid != pid) {
                uint64_t priv = private_anon(seen[i].pid);
                if (priv < m)
                    m = priv;
            }
            total += m;
        }
    }
    s->mem = s->anon = total;
    return 0;
}

// kills (SIGKILL) the processes seen that are still running, other than
// 'except', returning their number
static int kill_seen(pid_t except)
{
    int n = 0;
    for (int i = 0; i < nseen; i++)
        if (seen[i].pid != except && still_running(&seen[i]) &&
            kill(seen[i].pid, SIGKILL) == 0)
            n++;
    return n;
}

// kills (SIGKILL) the processes of the process group 'pgid' and those seen
// that are still running, other than 'except', returning their number; the
// processes of the group are killed one by one, to count them, and then all
// at once, to also kill those forked meanwhile
static int kill_all(pid_t pgid, pid_t except)
{
    pid_t pids[MAX_PIDS];
    int n = 0;
    int nb = proc_listpids(PROC_PGRP_ONLY, (uint32_t) pgid, pids, sizeof pids);
    for (int i = 0; i < nb / (int) sizeof(pid_t); i++)
        if (pids[i] > 0 && pids[i] != except && kill(pids[i], SIGKILL) == 0)
            n++;
    killpg(pgid, SIGKILL);
    // the processes seen that are still running were not in the group
    return n + kill_seen(except);
}

static void fp_kill_group(pid_t pid)
{
    kill(pid, SIGKILL);
    kill_all(pid, pid);
}

// kills the processes left after the command 'pid' ended, which left its
// tree when it ended; its process group outlives it while they run, and its
// id can't be reused meanwhile
static int fp_finish(const Args *args, pid_t pid, Result *res)
{
    (void) args;
    (void) res;
    int n = kill_all(pid, pid);
    if (n > 0)
        fprintf(stderr, "Killed %d process%s left after the command ended\n",
                n, n == 1 ? "" : "es");
    return 0;
}

static int fp_teardown(const Args *args)
{
    (void) args;
    return 0;
}

const Method method_footprint = {
    .name = "footprint",
    .help = "(macOS) sampled physical footprint of the processes",
    .sampled = true,
    .own_group = true,
    .setup = fp_setup,
    .spawn = fp_spawn,
    .sample = fp_sample,
    .kill_group = fp_kill_group,
    .finish = fp_finish,
    .teardown = fp_teardown
};

#endif
