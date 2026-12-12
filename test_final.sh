#!/usr/bin/env bash
# ==============================================================================
# ENTREGA-SO part 2 - end-to-end test suite (central / estafeta / gerador)
#
# Every scenario starts a fresh central and drives it, the estafetas and the
# geradores through their stdin (named pipes), then checks their output, exit
# codes, timing, and that no process / FIFO / lock file is left behind.
#
# Usage:  ./test_final.sh          (needs ./tarifador in this directory)
# Takes about 2-3 minutes. Do not run while another central is running here.
# ==============================================================================

cd "$(dirname "$0")" || exit 1
trap '' PIPE                       # writing to a program that already exited must not kill the script

WORK=$(mktemp -d /tmp/so_final_test.XXXXXX)
export CENTRAL_PIPE="$WORK/central_pipe"
export BINDIR="$PWD"
unset MAXESTAFETAS PRAZOACEITA INTMIN INTMAX

PASS=0; FAIL=0; RUN=0
declare -a ALL_PIDS=() GER_PIDS=() EST_PIDS_ALL=()
declare -A E_PID E_FD E_OUT

RED=$'\e[31m'; GREEN=$'\e[32m'; YELLOW=$'\e[33m'; BOLD=$'\e[1m'; RESET=$'\e[0m'

pass()    { echo "  ${GREEN}[PASS]${RESET} $1"; PASS=$((PASS+1)); }
fail()    { echo "  ${RED}[FAIL]${RESET} $1"; FAIL=$((FAIL+1)); [ -n "${2:-}" ] && [ -f "$2" ] && tail -n "${3:-8}" "$2" | sed 's/^/         | /'; }
info()    { echo "  ${YELLOW}[INFO]${RESET} $1"; }
section() { echo; echo "${BOLD}=== $1 ===${RESET}"; }
check()   { if eval "$2"; then pass "$1"; else fail "$1" "${3:-}"; fi; }   # check "desc" "condition" [file to show]

now_ms()  { date +%s%3N; }
count()   { grep -cE -- "$2" "$1" 2>/dev/null || true; }

# wait_for FILE REGEX [SECONDS] -> 0 as soon as the line appears, 1 on timeout
wait_for() {
    local end=$(( $(now_ms) + ${3:-5} * 1000 ))
    while (( $(now_ms) < end )); do
        grep -qE -- "$2" "$1" 2>/dev/null && return 0
        sleep 0.05
    done
    return 1
}

# wait_exit PID [SECONDS] -> 0 if it ended (EXIT_CODE set; only for our own children), 1 if still alive
wait_exit() {
    local end=$(( $(now_ms) + ${2:-5} * 1000 ))
    while kill -0 "$1" 2>/dev/null && (( $(now_ms) < end )); do sleep 0.05; done
    kill -0 "$1" 2>/dev/null && return 1
    wait "$1" 2>/dev/null; EXIT_CODE=$?
    return 0
}

# --- central --------------------------------------------------------------------
start_central() {                  # start_central [args...]
    RUN=$((RUN+1))
    CEN_OUT="$WORK/central.$RUN.out"
    rm -f "$WORK/cin"; mkfifo "$WORK/cin"
    ( close_my_fds; exec stdbuf -oL ./central "$@" < "$WORK/cin" > "$CEN_OUT" 2>&1 ) &
    CEN_PID=$!; ALL_PIDS+=("$CEN_PID")
    exec {CEN_FD}>"$WORK/cin"
    if ! wait_for "$CEN_OUT" "Central instance started" 3; then
        fail "central did not start (args: $*)" "$CEN_OUT"; return 1
    fi
    TARIF_PID=$(pgrep -P "$CEN_PID" -x tarifador | head -1)
}
ccmd() { echo "$*" >&"$CEN_FD"; }
close_central_stdin() { exec {CEN_FD}>&- 2>/dev/null; }

# stop_central [how=shutdown|sigint|sigterm|eof] [timeout]
stop_central() {
    case "${1:-shutdown}" in
        shutdown) ccmd shutdown ;;
        sigint)   kill -INT  "$CEN_PID" ;;
        sigterm)  kill -TERM "$CEN_PID" ;;
        eof)      close_central_stdin ;;
    esac
    if wait_exit "$CEN_PID" "${2:-10}"; then
        CEN_EXIT=$EXIT_CODE
    else
        CEN_EXIT=999; kill -9 "$CEN_PID" 2>/dev/null; wait "$CEN_PID" 2>/dev/null
    fi
    close_central_stdin
}

# checks after a central has ended: exit 0, tarifador reaped, nothing left on disk
assert_central_clean() {
    check "$1: central exited with code 0" '[ "$CEN_EXIT" = 0 ]' "$CEN_OUT"
    sleep 0.3
    check "$1: tarifador terminated and reaped (no zombie)" '[ -z "$TARIF_PID" ] || ! kill -0 "$TARIF_PID" 2>/dev/null'
    check "$1: central.lock removed" '[ ! -e ./central.lock ]'
    check "$1: central FIFO removed" '[ ! -e "$CENTRAL_PIPE" ]'
}

# children inherit every open fd of this script - including the write ends of the other
# programs' stdin FIFOs, which would then never see EOF (Ctrl+D tests). Close them in the child.
close_my_fds() {
    [ -n "${CEN_FD:-}" ] && eval "exec ${CEN_FD}>&-" 2>/dev/null
    for k in "${!E_FD[@]}"; do [ -n "${E_FD[$k]}" ] && eval "exec ${E_FD[$k]}>&-" 2>/dev/null; done
}

# --- estafetas ------------------------------------------------------------------
start_est() {                      # start_est KEY [NAME]  (NAME defaults to KEY)
    local key=$1 name=${2:-$1} fifo="$WORK/in_$1" fd
    rm -f "$fifo"; mkfifo "$fifo"
    E_OUT[$key]="$WORK/est_$key.$RUN.out"
    ( close_my_fds; exec stdbuf -oL ./estafeta "$name" < "$fifo" > "${E_OUT[$key]}" 2>&1 ) &
    E_PID[$key]=$!; ALL_PIDS+=("$!"); EST_PIDS_ALL+=("$!")
    exec {fd}>"$fifo"; E_FD[$key]=$fd
}
start_est_ok() {                   # start + wait for "Registered"
    start_est "$@"
    wait_for "${E_OUT[$1]}" "Registered as" 3 || { fail "estafeta $1 did not register" "${E_OUT[$1]}"; return 1; }
}
ecmd()      { echo "$2" >&"${E_FD[$1]}"; }
eclose()    { local fd=${E_FD[$1]}; [ -n "$fd" ] && eval "exec $fd>&-" 2>/dev/null; E_FD[$1]=""; }
eout()      { echo "${E_OUT[$1]}"; }
est_fifos_gone() { [ ! -e "/tmp/estafeta_${E_PID[$1]}_c2e" ] && [ ! -e "/tmp/estafeta_${E_PID[$1]}_e2c" ]; }

# --- geradores ------------------------------------------------------------------
start_gerador() {                  # start_gerador ID INTMIN INTMAX -> GER_PID, GER_RC, GER_OUT
    GER_OUT="$WORK/ger_$1.$RUN.out"
    ( close_my_fds; INTMIN=$2 INTMAX=$3 exec ./gerador "$1" > "$GER_OUT" 2>&1 )
    GER_RC=$?
    GER_PID=$(grep -o 'pid [0-9]*' "$GER_OUT" | head -1 | awk '{print $2}')
    [ -n "$GER_PID" ] && GER_PIDS+=("$GER_PID")
}
gone_within() {                    # gone_within PID SECONDS (works for non-children too)
    local end=$(( $(now_ms) + $2 * 1000 ))
    while kill -0 "$1" 2>/dev/null && (( $(now_ms) < end )); do sleep 0.05; done
    ! kill -0 "$1" 2>/dev/null
}

# --- end of every scenario: nothing of ours may survive --------------------------
reset_all() {
    for k in "${!E_FD[@]}"; do eclose "$k"; done
    for p in "${GER_PIDS[@]}"; do kill -TERM "$p" 2>/dev/null; done
    sleep 0.3
    for p in "${ALL_PIDS[@]}" "${GER_PIDS[@]}"; do kill -9 "$p" 2>/dev/null; done
    for p in "${EST_PIDS_ALL[@]}"; do rm -f "/tmp/estafeta_${p}_c2e" "/tmp/estafeta_${p}_e2c"; done
    wait 2>/dev/null
    rm -f ./central.lock "$CENTRAL_PIPE"
    ALL_PIDS=(); GER_PIDS=(); E_PID=(); E_FD=(); E_OUT=()
}

cleanup() {
    reset_all >/dev/null 2>&1
    pkill -P $$ 2>/dev/null
    rm -rf "$WORK"
}
trap cleanup EXIT
trap 'echo; echo "interrupted"; exit 130' INT

# ==============================================================================
if pgrep -x central >/dev/null || [ -e ./central.lock ]; then
    echo "A central is running (or ./central.lock exists). Stop it / remove the lock first."; exit 1
fi
[ -x ./tarifador ] || { echo "./tarifador not found in $PWD"; exit 1; }

# ==============================================================================
section "0. Build"
# ==============================================================================
make clean >/dev/null 2>&1
check "make clean removes the binaries" '[ ! -e central ] && [ ! -e estafeta ] && [ ! -e gerador ]'
BUILD=$(make all 2>&1); RC=$?
check "make all succeeds" '[ $RC = 0 ]'
check "build has no compiler warnings" '! grep -qi "warning" <<< "$BUILD"'
[ $RC = 0 ] || { echo "$BUILD"; echo "Cannot continue without binaries."; exit 1; }
check "make all builds central, estafeta and gerador" '[ -x central ] && [ -x estafeta ] && [ -x gerador ]'

# ==============================================================================
section "1. Gerador: arguments, environment, central missing"
# ==============================================================================
( unset CENTRAL_PIPE; ./gerador 4 >/dev/null 2>&1 ); RC=$?
check "no CENTRAL_PIPE -> exit 1" '[ $RC = 1 ]'
for bad in "" 0 100 abc 4x -3; do
    ./gerador $bad >/dev/null 2>&1; RC=$?
    check "invalid id '${bad:-<none>}' -> exit 1" '[ $RC = 1 ]'
done
./gerador 4 5 >/dev/null 2>&1; RC=$?
check "two arguments -> exit 1" '[ $RC = 1 ]'
INTMIN=5 INTMAX=2 ./gerador 4 >/dev/null 2>&1; RC=$?
check "INTMIN > INTMAX -> exit 1" '[ $RC = 1 ]'
INTMIN=x ./gerador 4 >/dev/null 2>&1; RC=$?
check "INTMIN=x -> exit 1" '[ $RC = 1 ]'
INTMAX=0 ./gerador 4 >/dev/null 2>&1; RC=$?
check "INTMAX=0 -> exit 1" '[ $RC = 1 ]'
OUT=$(./gerador 4 2>&1); RC=$?
check "central not running -> exit 1 with a message" '[ $RC = 1 ] && grep -qi "not running" <<< "$OUT"'
sleep 0.2
check "central not running -> no gerador left in the background" '! pgrep -f "^\./gerador 4$" >/dev/null'

# ==============================================================================
section "2. Estafeta: arguments, environment, central missing"
# ==============================================================================
BEFORE=$(ls /tmp/estafeta_* 2>/dev/null | sort)
./estafeta >/dev/null 2>&1; RC=$?
check "no name -> non-zero exit" '[ $RC != 0 ]'
./estafeta ana bob >/dev/null 2>&1; RC=$?
check "two names -> non-zero exit" '[ $RC != 0 ]'
./estafeta "$(printf 'a%.0s' {1..30})" >/dev/null 2>&1; RC=$?
check "30-character name -> non-zero exit" '[ $RC != 0 ]'
( unset CENTRAL_PIPE; ./estafeta ana >/dev/null 2>&1 ); RC=$?
check "no CENTRAL_PIPE -> non-zero exit" '[ $RC != 0 ]'
OUT=$(./estafeta ana 2>&1); RC=$?
check "central not running -> exit 1 with a message" '[ $RC = 1 ] && grep -qi "not running" <<< "$OUT"'
AFTER=$(ls /tmp/estafeta_* 2>/dev/null | sort)
check "failed estafetas leave no FIFOs in /tmp" '[ "$BEFORE" = "$AFTER" ]'

# ==============================================================================
section "3. Central: single instance, commands, feedback"
# ==============================================================================
start_central
OUT=$(./central < /dev/null 2>&1); RC=$?
check "second central refused (non-zero exit)" '[ $RC != 0 ] && grep -qi "already running" <<< "$OUT"'
check "second central left the first one's lock intact" '[ -e ./central.lock ] && grep -q "$CEN_PID" ./central.lock'
check "second central left the first one running" 'kill -0 $CEN_PID'
ccmd "requests"; ccmd "couriers"
check "'requests' on an empty system says so" 'wait_for "$CEN_OUT" "No active requests" 2' "$CEN_OUT"
check "'couriers' with nobody connected says so" 'wait_for "$CEN_OUT" "No connected couriers" 2' "$CEN_OUT"
N0=$(count "$CEN_OUT" "\[Error\]")
for c in "dance" "stats now" "requests 1" "couriers x" "window" "window abc" "window 0" "window 5 6" "shutdown now"; do ccmd "$c"; done
sleep 0.5
N1=$(count "$CEN_OUT" "\[Error\]")
check "9 invalid central commands -> 9 error messages" '[ $((N1-N0)) = 9 ]' "$CEN_OUT" 12
check "central still running after invalid commands" 'kill -0 $CEN_PID'
ccmd "window 7"
check "'window 7' is confirmed" 'wait_for "$CEN_OUT" "window has been changed to 7" 2' "$CEN_OUT"
stop_central shutdown
assert_central_clean "shutdown on idle system"
reset_all

# ==============================================================================
section "4. Gerador: background, ids, interleaving, SIGTERM, central gone"
# ==============================================================================
start_central -p 60
T0=$(now_ms); start_gerador 4 1 1; T1=$(now_ms)
check "gerador returns the prompt at once (exit 0, < 1 s)" '[ "$GER_RC" = 0 ] && (( T1 - T0 < 1000 ))' "$GER_OUT"
check "gerador prints the pid of its background process" '[ -n "$GER_PID" ] && kill -0 "$GER_PID"' "$GER_OUT"
G4=$GER_PID
check "gerador process is not the shell's child (really detached)" '[ "$(ps -o ppid= -p "$G4" | tr -d " ")" != "$$" ]'
start_gerador 7 1 1; G7=$GER_PID
wait_for "$CEN_OUT" "Request 4003 received" 6
wait_for "$CEN_OUT" "Request 7003 received" 4
check "requests 4001, 4002, 4003 arrive in order" '[ "$(grep -oE "Request 400[1-3] received" "$CEN_OUT" | tr -d "\n")" = "Request 4001 receivedRequest 4002 receivedRequest 4003 received" ]' "$CEN_OUT"
check "two geradores interleave (4xxx and 7xxx both arrive)" 'grep -q "Request 7001 received" "$CEN_OUT"' "$CEN_OUT"
check "every gerador request is valid (no discarded/invalid lines)" '! grep -qE "Invalid request|Field validation|Price request error" "$CEN_OUT"' "$CEN_OUT"
check "origin != destination and weight > 0 in every request" '! grep -E "Request [0-9]+ received" "$CEN_OUT" | awk "{o=\$4; d=\$6; w=\$7+0; if (o==d || w<=0) bad=1} END{exit !bad}"' "$CEN_OUT"
kill -TERM "$G4"
check "SIGTERM stops gerador 4 within 1 s" 'gone_within "$G4" 1'
start_gerador 9 30 30; G9=$GER_PID; sleep 0.5
T0=$(now_ms); kill -TERM "$G9"
check "SIGTERM interrupts a 30 s sleep immediately (< 1 s)" 'gone_within "$G9" 1'
stop_central shutdown
check "gerador 7 exits by itself after the central shuts down (EPIPE)" 'gone_within "$G7" 3'
assert_central_clean "shutdown with gerador running"
reset_all

# ==============================================================================
section "5. Registration: duplicates, capacity, MAXESTAFETAS / -m"
# ==============================================================================
start_central -m 2
start_est_ok ana
check "central reports the registration" 'wait_for "$CEN_OUT" "courier \"ana\" registered" 2' "$CEN_OUT"
check "ana created both FIFOs with its pid in the name" '[ -p "/tmp/estafeta_${E_PID[ana]}_c2e" ] && [ -p "/tmp/estafeta_${E_PID[ana]}_e2c" ]'
start_est dup ana
check "duplicate name rejected (non-zero exit)" 'wait_exit "${E_PID[dup]}" 3 && [ "$EXIT_CODE" != 0 ]' "$(eout dup)"
check "duplicate is told the reason" 'grep -q "name already in use" "$(eout dup)"' "$(eout dup)"
check "duplicate removed its own FIFOs" 'est_fifos_gone dup'
start_est_ok bob
start_est carl
check "third estafeta with -m 2 rejected (non-zero exit)" 'wait_exit "${E_PID[carl]}" 3 && [ "$EXIT_CODE" != 0 ]' "$(eout carl)"
check "third estafeta is told 'maximum capacity'" 'grep -q "maximum capacity" "$(eout carl)"' "$(eout carl)"
ccmd couriers
check "'couriers' lists ana and bob as free" 'wait_for "$CEN_OUT" "Name: bob.*Free: Yes" 2 && grep -q "Name: ana.*Free: Yes" "$CEN_OUT"' "$CEN_OUT"
check "ana still connected after the rejections" 'kill -0 "${E_PID[ana]}"'
stop_central shutdown
assert_central_clean "registration scenario"
reset_all

export MAXESTAFETAS=1
start_central
start_est_ok ana; start_est bob
check "MAXESTAFETAS=1 -> second estafeta rejected" 'wait_exit "${E_PID[bob]}" 3 && grep -q "maximum capacity" "$(eout bob)"' "$(eout bob)"
stop_central shutdown; reset_all
start_central -m 3
start_est_ok ana
check "-m 3 overrides MAXESTAFETAS=1 (second estafeta accepted)" 'start_est_ok bob'
stop_central shutdown; reset_all
unset MAXESTAFETAS

# ==============================================================================
section "6. Announcements, late estafeta, busy couriers get none, re-announce after delivery"
# ==============================================================================
start_central -p 60
start_est_ok ana
start_gerador 4 1 1; G4=$GER_PID
check "ana gets the announcement of 4001" 'wait_for "$(eout ana)" "New request 4001" 4' "$(eout ana)"
check "announcement has id, origin, destination, weight, value, time left" \
      'grep -qE "New request 4001: [a-z_]+ -> [a-z_]+, [0-9]+\.[0-9] kg \| value: [0-9]+\.[0-9]{2} EUR \| [0-9]+ s left to accept" "$(eout ana)"' "$(eout ana)"
wait_for "$CEN_OUT" "Request 4003 received" 4
start_est_ok bob
check "late estafeta bob receives all 3 pending requests at once" 'wait_for "$(eout bob)" "New request 4003" 1 && grep -q "New request 4001" "$(eout bob)"' "$(eout bob)"
ecmd ana "accept 4001"
wait_for "$(eout ana)" "4001 is yours" 2
C1=$(count "$(eout ana)" "^New request"); sleep 3; C2=$(count "$(eout ana)" "^New request")
check "busy ana receives no announcements for 3 s" '[ "$C1" = "$C2" ]' "$(eout ana)"
check "free bob keeps receiving announcements meanwhile" '[ "$(count "$(eout bob)" "^New request")" -gt 3 ]' "$(eout bob)"
ecmd ana "delivered"
wait_for "$(eout ana)" "acknowledged and completed" 2
check "after 'delivered' ana gets the still-pending requests again (4002 twice)" 'sleep 0.5; [ "$(count "$(eout ana)" "New request 4002:")" -ge 2 ]' "$(eout ana)"
check "re-announcement comes AFTER the delivery confirmation" \
      '[ "$(grep -n "acknowledged and completed" "$(eout ana)" | cut -d: -f1)" -lt "$(grep -n "New request 4002:" "$(eout ana)" | tail -1 | cut -d: -f1)" ]' "$(eout ana)"
kill -TERM "$G4"
stop_central shutdown
assert_central_clean "announcement scenario"
reset_all

# ==============================================================================
section "7. Accept: race (8 couriers), taken, busy, not found, bad syntax"
# ==============================================================================
start_central -p 60 -m 10
for i in 1 2 3 4 5 6 7 8; do start_est_ok "e$i"; done
start_gerador 4 1 1; G4=$GER_PID
wait_for "$CEN_OUT" "Request 4003 received" 6; kill -TERM "$G4"
for i in 1 2 3 4 5 6 7 8; do wait_for "$(eout e$i)" "New request 4003" 2; done
for id in 4001 4002 4003; do
    EPIDS=()
    for i in 1 2 3 4 5 6 7 8; do ( ecmd "e$i" "accept $id" ) & EPIDS+=($!); done
    wait "${EPIDS[@]}"; sleep 0.8
    WIN=0; TAKEN=0; WINNER=""
    for i in 1 2 3 4 5 6 7 8; do
        grep -q "Request $id is yours" "$(eout e$i)" && { WIN=$((WIN+1)); WINNER=e$i; }
        grep -q "Request $id was already taken" "$(eout e$i)" && TAKEN=$((TAKEN+1))
    done
    check "race on $id: exactly 1 winner and 7 'already taken' (got $WIN / $TAKEN)" '[ $WIN = 1 ] && [ $TAKEN = 7 ]'
    check "race on $id: central assigned it exactly once" '[ "$(count "$CEN_OUT" "Request $id assigned to")" = 1 ]' "$CEN_OUT"
    ccmd requests
    check "race on $id: 'requests' shows it IN PROGRESS with the winner's name" 'wait_for "$CEN_OUT" "IN PROGRESS \| Idx: $id \| Courier: $WINNER" 2' "$CEN_OUT"
    [ -n "$WINNER" ] && { ecmd "$WINNER" "delivered"; wait_for "$(eout $WINNER)" "Request $id acknowledged" 2; }
done
ecmd e1 "accept 9999"
check "accept of a non-existent request -> 'not found'" 'wait_for "$(eout e1)" "Request 9999 not found" 2' "$(eout e1)"
ecmd e1 "accept 4001"
check "accept of a completed request -> 'not found'" 'wait_for "$(eout e1)" "Request 4001 not found" 2' "$(eout e1)"
start_gerador 5 1 1; G5=$GER_PID
wait_for "$CEN_OUT" "Request 5002 received" 5; kill -TERM "$G5"
ecmd e2 "accept 5001"; wait_for "$(eout e2)" "5001 is yours" 2
ecmd e2 "accept 5002"
check "busy courier cannot accept another ('busy with request 5001')" 'wait_for "$(eout e2)" "busy with request 5001" 2' "$(eout e2)"
ccmd couriers
check "'couriers' shows e2 busy with 5001" 'wait_for "$CEN_OUT" "Name: e2 .*Busy with Request ID: 5001" 2' "$CEN_OUT"
L0=$(wc -l < "$CEN_OUT"); N0=$(count "$(eout e3)" "\[Error\]")
for c in "accept" "accept abc" "accept 0" "accept -5" "accept 1 2" "dance" "status now" "delivered x" "earnings 2" "quit now"; do ecmd e3 "$c"; done
sleep 0.5
N1=$(count "$(eout e3)" "\[Error\]")
check "10 invalid estafeta commands -> 10 local error messages" '[ $((N1-N0)) = 10 ]' "$(eout e3)" 12
check "invalid estafeta commands send nothing to the central" '[ "$(wc -l < "$CEN_OUT")" = "$L0" ]' "$CEN_OUT"
check "e3 still connected after invalid commands" 'kill -0 "${E_PID[e3]}"'
stop_central shutdown
assert_central_clean "race scenario (8 estafetas)"
reset_all

# ==============================================================================
section "8. status / delivered / earnings / stats"
# ==============================================================================
start_central -p 60
start_est_ok ana
ecmd ana status;    check "status when free -> 'Free'" 'wait_for "$(eout ana)" "Your status: Free" 2' "$(eout ana)"
ecmd ana delivered; check "delivered when free -> 'no delivery in progress'" 'wait_for "$(eout ana)" "no delivery in progress" 2' "$(eout ana)"
ecmd ana earnings;  check "earnings at start -> 0 / 0.00" 'wait_for "$(eout ana)" "Completed count:  0 \| Total Earnings: 0.00" 2' "$(eout ana)"
start_gerador 4 1 1; G4=$GER_PID
wait_for "$CEN_OUT" "Request 4002 received" 5; kill -TERM "$G4"
ecmd ana "accept 4001"; wait_for "$(eout ana)" "4001 is yours" 2
P1=$(grep -oE "4001 is yours.*value: [0-9.]+" "$(eout ana)" | grep -oE "[0-9]+\.[0-9]{2}$")
ecmd ana status
check "status when busy shows request 4001" 'wait_for "$(eout ana)" "Delivery in progress \| Request: 4001" 2' "$(eout ana)"
ecmd ana delivered; wait_for "$(eout ana)" "Request 4001 acknowledged" 2
check "central reports the delivery" 'grep -q "Courier \"ana\" delivered Request 4001" "$CEN_OUT"' "$CEN_OUT"
ecmd ana "accept 4002"; wait_for "$(eout ana)" "4002 is yours" 2
P2=$(grep -oE "4002 is yours.*value: [0-9.]+" "$(eout ana)" | grep -oE "[0-9]+\.[0-9]{2}$")
ecmd ana delivered; wait_for "$(eout ana)" "Request 4002 acknowledged" 2
SUM=$(awk -v a="$P1" -v b="$P2" 'BEGIN{printf "%.2f", a+b}')
ecmd ana earnings
check "earnings after 2 deliveries -> 2 / $SUM" 'wait_for "$(eout ana)" "Completed count:  2 \| Total Earnings: $SUM" 2' "$(eout ana)"
ccmd stats
wait_for "$CEN_OUT" "Total value completed" 2
check "stats: completed 2, assigned 2, value $SUM" \
      'grep -q "Total completed: 2" "$CEN_OUT" && grep -q "Total assigned: 2" "$CEN_OUT" && awk -v s="$SUM" "/Total value completed/{v=\$4} END{exit !(v-s<0.01 && s-v<0.01)}" "$CEN_OUT"' "$CEN_OUT"
ccmd couriers
check "'couriers' shows ana with 2 completed" 'wait_for "$CEN_OUT" "Name: ana .*Completed Count: 2" 2' "$CEN_OUT"
stop_central shutdown
assert_central_clean "delivery scenario"
reset_all

# ==============================================================================
section "9. Acceptance window: expiry timing, PRAZOACEITA, -p, 'window', accept after expiry"
# ==============================================================================
start_central -p 3
start_est_ok ana
start_gerador 4 1 1; G4=$GER_PID
wait_for "$CEN_OUT" "Request 4001 received" 4; T0=$(now_ms); kill -TERM "$G4"
wait_for "$CEN_OUT" "request 4001 expired|Request 4001 expired" 8; T1=$(now_ms)
check "-p 3: request expires 2-4.5 s after arrival (took $((T1-T0)) ms)" '(( T1-T0 >= 2000 && T1-T0 <= 4500 ))' "$CEN_OUT"
ecmd ana "accept 4001"
check "accept after expiry -> 'not found' or 'expired'" 'wait_for "$(eout ana)" "Request 4001 (not found|has expired)" 2' "$(eout ana)"
ccmd stats
check "stats counts the expiry" 'wait_for "$CEN_OUT" "Total Expired: [1-9]" 2' "$CEN_OUT"
stop_central shutdown; reset_all

export PRAZOACEITA=2
start_central
start_gerador 4 1 1; G4=$GER_PID
wait_for "$CEN_OUT" "Request 4001 received" 4; T0=$(now_ms); kill -TERM "$G4"
wait_for "$CEN_OUT" "[Rr]equest 4001 expired" 6; T1=$(now_ms)
check "PRAZOACEITA=2 is used (expired after $((T1-T0)) ms)" '(( T1-T0 >= 1000 && T1-T0 <= 3500 ))' "$CEN_OUT"
stop_central shutdown; reset_all
start_central -p 6
start_gerador 4 1 1; G4=$GER_PID
wait_for "$CEN_OUT" "Request 4001 received" 4; T0=$(now_ms); kill -TERM "$G4"
sleep 3.5
check "-p 6 overrides PRAZOACEITA=2 (not expired after 3.5 s)" '! grep -q "[Rr]equest 4001 expired" "$CEN_OUT"' "$CEN_OUT"
stop_central shutdown; reset_all
unset PRAZOACEITA

start_central -p 8
start_gerador 4 1 1; G4=$GER_PID
wait_for "$CEN_OUT" "Request 4001 received" 4
ccmd "window 2"
wait_for "$CEN_OUT" "Request 4002 received" 4; kill -TERM "$G4"
wait_for "$CEN_OUT" "[Rr]equest 4002 expired" 5
check "'window 2' applies to the new request (4002 expired first)" '! grep -q "[Rr]equest 4001 expired" "$CEN_OUT"' "$CEN_OUT"
check "older request 4001 keeps its 8 s window" 'wait_for "$CEN_OUT" "[Rr]equest 4001 expired" 8' "$CEN_OUT"
stop_central shutdown
assert_central_clean "window scenario"
reset_all

# ==============================================================================
section "10. Quit: re-announce with the remaining window, Ctrl+C and Ctrl+D on the estafeta"
# ==============================================================================
start_central -p 20
start_est_ok ana; start_est_ok bob
start_gerador 4 1 1; G4=$GER_PID
wait_for "$(eout bob)" "New request 4001" 4; kill -TERM "$G4"
sleep 4                                     # window runs: ~16 s left when ana accepts
ecmd ana "accept 4001"; wait_for "$(eout ana)" "4001 is yours" 2
sleep 4                                     # ana holds it: the window must be paused now
ecmd ana quit
check "ana is told the request was returned" 'wait_for "$(eout ana)" "Quit acknowledged, request 4001 was returned" 2' "$(eout ana)"
check "ana exits with code 0" 'wait_exit "${E_PID[ana]}" 3 && [ "$EXIT_CODE" = 0 ]' "$(eout ana)"
check "ana's FIFOs are removed" 'est_fifos_gone ana'
check "central reports the quit with the returned request" 'grep -q "Courier \"ana\" left, request 4001 returned" "$CEN_OUT"' "$CEN_OUT"
check "bob gets 4001 announced again" 'wait_for "$(eout bob)" "New request 4001.*" 2 && [ "$(count "$(eout bob)" "New request 4001:")" = 2 ]' "$(eout bob)"
TL=$(grep "New request 4001:" "$(eout bob)" | tail -1 | grep -oE "[0-9]+ s left" | grep -oE "^[0-9]+")
check "the window resumed where it was ($TL s left; resumed ~16, reset would be 20, never paused ~12)" '[ -n "$TL" ] && (( TL >= 14 && TL <= 17 ))' "$(eout bob)"
check "quit while busy is NOT counted as lost" '! grep -q "lost" "$CEN_OUT"' "$CEN_OUT"
ecmd bob "accept 4001"
check "bob can accept the returned request" 'wait_for "$(eout bob)" "4001 is yours" 2' "$(eout bob)"
start_est_ok carl
kill -INT "${E_PID[carl]}"
check "Ctrl+C on an estafeta = quit (central: 'left', not 'disappeared')" 'wait_for "$CEN_OUT" "Courier \"carl\" left" 2 && ! grep -q "carl\" disappeared" "$CEN_OUT"' "$CEN_OUT"
check "Ctrl+C: estafeta exits 0 and removes its FIFOs" 'wait_exit "${E_PID[carl]}" 3 && [ "$EXIT_CODE" = 0 ] && est_fifos_gone carl' "$(eout carl)"
start_est_ok dan
eclose dan
check "Ctrl+D on an estafeta = quit" 'wait_for "$CEN_OUT" "Courier \"dan\" left" 2' "$CEN_OUT"
check "Ctrl+D: estafeta exits 0 and removes its FIFOs" 'wait_exit "${E_PID[dan]}" 3 && [ "$EXIT_CODE" = 0 ] && est_fifos_gone dan' "$(eout dan)"
start_est_ok ana ana
check "the name of a courier that quit can be used again" 'grep -q "Registered as \"ana\"" "$(eout ana)"'
stop_central shutdown
assert_central_clean "quit scenario"
reset_all

# ==============================================================================
section "11. Estafeta death (kill -9): LOST, cleanup, name reusable"
# ==============================================================================
start_central -p 60
start_est_ok ana; start_est_ok bob
start_gerador 4 1 1; G4=$GER_PID
wait_for "$(eout ana)" "New request 4001" 4; kill -TERM "$G4"
ecmd ana "accept 4001"; wait_for "$(eout ana)" "4001 is yours" 2
APID=${E_PID[ana]}
T0=$(now_ms); kill -9 "$APID"
wait_for "$CEN_OUT" "Request 4001 lost" 3; T1=$(now_ms)
check "busy estafeta killed -> request LOST within 1 s (took $((T1-T0)) ms)" '(( T1-T0 <= 1000 )) && grep -q "Request 4001 lost" "$CEN_OUT"' "$CEN_OUT"
check "central reports the courier disappeared" 'grep -q "courier \"ana\" disappeared" "$CEN_OUT"' "$CEN_OUT"
check "central removed the dead estafeta's FIFOs" '[ ! -e "/tmp/estafeta_${APID}_c2e" ] && [ ! -e "/tmp/estafeta_${APID}_e2c" ]'
ccmd couriers; ccmd requests; ccmd stats
wait_for "$CEN_OUT" "Total value completed" 2
check "'couriers' no longer lists ana" '! grep -q "Name: ana " "$CEN_OUT"' "$CEN_OUT"
check "'requests' no longer lists 4001" '! grep -q "Idx: 4001 " "$CEN_OUT"' "$CEN_OUT"
check "stats: Total lost: 1" 'grep -q "Total lost: 1" "$CEN_OUT"' "$CEN_OUT"
ecmd bob "accept 4001"
check "a lost request cannot be accepted ('not found')" 'wait_for "$(eout bob)" "Request 4001 not found" 2' "$(eout bob)"
BPID=${E_PID[bob]}; kill -9 "$BPID"
check "free estafeta killed -> 'disappeared', nothing lost" 'wait_for "$CEN_OUT" "courier \"bob\" disappeared" 2 && [ "$(count "$CEN_OUT" "Request [0-9]+ lost:")" = 1 ]' "$CEN_OUT"
start_est_ok ana2 ana
check "name of a dead courier can be used again" 'grep -q "Registered as \"ana\"" "$(eout ana2)"'
stop_central shutdown
assert_central_clean "death scenario"
reset_all

# ==============================================================================
section "12. More than 30 unassigned requests are discarded"
# ==============================================================================
start_central -p 200
for g in 1 2 3 4; do start_gerador $g 1 1; done
check "a request is discarded once 30 are unassigned" 'wait_for "$CEN_OUT" "discarded.*\(30/30\)" 20' "$CEN_OUT"
for p in "${GER_PIDS[@]}"; do kill -TERM "$p" 2>/dev/null; done; sleep 0.5
ccmd stats; ccmd requests; sleep 0.8
check "stats: Total received: 30" 'grep -q "Total received: 30" "$CEN_OUT"' "$CEN_OUT"
check "'requests' lists exactly 30 unassigned" '[ "$(count "$CEN_OUT" "^UNASSIGNED")" = 30 ]' "$CEN_OUT"
stop_central shutdown
assert_central_clean "discard scenario"
reset_all

# ==============================================================================
section "13. Central shutdown with everything running (shutdown / Ctrl+C / SIGTERM / Ctrl+D)"
# ==============================================================================
for HOW in shutdown sigint sigterm eof; do
    start_central -p 60
    start_est_ok ana; start_est_ok bob
    start_gerador 4 1 1; G4=$GER_PID
    wait_for "$(eout ana)" "New request 4001" 4
    ecmd ana "accept 4001"; wait_for "$(eout ana)" "4001 is yours" 2
    T0=$(now_ms); stop_central "$HOW" 10; T1=$(now_ms)
    check "[$HOW] central ends quickly ($((T1-T0)) ms, < 2 s)" '(( T1-T0 < 2000 ))' "$CEN_OUT"
    assert_central_clean "[$HOW]"
    check "[$HOW] both estafetas were told and exited 0" \
          'wait_exit "${E_PID[ana]}" 3 && [ "$EXIT_CODE" = 0 ] && wait_exit "${E_PID[bob]}" 3 && [ "$EXIT_CODE" = 0 ] && grep -q "Central is shutting down" "$(eout ana)" && grep -q "Central is shutting down" "$(eout bob)"' "$(eout ana)"
    check "[$HOW] busy courier at shutdown is NOT counted as lost/disappeared" '! grep -qE "lost|disappeared" "$CEN_OUT"' "$CEN_OUT"
    check "[$HOW] no estafeta FIFOs left" 'est_fifos_gone ana && est_fifos_gone bob'
    check "[$HOW] gerador exits by itself" 'gone_within "$G4" 3'
    reset_all
done

# ==============================================================================
section "14. Shutdown with a stopped estafeta (Ctrl+Z / SIGSTOP)"
# ==============================================================================
start_central
start_est_ok ana; start_est_ok bob
kill -STOP "${E_PID[bob]}"
T0=$(now_ms); stop_central shutdown 15; T1=$(now_ms)
check "central still ends with a stopped estafeta ($((T1-T0)) ms, < 7 s)" '[ "$CEN_EXIT" = 0 ] && (( T1-T0 < 7000 ))' "$CEN_OUT"
check "central reported interrupting the remaining courier thread" 'grep -q "still running, interrupting" "$CEN_OUT"' "$CEN_OUT"
assert_central_clean "stopped estafeta"
kill -CONT "${E_PID[bob]}"
check "the stopped estafeta exits once continued" 'wait_exit "${E_PID[bob]}" 3 && grep -q "Central terminated" "$(eout bob)"' "$(eout bob)"
reset_all

# ==============================================================================
section "15. Tarifador dies -> orderly central shutdown"
# ==============================================================================
start_central
start_est_ok ana
start_gerador 4 1 1; G4=$GER_PID
wait_for "$CEN_OUT" "Request 4001 received" 4
kill -9 "$TARIF_PID"
check "central shuts down by itself after the tarifador died" 'wait_exit "$CEN_PID" 6' "$CEN_OUT"
CEN_EXIT=$EXIT_CODE; close_central_stdin
check "the shutdown was the orderly one ('Central shutting down')" 'grep -q "Central shutting down" "$CEN_OUT"' "$CEN_OUT"
assert_central_clean "tarifador death"
check "estafeta was told and exited" 'wait_exit "${E_PID[ana]}" 3 && grep -q "Central terminated" "$(eout ana)"' "$(eout ana)"
check "gerador exits by itself" 'gone_within "$G4" 3'
reset_all

# ==============================================================================
section "16. Central killed (kill -9): the others notice"
# ==============================================================================
start_central
start_est_ok ana
start_gerador 4 1 1; G4=$GER_PID
wait_for "$CEN_OUT" "Request 4001 received" 4
T0=$(now_ms); kill -9 "$CEN_PID"; wait "$CEN_PID" 2>/dev/null; close_central_stdin
check "estafeta notices within 1 s ('Central terminated')" 'wait_for "$(eout ana)" "Central terminated" 1' "$(eout ana)"
check "estafeta exits 0 and removes its own FIFOs" 'wait_exit "${E_PID[ana]}" 3 && [ "$EXIT_CODE" = 0 ] && est_fifos_gone ana' "$(eout ana)"
check "gerador exits by itself (EPIPE)" 'gone_within "$G4" 3'
check "orphaned tarifador ends by itself (stdin EOF)" 'gone_within "$TARIF_PID" 2'
if [ -e ./central.lock ]; then
    info "known limitation: central.lock and the central FIFO stay after kill -9 (removed by this script)"
fi
reset_all

# ==============================================================================
section "Summary"
# ==============================================================================
echo "  ${GREEN}$PASS passed${RESET}, $( ((FAIL)) && echo "${RED}$FAIL failed${RESET}" || echo "0 failed")"
exit $(( FAIL > 0 ))
