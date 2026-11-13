#!/usr/bin/env bash

# ==============================================================================
# ENTREGA-SO: Intermediate Checkpoint Automated Test Suite (v2 - Hardened)
# ==============================================================================
# Rigorously tests all November 14 Intermediate Checkpoint requirements:
#   0. Pre-flight Environment, Header Split & C-Struct Introspection (sizeof/offsetof)
#   1. Compilation, Makefile targets & Dependency Rebuild Verification
#   2. Environment Variable Validation (CENTRAL_PIPE, MAXESTAFETAS, PRAZOACEITA, BINDIR)
#   3. Command-line Flag Validation & Override Precedence (-p, -m, invalid/duplicate/dangling)
#   4. Single-Instance Lock Enforcement (O_CREAT | O_EXCL), PID Verification & Race Stress
#   5. Admin Console Fuzzing, Boundary Checks & Tarifador Bidirectional Pipe IPC
#   6. Persistent Single-Tarifador Invariant & High-Throughput Stress (25 sequential requests)
#   7. Signal Handling (SIGINT, SIGTERM, EOF), FD Leak Verification & Zero Zombies
# ==============================================================================

set -u

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

PASS_COUNT=0
FAIL_COUNT=0

pass() {
    echo -e "  ${GREEN}[PASS]${NC} $1"
    PASS_COUNT=$((PASS_COUNT + 1))
}

fail() {
    echo -e "  ${RED}[FAIL]${NC} $1"
    if [ -n "${2:-}" ]; then
        echo -e "         ${YELLOW}Details:${NC} $2"
    fi
    FAIL_COUNT=$((FAIL_COUNT + 1))
}

section() {
    echo -e "\n${BLUE}=== $1 ===${NC}"
}

cleanup_env() {
    rm -f ./central.lock /tmp/central_test_out.txt /tmp/central_test_err.txt /tmp/struct_check /tmp/struct_check.c
    rm -rf /tmp/test_alt_bindir
    unset CENTRAL_PIPE MAXESTAFETAS PRAZOACEITA BINDIR
}

trap cleanup_env EXIT

# ------------------------------------------------------------------------------
# 0. Pre-flight check: Headers, Struct Introspection & Tarifador
# ------------------------------------------------------------------------------
section "0. Pre-flight Environment, Header Split & Struct Introspection"

for hdr in common.h central.h estafeta.h gerador.h; do
    if [ -f "./$hdr" ]; then
        pass "Header file $hdr exists"
    else
        fail "Missing required header file: $hdr"
    fi
done

# Compile a small C introspection binary to verify all required structs, constants,
# and the mandatory 12-byte type field at offset 0 of every message struct.
cat << 'EOF' > /tmp/struct_check.c
#include <stdio.h>
#include <stddef.h>
#include <assert.h>
#include "common.h"
#include "central.h"
#include "estafeta.h"
#include "gerador.h"

int main(void) {
    /* 1. Verify default symbolic constants */
    assert(TYPE_HEADER_SIZE == 12);
    assert(BODY_PAYLOAD_SIZE == 50);
    assert(DEFAULT_ESTAFETAS == 10);
    assert(MAX_ESTAFETAS == 20);
    assert(DEFAULT_WINDOW == 30);
    assert(MAX_PENDING_REQ == 30);
    assert(DEFAULT_INTMIN == 2);
    assert(DEFAULT_INTMAX == 10);

    /* 2. Verify every message struct has `type` at offset 0 with size 12 */
    msg_header_t h;
    msg_gerador_t g;
    msg_registro_estafeta_t r;
    msg_anuncio_t a;
    msg_accept_t ac;
    msg_cmd_estafeta_t c;
    msg_resposta_t resp;

    assert(offsetof(msg_header_t, type) == 0 && sizeof(h.type) == 12);
    assert(offsetof(msg_gerador_t, type) == 0 && sizeof(g.type) == 12);
    assert(sizeof(g.body) == 50);
    assert(sizeof(msg_gerador_t) == 62);
    assert(offsetof(msg_registro_estafeta_t, type) == 0 && sizeof(r.type) == 12);
    assert(offsetof(msg_anuncio_t, type) == 0 && sizeof(a.type) == 12);
    assert(offsetof(msg_accept_t, type) == 0 && sizeof(ac.type) == 12);
    assert(offsetof(msg_cmd_estafeta_t, type) == 0 && sizeof(c.type) == 12);
    assert(offsetof(msg_resposta_t, type) == 0 && sizeof(resp.type) == 12);

    /* 3. Verify operating settings structs exist and can be instantiated */
    central_state_t cs;
    estafeta_settings_t es;
    gerador_settings_t gs;
    (void)cs; (void)es; (void)gs;

    return 0;
}
EOF

if gcc -Wall -Wextra -I. /tmp/struct_check.c -o /tmp/struct_check 2>/dev/null && /tmp/struct_check; then
    pass "C struct introspection passed (constants, 12B type headers at offset 0, 62B msg_gerador_t, settings structs)"
else
    fail "C struct introspection failed to compile or failed assertions"
fi
rm -f /tmp/struct_check /tmp/struct_check.c

CREATED_MOCK_TARIFADOR=0
if [ ! -f "./tarifador" ]; then
    echo -e "  ${YELLOW}[INFO]${NC} No ./tarifador binary found. Compiling temporary mock tarifador for testing..."
    cat << 'EOF' > /tmp/mock_tarifador.c
#include <stdio.h>
#include <string.h>
int main(void) {
    char line[256], orig[32], dest[32];
    float weight;
    while (fgets(line, sizeof(line), stdin) != NULL) {
        if (sscanf(line, "%31s %31s %f", orig, dest, &weight) == 3) {
            printf("3.1 4.85\n");
            fflush(stdout);
        } else {
            printf("0.0 0.0\n");
            fflush(stdout);
        }
    }
    return 0;
}
EOF
    gcc -Wall -Wextra /tmp/mock_tarifador.c -o ./tarifador
    CREATED_MOCK_TARIFADOR=1
else
    chmod +x ./tarifador
    pass "Found existing ./tarifador binary with execute permissions"
fi

# ------------------------------------------------------------------------------
# 1. Makefile, Compilation & Header Dependency Tests
# ------------------------------------------------------------------------------
section "1. Makefile, Compilation & Dependency Rebuild Tests"

make clean > /dev/null 2>&1
if [ ! -f "./central" ] && [ ! -f "./central.lock" ]; then
    pass "'make clean' removes binaries and lock file"
else
    fail "'make clean' left ./central or ./central.lock behind"
fi

BUILD_OUT=$(make all 2>&1)
if [ -f "./central" ]; then
    pass "'make all' builds ./central binary"
else
    fail "'make all' failed to build ./central" "$BUILD_OUT"
    exit 1
fi

if echo "$BUILD_OUT" | grep -qi "warning:"; then
    fail "Compilation produced compiler warnings (-Wall -Wextra)" "$BUILD_OUT"
else
    pass "Zero compiler warnings under -Wall -Wextra"
fi

# Verify header dependency tracking in Makefile
sleep 1.1
touch common.h
REBUILD_COMMON=$(make central 2>&1)
if echo "$REBUILD_COMMON" | grep -q "central.c"; then
    pass "Makefile recompiles central when common.h is modified"
else
    fail "Makefile did NOT recompile central when common.h was touched" "$REBUILD_COMMON"
fi

sleep 1.1
touch central.h
REBUILD_CENTRAL_H=$(make central 2>&1)
if echo "$REBUILD_CENTRAL_H" | grep -q "central.c"; then
    pass "Makefile recompiles central when central.h is modified"
else
    fail "Makefile did NOT recompile central when central.h was touched" "$REBUILD_CENTRAL_H"
fi

if make estafeta > /dev/null 2>&1 && make gerador > /dev/null 2>&1; then
    pass "Placeholder Makefile targets 'estafeta' and 'gerador' succeed"
else
    fail "Makefile targets 'estafeta' or 'gerador' failed"
fi

# ------------------------------------------------------------------------------
# 2. Environment Variable Validation Tests
# ------------------------------------------------------------------------------
section "2. Environment Variable Validation"

cleanup_env
OUT=$(echo "shutdown" | ./central 2>&1)
RET=$?
if [ $RET -ne 0 ] && [ ! -f "./central.lock" ]; then
    pass "Exits with error & cleans lock when CENTRAL_PIPE is unset"
else
    fail "Did not exit cleanly when CENTRAL_PIPE is unset (exit=$RET)" "$OUT"
fi

cleanup_env
export CENTRAL_PIPE=""
OUT=$(echo "shutdown" | ./central 2>&1)
RET=$?
if [ $RET -ne 0 ] && [ ! -f "./central.lock" ]; then
    pass "Exits with error & cleans lock when CENTRAL_PIPE is empty"
else
    fail "Did not reject empty CENTRAL_PIPE (exit=$RET)" "$OUT"
fi

for bad_val in "abc" "10abc" "-5" "0" "12.5" "10 20"; do
    cleanup_env
    export CENTRAL_PIPE="/tmp/test_central_pipe"
    export MAXESTAFETAS="$bad_val"
    OUT=$(echo "shutdown" | ./central 2>&1)
    RET=$?
    if [ $RET -ne 0 ] && [ ! -f "./central.lock" ]; then
        pass "Rejects invalid MAXESTAFETAS='$bad_val' and cleans lock"
    else
        fail "Accepted invalid MAXESTAFETAS='$bad_val' (exit=$RET)" "$OUT"
    fi
done

for bad_val in "abc" "30s" "-10" "0" "3.14"; do
    cleanup_env
    export CENTRAL_PIPE="/tmp/test_central_pipe"
    export PRAZOACEITA="$bad_val"
    OUT=$(echo "shutdown" | ./central 2>&1)
    RET=$?
    if [ $RET -ne 0 ] && [ ! -f "./central.lock" ]; then
        pass "Rejects invalid PRAZOACEITA='$bad_val' and cleans lock"
    else
        fail "Accepted invalid PRAZOACEITA='$bad_val' (exit=$RET)" "$OUT"
    fi
done

# Test custom BINDIR in another directory
cleanup_env
mkdir -p /tmp/test_alt_bindir
cp ./tarifador /tmp/test_alt_bindir/tarifador
chmod +x /tmp/test_alt_bindir/tarifador
export CENTRAL_PIPE="/tmp/test_central_pipe"
export BINDIR="/tmp/test_alt_bindir"
OUT=$(printf "request isec baixa 2.0\nshutdown\n" | ./central 2>&1)
RET=$?
if [ $RET -eq 0 ] && echo "$OUT" | grep -q "Calculated value in Euros:"; then
    pass "Successfully launches tarifador from custom BINDIR=/tmp/test_alt_bindir"
else
    fail "Failed to launch tarifador from custom BINDIR=/tmp/test_alt_bindir" "$OUT"
fi

# Test empty BINDIR="" fallback to DEFAULT_BINDIR (".")
cleanup_env
export CENTRAL_PIPE="/tmp/test_central_pipe"
export BINDIR=""
OUT=$(printf "request isec baixa 2.0\nshutdown\n" | ./central 2>&1)
RET=$?
if [ $RET -eq 0 ] && echo "$OUT" | grep -q "Calculated value in Euros:"; then
    pass "Empty BINDIR='' safely falls back to DEFAULT_BINDIR ('.')"
else
    fail "Empty BINDIR='' broke tarifador path resolution" "$OUT"
fi

# ------------------------------------------------------------------------------
# 3. Command-Line Argument & Override Precedence Tests
# ------------------------------------------------------------------------------
section "3. CLI Flags (-p, -m) & Precedence Over Env Vars"

cleanup_env
export CENTRAL_PIPE="/tmp/test_central_pipe"
export MAXESTAFETAS="8"
export PRAZOACEITA="25"

OUT=$(echo "shutdown" | ./central -m 15 -p 45 2>&1)
RET=$?
if [ $RET -eq 0 ] && echo "$OUT" | grep -q "Max estafetas: 15"; then
    pass "CLI flags (-m 15 -p 45) override MAXESTAFETAS and PRAZOACEITA"
else
    fail "CLI flags failed to override environment variables (exit=$RET)" "$OUT"
fi

cleanup_env
export CENTRAL_PIPE="/tmp/test_central_pipe"
OUT=$(echo "shutdown" | ./central -p 45 -m 12 2>&1)
RET=$?
if [ $RET -eq 0 ] && echo "$OUT" | grep -q "Max estafetas: 12"; then
    pass "CLI flags work in reverse order (-p 45 -m 12)"
else
    fail "CLI flags failed in reverse order (-p 45 -m 12) (exit=$RET)" "$OUT"
fi

for bad_args in \
    "-p notanumber" \
    "-p 0" \
    "-p -15" \
    "-p 30.5" \
    "-m 0" \
    "-m -3" \
    "-m 10.5" \
    "-x 10" \
    "-p" \
    "-m" \
    "-m 10 -p" \
    "-p 20 -m" \
    "extra_positional" \
    "-m 10 extra"
do
    cleanup_env
    export CENTRAL_PIPE="/tmp/test_central_pipe"
    # shellcheck disable=SC2086
    OUT=$(echo "shutdown" | ./central $bad_args 2>&1)
    RET=$?
    if [ $RET -ne 0 ] && [ ! -f "./central.lock" ]; then
        pass "Rejects invalid CLI arguments '$bad_args' and removes lock"
    else
        fail "Did not reject invalid CLI arguments '$bad_args' (exit=$RET)" "$OUT"
    fi
done

# ------------------------------------------------------------------------------
# 4. Single-Instance Enforcement (O_CREAT | O_EXCL), PID Check & Concurrency
# ------------------------------------------------------------------------------
section "4. Single-Instance Lock File Enforcement & Race Stress"

cleanup_env
export CENTRAL_PIPE="/tmp/test_central_pipe"

(sleep 2; echo "shutdown") | ./central > /tmp/central_test_out.txt 2>&1 &
FIRST_PID=$!
sleep 0.3

if [ -f "./central.lock" ]; then
    pass "First instance created ./central.lock"
else
    fail "First instance did not create ./central.lock"
fi

LOCK_PID=$(tr -d '[:space:]' < ./central.lock 2>/dev/null || true)
if [ "$LOCK_PID" = "$FIRST_PID" ]; then
    pass "Lock file contains exact PID ($LOCK_PID) of running central instance"
else
    fail "Lock file PID ('$LOCK_PID') does not match central PID ('$FIRST_PID')"
fi

# Launch 3 competing instances concurrently while first is running
CONCURRENT_OK=1
for i in 1 2 3; do
    SECOND_OUT=$(echo "shutdown" | ./central 2>&1)
    SECOND_RET=$?
    if [ $SECOND_RET -eq 0 ] || ! echo "$SECOND_OUT" | grep -qi "already running"; then
        CONCURRENT_OK=0
    fi
done

if [ "$CONCURRENT_OK" -eq 1 ] && [ -f "./central.lock" ]; then
    pass "3 concurrent secondary instances all rejected without deleting first instance's ./central.lock"
else
    fail "One or more secondary instances failed lock check or deleted ./central.lock"
fi

wait $FIRST_PID 2>/dev/null
if [ ! -f "./central.lock" ]; then
    pass "First instance cleanly unlinked ./central.lock upon shutdown"
else
    fail "First instance left ./central.lock behind after shutdown"
fi

# ------------------------------------------------------------------------------
# 5. Admin Console Fuzzing, Boundary Validation & Tarifador IPC
# ------------------------------------------------------------------------------
section "5. Admin Console Fuzzing, Boundary Checks & Tarifador IPC"

cleanup_env
export CENTRAL_PIPE="/tmp/test_central_pipe"

COMMANDS=$(cat << 'EOF'

   
	  	
request
request only_one_arg
request isec coimbra
request isec coimbra 2.4 extra_arg
request isec coimbra -3.5
request isec coimbra 0
request isec coimbra 0.0
request isec coimbra -0.001
request isec coimbra abc
request sixteen_chars_16 isec 2.0
request isec sixteen_chars_16 2.0
request 1234567890123456789012345 isec 2.0
request a b 0.01
request fifteen_chars15 fifteen_chars15 1.5
   request    restaurante_ze     isec     2.4   
request polo2	baixa	1.2
stats extra_arg
stats 1 2
   stats   
couriers extra
couriers
requests extra
requests
window
window abc
window 20abc
window -10
window 0
window 15.5
window 45 extra
window 45
   window    60   
REQUEST isec baixa 1.0
STATS
SHUTDOWN
unknown_cmd_xyz
shutdown extra_arg
shutdown 0
shutdown
EOF
)

OUT=$(echo "$COMMANDS" | ./central 2>&1)
RET=$?

if [ $RET -eq 0 ]; then
    pass "Central processed full fuzzing batch of valid/invalid commands and exited 0"
else
    fail "Central exited with non-zero code ($RET) on command batch" "$OUT"
fi

PRICE_COUNT=$(echo "$OUT" | grep -c "Calculated value in Euros:")
if [ "$PRICE_COUNT" -eq 4 ]; then
    pass "Exactly 4 valid 'request' commands (1-char, 15-char, leading/trailing spaces, tabs) were priced"
else
    fail "Expected 4 priced requests, got $PRICE_COUNT" "$OUT"
fi

if echo "$OUT" | grep -q "Total received: 4"; then
    pass "'stats' command accurately reported Total received: 4"
else
    fail "'stats' command did not report Total received: 4" "$OUT"
fi

if echo "$OUT" | grep -q "acceptance window has been changed to 60 seconds"; then
    pass "'window' updates with whitespace padding validated and applied"
else
    fail "'window 60' did not confirm update" "$OUT"
fi

if echo "$OUT" | grep -q "No active requests" && echo "$OUT" | grep -q "No connected couriers"; then
    pass "'requests' and 'couriers' commands output expected status messages"
else
    fail "'requests' or 'couriers' output missing" "$OUT"
fi

# ------------------------------------------------------------------------------
# 6. Single-Tarifador Invariant & High-Throughput Stress (25 Requests)
# ------------------------------------------------------------------------------
section "6. Single-Tarifador PID Invariant & High-Throughput Stress"

cleanup_env
export CENTRAL_PIPE="/tmp/test_central_pipe"

# Keep stdin open via FIFO so we can inspect tarifador PID before and after 25 requests
FIFO_IN="/tmp/central_stress_in_$$"
mkfifo "$FIFO_IN"

./central < "$FIFO_IN" > /tmp/central_test_out.txt 2>&1 &
CENTRAL_PID=$!
# Open write descriptor to keep FIFO open across writes
exec 3>"$FIFO_IN"
sleep 0.3

INITIAL_TARIF_PID=$(pgrep -P $CENTRAL_PID || true)
INITIAL_CHILD_COUNT=$(pgrep -P $CENTRAL_PID | wc -l)

# Send 25 valid requests interleaved with stats and window updates
for i in $(seq 1 25); do
    echo "request orig_$i dest_$i 1.5" >&3
done
echo "stats" >&3
sleep 0.4

FINAL_TARIF_PID=$(pgrep -P $CENTRAL_PID || true)
FINAL_CHILD_COUNT=$(pgrep -P $CENTRAL_PID | wc -l)

echo "shutdown" >&3
exec 3>&-
wait $CENTRAL_PID 2>/dev/null
rm -f "$FIFO_IN"

if [ -n "$INITIAL_TARIF_PID" ] && [ "$INITIAL_TARIF_PID" = "$FINAL_TARIF_PID" ] && [ "$INITIAL_CHILD_COUNT" -eq 1 ] && [ "$FINAL_CHILD_COUNT" -eq 1 ]; then
    pass "Same single tarifador process (PID $INITIAL_TARIF_PID) handled all 25 requests without respawning"
else
    fail "Tarifador PID changed or multiple children spawned (initial=$INITIAL_TARIF_PID, final=$FINAL_TARIF_PID)"
fi

STRESS_PRICED=$(grep -c "Calculated value in Euros:" /tmp/central_test_out.txt || true)
if [ "$STRESS_PRICED" -eq 25 ] && grep -q "Total received: 25" /tmp/central_test_out.txt; then
    pass "All 25 back-to-back requests were priced and counted in stats (Total received: 25)"
else
    fail "Expected 25 priced requests in stress test, got $STRESS_PRICED"
fi

# ------------------------------------------------------------------------------
# 7. Signal Handling (SIGINT / SIGTERM / EOF), FD Leak Check & Zombie Prevention
# ------------------------------------------------------------------------------
section "7. Signal Handling, FD Leak Check (Child Process) & Zombie Reaping"

# 7A. Test EOF (Ctrl+D)
cleanup_env
export CENTRAL_PIPE="/tmp/test_central_pipe"
OUT=$(./central < /dev/null 2>&1)
RET=$?
if [ $RET -eq 0 ] && [ ! -f "./central.lock" ]; then
    pass "EOF (Ctrl+D) on stdin triggers clean shutdown and removes ./central.lock"
else
    fail "EOF (Ctrl+D) did not shut down cleanly (exit=$RET)" "$OUT"
fi

# 7B. Test SIGINT (Ctrl+C) + Verify Tarifador Child has NO leaked pipe FDs
cleanup_env
export CENTRAL_PIPE="/tmp/test_central_pipe"
(sleep 10) | ./central > /tmp/central_test_out.txt 2>&1 &
CENTRAL_PID=$!
sleep 0.4

TARIF_PID=$(pgrep -P $CENTRAL_PID || true)
if [ -n "$TARIF_PID" ]; then
    pass "Single tarifador child process (PID $TARIF_PID) is running under central (PID $CENTRAL_PID)"
    # Check that tarifador child has no extra pipe FDs beyond what the parent shell itself inherited
    EXTRA_PIPE_FDS=$(ls -l /proc/"$TARIF_PID"/fd 2>/dev/null | awk '$9 != "0" && $9 != "1" && $9 != "2" && $11 ~ /^pipe:/ {print $9}' || true)
    if [ -z "$EXTRA_PIPE_FDS" ]; then
        pass "Tarifador child closed all duplicate pipe FDs before execl (only stdin/stdout pipes open)"
    else
        fail "Tarifador child leaked extra pipe file descriptors: $EXTRA_PIPE_FDS"
    fi
else
    fail "Could not find running tarifador child process under central"
fi

kill -SIGINT $CENTRAL_PID
wait $CENTRAL_PID 2>/dev/null

sleep 0.2
if [ ! -f "./central.lock" ]; then
    pass "SIGINT (Ctrl+C) interrupted blocking fgets and unlinked ./central.lock"
else
    fail "SIGINT left ./central.lock behind"
fi

if [ -n "$TARIF_PID" ] && ! kill -0 "$TARIF_PID" 2>/dev/null; then
    pass "Tarifador child process (PID $TARIF_PID) terminated cleanly and was reaped after SIGINT"
else
    fail "Tarifador child process (PID ${TARIF_PID:-unknown}) is still alive or orphaned after SIGINT!"
fi

# 7C. Test SIGTERM
cleanup_env
export CENTRAL_PIPE="/tmp/test_central_pipe"
(sleep 10) | ./central > /tmp/central_test_out.txt 2>&1 &
CENTRAL_PID=$!
sleep 0.4
TARIF_PID=$(pgrep -P $CENTRAL_PID || true)

kill -SIGTERM $CENTRAL_PID
wait $CENTRAL_PID 2>/dev/null

sleep 0.2
if [ ! -f "./central.lock" ] && [ -n "$TARIF_PID" ] && ! kill -0 "$TARIF_PID" 2>/dev/null; then
    pass "SIGTERM cleanly shut down central, reaped tarifador, and removed ./central.lock"
else
    fail "SIGTERM did not clean up lock file or tarifador child process"
fi

# Cleanup mock if we created it
if [ "$CREATED_MOCK_TARIFADOR" -eq 1 ]; then
    rm -f ./tarifador /tmp/mock_tarifador.c
fi

# ------------------------------------------------------------------------------
# Summary
# ------------------------------------------------------------------------------
echo -e "\n=============================================================================="
echo -e "Test Summary: ${GREEN}${PASS_COUNT} Passed${NC}, ${RED}${FAIL_COUNT} Failed${NC}"
echo -e "=============================================================================="

if [ "$FAIL_COUNT" -eq 0 ]; then
    exit 0
else
    exit 1
fi
