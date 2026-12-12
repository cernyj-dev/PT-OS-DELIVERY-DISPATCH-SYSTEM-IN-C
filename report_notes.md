# Report notes - final delivery (raw material, NOT the report, do not submit)

Facts, decisions, arguments and stories to write the report from, in the order of a
suggested structure. Everything here is true about the current code.

---

## 1. Architecture

**Processes**
- `central`: one instance (lock file), the only process with state and rules.
- `tarifador`: child of the central (fork + dup2 + execl), prices requests over two
  anonymous pipes (checkpoint part).
- `estafeta`: one per rider, an interface only (no request state, no rules).
- `gerador`: any number, background producers of requests.

**Channels** (diagram from the conversation can be reused)
```
 gerador  ──write──▶ $CENTRAL_PIPE (central opens O_RDWR) ◀──write── estafeta (RegistoEst, once)
 estafeta ◀─read──── c2e  /tmp/estafeta_<pid>_c2e  (central O_WRONLY, estafeta O_RDONLY)
 estafeta ──write──▶ e2c  /tmp/estafeta_<pid>_e2c  (central O_RDONLY, estafeta O_WRONLY)
 central  ──pipe───▶ tarifador stdin  /  tarifador stdout ──pipe──▶ central
```

**Threads in the central**
- `main`: keyboard commands, then the shutdown sequence.
- FIFO reader (`centralPipeReaderThread`): orders + registrations from `$CENTRAL_PIPE`.
- timer (`windowTimerThread`): acceptance windows.
- one courier thread per connected estafeta (`courierThread`), detached: handshake, then
  reads that estafeta's e2c.
- why threads: `select`/`poll` are forbidden; each blocking input gets its own thread with
  one blocking `read`.

**Threads in the estafeta**: `main` (keyboard) + reader thread (c2e). Same pattern as the
central and as lab exercises (Ex2/Ex4).

**gerador**: single-threaded, so `rand()` is fine (the thread-safety issue from Ex1 does
not apply).

---

## 2. Protocol (changes since the checkpoint)

- every message still starts with `char type[12]`; reading = header first, then
  `sizeof(struct) - 12` bytes into `(char*)&msg + 12`; writing = one `write` of the whole
  struct.
- all messages are < PIPE_BUF (4096) -> one write is atomic, several geradores/estafetas
  never interleave inside one message, so no partial-read loops are needed.
- `msg_resposta_t`: `int success` replaced by `enum EstResp code` (OK, TAKEN, EXPIRED,
  NOT_FOUND, BUSY, REJECTED, SHUTDOWN) + `message[256]`.
  **Decision:** the central formats the text, the estafeta just prints it -> estafeta stays
  a pure interface, no rule knowledge.
- `MAX_PENDING_REQ` renamed to `MAX_UNASSIGNED` (30); request array is 30 + 20 = 50 slots
  (30 unassigned + at most 20 in progress, one per courier).
- `estafeta_id` kept in the registration (my choice); the PID is also sent.

**Registration handshake (both sides same order, otherwise deadlock in `open`)**
1. estafeta: `mkfifo` c2e + e2c with its PID in the name.
2. estafeta: `open($CENTRAL_PIPE, O_WRONLY|O_NONBLOCK)` -> ENOENT/ENXIO = "central not
   running"; write `RegistoEst`.
3. central FIFO reader: decides accept/reject under the lock, reserves a slot, starts a
   courier thread. It never opens the estafeta's FIFOs itself (an `open` can block forever
   if that estafeta died -> the reader would stop receiving everything).
4. courier thread: `open(c2e, O_WRONLY)` -> send `resposta` (OK / REJECTED + reason).
5. estafeta reads the `resposta`; rejected -> print reason, unlink, exit.
6. both open e2c; central announces all pending requests to the new courier.
- rejected registrations also get a thread (it only sends the reason). Alternative
  O_NONBLOCK open of c2e is racy (ENXIO if the estafeta did not open it yet -> reply lost).
- PID in FIFO names: two estafetas never clash, not even with the same (rejected) name.

**Why O_RDONLY / O_RDWR**
- central opens its own FIFO O_RDWR: it is always its own writer -> never EOF when all
  geradores leave.
- c2e/e2c read-only on the reading side: EOF = the other side is gone (death detection).

---

## 3. Shared state and synchronisation in the central

- **one mutex (`state.lock`) for the whole state.** Short critical sections; check-then-act
  is atomic automatically; no lock-ordering problems between many small locks.
- **`tarifLock`** around write+read to the tarifador: two threads (FIFO reader and keyboard
  `request`) must not mix their questions/answers. Rule: never take `tarifLock` while
  holding `state.lock` (pricing happens before taking the state lock).
- never hold `state.lock` across a blocking call (`read`, `open`): my first FIFO reader
  version did that and froze the whole central.
- condition variables: `windowCond` (timer), `couriersDoneCond` (couriers -> main at
  shutdown). Always waited on in a loop, always under the same mutex as the predicate.
- signals: SIGINT/SIGTERM blocked (`pthread_sigmask`) while creating threads -> they
  inherit the mask -> only `main` gets them. SIGUSR1 with `sa_flags = 0` (no SA_RESTART)
  wakes a blocked `read`/`open` with EINTR. SIGPIPE ignored -> EPIPE instead of death.

---

## 4. Decisions with arguments + alternatives (core of the report)

**Acceptance windows - one timer thread**
- loop: scan UNASSIGNED requests, expire the ones with `deadline <= now`, find the nearest
  deadline; none -> `pthread_cond_wait`, some -> `pthread_cond_timedwait` until it.
- deadline is absolute (`time(NULL)` and CLOCK_REALTIME count the same seconds), so
  `ts = {nearest, 0}`.
- signalled by: new order, accept, quit (request back), shutdown (broadcast).
- the return value (ETIMEDOUT or not) is NOT used; after every wake-up it recomputes from
  the deadlines, because many deadlines change while it sleeps.
- no busy-wait (statement forbids it), any number of windows, one thread.
- alternatives: a thread per request that sleeps (up to 30 threads, hard to cancel on
  accept/shutdown); `alarm`/SIGALRM (one alarm per process, own queue needed, handler
  restrictions).

**Assignment guarantees - one critical section in `handleAccept`**
- everything under `state.lock`: find request -> courier busy? -> IN_PROGRESS = taken ->
  UNASSIGNED but `deadline <= now` = expired (marked here, does not wait for the timer) ->
  else assign (status, courier, `remainingWindow = deadline - now`, totalAssigned++).
- two accepts at the same moment: second one finds IN_PROGRESS -> "taken". At most one
  winner, both get a true answer.
- accept at the last second: decided by the clock, not by which thread runs first.
- counted once: a request is counted only on the transition out of UNASSIGNED, under the
  lock.
- tested: 8 estafetas accept the same request at once, 3 rounds -> always 1 winner + 7
  "already taken".

**Quit while busy**
- request back to UNASSIGNED, `deadline = now + remainingWindow` (window resumes where it
  was, statement rule), `busyReqIdx = -1` (so the cleanup does not count it as lost),
  announce to the free couriers (the quitting one is already free at that moment, so it
  may also get it - harmless, it is leaving), signal `windowCond`.

**Death detection - EOF on the FIFOs**
- estafeta dies (any way: kill -9, crash, closed terminal) -> kernel closes its fds ->
  courier thread `read(e2c)` returns 0 -> if not shutting down: "disappeared", busy request
  -> LOST, cleanup unlinks its FIFOs.
- reverse: central dies -> estafeta reader gets EOF on c2e -> "Central terminated".
- 0 s detection (statement allows 10 s), no CPU, no timers, no extra messages.
- limitation: a stopped process (Ctrl+Z) keeps its fds -> no EOF. Alternative: heartbeats
  (detects that too, but a message every few seconds per estafeta + timers); `kill(pid,0)`
  polling (busy check).
- `died` flag: EOF during shutdown is not a death (estafetas leave because of the notice),
  so nothing is counted as lost at shutdown.

**Courier threads - detached + counter + condition variable**
- they end at unpredictable times, nobody is there to join them; detached = resources
  freed when they end ("releasing the resources associated with it").
- `activeCourierThreads` + `couriersDoneCond`: main waits for "all done" at shutdown.
- `pthread_kill` on a courier only under `state.lock` and only for an active slot -> that
  thread cannot have finished its cleanup (cleanup needs the lock) -> its id is valid.
- thread id stored by the FIFO reader right after `pthread_create` (the reader is joined
  before main signals couriers, so every id is in place).
- argument: `malloc`ed struct {state ptr, slot or negative reject code, c2e path}, thread
  frees it. Not a local (Ex2 trap), not a comm struct (never leaves the process).
- alternative: joinable threads stored per slot (more bookkeeping, same guarantee).

**Tarifador failure**
- read returns 0 / write EPIPE -> `kill(getpid(), SIGTERM)`: a worker thread cannot run the
  shutdown itself (only main joins/destroys), so it turns the failure into the same signal
  an admin would send. SIGTERM (not SIGINT) because it is a software termination request,
  not a keyboard interrupt.

**Shutdown sequence (main), order = correctness**
1. leave the command loop (shutdown / Ctrl+C / SIGTERM / EOF on stdin)
2. lock; `shuttingDown = 1`; broadcast `windowCond` -> timer ends
3. SIGUSR1 to the FIFO reader, join -> no new orders/registrations
4. join timer
5. `resposta` SHUTDOWN to every connected estafeta -> they print it and exit -> courier
   threads get EOF -> cleanup
6. timed wait (3 s) on `couriersDoneCond` until 0; leftovers -> SIGUSR1 under the lock,
   wait 2 s more; if still some left: warning, skip destroying mutexes (exit ends them).
   Deadline computed once before the loop, here leaving on ETIMEDOUT is correct (the
   timeout is the event), opposite of the timer.
7. close tarifador pipes -> its stdin EOF -> exits; `waitpid` (retry on EINTR) -> no zombie
8. close + unlink central FIFO -> geradores get EPIPE and exit
9. destroy mutexes/conds, unlink lock file

**Announcements**
- new request -> all free couriers; new courier -> all pending; courier free again after
  `delivered` -> all pending (after the confirmation reply, so the order on screen makes
  sense); busy couriers get none.

**gerador**
- all checks before `fork` (args, INTMIN/INTMAX, central running) -> errors in the
  terminal with exit code 1; parent prints child PID and exits = "releases the console".
- SIGTERM handler with `sa_flags = 0` -> `sleep` returns early -> stops at once.
- SIGPIPE ignored -> EPIPE on write = central gone -> exit.
- `srand(nanoseconds ^ pid)` -> two geradores started at the same moment differ.
- origin != destination: destination chosen from the other N-1 places (skip origin index).
- INTMIN > INTMAX rejected (reference gerador swaps them) - my choice, consistent with how
  strict the central is. my-id limited to 1..99 like the reference.

**estafeta exit**
- quit, Ctrl+C, Ctrl+D = same path: send QUIT, close e2c, wait for the reader, which reads
  the last replies until EOF (central closes c2e after quit), unlink FIFOs.
- reader gets EOF without us leaving = central gone -> sets `centralGone`, SIGUSR1 to main
  (fgets -> EINTR).

---

## 5. Bugs / progression (my own experience, good for "decisions over the course of work")

- FIFO reader first version held `state.lock` across a blocking `read` and `continue`d on
  EINTR without unlocking -> rewritten.
- timer: put `pthread_cond_wait` inside `while(!shuttingDown)` -> it went back to sleep
  after every signal, nothing ever expired. Fix: one wait per iteration, the outer loop +
  scan is the predicate loop. Then a leftover `break` on ETIMEDOUT left the whole loop
  after the first timeout.
- `UNASSIGNED` is enum value 0 -> zero-initialised empty slots looked like unassigned
  requests with deadline 0 -> would "expire" 50 times. Fix: check `inUse`.
- `handleRegistration`: early returns kept the lock; then a double unlock; then the slot
  was reserved even for rejections (index -1). Fix: decide with if/else-if, one lock, one
  unlock, `activeCourierThreads++` for rejections too.
- handshake: the RESP_OK was never written -> estafeta waiting in `read(c2e)`, central
  waiting in `open(e2c)` = deadlock.
- `busyReqIdx = requestId` instead of the slot index -> out-of-bounds read in `couriers`.
- `snprintf(msg, sizeof(respMsg), ...)` with a `char*` -> sizeof = 8 -> replies cut to 7
  characters.
- courier thread read only the header -> the rest of the message was read as the next
  header.
- quit did not clear `busyReqIdx` -> with the LOST rule the returned request would have been
  counted as lost.
- possible race: courier thread stores its own id as first action, main could signal
  before -> id now stored by the reader after `pthread_create`.

---

## 6. Testing

- `test_final.sh`: 16 sections, 210 checks, ~90 s, all passing on two consecutive runs.
  Highlights: build without warnings; gerador/estafeta argument errors; single instance;
  9 invalid central / 10 invalid estafeta commands each get an error and send nothing;
  ids in order; 8-courier accept race x3; busy couriers get no announcements; delivery
  earnings sums; expiry timing; PRAZOACEITA / -p / `window`; quit with resumed window
  (~16 s left, reset would be 20); kill -9 -> LOST within 1 s; 30 unassigned + discard;
  shutdown 4 ways (command, SIGINT, SIGTERM, EOF) with everything running; stopped
  estafeta; tarifador killed; central killed.
- each shutdown test checks: exit 0, tarifador reaped (no zombie), no lock file, no
  central FIFO, no estafeta FIFOs, estafetas and geradores exited by themselves.
- checkpoint script (`test_checkpoint_v2.sh`): remaining "failures" are expected changes
  (MAX_PENDING_REQ renamed; keyboard `request` only prices and is not counted as received).

---

## 7. Known limitations

- central killed with `kill -9`: `central.lock` and its FIFO stay; next start says
  "already running" until the lock is removed by hand (possible improvement: store PID,
  check with `kill(pid, 0)`).
- stopped estafeta (Ctrl+Z) not detected by EOF (only matters at shutdown, handled by the
  SIGUSR1 fallback).
- estafeta dying in the middle of the handshake: its courier thread waits in `open` and the
  slot/name stays reserved until shutdown (rejected registration: thread cannot be
  signalled -> "did not finish" warning at shutdown).

---

## 8. AI use - facts to describe honestly (your words)

Tool: Claude (Claude Code, VS Code extension), used 10-12 December 2026 (+ Plan earlier).

What it did:
- produced the implementation plan (`Plan_Part2.md/pdf`) that I followed and edited.
- acted as a tutor: reviewed my code after each step, listed bugs, explained concepts
  (condition variables, EOF/EPIPE/EINTR, detached threads, shutdown order), gave hints.
- code written by the assistant on my explicit request (verify list against your memory):
  - FIFO reader thread rewrite (first version)
  - parts of 4.6/4.7 (requested fixes) and the `handleRegistration` final version
    (proposed in chat, typed in by me)
  - the cleanup block at the end of `courierThread`
  - the first version of `estafeta.c` + `estafeta.h` runtime state, in my style; later fix
    of the reader draining replies until EOF
  - the reply texts in `handleAccept` + the `busyReqIdx` fix
  - the empty-list messages in `requests` / `couriers`
  - in `gerador.c`: the places list + selection, env reading, write error handling and
    small fixes
  - restoring a brace I lost while deleting debug prints
  - the test scripts (`test_final.sh`), not part of the delivery
- I wrote: everything else in the central (timer, handleAccept logic, handleCourierCmd,
  LOST rule, shutdown steps 5-6, registration logic first versions, courier thread
  handshake + read loop), gerador base (args, fork, signals, loop), header structure.
- report: written by me; assistant used for notes/fact-check/English review (say which).

## 9. Prompt annex - your prompts in this project (copy, then add any from other tools)

Plan and understanding:
- "is there anything you would like to update in the Plan_Part2.pdf before i start reading it ..."
- "just quickly before i start reading, i added estafeta file, are there any other files i will need to add and if not, how to alter the makefile?"
- "i thought we are meant to use gerador binary, are we supposed to create it ourselves?"
- "can you please also print out a diagram explaining all the interprocess communication?"
- "what are all the threads in the planned architecture?"
- "how are handled both timers (estafeta disconnected, request running stale)"
- "im starting with the plan and so far is it truly necessary to use memset in F4? ..."
- "realistically based on the way i wrote the code in my part 1, how many lines of code will the part 2 entail per file?"
- "is 4.5 mandatory? seems like an overkill that is too much for this assignment"

Reviews and fixes (Part 1-4):
- "thank you, i finished reading and changing for the first 3 parts of the Part plan. Can you check it so far?"
- "ill leave F5 so it looks a bit natural. I think ill rather still leave the estafeta id. Check again and ill move onto part 4"
- "help me solve the 4.6 and 4.7 (the 1. and 2.) please"
- "check my current implementation and do the fixes 4.6 and 4.7 step 1 please"
- "okay, ive tried to finish all of the Part 4 changes, check it all after me please and if you find something wrong, write it out precisely here in the chat without changing the code itself"
- "okay check again please, i dont want to follow C2 though, it seems excessive"

Part 5:
- "lets focus on the 5.7 at the moment, i feel like im missing something about the cond_waits - the while conditions dont feel right"
- "1. tried to fix it, is it correct? it was just a bit unfamliar to me to see a cond_var not alone in a while block. 2. the inuse flag. 3. fixed"
- "how to merge the printfs for couriers"
- "okay im sorry, im gonna need further guidance on 5.1 part"
- "how to deal with the sent malloced struct? i thought the assignment mentioned all comm structs had to be done in Part 1"
- "what does courier_arg_t contain exactly"
- "check my code once more please and guide me on how to complete the registration handler, i also decided that we can use the slotIdx to encode other errors (-1, -2, -3, etc.)"
- "propose code changes to finally fix thoe handleRegistration"
- "how to copy the state"
- "oaky check my courierThread and help me fix mistakes and fill missing things"
- "how to skip to cleanup" / "without goto" / "without courier session"
- "okay fix the number 1 for me"
- "okay, check now my courierThread and then create the estafeta that closely follows the way i type code and comments"
- "after this is done, how much work is left then? And how long the report should be?"
- "okay i did the handleAccept, check the codebase please. Maybe enrich the respMsg a tiny bit ..."
- "wait show me a diagram of how the quit cascade happens"
- "okay guide me through central finish"
- "can you check my steps A, B, C?" / "check now again and guide me through step D please"
- "okay, i fixed the printf bug, can you implement the two empty lists messages"
- "... id like you to please do a rich and concise explanation of all the communication and most of all all the shutdown/quit/failure cases ..."
- "just quickly answer: the way pipe works is that if there is content but no writer ..."
- "i saw something in the estafeta - sendToCentral returns bool if the write failed, but we dont do anything with that value"
- "in priceRequest why are we using sigterm and not sigint"

gerador, testing, report:
- "thank you, lets get to gerador now, guide me through how to make it"
- "what if i use this ... srand(deadline.tv_nsec)"
- "check my code and implement the origin and destination list and selection for me please"
- "do now the bugs to fix and the small fixes please"
- "good, lets finalize the codebase and tomorrow i can do the report"
- "okay, i fixed it and decided to ignore estafeta feedback when a send fails. Create please again a very rigorous bash script to test the entire functionality and edge cases"
- "how many lines of code are all the source files"
- this request about the report (and how it was answered)
- (plus the many "check now please" / "check again please" review requests)

Lab6 Ex5 prompts are from the lab, not this project - leave them out unless you used them
for the assignment.
