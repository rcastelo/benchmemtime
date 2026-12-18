// benchmemtime - high-water memory usage and time of a command including its
//                descendant processes, on Linux and macOS
//
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: © 2022 Georg Sauthoff <mail@gms.tf>
// SPDX-FileCopyrightText: © 2026 Robert Castelo <robert.castelo@upf.edu>
//
// The interface between the front end (benchmemtime.c), which runs the
// command, samples its memory and prints the results, and the methods that
// measure the memory of the command and its descendants, each in a file of
// its own, compiled only on the system where it works.

#ifndef BENCHMEMTIME_H
#define BENCHMEMTIME_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>

struct Args {
    char **child_argv;
    bool machine_readable;
    char delim;
    const char *method;
    const char *mem_limit;
    uint64_t mem_limit_bytes;
    const char *samples;
    long interval_ms;
    // options of the cgroup method
    const char *cg_fs_dir;
    char *cg_dir;
    bool no_systemd_run;
    // the arguments of benchmemtime, to run it again with systemd-run
    int argc;
    char **argv;
};
typedef struct Args Args;

// a sample of the memory of the command and its descendants, in bytes, and
// of their anonymous memory, i.e., not backed by files
struct Sample {
    uint64_t mem;
    uint64_t anon;
};
typedef struct Sample Sample;

struct Result {
    struct timeval  child_user;
    struct timeval  child_sys;
    struct timespec child_wall;

    uint64_t child_rss_highwater;
    uint64_t group_mem_highwater;
    size_t oom_kills;
};
typedef struct Result Result;

// a method measuring the memory of the command and its descendants
struct Method {
    const char *name;
    // one line describing it in the help
    const char *help;
    // whether its memory is known only by sampling, so that the front end
    // samples it every -i milliseconds, also without -s, keeps its high-water
    // mark, and enforces the memory limit -M with kill_group()
    bool sampled;
    // whether spawn() runs the command in a process group of its own, which
    // keeps its descendants also after their parent ends, so that the front
    // end forwards to it the signals that the terminal sends to the
    // foreground process group, e.g., Ctrl+C
    bool own_group;
    // prepares the method before running the command; it gives 0 when the
    // method can be used, and otherwise the exit status of benchmemtime,
    // after explaining why on stderr. when 'required' is false, the front
    // end tries the next method
    int (*setup)(const Args *args, bool required);
    // runs the command, giving its pid, or -1 on error; NULL runs it with
    // spawn_fork()
    pid_t (*spawn)(const Args *args);
    // samples the memory of the command 'pid' and its descendants, giving 0
    // on success
    int (*sample)(pid_t pid, Sample *s);
    // kills the command 'pid' and its descendants (sampled methods only)
    void (*kill_group)(pid_t pid);
    // after the command 'pid' ended, completes 'res', when the method keeps
    // the high-water mark or the number of processes killed for exceeding
    // the memory limit itself, and kills the descendants left, which would
    // otherwise keep running, and holding the output of benchmemtime open;
    // it gives 0 on success
    int (*finish)(const Args *args, pid_t pid, Result *res);
    // releases what setup() created, giving 0 on success
    int (*teardown)(const Args *args);
};
typedef struct Method Method;

// runs the command of 'args' in a forked process, giving its pid, or -1
pid_t spawn_fork(const Args *args);

// sleeps 'ms' milliseconds
void sleep_ms(long ms);

#ifdef __linux__
extern const Method method_cgroup;
extern const Method method_pss;
#endif
#ifdef __APPLE__
extern const Method method_footprint;
#endif

#endif
