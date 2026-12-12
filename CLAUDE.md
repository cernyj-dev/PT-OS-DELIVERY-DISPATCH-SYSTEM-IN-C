# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project

ENTREGA-SO: an Operating Systems course assignment (C, POSIX, Linux). It simulates a delivery dispatch system with several cooperating processes that talk over named pipes (FIFOs), anonymous pipes and signals. The assignment statement is `SO - 2627 - Practical Assignment (EN ERASMUS).pdf`. `Plan_Part2.md` is the design plan for the final delivery (requirements, decisions, traps). `report_notes.md` holds raw notes for the report and `report_final.md` is the report itself.

Course constraints that shape the design. Don't break them:
- `select`/`poll` are forbidden. Every blocking input gets its own thread with one blocking `read`.
- No busy-waiting. Timing uses `pthread_cond_timedwait`.
- No extra FIFOs: exactly one central FIFO plus one pair per estafeta. The statement penalises more.

## Build and test

```sh
make            # builds central, estafeta, gerador (gcc -Wall -Wextra -g, -pthread)
make debug      # same, with -DDEBUG
make clean      # also removes ./central.lock and /tmp/estafeta_* FIFOs left by crashed runs
./test_final.sh # end-to-end suite for the final delivery, about 2-3 minutes
```

- `tarifador` is a prebuilt binary supplied with the assignment. It has no source here and the central needs it in `$BINDIR` (default `.`).
- `test_final.sh` takes no arguments; it always runs every section. To run one scenario, copy its `section` block together with the helper functions at the top (`start_central`, `start_est`, `ccmd`, `ecmd`, `wait_for`, ...). Don't run it while another central is running in this directory, because the lock file will refuse a second central.
- `test_checkpoint_v2.sh` is the older suite for the intermediate checkpoint (part 1).

Running by hand (central first, the others in other terminals):
```sh
export CENTRAL_PIPE=/tmp/central_pipe BINDIR=$PWD
./central [-p <window_s>] [-m <max_estafetas>]   # env: PRAZOACEITA, MAXESTAFETAS (flags override env)
./estafeta <name>                                 # commands: accept <id>, delivered, status, earnings, quit
./gerador <id 1..99>                              # daemonises at once; env INTMIN/INTMAX (default 2..10 s)
```
Central admin commands: `request <o> <d> <w>` (debug), `requests`, `couriers`, `stats`, `window <n>`, `shutdown`.

## Architecture

Processes and channels:
```
gerador(s) ─"pedido"─────┐
estafeta ─"RegistoEst"───┴─▶ $CENTRAL_PIPE ─▶ central (opens it O_RDWR so it never sees EOF)
central ─"anuncio"/"resposta"─▶ /tmp/estafeta_<pid>_c2e ─▶ estafeta reader thread
central ◀─"aceitar"/"comando"── /tmp/estafeta_<pid>_e2c ◀─ estafeta main (keyboard)
central ⇄ tarifador: fork + dup2 + execl over two anonymous pipes (prices each request)
```

- **central** is the only process that holds state and applies rules. A lock file (`./central.lock`, `O_CREAT|O_EXCL`) allows only one instance.
- **estafeta** only handles input and output. The central formats every `resposta` message and the estafeta just prints it.
- **gerador** forks into the background and sends requests at random intervals. It is single-threaded, so `rand()` is fine there. It exits on SIGTERM or on EPIPE once the central is gone.

**Protocol (`common.h`):** every message struct starts with `char type[12]`. A reader reads the header first, then `sizeof(struct) - 12` bytes into `(char*)&msg + 12`. A writer sends the whole struct in one `write`. All messages are smaller than `PIPE_BUF`, so writes are atomic and many writers never interleave inside a message.

**Registration handshake:** the estafeta creates its two FIFOs with its PID in the names and sends `RegistoEst`. The central's FIFO-reader thread decides accept or reject under the lock and starts a detached courier thread. That thread opens the c2e FIFO and sends OK or REJECTED. Rejected registrations get a thread too, only to deliver the reason. The FIFO reader itself never opens estafeta FIFOs, because `open` can block forever. Both sides must open the FIFOs in the same order, or `open` deadlocks.

**Threads in the central:** `main` (stdin admin commands, then the shutdown sequence), `centralPipeReaderThread`, `windowTimerThread`, and one `courierThread` per estafeta (detached, counted in `activeCourierThreads`; at shutdown `main` waits on `couriersDoneCond`). The estafeta has `main` plus a c2e reader thread. If the central dies, the reader sends SIGUSR1 to `main` to break its blocked `fgets`. When the estafeta leaves on its own, `main` closes e2c, sets `stopping` and joins the reader. The reader gets EOF and, because `stopping` is set, does not report the central as dead.

**Synchronisation rules (central):**
- One big mutex, `state.lock`, protects everything in `central_state_t`. Check-then-act, for example in the accept handler, happens in a single critical section.
- `tarifLock` serialises a tarifador write+read round trip. Never take `tarifLock` while holding `state.lock`: get the price first, then lock the state.
- Never hold `state.lock` across a blocking `read` or `open`.
- Helpers marked "called with lock held" never lock or unlock themselves. On every path out of a critical section there must be exactly one unlock.
- `windowTimerThread` sleeps until the nearest absolute `deadline`. Code that changes a deadline (new order, accept, quit, shutdown) signals `windowCond`.

**Signals:** SIGINT and SIGTERM are blocked while worker threads are created, so only `main` receives them. SIGPIPE is ignored, so writes return `EPIPE` instead of killing the process. SIGUSR1 is installed without `SA_RESTART` so it can interrupt a blocked `read` or `open` with `EINTR`.

**Request lifecycle:** `requests[]` has `MAX_UNASSIGNED + MAX_ESTAFETAS` (50) slots, and `inUse` marks occupied slots. `UNASSIGNED` is enum value 0, so a zeroed slot is not free without `inUse`. The 30-unassigned limit is enforced by counting unassigned requests, not by checking whether the array is full. Statuses: UNASSIGNED → IN_PROGRESS → COMPLETED, or EXPIRED (window ran out), or LOST (estafeta died). On `quit` while busy, the request goes back to UNASSIGNED with `deadline = now + remainingWindow`. A finished request frees its slot after the counters are updated.

**Death detection:** if a FIFO read returns EOF and the system is not shutting down, the other side died. The estafeta is marked "disappeared", its request becomes LOST and its FIFOs are unlinked. A stopped process (Ctrl+Z) keeps its fds open, so it is not detected; this is a known limitation.

**Shutdown order (`main`):**
1. Set `shuttingDown`, broadcast `windowCond`, and send SIGUSR1 to the FIFO reader. Then join the reader and the timer.
2. Send each estafeta a shutdown notice and wait on `couriersDoneCond` with a timeout. If courier threads are still running, wake them with SIGUSR1.
3. Close the tarifador pipes so its stdin gets EOF, then `waitpid` it.
4. `cleanupAndExit` unlinks the central FIFO and the lock file. `state` lives in `main`'s stack frame, so `main` must not return before every thread has finished.
