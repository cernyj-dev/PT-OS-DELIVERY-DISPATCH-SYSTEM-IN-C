# Intermediate Checkpoint Report

**Project:** ENTREGA-SO (Delivery Dispatch System)

**Author:** Jakub Černý (Student #: a2026109846)

**Date:** November 14, 2026

## 1. Architecture and Header Modularization

When I first started writing the structures for this checkpoint, I just put every constant and struct inside one single `common.h` file. In those early versions of my code, `common.h` had the message structs (`msg_header_t`, `msg_gerador_t`, `msg_registro_estafeta_t`), but also `central_state_t`, `request_t`, `estafeta_t`, and constants like `INTMIN` and `INTMAX` all mixed together. It compiled fine, but later I realized that this doesn't really make sense and also goes against the assignment requirement to define header files with both common symbolic constants and those specific to each program.

Because of that, I decided to split the single header into four separate files (`common.h`, `central.h`, `estafeta.h`, and `gerador.h`). Now `common.h` only keeps the things that multiple programs actually need to share to talk to each other. That means shared sizes like `TYPE_HEADER_SIZE` (12), `BODY_PAYLOAD_SIZE` (50), `MAX_ORIGIN_DEST` (16, because we have 15 chars limit plus 1 for `\0`), the `CENTRAL_PIPE` environment variable name (`ENV_CENTRAL_PIPE` in the header), and all the IPC message structs.

Then `central.h` includes `common.h` and defines the defaults that only `central` cares about, like `DEFAULT_ESTAFETAS` (10), `MAX_ESTAFETAS` (20), `DEFAULT_WINDOW` (30), `MAX_PENDING_REQ` (30), `DEFAULT_BINDIR` (`"."`), and `LOCK_FILE` (`"./central.lock"`). It also holds `central`'s internal tracking structs, which are `estafeta_t`, `request_t` (with `enum Status` matching the five states from the assignment diagram), and the main `central_state_t` struct. For the rider program, the assignment says `estafeta` keeps no state of its own about requests and does not validate rules. So in `estafeta.h` I only put `estafeta_settings_t` to hold its connection settings and file descriptors (`name`, `centralPipeName`, the two dedicated pipe names, and `centralFd`, `inPipeFd`, `outPipeFd`). Lastly, `gerador.h` just defines `DEFAULT_INTMIN` (2), `DEFAULT_INTMAX` (10), and `gerador_settings_t` for the generator's ID, interval settings, and pipe name.

## 2. IPC Message Protocol Design

Section 4.5 says that using a single message format for all messages on the named pipes is not acceptable, and suggests starting every message with a 12-character array to tell the message types apart. In the beginning, I only had the two structs mentioned directly in the text, which were `msg_gerador_t` for `"pedido"` and `msg_registro_estafeta_t` for `"RegistoEst"`. When I thought more about how Phase 2 will work, especially since `estafeta` has no state of its own, it became obvious that we need separate structs for broadcasting orders, accepting them, sending rider commands, and getting replies back from `central`.

The plan for reading messages in Phase 2 is doing it in two parts. First, the receiver reads `sizeof(msg_header_t)` (the 12 bytes of `char type[12]`) to see what kind of message just arrived, and then based on that string it does a second read for the rest of the struct payload (`sizeof(specific_struct) - 12`). Writing is easier because the sender just writes the whole struct in one go. That only works if every message really does start with the same 12-byte field at offset 0, so `char type[TYPE_HEADER_SIZE]` is the first member of all of them and nothing is ever declared in front of it:

```c
// msg reading is gonna be in two parts: reading the header and then reading the rest based on the type
// this way writing is simply just sending the structured msg
typedef struct {
    char type[TYPE_HEADER_SIZE];
} msg_header_t;

// [comms] gerador -> central - creation of new request/order by gerador (generator) to central pipe of central
typedef struct {
    char type[TYPE_HEADER_SIZE]; // "pedido" = MSG_TYPE_NEW_ORDER
    char body[BODY_PAYLOAD_SIZE];
} msg_gerador_t;

...

// [comms] central -> estafeta - announcement/broadcast
typedef struct {
    char type[TYPE_HEADER_SIZE]; // "anuncio" = MSG_TYPE_ANNOUNCEMENT
    int request_id;
    char origin[MAX_ORIGIN_DEST];
    char destination[MAX_ORIGIN_DEST];
    double weight;
    double price;
    int time_left;
} msg_anuncio_t;
```

Which means the read has to happen in that order too, because before the header arrives there is no way of knowing which struct is coming:

```c
// msg identification
msg_header_t header;
read(fd, header.type, sizeof(header.type));

// check which header it is and read the rest of the appropriate msg structure
if (strcmp(header.type, MSG_TYPE_ANNOUNCEMENT) == 0) {
    msg_anuncio_t msg;
    memcpy(msg.type, header.type, TYPE_HEADER_SIZE);
    read(fd, (char *)&msg + TYPE_HEADER_SIZE, sizeof(msg) - TYPE_HEADER_SIZE);
}
```

For communication going into `CENTRAL_PIPE`, there are two structs. The first one is `msg_gerador_t` with type `"pedido"` and `char body[50]`, which is the mandatory struct from the assignment carrying `<id> <origin> <destination> <weight>` as a space-separated string. The second one is `msg_registro_estafeta_t` with type `"RegistoEst"`, which a new rider sends when logging in. Its payload has `estafeta_id`, `name[30]`, and the two FIFO names (`pipeCentraltoEstafeta` and `pipeEstafetatoCentral`) so `central` knows which dedicated pipes to open for that rider.

Once a rider is registered, communication moves to those two dedicated pipes. When `central` announces a request to free riders on `pipeCentraltoEstafeta`, it sends `msg_anuncio_t` (type `"anuncio"`), which carries `request_id`, `origin`, `destination`, `weight`, `price`, and `time_left`. On the other pipe (`pipeEstafetatoCentral`), if the rider types `accept <id>`, `estafeta` sends `msg_accept_t` (type `"aceitar"`), where the payload is just `int request_id` since `central` already knows which rider owns that dedicated pipe. If the rider types a command without parameters (`delivered`, `status`, `earnings`, or `quit`), `estafeta` sends `msg_cmd_estafeta_t` (type `"comando"`) containing `enum EstCmd command` and `int estafeta_id`. Finally, to reply to any command or to warn riders on shutdown, `central` sends `msg_resposta_t` (type `"resposta"`), which has an `int success` flag and `char message[256]` with the text that `estafeta` prints to the terminal.

## 3. Technical Decisions and Progression of Implementation

Writing `central.c` took quite a few tries to get all the Unix calls and edge cases working properly without crashes or zombie processes.

`isAlreadyRunning()` was one of the first things I wrote and it is not that complicated on its own. It uses a lock file (`./central.lock`) created via `open()` with `O_WRONLY | O_CREAT | O_EXCL`. Because `O_CREAT | O_EXCL` is atomic in the kernel, if the file is already there, `open()` fails with `errno == EEXIST`. When that happens, the second instance prints an error and returns `1` directly from `main()` instead of calling `cleanupAndExit()`, so it doesn't delete the first instance's lock file. The real instance writes its PID into the lock file and only calls `unlink(LOCK_FILE)` when it shuts down.

Loading the operating parameters ended up split into three functions, mainly so that the override order is clear just from reading `main()`. First `initializeState()` sets the defaults and zeroes all the stats counters. Next `enrichStateWithEnv()` reads `CENTRAL_PIPE` (exiting if it doesn't exist or is empty), `BINDIR`, `MAXESTAFETAS`, and `PRAZOACEITA`. After that, `enrichStateWithCmdLineArgs()` checks the `-p` and `-m` command line flags and overwrites the values from the environment variables. To check that numbers in environment variables and CLI arguments are actually valid positive integers, I wrote `validateAndConvertTxtToPosNum()` using `strtol()`. Checking `*endptr != '\0' || *output <= 0` lets me catch non-positive numbers and also strings with letters stuck to the end like `"10abc"`.

`tarifadorSetup()` was the most difficult part, mostly because it took me some time to properly understand `dup2`, the correct order of its two arguments and its use with `fork` and `exec` (man pages & Stack Overflow proved useful: [link](https://stackoverflow.com/questions/33884291/pipes-dup2-and-exec)). I wasn't sure if we needed four pipes or two pipes for two-way communication, before realizing that one `int fd[2]` array is already one unidirectional pipe with a read end `[0]` and write end `[1]`. So we just need `pipeToTarif[2]` going from `central` to `tarifador`, and `pipeFromTarif[2]` coming back. In my first try at writing the child process after `fork()`, I mixed up the order of arguments in `dup2()` and wrote `dup2(STDIN_FILENO, pipeToTarif[0])`. That was backwards because `dup2(oldfd, newfd)` makes the second descriptor point to the first one, so I changed it to `dup2(pipeToTarif[0], STDIN_FILENO)` and `dup2(pipeFromTarif[1], STDOUT_FILENO)` to redirect `tarifador`'s standard input and output to the pipes. Then the child closes all four original pipe descriptors before running `execl()` to launch `tarifador`, while the parent closes the two ends it doesn't use (`pipeToTarif[0]` and `pipeFromTarif[1]`) and saves `toTarifFd`, `fromTarifFd`, and `tarifPid` inside `state`.

The console commands extraction was probably the second most difficult part because of all the different edge cases regarding the input. `fgets()` was used to read the whole line at once and then the output gets parsed with `sscanf()`. At first the `request` command had `sscanf(lineBuf, "%31s %31s %d", origin, destination, weight)`, which failed, because I thought the earlier `sscanf` that read the command name had already consumed the word `"request"` from `lineBuf`, so my second `sscanf` read `"request"` into `origin`. However `sscanf` always starts reading `lineBuf` from offset `0` every time (as opposed to `scanf` which shifts its inside offset), so I just added a `cmd` buffer at the start of the format string, which fixed it. To also reject commands when the user types extra garbage parameters at the end, I added a dummy `char garbage[32]` buffer and checked that `sscanf(lineBuf, "%31s %31s %31s %f %31s", cmd, origin, destination, &weight, garbage)` returns 4 (not 5 which would mean garbage ending was collected). I also check that `weight > 0` and that `origin` and `destination` are at most 15 characters. After writing the request to `state.toTarifFd`, `central` reads the answer from `state.fromTarifFd` using `read()`, puts `\0` at `toRead[bytesRead]` and parses the distance and price. For commands that take no arguments (`stats`, `shutdown`, `requests`, `couriers`), I made a helper `validateNoArgCmd(lineBuf)` that checks `sscanf(lineBuf, "%31s %31s", command, garbage) != 1` so extra arguments print an error instead of being ignored.

Signal handling proved a bit problematic as well, because in the beginning it called `cleanupAndExit(0)` in the `handleSignal()` function, which meant it ended the program before it closed the pipe and waited for `tarifador` child process to finish, creating an orphan/zombie in the process. Once I changed `handleSignal()` to just set `keepRunning = 0` instead of exiting directly, I noticed `Ctrl+C` still wouldn't break out of `fgets()` right away because `signal()` restarts interrupted reads by default. Switching to `sigaction()` with `sa_flags = 0` stops `fgets()` from restarting, so it returns `NULL` with `EINTR` error in `errno`. The main loop ends immediately, and so the cleanup at the bottom of main() finally runs.

During that shutdown sequence, `central` first calls `close(state.toTarifFd)` and `close(sate.fromTarifFd)`. Because the child process already closed its own copy of `pipeToTarif[1]` before `execl()`, closing `state.toTarifFd` in `central` drops the kernel's writer reference count on that pipe to zero, so `tarifador` gets `EOF` on its `stdin` and exits its loop naturally. Then `central` calls `waitpid(state.tarifPid, NULL, 0)` to reap the dead child process so there is no zombie left behind.

## 4. Authorship & Work Distribution

I declare that I am the sole author of the code and of this report submitted for the ENTREGA-SO Intermediate Checkpoint. Since I am working solo on this project, my contribution across all parts of the work (header design, `central` implementation, `tarifador` pipe communication, signal handling, `Makefile`, testing, and writing this report) is 100%.

## 5. Use of AI Tools

I used an AI assistant (Gemini) for three things in this checkpoint: writing tests to check my code, reviewing code I've written and correcting/improving the English, the structure and the styling of this report. I wrote the code itself.

The tests were where the assistant helped most, because writing testing shell scripts is not my strong suit. I described what I wanted to test on a running central and had that turned into a script. That script is not part of the delivery and is not in the archive; I only used it while developing.

The review pass is how the signal handling problem was found. My version used `signal()` and called `cleanupAndExit(0)` inside `handleSignal()`, and it looked correct to me because pressing Ctrl+C did stop the program. The review pointed out that `exit()` there skips the closing and the `waitpid()` at the end of `main()`, and that `signal()` on Linux sets `SA_RESTART`, so `fgets()` would be restarted instead of failing with `EINTR` and the loop would never see `keepRunning` change. I made the change to `sigaction()` with `sa_flags = 0` myself, and the explanation in section 3 is my own.

For the report I decided what each section says based on the assignment description, and the assistant helped with the order and contents of the sections, with the English (since I am writing in a second language) and the styling (like code snippets). No part of `central.c` was generated as a whole: the functions, the header split, the message structs, the parameter handling and the command parsing are mine, and no features were added by the assistant. I used Gemini between early November and 14 November 2026.

## Annex A: Prompts Used

Testing and code review:

- "check all the files in my semestral folder to check if it completes the checkpoint requirements"
- "lets create a separate file that would be full of rigorous tests to make sure we got all edge cases"
- "enhance the testing script with harder tests please"
- "why fgets doesnt return after the signal handler sets volatile sig_atomic_t flag?"
- "can i call close(state.fromTarifFd) before waitpid?"
- "how do i check from a shell script that no zombie or orphan child is left after ctrl+c?"

Report:

- "how should i structure this checkpoint report regarding this assignment?"
- "here is my report for the checkpoint, does it cover everything in the checkpoint list and whats missing"
- "review the report once more. Be direct

