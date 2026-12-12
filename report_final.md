# Final Report

**Project:** ENTREGA-SO (Delivery Dispatch System)

**Author:** Jakub Černý (Student #: a2026109846)

**Date:** December 12, 2026

## 1. Overview and Architecture

The system is made of four programs that only talk to each other through pipes:

- `central` is the only program that holds state and applies the rules. It keeps the requests and the connected estafetas, announces requests, decides who gets them, controls the acceptance windows and talks to the administrator.
- `tarifador` is the pricing program given with the assignment. The central launches it once at startup as its child (`fork`, `dup2`, `execl`, as described in the checkpoint report) and talks to it through two anonymous pipes.
- `estafeta` is the program of one rider. It is only an interface: it keeps no information about requests and checks no rules, it sends what the rider types and prints what the central answers.
- `gerador` produces requests in the background and sends them to the central. Any number of them can run at the same time.

The communication channels and who holds which end:

```
 gerador  ──write──▶ $CENTRAL_PIPE  (central opens it O_RDWR)  ◀──write── estafeta (registration only)
 estafeta ◀──read─── c2e  /tmp/estafeta_<pid>_c2e   central: O_WRONLY   estafeta: O_RDONLY
 estafeta ──write──▶ e2c  /tmp/estafeta_<pid>_e2c   central: O_RDONLY   estafeta: O_WRONLY
 central  ──pipe───▶ tarifador stdin        tarifador stdout ──pipe──▶ central
```

Because `select` and `poll` are not allowed, every input that can block got its own thread with one blocking `read`. The central has these threads:

| Thread | Blocks on | Job |
|---|---|---|
| `main` | `fgets(stdin)` | administrator commands, at the end the shutdown sequence |
| FIFO reader (`centralPipeReaderThread`) | `read($CENTRAL_PIPE)` | new requests from geradores, registrations of estafetas |
| timer (`windowTimerThread`) | `pthread_cond_(timed)wait` | expires requests whose acceptance window ran out |
| one courier thread per estafeta (`courierThread`) | `open`, then `read(e2c)` | registration handshake, then the commands of that estafeta |

The estafeta uses the same pattern with two threads: `main` reads the keyboard and a reader thread reads the c2e pipe, so announcements can appear at any time while the rider is typing. The gerador has only one thread, it sleeps, sends a request and sleeps again.

The whole project has 2240 lines (Makefile, 4 headers and 3 source files), about 1700 without blank lines and comments. `central.c` is the biggest part with around 1350 lines.

## 2. Changes to the Message Protocol Since the Checkpoint

The base of the protocol stayed the same as I planned it in the checkpoint: every message starts with `char type[12]`, the receiver first reads these 12 bytes, and then reads `sizeof(struct) - 12` more bytes into `(char*)&msg + 12` depending on the type. The sender always writes the whole struct with one `write`. All my messages are much smaller than `PIPE_BUF` (4096 bytes on Linux), so one `write` is atomic. This matters for `$CENTRAL_PIPE`, where several geradores and estafetas write at the same time: their messages can never get mixed inside each other, so I don't need any loops for partial reads.

During part 2 I changed a few things:

- `msg_resposta_t` had an `int success` flag. I replaced it with `enum EstResp code` (`RESP_OK`, `RESP_TAKEN`, `RESP_EXPIRED`, `RESP_NOT_FOUND`, `RESP_BUSY`, `RESP_REJECTED`, `RESP_SHUTDOWN`), because "success or not" was not enough: the estafeta must know for example that the central is shutting down. The text in `message[256]` is always formatted by the central and the estafeta just prints it. This way the estafeta really stays an interface with no knowledge of the rules, and when I changed a message I only had to change the central.
- `MAX_PENDING_REQ` was renamed to `MAX_UNASSIGNED` (30). The array of requests has `MAX_UNASSIGNED + MAX_ESTAFETAS` = 50 slots, because at most 30 requests can wait and at most 20 can be in progress at once (one per estafeta, and there are at most 20 estafetas).
- The registration message also carries the PID of the estafeta. I kept `estafeta_id` from the checkpoint version.

### 2.1 Registration handshake

The registration was the trickiest part of the protocol, because both sides open FIFOs and `open` on a FIFO blocks until the other side opens it too. The order is the same on both sides, otherwise each side would wait in `open` for the other one forever:

```
estafeta                                    central
--------                                    -------
mkfifo c2e, e2c (PID in the names)
open $CENTRAL_PIPE (O_WRONLY|O_NONBLOCK)
   ENOENT/ENXIO -> "central not running"
write RegistoEst ─────────────────────────▶ FIFO reader: decide (accept/reject),
                                              reserve slot, start courier thread
open c2e O_RDONLY  ── blocks until ──────── courier thread: open c2e O_WRONLY
read resposta      ◀───────────────────────  write resposta (OK, or REJECTED + reason)
   rejected -> print reason, unlink, exit
open e2c O_WRONLY  ── blocks until ──────── courier thread: open e2c O_RDONLY
                                              lock; announce all pending requests; unlock
reader thread + command loop                loop: read e2c
```

Some decisions here:

- **The FIFO reader never opens the FIFOs of an estafeta itself.** If the estafeta died right after sending `RegistoEst`, the `open` would block forever and the central would stop receiving all requests and all registrations. So the blocking opens happen in the new courier thread, where blocking only affects that one estafeta.
- **A rejected registration also gets a courier thread.** The estafeta still has to be told why it was rejected (name already used, maximum reached, central shutting down). The thread only opens c2e, sends the `resposta` with the reason and ends. I considered opening c2e with `O_NONBLOCK` from the FIFO reader instead, but that is racy: if the central gets there before the estafeta opened c2e for reading, `open` fails with `ENXIO`, the reply is lost and the estafeta waits forever.
- **The FIFO names contain the PID of the estafeta** (`/tmp/estafeta_<pid>_c2e`). Two estafetas can never clash, not even two that try to use the same name (the second one is rejected, but its FIFOs must not overwrite the first one's).
- **The open modes are chosen on purpose.** The central opens its own FIFO with `O_RDWR`, so it is always its own writer and never gets EOF when all geradores are gone. The c2e and e2c pipes are opened read-only on the reading side, so `read` returns 0 (EOF) as soon as the other side disappears. This is the death detection from section 4.4 and it costs nothing.

## 3. Shared State and Synchronization in the Central

All the state lives in one `central_state_t` struct in `main`'s stack and every thread gets a pointer to it.

**One mutex for the whole state (`state.lock`).** I decided to use one lock for everything instead of one per request or per courier. The critical sections are all short (a loop over at most 50 requests, a few assignments), so the lock is never held for long. With one lock every "check and then change" is automatically atomic, for example "is the request still unassigned? then assign it". With many small locks I would also have to think about the order of taking them to avoid deadlocks.

**A second mutex for the tarifador (`tarifLock`).** Both the FIFO reader (requests from geradores) and `main` (the `request` command) ask the tarifador for prices. If they did it at the same time, one could read the answer meant for the other. `tarifLock` is held around the `write` of the question and the `read` of the answer. The rule is that `tarifLock` is never taken while holding `state.lock` (the price is computed first, then the state is locked), so the two locks can never deadlock each other.

**Never hold `state.lock` across a blocking call.** My first version of the FIFO reader locked the state and then called `read`, which blocks until a message arrives. The whole central froze, because every other thread was waiting for the lock. Since then the rule in my code is: blocking calls (`read`, `open`) happen without the lock, and the lock is only taken to work with the state.

**Condition variables.** `windowCond` wakes the timer when something about the deadlines changes, and `couriersDoneCond` lets `main` wait at shutdown until all courier threads have ended. Every wait is inside a loop that checks the condition again, and the condition is always protected by the same mutex that is passed to the wait (otherwise a wake-up can be lost between the check and the wait).

**Signals.** SIGINT and SIGTERM are blocked with `pthread_sigmask` while the worker threads are created. Threads inherit the signal mask of the thread that creates them, so only `main` receives these signals, and its `fgets` is interrupted. SIGUSR1 has an empty handler installed with `sa_flags = 0` (no `SA_RESTART`), so sending it to a thread that is blocked in `read` or `open` makes that call fail with `EINTR`. The thread then checks the `shuttingDown` flag. SIGPIPE is ignored, so writing to a pipe whose reader is gone returns `EPIPE` instead of killing the central.

## 4. Main Decisions

### 4.1 Acceptance windows: one timer thread

Every unassigned request has an absolute `deadline` (`time(NULL)` + window). One timer thread manages all of them:

```
lock
while not shuttingDown:
    expire every UNASSIGNED request with deadline <= now (print, totalExpired++, free the slot)
    nearest = smallest deadline of the remaining UNASSIGNED requests
    none -> pthread_cond_wait(&windowCond, &lock)
    some -> pthread_cond_timedwait(&windowCond, &lock, {nearest, 0})
unlock
```

`time(NULL)` and `CLOCK_REALTIME` (the clock used by `pthread_cond_timedwait`) count the same seconds, so the deadline itself can be used as the timeout. The thread is signalled when a new request arrives, when a request is accepted, when an estafeta quits and gives a request back, and at shutdown (broadcast).

The important detail is that the timer does **not** use the return value of the wait to decide anything. After every wake-up it goes back to the top and looks at all deadlines again. A wake-up can have many causes (timeout, new request, accept, shutdown, or a spurious one) and the deadlines always tell the truth. This was actually my first bug here: I put each wait inside its own `while(!shuttingDown)` loop, so after a signal the timer went straight back to sleep without looking at the new request, and nothing ever expired. The outer loop together with the scan is the "while around the wait", the condition is just checked by the scan instead of a single expression.

With this design there is no busy-waiting (which the assignment forbids), one thread handles any number of windows, and it is easy to wake it up when something changes. Alternatives I considered: one thread per request that sleeps for its window (up to 30 extra threads, and hard to cancel when the request is accepted or at shutdown), or `alarm`/SIGALRM (only one alarm per process, so I would need my own queue of deadlines anyway, plus the restrictions of code inside a signal handler).

### 4.2 Guarantees on assignment

The assignment says that two acceptances of the same request can arrive at practically the same instant, or an acceptance can arrive exactly when the window runs out. My answer is that the whole decision happens in one critical section in `handleAccept`, under `state.lock`:

```
find the request by id                     not found          -> RESP_NOT_FOUND
courier already busy?                                         -> RESP_BUSY
status IN_PROGRESS                                            -> RESP_TAKEN
status UNASSIGNED and now >= deadline  ->  mark EXPIRED here  -> RESP_EXPIRED
status UNASSIGNED and now <  deadline  ->  assign:
      status = IN_PROGRESS, courier index, courier.busyReqIdx,
      remainingWindow = deadline - now, totalAssigned++, signal windowCond -> RESP_OK
```

- **Two acceptances at the same time** come from two different courier threads, and both need the lock. The first one assigns the request, the second one finds it `IN_PROGRESS` and gets "already taken". So at most one estafeta gets the delivery and both get a true answer.
- **An acceptance when the window ends** is decided by comparing with `deadline` directly, not by waiting for the timer. If the timer thread is a few milliseconds late, the result still depends on the clock, not on which thread ran first.
- **Counted only once:** a request is counted as assigned or expired only when it leaves the `UNASSIGNED` state, and that happens under the lock. Whoever does it first counts it, the other thread then sees the new state and does nothing.

I tested this with 8 estafetas sending `accept` for the same request at the same moment, three times in a row: every time exactly one got the request and the other seven got "already taken".

### 4.3 Commands of the estafeta and quitting

`handleCourierCmd` handles `delivered`, `status`, `earnings` and `quit`, also under the lock, and answers with one `resposta`. After `delivered` the courier is free again, so the central sends it all the requests that are still waiting (it did not receive them while it was busy). This is done after the reply is written, so the rider first sees "completed" and only then the list.

For `quit` while busy, the assignment says that the request is announced again and that the acceptance window "resumes from the point it had reached when the request was accepted". This is why `remainingWindow` is saved at the moment of assignment. On quit:

1. the request goes back to `UNASSIGNED` with `deadline = now + remainingWindow`,
2. `busyReqIdx` of the courier is cleared,
3. the request is announced to the free couriers (the quitting courier is already free at this point, so it may also receive the announcement, which does no harm because it is leaving),
4. `windowCond` is signalled because there is a new deadline.

Clearing `busyReqIdx` in step 2 is important. The cleanup at the end of the courier thread marks a request as LOST if the courier is still busy with it, so without step 2 every quit while busy would also count the returned request as lost. In my test, a request accepted with about 16 seconds left and held for 4 seconds was announced again with 16 seconds left (a reset would show 20, a window that kept running would show about 12).

### 4.4 Detecting estafetas that disappear

I used EOF on the pipes. The courier thread is always blocked in `read(e2c)`. When the estafeta process ends in any way (`kill -9`, a crash, the terminal is closed), the kernel closes all its file descriptors, so e2c has no writer left and `read` returns 0 right away. The courier thread then prints that the courier disappeared, marks its request as `LOST` (`totalLost++`) if it had one, and removes the courier. The detection takes 0 seconds (the assignment allows 10) and it costs no CPU, no timers and no extra messages.

A `died` flag separates a real death from an estafeta that is leaving because the central told it to shut down: an EOF during the shutdown is not a death, so nothing is counted as lost then.

The other direction is the same: when the central dies, the reader thread of the estafeta gets EOF on c2e, prints "Central terminated" and the estafeta ends.

The limitation of EOF is a stopped process (Ctrl+Z): it keeps its file descriptors open, so no EOF arrives. Heartbeats (every estafeta sends a message every few seconds and the central uses timeouts) would detect that too, but they cost a message per estafeta every few seconds and extra timers. Polling with `kill(pid, 0)` would be a periodic busy check. I decided EOF is enough because it covers every way of dying listed in the assignment, and the stopped case is handled at shutdown (section 4.7).

### 4.5 Life of the courier threads

Courier threads are created **detached** (`pthread_attr_setdetachstate(..., PTHREAD_CREATE_DETACHED)`). They end at unpredictable moments (quit, death), and at that moment no thread is waiting to `join` them. A detached thread gives its resources back to the system as soon as it ends, which is what the assignment means by "releasing the resources associated with it". At shutdown `main` only needs to know that all of them are done, so I keep a counter `activeCourierThreads` and the condition variable `couriersDoneCond`. The cleanup at the end of every courier thread does, under the lock: mark the slot inactive, set its file descriptors to -1, unlink both FIFOs (if the estafeta died nobody else would remove them), close the pipes, decrement the counter and signal `couriersDoneCond`. After this unlock the thread does not touch the state anymore.

The thread receives a small `malloc`ed struct `courier_arg_t` with a pointer to the state, its slot index and the path of c2e, and frees it itself. A local variable of the FIFO reader would change with the next message, and this struct is not a message, it never leaves the central, so it lives in `central.h` and not in `common.h`. For a rejected registration the slot index is negative and encodes the reason (`REG_REJ_DUPLICATE`, `REG_REJ_MAX_CAP`, `REG_REJ_SHUTDOWN`).

The FIFO reader stores the thread id in the courier's slot right after `pthread_create`. When `main` needs to signal a courier thread at shutdown, it does it while holding `state.lock` and only for active slots: a slot that is still active under the lock belongs to a thread that has not finished its cleanup yet (the cleanup needs the same lock), so the thread is alive and its id is valid. Signalling a thread that already ended would be undefined behaviour.

The alternative was joinable threads with the `pthread_t` stored per slot and joined before the slot is reused and again at shutdown. It also works, but it is more bookkeeping for the same guarantee.

### 4.6 Failure of the tarifador

If the tarifador dies, the next `read` from it returns 0 or the next `write` fails with `EPIPE`. The thread that was pricing then calls `kill(getpid(), SIGTERM)`. A worker thread cannot do the shutdown itself, because only `main` joins the threads and destroys the mutexes, so it turns the failure into the same signal an administrator would send. I used SIGTERM and not SIGINT because SIGTERM means "terminate in an orderly way" sent by software, while SIGINT means the user pressed Ctrl+C.

### 4.7 Shutdown of the central

The order of the steps is what makes the shutdown correct:

1. Leave the command loop (`shutdown`, Ctrl+C, SIGTERM or EOF on stdin).
2. Lock, set `shuttingDown = 1`, broadcast `windowCond`, unlock. The timer wakes up and ends.
3. Send SIGUSR1 to the FIFO reader (its `read` returns `EINTR`, it sees the flag) and join it. After this no new requests or registrations are accepted.
4. Join the timer.
5. Send a `resposta` with `RESP_SHUTDOWN` to every connected estafeta. Each one prints it and exits, which closes its e2c, so its courier thread gets EOF and does its cleanup.
6. Wait for the courier threads: `pthread_cond_timedwait` on `couriersDoneCond` until the counter is 0, at most 3 seconds. The deadline is computed once before the loop; here leaving the loop on `ETIMEDOUT` is correct, because the timeout is exactly what I am waiting for (the opposite of the timer). If some threads are still running (for example the estafeta is stopped with Ctrl+Z and never read the notice), `main` sends them SIGUSR1 under the lock and waits 2 more seconds. If some thread still did not finish, the central prints a warning and skips destroying the mutexes, because that thread could still use them; `exit` ends it anyway.
7. Close both pipes to the tarifador. Its stdin gets EOF and it ends. `waitpid` (repeated on `EINTR`) collects it, so no zombie is left.
8. Close and unlink the central FIFO. Running geradores get `EPIPE` on their next write and end.
9. Destroy the mutexes and condition variables, remove the lock file and exit.

### 4.8 The estafeta

The estafeta checks only the syntax of commands (for example that `accept` has one positive number), the rules are checked by the central. Wrong commands get a local error message and nothing is sent. `quit`, Ctrl+C and Ctrl+D all end the same way: send `CMD_QUIT`, close e2c, wait for the reader thread and remove the FIFOs. The reader thread keeps reading until EOF, so the last answers of the central (like "Quit acknowledged") are still printed. The central closes c2e after handling the quit, and that EOF is the signal for the reader that the central is done with it. A `stopping` flag tells the reader that this EOF is expected. If the reader gets EOF without `stopping` (or a `RESP_SHUTDOWN`), the central is gone: it sets `centralGone` and sends SIGUSR1 to `main`, whose `fgets` returns `EINTR`, and the estafeta ends without sending a quit.

### 4.9 The gerador

- All checks are done **before** the `fork`: the argument my-id (1 to 99, like the reference gerador), `INTMIN` and `INTMAX` (defaults 2 and 10, positive numbers, `INTMIN > INTMAX` is rejected), `CENTRAL_PIPE`, and that the central is running. The central check opens the FIFO with `O_WRONLY | O_NONBLOCK`, which fails at once with `ENOENT` (no FIFO) or `ENXIO` (no reader), and then clears `O_NONBLOCK` with `fcntl`. Because of this order, errors appear in the terminal with exit code 1.
- After the `fork` the parent prints the PID of the child and exits, so the console is free again. The child inherits the open pipe and works in the background.
- SIGTERM sets a flag through a handler with `sa_flags = 0`, so a running `sleep` is interrupted and the gerador stops at once, not up to INTMAX seconds later. SIGPIPE is ignored, so when the central is gone the `write` returns `EPIPE` and the gerador ends.
- Requests use the mandatory struct (`type[12]` + `body[50]`) with the body `"<id> <origin> <destination> <weight>"`, `id = my_id * 1000 + n`. Origin and destination come from a list of places of at most 15 characters, and the destination is chosen from the other places, so it is never the same as the origin. The random generator is seeded with `nanoseconds ^ pid`, so two geradores started at the same moment do not produce the same requests.

## 5. Problems I Ran Into

Some bugs that taught me the most:

- **Holding the lock during `read`** in the first FIFO reader, which froze the central (section 3).
- **The timer's wait loops** (section 4.1): an inner `while` made it ignore every signal, and after I removed it, a leftover `break` on `ETIMEDOUT` ended the whole thread after the first timeout.
- **`UNASSIGNED` is the value 0 of the enum.** The state is zero-initialized, so the 50 empty request slots looked like unassigned requests with deadline 0, and the timer would expire all of them. The fix was checking `inUse`.
- **The registration handler** first returned early while holding the lock, then unlocked twice, and then reserved a slot even for rejected registrations (with index -1 when everything was full). The final version decides with one `if / else if` chain, between one lock and one unlock, and counts rejected registrations in `activeCourierThreads` too.
- **A deadlock in the handshake:** the courier thread did not write the OK reply before opening e2c, so the estafeta waited in `read(c2e)` and the central waited in `open(e2c)`.
- **`busyReqIdx` got the request id (like 2001) instead of the slot index**, so the `couriers` command read far outside the array.
- **`snprintf(msg, sizeof(respMsg), ...)` with `respMsg` being a `char*`:** `sizeof` was 8, the size of a pointer, so all replies were cut to 7 characters.
- **The courier thread read only the 12-byte header** and left the rest of the message in the pipe, where it was read as the next header.

## 6. Testing

I tested the system with a bash script (`test_final.sh`) that starts the programs, sends them commands through named pipes connected to their stdin, and checks their output, exit codes, timing, and that nothing is left behind. It has 16 sections and 210 checks, takes about 90 seconds, and all checks passed on two runs in a row. The main scenarios:

- the build has no warnings, `make clean` removes the binaries;
- wrong arguments and environment variables of the gerador and the estafeta, and starting them without a central (exit code 1, no process and no FIFO left);
- a second central is refused and does not touch the lock file of the first one;
- 9 invalid central commands and 10 invalid estafeta commands each get an error, and the invalid estafeta commands send nothing to the central;
- the gerador frees the console at once, request ids arrive in order, two geradores mix correctly, SIGTERM stops it even during a 30-second sleep, and it ends by itself when the central stops;
- duplicate names and the maximum number of estafetas are rejected with the reason, `MAXESTAFETAS` and `-m` work;
- announcements have all the fields, a late estafeta receives all waiting requests, a busy courier receives nothing, and after `delivered` it receives the waiting ones again;
- 8 estafetas accepting the same request at once, three times: always one winner and seven "already taken";
- `status`, `delivered`, `earnings` and `stats` show the right values (earnings are the sum of the prices);
- expiry happens on time, `PRAZOACEITA`, `-p` and `window` work, and `window` changes only new requests;
- `quit` while busy returns the request with the paused window, Ctrl+C and Ctrl+D behave like `quit`;
- `kill -9` of a busy estafeta makes its request LOST within one second and its FIFOs are removed;
- more than 30 unassigned requests: the next ones are discarded;
- shutdown in four ways (`shutdown`, SIGINT, SIGTERM, EOF on stdin) with estafetas and a gerador running: everything ends in less than 2 seconds, no zombie tarifador, no FIFOs and no lock file left;
- shutdown with a stopped estafeta, a killed tarifador, and a killed central.

I also ran the checkpoint test script again. The remaining differences there are expected: it looks for the old name `MAX_PENDING_REQ`, and it expects the keyboard `request` command to be counted as a received request, while in part 2 only requests from geradores are counted (the `request` command only asks the tarifador for a price).

## 7. Known Limitations

- If the central is killed with `kill -9`, it cannot clean up, so `central.lock` and its FIFO stay. The next central then says that another one is already running until the lock file is removed by hand. An improvement would be to check if the PID written in the lock file still exists with `kill(pid, 0)`.
- A stopped estafeta (Ctrl+Z) is not detected by EOF (section 4.4). It only matters at shutdown, where the SIGUSR1 fallback handles it.
- If an estafeta dies in the few milliseconds between sending its registration and opening its pipes, its courier thread waits in `open` and its slot and name stay reserved until the shutdown, which then interrupts it with SIGUSR1. For a rejected registration the thread has no slot and cannot be signalled, so the central prints a warning at shutdown.

## 8. Authorship & Work Distribution

I am the only member of this group, so the work distribution is 100% mine: the design of the headers and messages, `central`, `estafeta`, `gerador`, the `Makefile`, testing and this report. External contributions (the AI assistant) are described in section 9, including which parts of the code and of this report it produced.

## 9. Use of AI Tools

For part 2 I used Claude (Anthropic), through the Claude Code extension in VS Code, between [start date] and 12 December 2026. I am doing the project alone as an Erasmus student and the course materials are in Portuguese, so I used it a lot as a tutor.

- **Plan:** it wrote an implementation plan (`Plan_Part2`) based on the assignment, which I read, changed in some places and followed step by step.
- **Tutoring and review:** after each step I asked it to check my code. It listed the bugs and explained the concepts behind them (condition variables, EOF / EPIPE / EINTR, detached threads, the shutdown order), and in most cases I fixed the code myself after its hints.
- **Code it wrote when I asked for it:** [verify this list] the first rewrite of the FIFO reader thread; the final version of `handleRegistration` (proposed in the chat); the cleanup block at the end of `courierThread`; the first version of `estafeta.c` and the runtime state in `estafeta.h` (written following my coding style), and a later fix of its reader thread; the reply texts in `handleAccept`; the empty-list messages of `requests` and `couriers`; in `gerador.c` the list of places, the reading of `INTMIN`/`INTMAX`, the handling of write errors and some small fixes.
- **Testing:** it wrote the test script `test_final.sh` from my description; it is not part of the delivery.
- **This report:** the draft of this report was generated by the assistant from notes it collected during our conversation (my decisions, the bugs I fixed and the test results). I then revised and edited it myself. [describe what you changed]

The prompts I used are in Annex A.

## Annex A: Prompts Used

[copy the list from report_notes.md, section 9]
