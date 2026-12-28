#!/bin/bash
# A-worker integration test (level L4) with the real programs: osmo-stp (libosmo-sigtran) as the M3UA peer, bsc-aworker
# (Supervisor + worker) and osmo-bsc in supervisor mode, M3UA over SCTP on 127.0.0.1. Run it as a normal user on a
# machine (or in a container) where these programs and their libraries are installed; it needs the kernel's SCTP.
#
#   l4-sigtran-e2e.sh [--no-pidfd]       --no-pidfd: the Supervisor fences as on a kernel without pidfds (< 5.3)
#
# What it checks (each a PASS/FAIL line; exit 1 if any FAIL):
#   start-up: worker READY; its ASP ACTIVE at the STP; the SCTP association held by the worker process only
#   osmo-bsc attaches (session ACTIVE) and holds no SCTP association itself
#   worker SIGKILLed: restarted, ASP ACTIVE again, session attached again
#   osmo-bsc SIGKILLed: session CLOSED while the worker keeps the ASP ACTIVE; a new osmo-bsc attaches
#   osmo-bsc stopped (SIGSTOP): session UNRESPONSIVE; 'fence-session' kills it; session CLOSED; a new one attaches
#   shutdown (SIGTERM): exit 0, no process, socket or snapshot directory left, the ASP gone at the STP
# Nothing outside 127.0.0.1 is contacted. Ports: M3UA 2905, VTY 4239 (STP) and 4242 (BSC) must be free.
set -u
NO_PIDFD=0; [[ "${1:-}" == --no-pidfd ]] && NO_PIDFD=1
D=$(mktemp -d "${TMPDIR:-/tmp}/aworker-l4.XXXXXX")
# the session socket's path must fit sun_path (107 octets): a short directory of its own
SD=$(mktemp -d /tmp/awl4.XXXXXX) SOCK= PASS=0 FAIL=0 STP=0 SUP=0 BSC=0
SOCK=$SD/sup.sock
for p in osmo-stp bsc-aworker osmo-bsc python3; do command -v $p >/dev/null || { echo "missing: $p"; exit 2; }; done

cleanup() { for p in $BSC $SUP $STP; do (( p )) && kill -9 $p 2>/dev/null; done; wait 2>/dev/null; rm -rf "$SD"; }
trap cleanup EXIT
res() { if [[ $1 == 0 ]]; then PASS=$((PASS + 1)); echo "[PASS] $2"; else FAIL=$((FAIL + 1)); echo "[FAIL] $2"; fi; }
check() { local d=$1; shift; "$@"; res $? "$d"; }
# a step the rest depends on: on failure, stop here
require() { local d=$1 rc; shift; "$@"; rc=$?; res $rc "$d"; ((rc == 0)) || { echo "stopping: '$d' failed; logs in $D"; exit 1; }; }
# wait for our child pid to end within s seconds; one that does not is killed (and reported). Wait status in RS
# (not echoed: in a $(...) subshell the pid would not be a child, and wait could not report it).
reap() {
	local pid=$1 s=$2 i
	for ((i = 0; i < s * 10; i++)); do kill -0 $pid 2>/dev/null || break; sleep 0.1; done
	if kill -0 $pid 2>/dev/null; then echo "  (pid $pid did not end within $s s: killed)" >&2; kill -9 $pid; fi
	wait $pid 2>/dev/null; RS=$?
}
wait_for() { local s=$1 i; shift; for ((i = 0; i < s * 10; i++)); do "$@" && return 0; sleep 0.1; done; return 1; }
status() { bsc-aworker --control "$SOCK" status 2>/dev/null; }
status_has() { status | grep -qE -- "$1"; }
# VTY: commands in the enable node, output on stdout
vty() {
	python3 - "$@" <<'PY'
import socket, sys
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=3)
def until_prompt():
    b = b""
    while not (b.rstrip().endswith(b">") or b.rstrip().endswith(b"#")):
        c = s.recv(4096)
        if not c:
            break
        b += c
    return b.decode(errors="replace")
until_prompt()
for cmd in ["enable"] + sys.argv[2:]:
    s.sendall(cmd.encode() + b"\r\n")
    out = until_prompt()
    if cmd != "enable":
        sys.stdout.write(out + "\n")
PY
}
asp_active() { vty 4239 "show cs7 instance 0 asp" 2>/dev/null | grep -q ASP_ACTIVE; }
# SCTP associations whose socket a process holds (/proc/net/sctp/assocs column INODE)
sctp_of() {
	local pid=$1 ino n=0
	for ino in $(awk 'NR > 1 {print $11}' /proc/net/sctp/assocs 2>/dev/null); do
		ls -l /proc/$pid/fd 2>/dev/null | grep -q "socket:\[$ino\]" && n=$((n + 1))
	done
	echo $n
}
asp_gone() { ! asp_active; }
vty_up() { vty 4239 "show cs7 instance 0 asp" >/dev/null 2>&1; }
worker_pid() { pgrep -P "$SUP" | head -1; }
worker_replaced() { local p; p=$(worker_pid); [[ -n "$p" && "$p" != "$W" ]]; }
bsc_vty_pool() { vty 4242 "show a-worker-pool" 2>/dev/null | grep -q "worker 0"; }
start_bsc() { osmo-bsc -c $D/bsc.cfg >> $D/bsc.log 2>&1 & BSC=$!; }

cat > $D/stp.cfg <<EOF
log stderr
 logging filter all 1
 logging color 0
 logging print category 1
 logging level set-all notice
line vty
 no login
 bind 127.0.0.1
cs7 instance 0
 point-code 0.23.1
 xua rkm routing-key-allocation dynamic-permitted
 listen m3ua 2905
  local-ip 127.0.0.1
  accept-asp-connections dynamic-permitted
EOF
cat > $D/bsc.cfg <<EOF
log stderr
 logging filter all 1
 logging color 0
 logging print category 1
 logging level set-all notice
 logging level aworker info
line vty
 no login
 bind 127.0.0.1
cs7 instance 0
 point-code 0.23.3
 asp asp-w0 2905 0 m3ua
  remote-ip 127.0.0.1
  local-ip 127.0.0.1
  role asp
  transport-role client
  no shutdown
 sccp-address msc
  routing-indicator PC
  point-code 0.23.1
msc 0
 msc-addr msc
network
 network country code 001
 mobile network code 01
a-worker-pool
 mode supervisor
 workers 1
 worker 0 cs7-instance 0
 restart-delay 1
 supervisor-socket $SOCK
 session-echo-interval 1
EOF

echo "A-worker L4 (SCTP, real osmo-stp / bsc-aworker / osmo-bsc) in $D$( ((NO_PIDFD)) && echo ', fencing without pidfds')"
osmo-stp -c $D/stp.cfg > $D/stp.log 2>&1 & STP=$!
require "osmo-stp up (VTY answers)" wait_for 10 vty_up
hook=(); ((NO_PIDFD)) && hook=(--aworker-test-hook no-pidfd)
bsc-aworker -c $D/bsc.cfg "${hook[@]}" > $D/sup.log 2>&1 & SUP=$!
require "worker 0 READY" wait_for 30 status_has "worker 0: READY"
require "ASP ACTIVE at the STP (M3UA over SCTP)" wait_for 15 asp_active
W=$(worker_pid)
check "the SCTP association is the worker's (pid $W) only" test "$(sctp_of "$W"):$(sctp_of $SUP)" == "1:0"

start_bsc
require "osmo-bsc attached: session ACTIVE" wait_for 30 status_has "session: ACTIVE"
check "worker 0 attached to the session" wait_for 10 status_has "worker 0: READY, pid [0-9]+, incarnation 1, attached"
check "osmo-bsc holds no SCTP association" test "$(sctp_of $BSC)" == 0
check "osmo-bsc VTY answers 'show a-worker-pool'" wait_for 10 bsc_vty_pool

echo "-- worker SIGKILLed"
kill -9 "$W"
check "worker restarted (new process)" wait_for 15 worker_replaced
check "ASP ACTIVE again at the STP" wait_for 20 asp_active
check "the restarted worker is attached again" wait_for 20 status_has "worker 0: READY, pid [0-9]+, incarnation 2, attached"
W=$(worker_pid)
check "the new association is the new worker's (pid $W) only" test "$(sctp_of "$W"):$(sctp_of $SUP):$(sctp_of $BSC)" == "1:0:0"

echo "-- osmo-bsc SIGKILLed"
kill -9 $BSC; reap $BSC 5; BSC=0
check "session CLOSED" wait_for 15 status_has "session: CLOSED"
check "the worker keeps the ASP ACTIVE meanwhile" asp_active
start_bsc
check "a new osmo-bsc is admitted: session ACTIVE" wait_for 30 status_has "session: ACTIVE"

echo "-- osmo-bsc stopped, then fenced"
kill -STOP $BSC
check "session UNRESPONSIVE" wait_for 30 status_has "session: UNRESPONSIVE"
out=$(bsc-aworker --control "$SOCK" fence-session 2>&1); rc=$?
check "fence-session: exit 0 ($(echo "$out" | head -1 | cut -c1-80))" test $rc == 0
reap $BSC 10
check "osmo-bsc was killed by SIGKILL (wait status $RS)" test "$RS" == 137
BSC=0
check "session CLOSED after the fence" wait_for 15 status_has "session: CLOSED"
check "fencing mechanism logged: $(grep -o 'fencing available ([^)]*)' $D/sup.log | tail -1)" \
	grep -q "fencing available ($( ((NO_PIDFD)) && echo 'pid + start time' || echo pidfd))" $D/sup.log
start_bsc
check "a new osmo-bsc is admitted after the fence" wait_for 30 status_has "session: ACTIVE"

echo "-- shutdown"
kill -TERM $BSC; reap $BSC 10; BSC=0
check "osmo-bsc's SIGTERM closes the session" wait_for 15 status_has "session: CLOSED"
kill -TERM $SUP; reap $SUP 30; SUP=0
check "Supervisor exit status 0 (was $RS)" test "$RS" == 0
check "no bsc-aworker process left" bash -c "! pgrep -x bsc-aworker >/dev/null"
check "session socket removed" test ! -e "$SOCK"
check "no snapshot directory left" bash -c "! ls -d ${TMPDIR:-/tmp}/bsc-aworker-snap.* ${XDG_RUNTIME_DIR:-/nonexistent}/bsc-aworker-snap.* 2>/dev/null | grep -q ."
check "the ASP is gone at the STP" wait_for 15 asp_gone
check "no assertion, abort or sanitizer report in the logs" bash -c "! grep -lE 'Assert|BUG|ERROR: (Address|Leak)Sanitizer|runtime error:' $D/*.log"

echo "$PASS passed, $FAIL failed; logs in $D"
((FAIL == 0))
