---
title: "Plan: ENTREGA-SO, part 2 (final delivery)"
---

# Plan: ENTREGA-SO, part 2 (final delivery)

A working map from the checkpoint code to the final delivery. It says **what** must be
added, **where** (program, file, function, struct field) and **why** (which requirement or
which OS rule forces it). It deliberately contains no finished code: the design decisions
and their reasons are here, the implementation is yours.

How to use it:

- **Part 1** is the target architecture: threads, pipes, locks. Read it first.
- **Part 2** lists the fixes to make to the checkpoint code before building on it.
- **Parts 3 to 6** go program by program: header changes, then each function to add or change.
- **Part 7** is the order of work, with a test for each step.
- **Part 8** lists what the report must justify, with the reasons already collected.

Labels: **[decision]** = a design choice, with the recommended option first and the
alternatives after; **[rule]** = an OS fact the design depends on; **[trap]** = a mistake
that is easy to make here. "Ex1/Ex4..." refers to the lab6 exercises you already did.

---

# Part 1. Target architecture

## 1.1 What the final version must do, in one list

From the statement (sections 4 to 7), beyond the checkpoint:

1. Central creates the named pipe `$CENTRAL_PIPE` and reads **pedido** (gerador) and
   **RegistoEst** (estafeta) messages from it.
2. Each estafeta gets **its own pair of FIFOs** (central -> estafeta, estafeta -> central),
   agreed at registration.
3. New requests are priced (tarifador), stored as **unassigned**, and **announced to every
   free estafeta**. A newly connected estafeta also receives every request still unassigned.
4. **First acceptance wins**; every other try gets a consistent answer.
5. Each request has an **acceptance window**; when it runs out, the request **expires**.
   No busy-wait.
6. Estafeta commands: `accept <id>`, `delivered`, `status`, `earnings`, `quit`
   (quit while busy: the request is re-announced and its window **resumes where it was**).
7. **Dead estafeta detected within 10 s** (its request becomes **lost**); the estafeta
   detects a dead central.
8. Admin commands `couriers`, `requests` (with time left), `stats`, `window <n>`
   become real.
9. **Shutdown** (`shutdown` or SIGINT): warn estafetas, stop tarifador, `waitpid`,
   remove every resource. Geradores notice and exit.
10. **Gerador** program: daemonises itself, sends requests at random intervals, stops on
    SIGTERM or when the central is gone.
11. Makefile targets `all`, `central`, `estafeta`, `gerador`, `clean`. Report.

## 1.2 Processes and pipes

```
 gerador(s) ──"pedido"──────┐
                            ├──▶ [ $CENTRAL_PIPE ] ──▶ central: FIFO-reader thread
 estafeta  ──"RegistoEst"───┘

 central ──"anuncio"/"resposta"──▶ [ c2e FIFO of estafeta X ] ──▶ estafeta X: reader thread
 central ◀──"aceitar"/"comando"─── [ e2c FIFO of estafeta X ] ◀── estafeta X: main (keyboard)

 central ──anonymous pipes (unchanged)──▶ tarifador
```

Exactly one central FIFO plus one pair per estafeta. The statement penalises extra FIFOs,
so there is no "reply FIFO for the gerador" and no FIFO per request.

## 1.3 Threads in the central

The central cannot use `select`/`poll` (7.1), so every blocking input gets its own thread
(the Ex2/Ex4 pattern):

| Thread | Blocks on | Does | Count |
|---|---|---|---|
| **main** | `fgets(stdin)` | admin commands; runs the shutdown sequence at the end | 1 |
| **FIFO reader** | `read($CENTRAL_PIPE)` | `pedido` -> new request; `RegistoEst` -> registration | 1 |
| **window timer** | `pthread_cond_timedwait` | expires requests whose deadline passed | 1 |
| **courier reader** | `read(e2c of courier i)` | `aceitar`, `comando`; EOF -> courier gone | 1 per estafeta (max 20) |

Total at most 23 threads. Every thread except `main` is created with **SIGINT and SIGTERM
blocked** (Ex4: block, create, unblock in main), so a Ctrl+C always interrupts `main`'s
`fgets`, exactly as in the checkpoint.

## 1.4 Synchronisation objects

| Object | Protects / means | Used by |
|---|---|---|
| `state.lock` (mutex) | **everything** in `requests[]`, `couriers[]`, the counters, `shuttingDown`, `activeCourierThreads` | all threads |
| `state.windowCond` (cond, with `state.lock`) | "the set of deadlines changed, or we are shutting down" | waited on by the timer; signalled by whoever changes a deadline |
| `state.couriersDoneCond` (cond, with `state.lock`) | "a courier thread finished" | waited on by `main` at shutdown |
| `state.tarifLock` (mutex) | one **write + read round trip** to the tarifador at a time | FIFO reader (`pedido`) and main (`request` debug command) |

**[decision] One big lock for the state.** Recommended: a single `state.lock` for all
shared state. Every operation is short (a few array scans of at most 50 + 20 entries) and
the important rule "check-then-act in one critical section" becomes automatic. Finer locks
(one per request) would need lock ordering between request locks and courier locks, for no
real gain at this size.

**[rule] Lock order.** Never take `tarifLock` while holding `state.lock`. Price first
(holding only `tarifLock`), then take `state.lock` to store the result. Two locks always
taken in the same order cannot deadlock; and the slow tarifador round trip then never
blocks the other threads.

**[rule] Exactly one unlock on every path (Ex5).** For every `pthread_mutex_lock`, follow
each way out of the critical section (`return`, `break`, `continue`, the error branches)
and count the unlocks: exactly one each. Functions like `handleAccept` (5.3) have many
early exits, so this is where it goes wrong. The two bugs you met in Ex5:

- **A missing unlock** on one path: the loop comes back to `lock` while the thread still
  holds it. A default mutex does not detect that, so the thread waits for itself forever,
  and every other thread then blocks on the same lock.
- **`break` inside a nested loop** leaves only the inner loop. If you unlocked before that
  `break`, the code after the loop runs without the lock and later unlocks a second time.
  Put the "why did I stop waiting?" check **after** the wait loop, where you still hold
  the lock.

A simple way to keep this safe: helpers that run under the lock (marked "called with
`state.lock` held") never lock or unlock themselves; the caller does both, once.

**[rule] Waiting on a condition variable (Ex5).** Always in a `while` that re-checks the
state, and every variable in that condition (including `shuttingDown`) is protected by the
mutex passed to the wait. Otherwise a broadcast can happen between your check and your
wait, and it is lost. **Signal** is enough when exactly one thread can be waiting
(`windowCond`: only the timer; `couriersDoneCond`: only `main`). **Broadcast** when the
news concerns several waiters, and at shutdown (wake everyone).

**[rule] Printing.** Each event is reported with **one** `printf` ending in `\n`. stdio's
internal lock keeps a single call whole (Ex2), so lines from different threads never mix.

---

# Part 2. Fix the checkpoint code first

These are from Notes Part 10. Each one is small, and several become real bugs once there are
threads and many processes.

| # | Problem | Where | Fix (what, not how) |
|---|---|---|---|
| F1 | **SIGPIPE kills the central** when it writes to a pipe whose reader is gone (dead tarifador, dead estafeta). With 20 estafetas this *will* happen. | `setupSignalHandlers` | ignore SIGPIPE; every `write` then returns -1/`EPIPE`, which you handle |
| F2 | **Failed tarifador launch not detected** (the statement requires reporting it and terminating) | `tarifadorSetup` | check before `fork` that `$BINDIR/tarifador` exists and is executable (`access(..., X_OK)`); also treat EOF/`EPIPE` from the tarifador at runtime as fatal (see 4.9) |
| F3 | `MAXESTAFETAS` / `-m` not capped at 20 | `enrichStateWithEnv`, `enrichStateWithCmdLineArgs` | reject (or clamp) values above `MAX_ESTAFETAS` |
| F4 | `requests[]`, `couriers[]` hold stack garbage | `initializeState` | zero the whole state first (`memset`), then set defaults. With threads this is essential, see [trap] in 3.1 |
| F5 | `handleSignal`: the `if` is redundant | `handleSignal` | keep only `keepRunning = 0` |
| F6 | `request` uses `float` and prints raw `%f` | `main` | use `double` like `request_t`; the pricing moves into a function anyway (4.8) |
| F7 | Makefile builds without `-pthread`, no estafeta/gerador | `Makefile` | see 6.1 |

---

# Part 3. Header changes

## 3.1 `central.h`

**`request_t`** add:

| Field | Why |
|---|---|
| `int inUse` | marks a slot as occupied. **[trap]** After the `memset` of F4, `status` is 0, and `UNASSIGNED` is 0 in your enum, so without `inUse` all 30 empty slots look like unassigned requests to the timer. (Alternative: add `FREE` as the first enum value, which shifts the others.) |
| `time_t deadline` | absolute expiry time (`arrival + window`). The timer and the accept handler both decide from this one field (5.3). |
| `int remainingWindow` | seconds that were left when the request was accepted. Needed because on `quit` "the acceptance window resumes from the point it had reached". |
| `int courierIdx` | index into `couriers[]` of whoever is carrying it, `-1` if nobody. Needed by `requests` and by LOST/quit handling. |

`timestamp` can stay (arrival time, nice for printing) or be replaced by `deadline`.

**[decision] Capacity of `requests[]`.** The limit in the statement is **30 unassigned**,
but in-progress requests occupy slots too (up to 20, one per estafeta). So size the array
`MAX_PENDING_REQ + MAX_ESTAFETAS` (= 50) and enforce the 30 by **counting unassigned
slots**, not by "array full". Finished requests (completed/expired/lost) free their slot
(`inUse = 0`) after the counters are updated.

**`estafeta_t`** add:

| Field | Why |
|---|---|
| `int toCourierFd` | write end of c2e (central -> estafeta) |
| `int fromCourierFd` | read end of e2c (estafeta -> central) |
| `int busyReqIdx` | index into `requests[]`, `-1` = free. "Free / busy" is then derived, not stored twice. |
| `pid_t pid` (optional) | handy for messages / debugging |

`isActive` stays as the "slot in use" flag. `currentRequestsHandled` = number of completed
deliveries (consider renaming it `completedCount`; that is what `earnings` must print).

**`central_state_t`** add:

| Field | Why |
|---|---|
| `int centralPipeFd` | the open `$CENTRAL_PIPE`, so shutdown can close it |
| `int centralPipeCreated` | so `cleanupAndExit` knows whether it may `unlink` the FIFO |
| `pthread_mutex_t lock`, `tarifLock` | 1.4 |
| `pthread_cond_t windowCond`, `couriersDoneCond` | 1.4 |
| `int shuttingDown` | the stop flag for the non-main threads (read/written under `lock`; Ex1/Ex4 style) |
| `int activeCourierThreads` | how many courier threads are still running (5.6) |
| `pthread_t centralPipeReaderTid`, `timerTid` | these two are joinable and get joined at shutdown |
| `int nextLocalId` (optional) | ids for requests created by the `request` debug command (4.8) |

**[trap] The state lives in `main`'s stack frame**, and every thread receives `&state`.
That is fine only because `main` does not return until every thread has finished; the
shutdown order in 4.10 guarantees that.

## 3.2 `common.h`

The message structs are already done (Notes 6.2). Add only:

- **Reply meanings** for `msg_resposta_t`. A rider must be told *which* outcome happened
  (assigned / already assigned / expired / does not exist / busy). Either use the `message`
  text only, or add an `int code` (an enum `RESP_OK, RESP_TAKEN, RESP_EXPIRED,
  RESP_NOT_FOUND, RESP_BUSY, RESP_REJECTED, RESP_SHUTDOWN`). A code lets the estafeta react
  to `RESP_SHUTDOWN` without comparing strings.
- **FIFO name pattern** for the estafeta pair, e.g. `"/tmp/estafeta_%d_c2e"` and
  `"/tmp/estafeta_%d_e2c"` with the estafeta's **PID**. **[trap]** Do not build them from
  the rider's name: a second `./estafeta vitor` (which must be rejected) would `mkfifo` and
  later `unlink` the FIFOs of the first `vitor`.
- A "shutdown" constant for the reason text, if you go with text only.

`msg_cmd_estafeta_t.estafeta_id` is redundant (the central knows who wrote, from which e2c
FIFO it read). Keep it or remove it, but do not trust it over the pipe.

## 3.3 `estafeta.h`, `gerador.h`

Already fine. The estafeta may need `pid_t` for the FIFO names and a "connected" flag; the
gerador may need a request counter `n`.

---

# Part 4. `central.c`: function by function

New functions are marked **new**; changed ones **changed**.

## 4.1 `setupSignalHandlers` (changed)

- Ignore **SIGPIPE** (F1).
- Install a handler for **SIGUSR1** with `sa_flags = 0` and an empty body. It is only used
  to wake the FIFO reader out of `read()` at shutdown (Ex4, exactly the same mechanism).
- SIGINT and SIGTERM keep `handleSignal` (sets `keepRunning = 0`).

## 4.2 `initializeState` (changed)

`memset` the whole state (F4), set the defaults, mark all fds as `-1`, all
`courierIdx`/`busyReqIdx` as `-1`, and initialise the two mutexes and two condition
variables (`pthread_mutex_init`, `pthread_cond_init`). Check their return values.
**[rule]** pthread functions return the error number; they do not set `errno`, so
`perror` after them prints the wrong reason. Print the returned code with `strerror(rc)`.

## 4.3 `createCentralPipe` (new)

Called in `main` after the parameters are read and before the tarifador is launched
(statement section 6, "Start-up" order). `mkfifo($CENTRAL_PIPE, 0666)`; `EEXIST` is
acceptable only because the lock file already proves no other central is alive (a stale
FIFO from a `kill -9`). Then open it **`O_RDWR`**.

**[rule] Why `O_RDWR`** (lab5, Ex4): the central itself counts as a writer, so `read()`
never returns EOF just because no gerador is connected at the moment, and the `open` does
not block waiting for the first writer. Set `centralPipeCreated = 1`.

## 4.4 `cleanupAndExit` (changed)

Also `unlink` the central FIFO if `centralPipeCreated`. It stays the function for *error*
paths. The normal shutdown is in 4.10.

## 4.5 `readFull(fd, buf, n)` (new helper)

Loops on `read` until exactly `n` bytes are in `buf`. Returns `n`, or `0` on EOF, or `-1`
on error. **[decision]** On `EINTR`: return `-1` and let the caller check `shuttingDown`
(that is how SIGUSR1 stops the FIFO reader). Do *not* silently retry `EINTR` here, or the
shutdown wake-up is lost. Why the helper at all: `read` may legally return fewer bytes
than asked (Notes 6.4), and every message is read in two steps (header, then rest), so
both steps need it.

## 4.6 `centralPipeReaderThread` (new): reads `$CENTRAL_PIPE`

```
loop while not shuttingDown:
    readFull(header, 12 bytes)        -> -1 with EINTR: go check the flag
    "pedido"     -> readFull(rest of msg_gerador_t)          -> handleNewOrder
    "RegistoEst" -> readFull(rest of msg_registro_estafeta_t) -> handleRegistration
    anything else -> print "unknown message type", and resynchronise (see trap)
```

**[trap]** An unknown type means the stream is no longer aligned on message boundaries
(you do not know how many bytes to skip). With only your own programs writing, this should
not happen. Print it, and decide whether to ignore or to drain; mention the choice in the
report.

**[rule]** Writes of at most `PIPE_BUF` (4096) bytes to a FIFO are atomic, so messages
from different geradores and estafetas never interleave. That is what makes "read header,
then the rest" safe with many writers and one reader.

## 4.7 `handleNewOrder(state, msg_gerador_t*)` (new), called by the FIFO reader

1. Parse `body` (`<id> <origin> <destination> <weight>`): exactly 4 fields, origin and
   destination at most 15 characters, weight > 0. Same validation as your `request`
   command (reuse it as a function).
2. **Price it** with `priceRequest` (4.8). It takes `tarifLock`, **not** `state.lock`.
3. Take `state.lock`:
   - if there are already 30 unassigned requests: discard, print it on the admin terminal
     (the statement requires the record), unlock, done;
   - else fill a free slot: `inUse`, data, `status = UNASSIGNED`,
     `deadline = now + acceptanceWindow` (**[rule]** the window is read *now*, so `window
     <n>` only affects later requests, as the statement says), `courierIdx = -1`;
     `totalReceived++`; print "request received and priced";
   - `announceReqToFreeCouriers` (4.11);
   - `pthread_cond_signal(&windowCond)`: there may be a new nearest deadline.
4. Unlock.

## 4.8 `priceRequest(state, origin, dest, weight, &distance, &price)` (new)

Moves the tarifador round trip out of `main` into one function, used by **both** the
`request` debug command and `handleNewOrder`. It holds `tarifLock` for the whole
`write` + `read`.

**[rule] Why the lock.** If two threads each wrote a line before either read the answer,
one `read` could return both answers, or each thread could get the other's price (Notes
5.3, step 3). "Several calls that must stay together" needs a mutex (Ex1b).

If `write` returns `EPIPE` or `read` returns 0, the tarifador is dead: report it and start
the shutdown (4.9).

**[decision] The `request` debug command.** Recommended: let it go through the real path
(build a body and call `handleNewOrder` with a local id), so you can test announcements and
windows without a gerador. The statement only requires "prices it and shows the result",
so pricing only is also acceptable.

## 4.9 Starting the shutdown from a non-main thread (new idea, no new function)

If the tarifador dies, the thread that notices is not `main`, and `main` is blocked in
`fgets`. **[decision]** Simplest: `kill(getpid(), SIGTERM)`. All other threads block
SIGTERM, so the kernel delivers it to `main`; `fgets` returns with `EINTR`, `keepRunning`
is 0, and the normal shutdown runs. One shutdown path for every cause.

## 4.10 Shutdown sequence in `main` (changed)

The order is what makes it correct. Each step says why it is in that position.

1. **Leave the command loop** (shutdown command, SIGINT/SIGTERM, EOF), as today.
2. **Lock; `shuttingDown = 1`; broadcast `windowCond`; unlock.** The timer wakes up and
   exits; no new requests or registrations are accepted after this.
3. **Stop the FIFO reader**: `pthread_kill(centralPipeReaderTid, SIGUSR1)`, then
   `pthread_join`. (Ex4. The flag is set before the signal, for the same reason as in Ex4.)
   Doing this early means no new estafeta can register while you are saying goodbye to the
   others.
4. **Join the timer.**
5. **Warn every connected estafeta**: send a `resposta` shutdown notice on each c2e.
   Each estafeta prints it and exits, which closes its e2c, which makes its courier
   thread's `read` return **0**; the courier thread cleans its slot and finishes (5.6).
6. **Wait for the courier threads**: under `lock`,
   `while (activeCourierThreads > 0) pthread_cond_wait(&couriersDoneCond, &lock)`.
   **[decision]** Use `pthread_cond_timedwait` with a few seconds instead, and for courier
   threads still active after that, `pthread_kill(tid, SIGUSR1)` **while holding `lock`**
   (see [rule] in 5.6), then wait again. This covers an estafeta that is stopped (Ctrl+Z)
   and never reads the notice. Compute the deadline **once, before** the wait loop
   (`clock_gettime(CLOCK_REALTIME)` + a few seconds), exactly like the pause in Ex5: if you
   recomputed it inside the loop, every wake-up would restart the timeout. Here the
   timeout *is* the event you care about, so leaving the loop on `ETIMEDOUT` is correct
   (compare 5.7, where it is not).
7. **Tarifador**: close both pipe ends, `waitpid` (as today, so no zombie). Retry
   `waitpid` on `EINTR` (Notes Part 10, item 7).
8. **Close and `unlink` the central FIFO.** Geradores now get `EPIPE` on their next write
   and exit.
9. Destroy mutexes/condvars, then `cleanupAndExit(0)` (lock file).

## 4.11 `announceReqToFreeCouriers(state, reqIdx)` and `announceAllReqToCour(state, courierIdx)` (new)

Called with `state.lock` **held**. Build one `msg_anuncio_t` (`memset` first, Notes 6.2
padding) with `timeLeft = deadline - now`, and `write` it to the c2e fd of every active,
free courier. The second variant sends every unassigned, unexpired request to one courier;
it is used right after a registration ("a estafeta that connects receives the requests
that are unassigned and still within their window").

**[decision] Writing while holding the lock.** Recommended: yes, write while holding
`state.lock`. The messages are tiny and the c2e FIFOs are only read by live estafetas, so
the write does not block in practice. The alternative (copy the fd, unlock, write) has a
real bug: between the unlock and the `write` the courier can leave, its fd number can be
closed and **reused by a new courier's pipe**, and the announcement lands in the wrong
estafeta. If you want a guarantee that a write never blocks, open the c2e fd with
`O_NONBLOCK` after the handshake (`fcntl`) and treat `EAGAIN` as "courier not keeping up".

## 4.12 Admin commands (changed)

All of them read shared state, so every one takes `state.lock` for its loop.

| Command | Now prints |
|---|---|
| `couriers` | each active courier: name, free/busy (and which request), completed count, total earned |
| `requests` | unassigned: id, origin, destination, value, **seconds left**; in progress: id and the courier's name |
| `stats` | unchanged content, but read under the lock |
| `window <n>` | changes `acceptanceWindow` under the lock (new requests only) |
| `shutdown` | unchanged |

---

# Part 5. `central.c`: registration, couriers, windows

## 5.1 `handleRegistration(state, msg_registro_estafeta_t*)` (new), in the FIFO reader

1. Take `state.lock`. Reject if the name is already used, if `maxEstafetas` couriers are
   active, or if `shuttingDown`. Otherwise **reserve** a free courier slot (`isActive = 1`,
   name, FIFO paths, `busyReqIdx = -1`), increment `activeCourierThreads`, unlock.
2. Create the courier thread (**detached**, 5.6) and pass it the slot. **The FIFO reader
   does not open the courier's FIFOs itself** (see [trap]).
3. A rejected estafeta must still be told why, through its c2e. **[decision]** Start a
   courier thread for a rejection too: it only opens c2e, sends the `resposta` with the
   reason, closes it and ends (count it in `activeCourierThreads` like any other, so the
   shutdown waits for it). Opening c2e with `O_NONBLOCK` instead looks simpler but is
   **racy**: if the central gets there before the estafeta has opened c2e for reading, the
   open fails with `ENXIO`, the reply is lost, and the estafeta waits forever.

**[rule]** A courier thread blocked in `open` (its estafeta died right after registering)
is woken at shutdown the same way as one blocked in `read`: SIGUSR1 with `sa_flags = 0`
makes `open` fail with `EINTR`. That is why the timed fallback in 4.10 step 6 matters.

**[trap] Never block the FIFO reader.** `open` on a FIFO blocks until the other side opens
it (Notes 6.4). If the FIFO reader opened the courier's FIFOs and that estafeta died right
after sending `RegistoEst`, the FIFO reader would block forever, and the central would stop
receiving **all** requests and registrations. So the blocking opens belong in the new
courier's own thread, where blocking only affects that courier.

**[trap] Passing the argument.** The thread needs both `&state` and its slot index. Do not
pass a pointer to a local variable of the FIFO reader's loop (it changes on the next
message, Ex2). Use a small struct that lives as long as the thread: `malloc` it and let the
thread `free` it, or keep one per courier slot inside the state.

## 5.2 The registration handshake (both programs must follow the same order)

```
estafeta                                   central
--------                                   -------
mkfifo c2e, mkfifo e2c (names with PID)
open $CENTRAL_PIPE (O_WRONLY|O_NONBLOCK)
  ENOENT/ENXIO -> "central not running", exit
write RegistoEst
open c2e O_RDONLY       ── blocks until ──  courier thread: open c2e O_WRONLY
read resposta (OK / rejected + reason) ◀──  write resposta OK
  rejected -> unlink FIFOs, exit
open e2c O_WRONLY       ── blocks until ──  courier thread: open e2c O_RDONLY
                                           lock; announceAllReqToCour(this courier); unlock
start reader thread, command loop          loop: read e2c
```

**[rule] Same order on both sides** (c2e first, then e2c). If one side opened e2c first and
the other c2e first, each would block waiting for the other: a deadlock.

**[rule] `O_RDONLY`, not `O_RDWR`, on purpose.** In Ex4 you used `O_RDWR` so a FIFO would
*never* report EOF. Here you want EOF: the central opens e2c **read-only** and the
estafeta opens c2e **read-only**, so each side's `read` returns 0 as soon as the other
process is gone (no writers left). That is the death detection of 5.5, and it costs
nothing.

**[trap]** For EOF to arrive, nobody else may hold a write end of that FIFO. The central
must never open e2c for writing, and the estafeta must never open c2e for writing.

## 5.3 `handleAccept(state, courierIdx, requestId)` (new), in a courier thread

Everything below happens with `state.lock` held: that single critical section is the
whole "guarantees on assignment" section of the statement.

```
find the request with that id         not found  -> RESP_NOT_FOUND
courier already busy?                            -> RESP_BUSY
status IN_PROGRESS                               -> RESP_TAKEN
status UNASSIGNED and now >= deadline -> mark EXPIRED here (count once, print)
                                                 -> RESP_EXPIRED
status UNASSIGNED and now < deadline  -> ASSIGN:
     status = IN_PROGRESS, courierIdx, courier.busyReqIdx,
     remainingWindow = deadline - now, totalAssigned++, print "assigned to <name>",
     signal windowCond (the nearest deadline may have changed)
                                                 -> RESP_OK with the request data
reply on this courier's c2e
```

**[rule] Why this is race-free.**

- *Two acceptances at the same instant*: they come from two courier threads, and both need
  `state.lock`. The first one in assigns; the second one finds `IN_PROGRESS`. At most one
  winner, and both get a true answer.
- *An acceptance at the moment the window ends*: the accept handler compares with
  `deadline` itself and does not wait for the timer. If the timer thread is a few
  milliseconds late, the request is still decided by the time, not by thread scheduling.
- *Counted once*: a request is counted as expired/assigned only on the transition **out
  of** `UNASSIGNED`, and that transition happens under the lock. Whoever does it first
  counts it. The other thread sees the new status and does nothing.

## 5.4 `handleCourierCmd(state, courierIdx, command)` (new)

| Command | Effect (under `state.lock`) | Reply |
|---|---|---|
| `delivered` | busy? request `COMPLETED`, `totalCompleted++`, `totalValueCompleted += price`, courier count++ and earnings += price, courier free, slot freed; print | OK / "no delivery in progress" |
| `status` | read only | free, or busy + the request's data |
| `earnings` | read only | completed count, total euros |
| `quit` | busy? request back to `UNASSIGNED`, `deadline = now + remainingWindow`, `courierIdx = -1`, announce to the **other** free couriers, signal `windowCond`. Then remove the courier (5.6). Print "estafeta left" | OK, then the thread finishes |

**[rule] The quit rule.** "The acceptance window resumes from the point it had reached
when the request was accepted": that is exactly `remainingWindow`, stored at assignment
time. It is also why the statement's state diagram has an arrow from *in progress* back to
*unassigned*.

## 5.5 Detecting a dead estafeta (and the estafeta detecting a dead central)

**[decision]** Recommended: **EOF on the FIFO**. The courier thread is always blocked in
`read(e2c)`. When the estafeta process ends for any reason (killed, `kill -9`, terminal
closed: SIGHUP's default action is to terminate), the kernel closes its write end, no
writers are left, and `read` returns **0** immediately. Detection takes 0 seconds and costs
no CPU, no timers and no extra messages.

On EOF the courier thread: lock; if busy, the request becomes `LOST`, `totalLost++`; print
"estafeta disappeared"; remove the courier (5.6).

The reverse direction is symmetric: the estafeta's reader thread gets EOF on c2e when the
central dies (orderly or not), prints "central terminated", and exits.

*Alternatives for the report:* heartbeats (an estafeta sends a message every few seconds
and the central uses timed waits) work even for a process that is stopped (Ctrl+Z), but
cost a message every few seconds per estafeta and extra timers; `kill(pid, 0)` polling is
a periodic busy check. EOF satisfies "within 10 seconds" for every way of dying the
statement lists, without wasting resources. Mention the stopped-process limitation.

## 5.6 Courier thread lifetime: detached + counter

**[decision]** Recommended: create courier threads **detached**
(`pthread_attr_setdetachstate(..., PTHREAD_CREATE_DETACHED)`, APUE fig. 12.4) and keep
`activeCourierThreads`. Reasons:

- courier threads end at unpredictable times (quit, death), and no thread is waiting for
  them at that moment, so nobody is in a position to `join` them;
- a detached thread's resources go back to the system as soon as it ends, which is the
  statement's "releasing the resources associated with it";
- at shutdown, `main` needs exactly one thing: "all of them are done", which is one
  condition: `activeCourierThreads == 0`.

*Alternative:* joinable threads with the `pthread_t` stored in the courier slot, joined
before the slot is reused and again at shutdown. It works too; it is more bookkeeping
(remember who has been joined) for the same guarantee.

**Removing a courier** (called by the courier thread itself, at the end; `removeCourier`
helper, new). Under `state.lock`:

1. `isActive = 0`, `busyReqIdx = -1`;
2. close both fds and `unlink` both FIFOs (if the estafeta died, nobody else will remove
   them, and "no undeleted resources" is required);
3. `activeCourierThreads--`; `pthread_cond_signal(&couriersDoneCond)`;
4. unlock, free the thread argument, return. **Nothing touches the state after step 3.**

**[rule] Why `pthread_kill` must happen under the lock.** Using the ID of a thread that has
already ended is undefined behaviour, and for detached threads you cannot tell from outside
whether that happened. If `main` holds `state.lock` and sees a courier still active, that
thread cannot have done step 3 yet (step 3 needs the lock), so it is still alive and
signalling it is safe.

## 5.7 `windowTimerThread` (new)

```
lock
while not shuttingDown:
    now = time(NULL)
    every UNASSIGNED request with deadline <= now:
        status EXPIRED, totalExpired++, print "request <id> expired", free slot
    nearest = smallest deadline among UNASSIGNED requests
    none     -> pthread_cond_wait(&windowCond, &lock)
    some     -> ts = { nearest, 0 }; pthread_cond_timedwait(&windowCond, &lock, &ts)
unlock
```

- **[rule]** The timeout is **absolute**. `time(NULL)` and `CLOCK_REALTIME` (the default
  clock of `pthread_cond_timedwait`) count the same seconds since the epoch, so the
  deadline itself is the timeout: `tv_sec = nearest`, `tv_nsec = 0`. No `tv_nsec`
  arithmetic is needed with whole seconds.
- **[rule]** The return value (`ETIMEDOUT` or 0) is **not** used for the decision. After
  every wake-up the loop recomputes from the deadlines. A wake-up can have any cause
  (timeout, new request, acceptance, quit, shutdown, or a spurious one), and the deadlines
  always tell the truth. *Compare Ex5:* there, the generator's pause used `ETIMEDOUT` to
  leave its loop, which was right because "my own pause is over" was the only thing it
  waited for. The timer waits for **many** deadlines that change while it sleeps, so after
  every wake-up it must look at all of them again.
- **[rule]** `ETIMEDOUT` comes from `<errno.h>`. If your editor auto-inserts
  `<asm-generic/errno.h>`, replace it: that is an internal Linux kernel header.
- **Who signals `windowCond`:** `handleNewOrder` (new deadline), `handleAccept` (a request
  left the unassigned set), quit (a request came back with a new deadline), shutdown
  (broadcast).
- One thread for any number of windows; it sleeps between deadlines; no busy-wait. This is
  the justification the report needs.

*Alternatives for the report:* one thread per request that `sleep`s for its window (up to
30 extra threads, and they are hard to cancel when the request is accepted or at
shutdown); `alarm`/SIGALRM (only one alarm per process, so you would need your own queue
of deadlines anyway, plus all the signal-safety restrictions in the handler).

---

# Part 6. The other programs

## 6.1 `Makefile`

- `all: central estafeta gerador`
- `central` and `estafeta` are compiled and linked with **`-pthread`** (`gerador` too if
  it ends up using threads).
- Prerequisites include the headers each program uses (`estafeta.h`, `gerador.h`).
- `clean` also removes `central.lock` (already) and, optionally, leftover `/tmp/estafeta_*`
  FIFOs from crashed runs.

## 6.2 `estafeta.c` (new)

Statement 4.4 and 5.1: an interface only, no rules, no request state. It listens to the
keyboard and to the central at the same time.

| Part | What | Why |
|---|---|---|
| startup | `argv[1]` = name (validate length), `$CENTRAL_PIPE` mandatory | statement 5.1 / 7.2 |
| handshake | 5.2, estafeta side | reject -> print reason, `unlink` own FIFOs, exit |
| **reader thread** | loop on `read(c2e)`: `anuncio` -> print id, origin, destination, weight, value, seconds left; `resposta` -> print the outcome; shutdown notice or **EOF** -> print "central terminated", stop the program | must "not stay running if the central terminates" |
| main | `fgets` loop: `accept <id>` -> `msg_accept_t`; `delivered`/`status`/`earnings`/`quit` -> `msg_cmd_estafeta_t`; anything else -> local error message (no message sent) | the statement requires feedback for every command; validating the *syntax* locally is fine, the rules are the central's |
| quit / Ctrl+C | Ctrl+C behaves like `quit` (Ex4 client): send `CMD_QUIT`, close fds, `unlink` own FIFOs, exit | orderly exit, no leftover FIFOs |

**[decision] Two inputs.** The estafeta, unlike the central, *may* use `select`. Recommended
anyway: a reader thread plus `main` on the keyboard, the same pattern as the central and as
Ex2/Ex4, which keeps the report consistent. With `select`, it would be one thread
alternating between the two fds.

**[decision] How the reader thread ends the program** when the central disappears: `main`
is blocked in `fgets`. Options: the reader thread sends SIGUSR1 to the main thread with
`pthread_kill` (handler with `sa_flags = 0`, so `fgets` returns `EINTR`; main sees a flag
and runs the normal exit path); or the reader thread does the cleanup itself (`unlink`
FIFOs) and calls `exit()`, which ends every thread. The first is "more orderly" and
mirrors the central; the second is simpler. Either can be justified.

Messages arriving while the rider types will appear in the middle of the typed line. The
statement accepts that ("cope with messages appearing at the same time as the user is
typing"); printing each message as one complete line is enough.

## 6.3 `gerador.c` (new)

Statement 4.1. Must be compatible with the reference binary in
`os_course/gerador_tarifador_linux_x86_64/gerador`, which you can also use to test the
central **before** writing your own.

| Part | What | Why |
|---|---|---|
| args/env | `argv[1]` = my-id (positive int, mandatory); `INTMIN`, `INTMAX` (defaults 2 and 10, check min <= max); `$CENTRAL_PIPE` | 7.2 |
| central check | open `$CENTRAL_PIPE` with `O_WRONLY | O_NONBLOCK`: `ENOENT` (no FIFO) or `ENXIO` (no reader) -> "central not running", exit 1. Then clear `O_NONBLOCK` (`fcntl`) for normal blocking writes | "if the central is not running, the gerador must terminate" |
| **background** | `fork`; the parent prints the child's PID and exits; the child continues (optionally `setsid`). Do the checks above **before** the fork, so errors appear in the terminal with a proper exit code | "releases the console and puts itself in the background automatically" (lab3) |
| signals | SIGTERM handler sets a flag, `sa_flags = 0`; ignore SIGPIPE | stops only on SIGTERM; `sleep` returns early when a signal arrives, so the flag is seen at once |
| loop | `sleep(random in [INTMIN, INTMAX])`; build `msg_gerador_t` (`memset`, `type = "pedido"`, body `"%d %s %s %.1f"` with `id = my_id * 1000 + n`, random origin/destination from a small list of words of at most 15 characters, random weight); **one** `write` | the mandatory struct; one atomic write |
| central gone | `write` returns -1 with `EPIPE` -> exit | "if the central stops running, the gerador must terminate" |

**[trap]** The reader count of `$CENTRAL_PIPE` reaches zero only when the central closes it
(or dies). `EPIPE` is therefore the gerador's death detector for the central. It is seen
at the next write, at most `INTMAX` seconds later.

---

# Part 7. Order of work (each step ends with something you can test)

| Step | Build | Test |
|---|---|---|
| 0 | Part 2 fixes, `priceRequest`, state with mutexes/condvars, Makefile with `-pthread` | the checkpoint tests still pass (`test_checkpoint_v2.sh`) |
| 1 | central FIFO + FIFO reader + `handleNewOrder` (no announcing yet) + `requests` command | run the **reference gerador**; requests appear, priced; `requests` lists them; the 31st unassigned is discarded with a message |
| 2 | timer thread | short window (`-p 5`): requests expire on time; `stats` counts them; `window 20` affects only new ones |
| 3 | estafeta: handshake + reader thread; central: `handleRegistration`, courier thread, announcements, `couriers` | two estafetas receive announcements; duplicate name and max reached are rejected; a late estafeta receives the pending requests |
| 4 | `accept`, `delivered`, `status`, `earnings` | two estafetas `accept` the same id: one wins, the other is told; accept after expiry says "expired" |
| 5 | `quit` (re-announce with the remaining window) and EOF -> LOST | `quit` while busy: the others see it again, with the old time left; `kill -9` an estafeta while busy: LOST within a second, its FIFOs are gone |
| 6 | full shutdown (4.10) | `shutdown` and Ctrl+C with estafetas and geradores running: everybody exits; no zombie (`ps`), no FIFO, no lock file |
| 7 | own gerador | behaves like the reference one; `kill -TERM` stops it; stopping the central stops it |
| 8 | report | Part 8 |

---

# Part 8. What the report must justify (and the arguments)

| Topic | Choice | Main argument |
|---|---|---|
| Concurrency in the central | one thread per blocking input + a timer thread | `select`/`poll` are forbidden; one blocked `read` per thread |
| Shared state | one mutex for the whole state | short critical sections; check-then-act becomes automatic; no lock-ordering problems |
| Assignment guarantees | single critical section in `handleAccept`, decision by `deadline` | 5.3, three cases |
| Acceptance windows | one timer thread, `pthread_cond_timedwait` on the nearest deadline | no busy-wait, any number of windows, easy to wake on changes and at shutdown; alternatives in 5.7 |
| Death detection | EOF on the e2c / c2e FIFOs (read-only opens) | instant, free; alternatives and the stopped-process limit in 5.5 |
| FIFO naming / handshake | estafeta creates the pair with its PID; fixed open order | 5.2; PID avoids clashes on rejected duplicate names |
| Courier thread lifetime | detached + counter + condition variable | 5.6 |
| Tarifador access | `tarifLock` around write + read | 4.8 |
| Shutdown | the ordered sequence | 4.10, with the reason for each position |
| Signals | SIGINT/SIGTERM only in main (masks), SIGUSR1 to wake the FIFO reader, SIGPIPE ignored | Ex4 pattern; `EPIPE` instead of being killed |

Also required by the statement (section 8): the AI tools used, what for, and **the prompts
as an annex**. This plan was produced with an AI assistant, so it belongs in that list.
