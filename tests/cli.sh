#!/bin/sh
# CLI checks that need no NIC: usage errors and refusing non-i40e devices.
# Usage: tests/cli.sh ./xl710_unlock
bin=${1:-./xl710_unlock}
fail=0

expect() { # expect <exit code> <description> <args...>
    want=$1 desc=$2; shift 2
    "$bin" "$@" >/dev/null 2>&1; got=$?
    if [ "$got" -eq "$want" ]; then echo "ok   $desc"
    else echo "FAIL $desc (exit $got, want $want)"; fail=1; fi
}

expect 2 "no interface is a usage error"
expect 2 "-u with -r is a usage error"        -u -r x eth0
expect 2 "-b without -u is a usage error"     -b x eth0
expect 2 "extra argument is a usage error"    eth0 eth1
expect 0 "-h prints help"                     -h
expect 1 "missing interface is refused"       no-such-if0
expect 1 "loopback (no PCI device) refused"   lo

exit $fail
