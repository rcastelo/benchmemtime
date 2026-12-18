# Benchmarking main memory and CPU usage

[![License](https://img.shields.io/badge/license-GPL--3+-blue.svg)][gpl]

The benchmemtime tool benchmarks the consumption of main memory and CPU time of
a given command, including all its descendant processes, in both Linux and
macOS. It is derived from [cgmemtime](https://codeberg.org/gms/cgmemtime). For
example, a process that allocates 10 MiB and forks three processes that allocate
20, 30 and 40 MiB at the same time uses 100 MiB:

```
$ ./benchmemtime ./testa x 10 20 30 40
[..]
user:   0.005 s
sys:    0.015 s
wall:   7.103 s
child_RSS_high:      42096 KiB
group_mem_high:     105392 KiB
method:          footprint
```

`group_mem_high` is the high-water mark of the memory of the command and all
its descendants, counting once the pages that forked processes share
copy-on-write. `child_RSS_high` is the high-water mark of the resident set
size (RSS) reported by the kernel when the command ends, which on Linux is the
one of the command and of the descendants that it waited for, and on macOS
also includes the others, such as the largest forked process of the example
above.

## Build

It requires a C compiler and make, and builds on Linux and macOS with:

```
make
make check                # tests the default method
make check METHOD=pss     # tests the pss method, on Linux
make install PREFIX=~/.local
```

## Usage

```
benchmemtime [OPTION..] COMMAND [COMMAND_OPTION..]
```

| Option | Description |
|---|---|
| `-b METHOD` | method measuring the memory, see below (default: `auto`) |
| `-t` | machine readable output, in delimited columns |
| `-d CHAR` | column delimiter (default: `;`) |
| `-M LIMIT` | memory limit, in bytes or with suffix K, M, G or T (powers of 1024) |
| `-s FILE` | write a sample of the memory to FILE every `-i` milliseconds |
| `-i MSEC` | sampling interval in milliseconds (default: 100) |
| `-V` | display the version |
| `-h` | display the help |
| `-m CGFS`, `-c DIR`, `-Z` | options of the `cgroup` method, use `-h` |

The machine readable output has the columns user and system CPU time and wall
clock time, in seconds, `child_RSS_high` and `group_mem_high`, in KiB, and,
with `-M`, `oom_kill`, the number of processes killed for exceeding the
memory limit. The file of `-s` has a line per sample with the time in seconds
since the epoch, the memory and the anonymous memory, i.e., not backed by
files, in KiB, separated by commas.

The exit status is the one of the command, 128 plus the number of the signal
that killed it, e.g., 137 for SIGKILL when it exceeds the memory limit, 127
when it is not found, and 126 when it can't be executed. The exit status
values between 118 and 125 are errors of benchmemtime, see `benchmemtime.c`
and `method_cgroup.c`.

## Methods

| Method | System | Memory | Memory limit `-M` |
|---|---|---|---|
| `cgroup` | Linux | high-water mark of a cgroup v2 of its own, kept by the kernel (`memory.peak`) | hard limit of the cgroup (`memory.max`), with swap disabled, enforced by the kernel |
| `pss` | Linux | sampled sum of the proportional set size (PSS) of the processes | killing the command and its descendants when a sample exceeds it |
| `footprint` | macOS | sampled sum of the physical footprint of the processes | killing the command and its descendants when a sample exceeds it |

The default method, `auto`, is `cgroup` on Linux, when it can be used, and
otherwise `pss`, e.g., in jobs of a workload manager such as SLURM, or on
systems with cgroup v1, and `footprint` on macOS.

- **cgroup** is the method of cgmemtime. It requires cgroup v2 with the memory
  controller, Linux 5.19 or later, and a cgroup where the user can create
  others, usually the one of the systemd user manager, which benchmemtime
  reaches with `systemd-run --user` when needed, e.g., in ssh sessions. The
  memory of a cgroup includes the page cache of the files that its processes
  read, which the kernel reclaims before reaching the memory limit, while the
  anonymous memory of the samples excludes it.
- **pss** reads `/proc/PID/smaps_rollup` (Linux 4.14 or later) of each process.
  The PSS divides each page by the number of processes that share it, so that
  their sum counts it once. It excludes the page cache of files read but not
  mapped, and swapped pages. The anonymous memory of the samples is the sum of
  `Pss_Anon` (Linux 5.10 or later). benchmemtime becomes a child subreaper, so
  that descendants whose parent ends remain its descendants.
- **footprint** sums the physical footprint of the processes, the metric shown
  by Activity Monitor, which includes compressed and swapped memory, and
  excludes the page cache. Pages that forked processes share copy-on-write
  are counted once, in the command. Since the footprint excludes the page
  cache, the anonymous memory of the samples is the memory itself. The
  command runs in a process group of its own, so that its descendants are
  killed also when their parent ended before a sample saw them. It therefore
  can't read from the terminal, and benchmemtime forwards to it Ctrl+C,
  SIGTERM and SIGHUP.

### Comparing methods

The `cgroup` method measures the memory exactly, at any time, while the
sampled methods measure it every `-i` milliseconds, missing shorter peaks,
and enforce the memory limit with a delay of up to `-i` milliseconds. Reading
the memory of a process takes longer the more memory it has, e.g., some tens
of milliseconds for tens of GB with the `pss` method, so very short intervals
slow down the command.

For example, in R processes with six forked workers using up to 6 GB in all,
the anonymous memory of a cgroup and the sum of the `Pss_Anon` of its
processes, sampled at the same times, agreed within 1%, except at the moments
when workers started or ended, while the processes were being read. However, the
high-water mark of the cgroup exceeded the peak of its samples every 100
milliseconds by 0.7–4.4%, probably because of transient peaks when the
workers end and the main process collects their results, which the samples
missed also every 50 milliseconds. The `pss` method also slowed down these processes by
2–4%.

The methods also measure different memory: the `cgroup` method includes the
page cache, which `group_mem_high` of the other methods excludes, and the
`footprint` method includes compressed and swapped memory, which the Linux
methods exclude. Memory measured with different methods, and on different
systems, is therefore comparable only approximately, and the column used,
e.g., the anonymous memory of the samples, should be the same.

## Differences with cgmemtime

benchmemtime keeps the interface and output of cgmemtime, adding the following:

- the methods `pss` and `footprint`, and the option `-b`;
- the memory limit `-M`, with the column `oom_kill`;
- the samples of the memory `-s`, every `-i` milliseconds;
- killing the processes left after the command ends, e.g., forked workers of
  a command killed for exceeding the memory limit, which would otherwise keep
  running, and holding the output open;
- the version `-V`, and the method in the human readable output.

## Contributions

This software has been built on top of `cgmemtime` (see its former archived
[GitHub repo](https://github.com/gsauthof/cgmemtime) and its currently
maintained [Codeberg repo](https://codeberg.org/gms/cgmemtime)), by Georg
Sauthoff, with the assistance of Claude Code (Anthropic). Contributions are
welcome, as long as contributors abide to the terms of the
[Contributor Covenant 3.0 Code of Conduct](https://www.contributor-covenant.org/version/3/0/code_of_conduct).
If you want to contribute, please open an
[issue](https://github.com/rcastelo/benchmemtime/issues) to start discussing
your suggestion or, in case of a bugfix or a straightforward feature, submit
a [pull request](https://github.com/rcastelo/benchmemtime/pulls).

## License

benchmemtime is free software, distributed under the
[GNU General Public License version 3](LICENSE) or later. It derives from
[cgmemtime](https://codeberg.org/gms/cgmemtime), © 2022 Georg Sauthoff,
distributed under the same license.

[gpl]: https://en.wikipedia.org/wiki/GNU_General_Public_License
