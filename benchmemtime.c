// benchmemtime - high-water memory usage and time of a command including its
//                descendant processes, on Linux and macOS
//
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: © 2022 Georg Sauthoff <mail@gms.tf>
// SPDX-FileCopyrightText: © 2026 Robert Castelo <robert.castelo@upf.edu>
//
// benchmemtime derives from cgmemtime (https://github.com/gsauthof/cgmemtime,
// https://codeberg.org/gms/cgmemtime) whose interface and output it keeps. The
// memory of the command and its descendants is measured by one of the following
// methods, see README.md:
//
//   cgroup     (Linux) the command runs in a control group (cgroup) v2 of its
//              own, whose high-water mark (memory.peak) is kept by the kernel,
//              which also enforces the memory limit -M (memory.max)
//   pss        (Linux) the proportional set size (PSS) of the command and its
//              descendants is sampled, for when cgroups can't be used, e.g.,
//              in jobs of SLURM
//   footprint  (macOS) the physical footprint of the command and its
//              descendants is sampled, since macOS has no cgroups
//
// With the sampled methods, the memory limit is enforced by killing the
// command and its descendants as soon as a sample exceeds it.

#ifdef __linux__
#define _GNU_SOURCE
#endif

#include "benchmemtime.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#if !defined(__linux__) && !defined(__APPLE__)
#error "benchmemtime runs only on Linux and macOS"
#endif

#define VERSION "0.2.0"

// the methods, the default one (auto) being the first that can be used
static const Method *const methods[] = {
#ifdef __linux__
    &method_cgroup,
    &method_pss,
#endif
#ifdef __APPLE__
    &method_footprint,
#endif
    0
};

#define SYNOPSIS "[OPTION..] COMMAND [COMMAND_OPTION..]"

// short usage, pointing to the help of -h, when the arguments have no command
// or are invalid
static void usage_hint(FILE *o, const char *argv0)
{
    fprintf(o, "Usage: %s %s\n"
            "Try '%s -h' for more information.\n", argv0, SYNOPSIS, argv0);
}

static void help(FILE *o, const char *argv0)
{
    fprintf(o, "%s - high-water memory usage and time of a command including descendants\n"
            "Usage: %s " SYNOPSIS "\n"
            "\n"
            "Options:\n"
            "    -h            display this help text\n"
            "    -V            display the version\n"
            "    -b METHOD     method measuring the memory, 'auto' (default) for the\n"
            "                  first one of the following that can be used:\n",
            argv0, argv0);
    for (int i = 0; methods[i]; ++i)
        fprintf(o, "                    %-10s %s\n", methods[i]->name, methods[i]->help);
    fprintf(o,
            "    -t            machine readable output (delimited columns)\n"
            "    -d CHAR       column delimiter (default: ';')\n"
            "    -M LIMIT      memory limit, in bytes or with suffix K, M, G or T\n"
            "                  (powers of 1024), which adds to the output the number\n"
            "                  of processes killed for exceeding it. the cgroup method\n"
            "                  sets it as the hard limit of the cgroup (memory.max),\n"
            "                  with swap disabled (memory.swap.max=0), and the sampled\n"
            "                  methods kill the command and its descendants as soon\n"
            "                  as a sample exceeds it\n"
            "    -s FILE       sample the memory every -i milliseconds, writing each\n"
            "                  sample to FILE as a line with the time in seconds since\n"
            "                  the epoch, the memory and the anonymous memory, which\n"
            "                  excludes the page cache, in KiB\n"
            "    -i MSEC       sampling interval in milliseconds (default: 100)\n"
#ifdef __linux__
            "\n"
            "Options of the cgroup method:\n"
            "    -m CGFS       cgroup v2 base (default: /sys/fs/cgroup)\n"
            "    -c BASE_DIR   cgroup directory, must end in XXXXXX (default:\n"
            "                  $CGFS/user.slice/user-$UID.slice/user@$UID.service/bmt-XXXXXX)\n"
            "    -Z            disable falling back to systemd-run\n"
#endif
            "\n"
            "Columns (-t): user, sys, wall, child_RSS_high, group_mem_high and,\n"
            "with -M, oom_kill (times in seconds, memory in KiB)\n"
            "\n"
            "Derived from cgmemtime, 2022, Georg Sauthoff, GPLv3+\n");
}

// parses a memory size given in bytes or with suffix K, M, G or T
static int parse_mem(const char *s, uint64_t *bytes)
{
    char *end = 0;
    double x = strtod(s, &end);
    if (end == s || x <= 0)
        return -1;
    double fac = 1;
    switch (*end) {
        case 0:                           break;
        case 'K': case 'k': fac = 1024.0; break;
        case 'M': case 'm': fac = 1024.0 * 1024; break;
        case 'G': case 'g': fac = 1024.0 * 1024 * 1024; break;
        case 'T': case 't': fac = 1024.0 * 1024 * 1024 * 1024; break;
        default: return -1;
    }
    if (*end && end[1])
        return -1;
    *bytes = (uint64_t) (x * fac);
    return 0;
}

static void parse_args(int argc, char **argv, Args *args)
{
    *args = (Args){
        .delim = ';',
        .method = "auto",
        .interval_ms = 100,
        .cg_fs_dir = "/sys/fs/cgroup",
        .argc = argc,
        .argv = argv
    };
    // int, because getopt() gives -1 at the end, which a char can't hold
    // where it is unsigned, e.g., on ARM. the '+' prefix stops at the first
    // non-option argument, the command, also with glibc
    int c;
    while ((c = getopt(argc, argv, "+b:c:d:hi:m:M:s:tVZ")) != -1) {
        switch (c) {
            case 'b':
                args->method = optarg;
                break;
            case 'c':
                args->cg_dir = optarg;
                break;
            case 'd':
                args->delim = *optarg;
                break;
            case 'h':
                help(stdout, argv[0]);
                exit(0);
            case 'i':
                args->interval_ms = atol(optarg);
                if (args->interval_ms < 1) {
                    fprintf(stderr, "invalid sampling interval: %s\n", optarg);
                    exit(125);
                }
                break;
            case 'm':
                args->cg_fs_dir = optarg;
                break;
            case 'M':
                args->mem_limit = optarg;
                if (parse_mem(optarg, &args->mem_limit_bytes)) {
                    fprintf(stderr, "invalid memory limit: %s\n", optarg);
                    exit(125);
                }
                break;
            case 's':
                args->samples = optarg;
                break;
            case 't':
                args->machine_readable = true;
                break;
            case 'V':
                printf("benchmemtime %s\n", VERSION);
                exit(0);
            case 'Z':
                args->no_systemd_run = true;
                break;
            default:
                usage_hint(stderr, argv[0]);
                exit(125);
        }
    }
    if (optind >= argc) {
        if (argc > 1)
            fprintf(stderr, "No command found in the arguments!\n");
        usage_hint(stderr, argv[0]);
        exit(125);
    }
    args->child_argv = argv + optind;
}

// sets up the method of -b, or, with 'auto', the first one that can be used,
// giving 0, or otherwise the exit status of benchmemtime
static int select_method(const Args *args, const Method **m)
{
    bool any = !strcmp(args->method, "auto");
    for (int i = 0; methods[i]; ++i) {
        if (!any && strcmp(args->method, methods[i]->name))
            continue;
        int r = methods[i]->setup(args, !any);
        if (!r) {
            *m = methods[i];
            return 0;
        }
        if (!any || !methods[i + 1])
            return r;
        fprintf(stderr, "benchmemtime: the %s method can't be used, using the %s method\n",
                methods[i]->name, methods[i + 1]->name);
    }
    fprintf(stderr, "unknown method, or not of this system: %s\n", args->method);
    usage_hint(stderr, args->argv[0]);
    return 125;
}

pid_t spawn_fork(const Args *args)
{
    pid_t pid = fork();
    if (pid == -1) {
        fprintf(stderr, "fork failed: %d - %s\n", errno, strerror(errno));
        return -1;
    }
    if (!pid) { // child
        execvp(*args->child_argv, args->child_argv);
        fprintf(stderr, "execvp failed: %d - %s\n", errno, strerror(errno));
        _exit(errno == ENOENT ? 127 : 126);
    }
    return pid;
}

void sleep_ms(long ms)
{
    struct timespec t = {
        .tv_sec  = ms / 1000,
        .tv_nsec = (ms % 1000) * 1000000l
    };
    nanosleep(&t, 0);
}

static void print_timeval(FILE *o, const struct timeval *t)
{
    fprintf(o, "%7.3f s",
            (double) t->tv_sec + (double)t->tv_usec / (1000.0 * 1000.0));
}

static void print_timeval_m(FILE *o, const struct timeval *t)
{
    fprintf(o, "%g",
            (double) t->tv_sec + (double)t->tv_usec / (1000.0 * 1000.0));
}

static void print_timespec(FILE *o, const struct timespec *t)
{
    fprintf(o, "%7.3f s",
            (double) t->tv_sec + (double)t->tv_nsec / 1000000000.0);
}

static void print_timespec_m(FILE *o, const struct timespec *t)
{
    fprintf(o, "%g",
            (double) t->tv_sec + (double)t->tv_nsec / 1000000000.0);
}

static void pretty_print(FILE *o, const Args *args, const Method *m, const Result *res)
{
    fputc('\n', o);
    fputs("user: ", o);
    print_timeval(o, &res->child_user);
    fputc('\n', o);
    fputs("sys:  ", o);
    print_timeval(o, &res->child_sys);
    fputc('\n', o);
    fputs("wall: ", o);
    print_timespec(o, &res->child_wall);
    fputc('\n', o);
    fprintf(o, "child_RSS_high: %10llu KiB\n",
            (unsigned long long) (res->child_rss_highwater / 1024));
    fprintf(o, "group_mem_high: %10llu KiB\n",
            (unsigned long long) (res->group_mem_highwater / 1024));
    if (args->mem_limit)
        fprintf(o, "oom_kill:       %10zu\n", res->oom_kills);
    fprintf(o, "method:         %10s\n", m->name);
}

static void machine_print(FILE *o, const Args *args, const Result *res)
{
    print_timeval_m(o, &res->child_user);
    fputc(args->delim, o);
    print_timeval_m(o, &res->child_sys);
    fputc(args->delim, o);
    print_timespec_m(o, &res->child_wall);
    fputc(args->delim, o);
    fprintf(o, "%llu%c%llu",
            (unsigned long long) (res->child_rss_highwater / 1024),
            args->delim,
            (unsigned long long) (res->group_mem_highwater / 1024));
    if (args->mem_limit)
        fprintf(o, "%c%zu", args->delim, res->oom_kills);
    fputc('\n', o);
}

static struct timespec sub_ts(const struct timespec *a, const struct timespec *b)
{
    struct timespec r = {
        .tv_sec  = a->tv_sec  - b->tv_sec,
        .tv_nsec = a->tv_nsec - b->tv_nsec
    };
    if (r.tv_nsec < 0) {
        --r.tv_sec;
        r.tv_nsec += 1000000000l;
    }
    return r;
}

static void write_sample(FILE *samples, const Sample *s)
{
    struct timespec now = {0};
    clock_gettime(CLOCK_REALTIME, &now);
    fprintf(samples, "%.3f,%llu,%llu\n",
            (double) now.tv_sec + (double) now.tv_nsec / 1000000000.0,
            (unsigned long long) (s->mem / 1024),
            (unsigned long long) (s->anon / 1024));
}

// the process group of the command, once it runs, when the method runs it in
// one of its own
static volatile sig_atomic_t command_pgid = 0;

// forwards a signal to the process group of the command, which the terminal
// no longer sends it to, since it is not the foreground process group
static void forward_signal(int sig)
{
    if (command_pgid > 0)
        killpg((pid_t) command_pgid, sig);
}

// runs the command until it ends, sampling its memory every -i milliseconds
// with -s or a sampled method, and gives its exit status, 128 plus the signal
// that killed it, or a negative value on error
static int execute(const Args *args, const Method *m, pid_t *opid, Result *res)
{
    struct timespec start = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &start) == -1) {
        fprintf(stderr, "gettime start failed: %d - %s\n", errno, strerror(errno));
        return -1;
    }
    // otherwise, Ctrl+C/+] also kill benchmemtime before it has a chance
    // printing its summary. when the command runs in a process group of its
    // own, they are forwarded to it, together with SIGTERM and SIGHUP, from
    // before it runs, not to miss any; execvp() resets the handlers in the
    // command. otherwise, they are ignored once the command runs, which gets
    // them from the terminal
    struct sigaction sa = {
        .sa_handler = m->own_group ? forward_signal : SIG_IGN
    };
    if (m->own_group &&
        (sigaction(SIGTERM, &sa, 0) == -1 || sigaction(SIGHUP, &sa, 0) == -1 ||
         sigaction(SIGINT, &sa, 0) == -1 || sigaction(SIGQUIT, &sa, 0) == -1))
        fprintf(stderr, "failed to forward signals: %d - %s\n", errno, strerror(errno));

    pid_t pid = m->spawn ? m->spawn(args) : spawn_fork(args);
    if (pid == -1)
        return -2;
    *opid = pid;
    command_pgid = pid;

    if (!m->own_group) {
        if (sigaction(SIGINT, &sa, 0) == -1)
            fprintf(stderr, "failed to ignore SIGINT: %d - %s\n", errno, strerror(errno));
        if (sigaction(SIGQUIT, &sa, 0) == -1)
            fprintf(stderr, "failed to ignore SIGQUIT: %d - %s\n", errno, strerror(errno));
    }

    FILE *samples = 0;
    if (args->samples && !(samples = fopen(args->samples, "w")))
        fprintf(stderr, "Can't open %s (errno: %d - %s)\n", args->samples,
                errno, strerror(errno));
    bool poll = m->sampled || samples;
    int status = 0;
    struct rusage usg = {0};
    // when polling, the command is waited for between samples instead of
    // blocking. other processes waited for are descendants that the pss
    // method adopts as a child subreaper, when their parent ends
    for (;;) {
        Sample s = {0};
        if (poll && !m->sample(pid, &s)) {
            if (samples)
                write_sample(samples, &s);
            if (m->sampled && s.mem > res->group_mem_highwater)
                res->group_mem_highwater = s.mem;
            if (m->sampled && args->mem_limit && !res->oom_kills &&
                s.mem > args->mem_limit_bytes) {
                m->kill_group(pid);
                res->oom_kills = 1;
                fprintf(stderr, "benchmemtime: memory %llu KiB above the limit %s, "
                        "command and descendants killed\n",
                        (unsigned long long) (s.mem / 1024), args->mem_limit);
            }
        }
        int st = 0;
        struct rusage ru = {0};
        pid_t w = wait4(-1, &st, poll ? WNOHANG : 0, &ru);
        if (w == pid) {
            status = st;
            usg = ru;
            break;
        }
        if (w > 0)
            continue;
        if (w == -1) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "wait4 failed: %d - %s\n", errno, strerror(errno));
            if (samples)
                fclose(samples);
            return -3;
        }
        sleep_ms(args->interval_ms);
    }
    struct timespec stop = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &stop) == -1) {
        fprintf(stderr, "gettime stop failed: %d - %s\n", errno, strerror(errno));
        return -4;
    }
    if (samples)
        fclose(samples);
    res->child_user = usg.ru_utime;
    res->child_sys  = usg.ru_stime;
    res->child_wall = sub_ts(&stop, &start);
#ifdef __APPLE__
    // ru_maxrss is in bytes on macOS and in KiB on Linux
    res->child_rss_highwater = (uint64_t) usg.ru_maxrss;
#else
    res->child_rss_highwater = (uint64_t) usg.ru_maxrss * 1024;
#endif
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return WEXITSTATUS(status);
}

int main(int argc, char **argv)
{
    Args args;
    parse_args(argc, argv, &args);

    const Method *m = 0;
    int r = select_method(&args, &m);
    if (r)
        return r;

    Result res = {0};
    pid_t pid = -1;
    r = execute(&args, m, &pid, &res);
    int f = m->finish(&args, pid, &res);
    if (r >= 0 && !f) {
        if (args.machine_readable)
            machine_print(stdout, &args, &res);
        else
            pretty_print(stdout, &args, m, &res);
    }

    if (m->teardown(&args))
        return 122;
    if (r < 0 || f)
        return 121;
    return r;
}
