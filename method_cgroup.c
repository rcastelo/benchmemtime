// benchmemtime - the cgroup method (Linux)
//
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: © 2022 Georg Sauthoff <mail@gms.tf>
// SPDX-FileCopyrightText: © 2026 Robert Castelo <robert.castelo@upf.edu>
//
// The command runs in a control group (cgroup) v2 of its own, which the
// kernel charges with the memory of all its processes, including the page
// cache of the files that they read, and whose high-water mark it keeps in
// memory.peak (Linux 5.19 or later). The memory limit -M is the hard limit
// of the cgroup (memory.max), with swap disabled, as workload managers such
// as SLURM do with their jobs, and the kernel kills processes of the cgroup
// exceeding it (OOM killer). This is the method of cgmemtime.

#ifdef __linux__

// for asprintf(), clone3(), ...
#define _GNU_SOURCE

#include "benchmemtime.h"

#include <errno.h>
#include <fcntl.h>        // open(), ...
#include <linux/sched.h>  // clone3(), ...
#include <sched.h>        // clone3(), ...
#include <signal.h>       // kill(), ...
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>     // mkdirat(), ...
#include <sys/syscall.h>  // SYS_*, ...
#include <unistd.h>

// the cgroup directory, and the file descriptors of it and of its leaf
static char *cg_dir;
static int cgp_fd = -1;
static int cg_fd = -1;

static long clone3(struct clone_args *args)
{
    return syscall(SYS_clone3, args, sizeof *args);
}

static int current_cgroup(char *s, size_t n, const char **dest, size_t *dest_n)
{
    int fd = open("/proc/self/cgroup", O_RDONLY);
    if (fd == -1) {
        fprintf(stderr, "Can't open /proc/self/cgroup (errno: %d - %s)\n",
                errno, strerror(errno));
        return -1;
    }
    ssize_t l = read(fd, s, n - 1);
    if (l == -1) {
        fprintf(stderr, "Can't read /proc/self/cgroup (errno: %d - %s)\n",
                errno, strerror(errno));
        close(fd);
        return -2;
    }
    if (!l) {
        fprintf(stderr, "Read nothing from /proc/self/cgroup\n");
        close(fd);
        return -3;
    }
    --l;
    s[l] = 0;
    if (close(fd) == -1) {
        fprintf(stderr, "Can't close /proc/self/cgroup (errno: %d - %s)\n",
                errno, strerror(errno));
        return -4;
    }
    char *p = memchr(s, '/', l);
    if (!p) {
        fprintf(stderr, "Cgroup %s doesn't contain a slash\n", s);
        return -5;
    }
    *dest = p;
    *dest_n = l - (p - s);
    return 0;
}

static int search_cgroup_dir(const char *cg_fs_dir, char **dir)
{
    size_t a = strlen(cg_fs_dir);
    char buf[1024] = {0};
    const char *d = 0;
    size_t n = 0;
    if (current_cgroup(buf, sizeof buf, &d, &n))
        return -1;
    char *p = memmem(d, n, ".service", 8);
    if (!p) {
        return 1;
    }
    p[8] = 0;
    size_t b = (p + 8 - d);
    const char leaf[] = "/bmt-XXXXXX";
    size_t m = a + b + sizeof leaf;
    char *t = calloc(m, 1);
    if (!t) {
        fprintf(stderr, "Couldn't alloc cgroup directory string\n");
        return -2;
    }
    memcpy(mempcpy(mempcpy(t, cg_fs_dir, a), d, b), leaf, sizeof leaf - 1);
    *dir = t;
    return 0;
}

static int add_memory_controller(int fd)
{
    const char fn[] = "cgroup.subtree_control";
    int wfd = openat(fd, fn, O_WRONLY);
    if (wfd == -1) {
        fprintf(stderr, "Can't open %s/%s (errno: %d - %s)\n", cg_dir, fn,
                errno, strerror(errno));
        return -1;
    }
    const char s[] = "+memory";
    ssize_t l = write(wfd, s, sizeof s - 1);
    if (l == -1) {
        fprintf(stderr, "Write to %s/%s failed (errno: %d - %s)\n", cg_dir, fn,
                errno, strerror(errno));
        close(wfd);
        return -2;
    }
    if (l != sizeof s - 1) {
        fprintf(stderr, "Partial write to %s/%s\n", cg_dir, fn);
        close(wfd);
        return -3;
    }
    if (close(wfd) == -1) {
        fprintf(stderr, "Can't close %s/%s (errno: %d - %s)\n", cg_dir, fn,
                errno, strerror(errno));
        return -4;
    }
    return 0;
}

static int check_cgroupfs_memory(const Args *args, const char *filename, const char *verb, const char *hint)
{
    char *fn = 0;
    if (asprintf(&fn, "%s/%s", args->cg_fs_dir, filename) == -1) {
        fprintf(stderr, "can't allocate %s string\n", filename);
        return -1;
    }
    int r = 0;
    int fd = open(fn, O_RDONLY);
    if (fd == -1) {
        fprintf(stderr, "Can't open %s (errno: %d - %s), no cgroup v2?\n",
                fn, errno, strerror(errno));
        r = -2;
        goto error;
    }
    char buf[1024] = {0};
    ssize_t l = read(fd, buf, sizeof buf - 1);
    if (l == -1) {
        fprintf(stderr, "Can't read %s (errno: %d - %s)\n",
                fn, errno, strerror(errno));
        r = -3;
        goto error;
    }
    const char *p = strstr(buf, "memory");
    // the list of controllers ends with a newline
    if (!p || !(p[6] == 0 || p[6] == ' ' || p[6] == '\n')) {
        fprintf(stderr, "Cgroup memory controller isn't %s in %s"
                " (%s)\n", verb, fn, hint);
        r = -23;
        goto error;
    }
error:
    if (fd != -1)
        close(fd);
    free(fn);
    return r;
}

static int check_cgroupfs(const Args *args)
{
    int r = check_cgroupfs_memory(args, "cgroup.controllers", "available", "perhaps disable via kernel parameter?");
    if (r)
        return r;
    r = check_cgroupfs_memory(args, "cgroup.subtree_control", "enabled", "systemd should enable it, by default");
    return r;
}

static int write_cg_file(int fd, const char *fn, const char *s)
{
    int wfd = openat(fd, fn, O_WRONLY);
    if (wfd == -1) {
        fprintf(stderr, "Can't open %s/leaf/%s (errno: %d - %s)\n", cg_dir, fn,
                errno, strerror(errno));
        return -1;
    }
    size_t n = strlen(s);
    ssize_t l = write(wfd, s, n);
    if (l == -1 || (size_t) l != n) {
        fprintf(stderr, "Write to %s/leaf/%s failed (errno: %d - %s)\n", cg_dir, fn,
                errno, strerror(errno));
        close(wfd);
        return -2;
    }
    if (close(wfd) == -1) {
        fprintf(stderr, "Can't close %s/leaf/%s (errno: %d - %s)\n", cg_dir, fn,
                errno, strerror(errno));
        return -3;
    }
    return 0;
}

// sets the hard memory limit of the leaf cgroup and disables swap, as workload
// managers such as SLURM do with their jobs, e.g., with ConstrainRAMSpace=yes
// and AllowedSwapSpace=0
static int set_mem_limit(int fd, const Args *args)
{
    char buf[32] = {0};
    snprintf(buf, sizeof buf, "%llu", (unsigned long long) args->mem_limit_bytes);
    if (write_cg_file(fd, "memory.max", buf))
        return -1;
    // memory.swap.max is missing without swap accounting, e.g., swapaccount=0
    if (faccessat(fd, "memory.swap.max", F_OK, 0) == 0) {
        if (write_cg_file(fd, "memory.swap.max", "0"))
            return -2;
    } else
        fprintf(stderr, "Warning: no memory.swap.max in %s/leaf, swap can't be disabled\n",
                cg_dir);
    return 0;
}

// removes the leaf cgroup and the cgroup directory, as far as they were
// created
static int remove_cgroup(void)
{
    int r = 0;
    if (cg_fd != -1) {
        if (close(cg_fd) == -1) {
            fprintf(stderr, "Can't close %s/leaf (errno: %d - %s)\n", cg_dir,
                    errno, strerror(errno));
            r = -1;
        }
        cg_fd = -1;
    }
    if (cgp_fd != -1) {
        if (unlinkat(cgp_fd, "leaf", AT_REMOVEDIR) == -1 && errno != ENOENT) {
            fprintf(stderr, "Can't remove %s/leaf (errno: %d - %s)\n", cg_dir,
                    errno, strerror(errno));
            r = -2;
        }
        if (close(cgp_fd) == -1) {
            fprintf(stderr, "Can't close %s (errno: %d - %s)\n", cg_dir,
                    errno, strerror(errno));
            r = -3;
        }
        cgp_fd = -1;
        if (rmdir(cg_dir) == -1) {
            fprintf(stderr, "Can't remove %s (errno: %d - %s)\n", cg_dir,
                    errno, strerror(errno));
            r = -4;
        }
    }
    return r;
}

static int setup_cgroup(const Args *args)
{
    if (!mkdtemp(cg_dir)) {
        fprintf(stderr, "Can't create %s (errno: %d - %s)\n", cg_dir,
                errno, strerror(errno));
        return -1;
    }
    cgp_fd = open(cg_dir, O_PATH);
    if (cgp_fd == -1) {
        fprintf(stderr, "Can't open %s (errno: %d - %s)\n", cg_dir,
                errno, strerror(errno));
        rmdir(cg_dir);
        return -2;
    }

    // otherwise, without the nested setup we can't add a process to the parent cgroup
    // because we also need to write its cgroup.subtree_control file Cgroup v2
    // disallows doing both (yields EBUSY) - cf. https://unix.stackexchange.com/a/713343/1131
    const char fn[] = "leaf";
    if (mkdirat(cgp_fd, fn, 0700) == -1) {
        fprintf(stderr, "Can't mkdir %s/%s (errno: %d - %s)\n", cg_dir, fn,
                errno, strerror(errno));
        remove_cgroup();
        return -3;
    }

    if (add_memory_controller(cgp_fd)) {
        remove_cgroup();
        return -4;
    }

    cg_fd = openat(cgp_fd, fn, O_PATH);
    if (cg_fd == -1) {
        fprintf(stderr, "Can't open %s/%s (errno: %d - %s)\n", cg_dir, fn,
                errno, strerror(errno));
        remove_cgroup();
        return -5;
    }

    if (args->mem_limit && set_mem_limit(cg_fd, args)) {
        remove_cgroup();
        return -6;
    }
    return 0;
}

// whether the systemd user manager runs, which systemd-run --user needs, e.g.,
// not in jobs of SLURM
static bool user_manager_available(void)
{
    const char *d = getenv("XDG_RUNTIME_DIR");
    char *fn = 0;
    if (!d || asprintf(&fn, "%s/systemd/private", d) == -1)
        return false;
    bool r = access(fn, F_OK) == 0;
    free(fn);
    return r;
}

// The reexec is done in cases where the user's session doesn't run
// under something like /sys/fs/cgroup/.../user@$UID.service/...,
// e.g. when being logged in via ssh.
// In that case the process in a cgroup such as /user.slice/user-1000.slice/session-46.scope
// for which user 1000 doesn't have write permissions on cgroup.procs.
// Since /user.slice/user-$UID.slice/user@$UID.service/cgroup.procs usually
// is set up with write permissions we need to move the process to it because
// of the Cgroup v2 'Cgroup delegation containment rules' (cf. cgroups(7)), especially:
//
// > The writer has write permission on the cgroup.procs file in the nearest
// > common ancestor of the source  and  destination cgroups.
//
// Because systemd-run runs the process under /user.slice/user-1000.slice/user@1000.service/app.slice/run-$RANDOM.scope (with privilleged help) we can follow that rule again (without extra privilleges).
//
// NB: A Wayland/X11 terminal already runs under .../user@UID.service/... such that
//     there is no need to reexec like that.
//
// See also: https://github.com/systemd/systemd/issues/3388
static int reexec_with_systemd_run(int argc, char **argv)
{
    char **new_argv = calloc(argc + 5 + 1, sizeof new_argv[0]);
    if (!new_argv) {
        fprintf(stderr, "Can't allocate new argv\n");
        return -1;
    }
    new_argv[0] = (char *) "systemd-run";
    new_argv[1] = (char *) "--user";
    new_argv[2] = (char *) "--scope";
    new_argv[3] = (char *) "--quiet";
    new_argv[4] = argv[0];
    new_argv[5] = (char *) "-Z";
    for (int i = 1; i < argc; ++i)
        new_argv[5 + i] = argv[i];
    execvp(new_argv[0], new_argv);
    if (errno == ENOENT)
        fprintf(stderr, "Couldn't find systemd-run\n");
    else
        fprintf(stderr, "Execing with systemd-run failed (errno: %d - %s)\n",
                errno, strerror(errno));
    free(new_argv);
    return -2;
}

static int cg_setup(const Args *args, bool required)
{
    if (check_cgroupfs(args))
        return 124;

    cg_dir = args->cg_dir;
    if (!cg_dir) {
        int r = search_cgroup_dir(args->cg_fs_dir, &cg_dir);
        if (r < 0)
            return 120;
        if (r == 1) {
            if (args->no_systemd_run) {
                fprintf(stderr, "Couldn't find user@$UID.service cgroup - cf. -c option\n");
                return 119;
            }
            // with -b auto, systemd-run is run only when it can work, since
            // benchmemtime can't fall back to another method once replaced
            if (!required && !user_manager_available()) {
                fprintf(stderr, "Couldn't find user@$UID.service cgroup, nor the "
                        "systemd user manager for systemd-run\n");
                return 119;
            }
            reexec_with_systemd_run(args->argc, args->argv);
            return 118;
        }
    }

    if (setup_cgroup(args))
        return 123;
    return 0;
}

static pid_t cg_spawn(const Args *args)
{
    struct clone_args ca = {
        .flags = CLONE_INTO_CGROUP | CLONE_VFORK,
        // otherwise, there is nothing to wait on
        .exit_signal = SIGCHLD,
        .cgroup = cg_fd
    };
    long pid = clone3(&ca);
    if (pid == -1) {
        fprintf(stderr, "clone3 failed: %d - %s\n", errno, strerror(errno));
        return -1;
    }
    if (!pid) { // child
        execvp(*args->child_argv, args->child_argv);
        fprintf(stderr, "execvp failed: %d - %s\n", errno, strerror(errno));
        _exit(errno == ENOENT ? 127 : 126);
    }
    return (pid_t) pid;
}

// reads the number in the file 'fn' of the leaf cgroup
static int read_cg_number(const char *fn, uint64_t *x)
{
    int fd = openat(cg_fd, fn, O_RDONLY);
    if (fd == -1)
        return -1;
    char b[32] = {0};
    ssize_t l = read(fd, b, sizeof b - 1);
    close(fd);
    if (l <= 0)
        return -2;
    *x = strtoull(b, 0, 10);
    return 0;
}

// reads the value of 'key' in the file 'fn' of the leaf cgroup, of lines
// with a key and a value, such as memory.stat or memory.events
static int read_cg_key(const char *fn, const char *key, uint64_t *x)
{
    int fd = openat(cg_fd, fn, O_RDONLY);
    if (fd == -1)
        return -1;
    char b[8192] = {0};
    ssize_t l = read(fd, b, sizeof b - 1);
    close(fd);
    if (l <= 0)
        return -2;
    size_t n = strlen(key);
    for (const char *p = b; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : 0) {
        if (!strncmp(p, key, n) && p[n] == ' ') {
            *x = strtoull(p + n + 1, 0, 10);
            return 0;
        }
    }
    return -3;
}

// the memory of the cgroup (memory.current), and its anonymous memory (line
// 'anon' of memory.stat), which excludes the page cache
static int cg_sample(pid_t pid, Sample *s)
{
    (void) pid;
    if (read_cg_number("memory.current", &s->mem) ||
        read_cg_key("memory.stat", "anon", &s->anon))
        return -1;
    return 0;
}

// number of processes in the cgroup, from cgroup.procs, killing each of them
// when 'kill_them' is true, or -1 when it can't be read
static int cg_procs(bool kill_them)
{
    int fd = openat(cg_fd, "cgroup.procs", O_RDONLY);
    if (fd == -1)
        return -1;
    int n = 0;
    char b[4096];
    char pid[21] = {0};
    size_t k = 0;
    ssize_t l;
    while ((l = read(fd, b, sizeof b)) > 0) {
        for (ssize_t i = 0; i < l; ++i) {
            if (b[i] != '\n') {
                if (k < sizeof pid - 1)
                    pid[k++] = b[i];
                continue;
            }
            pid[k] = 0;
            k = 0;
            ++n;
            if (kill_them)
                kill((pid_t) strtol(pid, 0, 10), SIGKILL);
        }
    }
    close(fd);
    if (l == -1)
        return -1;
    return n;
}

// kills the processes left in the cgroup after the command ended, e.g.,
// forked workers of a command killed for exceeding the memory limit, which
// would otherwise keep running, and the cgroup could not be removed. it
// writes to cgroup.kill (Linux 5.14 or later), which kills them all at once,
// also those that they fork, or otherwise kills them one by one from
// cgroup.procs, and waits up to 10 s for the cgroup to be empty
static void kill_cg_leftovers(void)
{
    int n = cg_procs(false);
    if (n <= 0)
        return;
    fprintf(stderr, "Killing %d process%s left in %s/leaf after the command ended\n",
            n, n == 1 ? "" : "es", cg_dir);
    bool cgkill = false;
    int fd = openat(cg_fd, "cgroup.kill", O_WRONLY);
    if (fd != -1) {
        cgkill = write(fd, "1", 1) == 1;
        close(fd);
    }
    for (int i = 0; i < 100; ++i) {
        int m = cg_procs(!cgkill);
        if (m == 0)
            return;
        if (m < 0)
            break;
        sleep_ms(100);
    }
    fprintf(stderr, "Processes still left in %s/leaf\n", cg_dir);
}

// the high-water mark of the cgroup (memory.peak), and the number of its
// processes killed by the OOM killer (line 'oom_kill' of memory.events)
static int cg_finish(const Args *args, pid_t pid, Result *res)
{
    int r = 0;
    if (pid != -1) {
        if (read_cg_number("memory.peak", &res->group_mem_highwater)) {
            fprintf(stderr, "Can't read memory.peak (requires Kernel 5.19 or later): %d - %s\n",
                    errno, strerror(errno));
            r = -1;
        }
        uint64_t kills = 0;
        if (args->mem_limit && read_cg_key("memory.events", "oom_kill", &kills)) {
            fprintf(stderr, "Can't read oom_kill in memory.events\n");
            r = -2;
        }
        res->oom_kills = (size_t) kills;
    }
    kill_cg_leftovers();
    return r;
}

static int cg_teardown(const Args *args)
{
    (void) args;
    return remove_cgroup();
}

const Method method_cgroup = {
    .name = "cgroup",
    .help = "(Linux) cgroup v2, with memory charged by the kernel",
    .sampled = false,
    .setup = cg_setup,
    .spawn = cg_spawn,
    .sample = cg_sample,
    .kill_group = 0,
    .finish = cg_finish,
    .teardown = cg_teardown
};

#endif
