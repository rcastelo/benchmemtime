#!/bin/sh
# tests of benchmemtime, on Linux and macOS, of the method given by the
# environment variable METHOD (default: auto)
#
# derived from the tests of cgmemtime, 2012, Georg Sauthoff <mail@georg.so>
# SPDX-License-Identifier: GPL-3.0-or-later

set -u

BMT=./benchmemtime
TESTA=./testa
METHOD=${METHOD:-auto}
[ -z "$METHOD" ] && METHOD=auto
BMTM="$BMT -b $METHOD"
TMP=${TMPDIR:-/tmp}

# whether $1 MiB, given in KiB, is within [$2, $3] MiB
in_mib()
{
  [ $(($1/1024)) -ge $2 ] && [ $(($1/1024)) -le $3 ]
}

test_method()
{
  m=`$BMTM true 2>/dev/null | grep 'method:' | awk '{print $2}'`
  printf "%s" "($m) "
  [ -n "$m" ]
}

# a process allocating 10 MiB; the group memory includes, with the cgroup
# method, the page cache of the program and its libraries
test_simple()
{
  o=`$BMTM -t $TESTA x 10 2>/dev/null | grep ';'`
  x=`echo $o | cut -d';' -f 4`
  if ! in_mib $x 10 12; then
    printf "%s" "child_RSS_high not 10 MiB (x=$x)"
    return 1
  fi
  x=`echo $o | cut -d';' -f 5`
  if ! in_mib $x 10 13; then
    printf "%s" "group_mem_high not 10 MiB (x=$x)"
    return 1
  fi
  return 0
}

# a process allocating 10 MiB and forking three children, which share it
# copy-on-write, allocating 20, 30 and 40 MiB at the same time. the child RSS
# high-water mark is the one of the process on Linux, and on macOS, where it
# includes the children, the one of the largest child
test_accum()
{
  o=`$BMTM -t $TESTA x 10 20 30 40 2>/dev/null | grep ';'`
  x=`echo $o | cut -d';' -f 4`
  hi=12
  [ `uname -s` = Darwin ] && hi=52
  if ! in_mib $x 10 $hi; then
    printf "%s" "child_RSS_high not 10 MiB (x=$x)"
    return 1
  fi
  x=`echo $o | cut -d';' -f 5`
  if ! in_mib $x 100 106; then
    printf "%s" "group_mem_high not 100 MiB (x=$x)"
    return 1
  fi
  return 0
}

test_wall()
{
  x=`$BMTM -t sleep 3 2>/dev/null | grep ';' | cut -d';' -f 3 | cut -d'.' -f1`
  if [ "$x" -ne 3 ]; then
    printf "%s" "Not 3 seconds wall clock time (x=$x)"
    return 1
  fi
  return 0
}

test_notfound()
{
  $BMTM ./notfound >/dev/null 2>&1
  x=$?
  if [ $x -ne 127 ]; then
    printf "%s" "Exit status is not 127 (x=$x)"
    return 1
  fi
  return 0
}

test_exitstatus()
{
  $BMTM false >/dev/null 2>&1
  x=$?
  if [ $x -ne 1 ]; then
    printf "%s" "Exit status is not 1 (x=$x)"
    return 1
  fi
  return 0
}

# the processes allocating 100 MiB in all, with a limit of 50 MiB, of which
# at least one is killed
test_limit()
{
  o=`$BMTM -t -M 50M $TESTA x 10 20 30 40 2>/dev/null | grep ';'`
  x=`echo $o | cut -d';' -f 6`
  if [ -z "$x" ] || [ "$x" -lt 1 ]; then
    printf "%s" "No process killed (oom_kill=$x)"
    return 1
  fi
  return 0
}

# the samples, with three columns, the time, the memory and the anonymous
# memory, the last two of which include the 10 MiB allocated
test_samples()
{
  f=`mktemp "$TMP/bmt.samples.XXXXXX"`
  $BMTM -t -i 50 -s $f $TESTA x 10 >/dev/null 2>&1
  n=`awk -F, 'NF == 3' $f | wc -l`
  a=`awk -F, 'BEGIN {m = 0} $3 > m {m = $3} END {print m}' $f`
  rm -f $f
  if [ $n -lt 5 ]; then
    printf "%s" "Less than 5 samples (n=$n)"
    return 1
  fi
  if ! in_mib $a 10 13; then
    printf "%s" "Anonymous memory not 10 MiB (a=$a)"
    return 1
  fi
  return 0
}

# a process left running in the background after the command ends, which
# is killed instead of holding the output open. the command runs for a
# second, so that the sampled methods see the process before it leaves
test_leftover()
{
  s=`date +%s`
  o=`$BMTM -t sh -c 'sleep 30 & sleep 1' 2>/dev/null`
  e=$((`date +%s` - s))
  if [ $e -gt 10 ]; then
    printf "%s" "Waited for the process left ($e s)"
    return 1
  fi
  return 0
}

tests="
test_method
test_simple
test_accum
test_wall
test_notfound
test_exitstatus
test_limit
test_samples
test_leftover
"
failed=0

for i in $tests; do
  printf "%s" "Executing $i ..."
  $i
  if [ $? -eq 0 ]; then
    echo ' OK'
  else
    echo ' FAIL'
    failed=$((failed+1))
  fi
done

echo ================================================================================
if [ $failed -eq 0 ]; then
  echo '=> Everything went just fine!'
  exit 0
else
  echo '=> '$failed' tests failed'
  exit 1
fi
