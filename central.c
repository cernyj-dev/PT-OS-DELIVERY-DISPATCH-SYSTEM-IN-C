#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <stdbool.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/stat.h>

#include "central.h"
#include "common.h"

volatile sig_atomic_t keepRunning = 1;

void cleanupAndExit(int sig, central_state_t* state) {
    // const char *msg = "\ncleanupAndExit executed\n";
    // write(STDOUT_FILENO, msg, strlen(msg));
    
    // unlink (therefore delete after end of this process) our link file so future runs can run
    unlink(LOCK_FILE);

    if(state->centralPipeCreated) {
        unlink(state->centralPipeName);
    }

    exit(sig);
}

void handleSignal(int sig) {
    // const char *msg = "\nhandleSignal executed";
    // write(STDOUT_FILENO, msg, strlen(msg));

    if(sig == SIGINT || sig == SIGTERM) {
        keepRunning = 0;
    }
    keepRunning = 0;
}

// its only purpose is to interrupt a blocking call with EINTR - used to wake up reader thread
void wakeUp(int sig) {
    (void)sig;
}

void setupSignalHandlers() {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handleSignal;
    sigemptyset(&sa.sa_mask);
    // needed to clear the SA_RESTART flag which would outherwise restart fgets() aftetr CTRL+C interrupt
    sa.sa_flags = 0;
    signal(SIGPIPE, SIG_IGN); // enable graceful shutdown instead of killing the process

    if(sigaction(SIGINT, &sa, NULL) < 0) {
        perror("sigaction SIGINT failed");
        exit(1);
    }

    if(sigaction(SIGTERM, &sa, NULL) < 0) {
        perror("sigaction SIGTERM failed");
        exit(1);
    }

    struct sigaction saWakeUp;
    memset(&saWakeUp, 0, sizeof(sa));
    saWakeUp.sa_handler = wakeUp;
    sigemptyset(&saWakeUp.sa_mask);
    saWakeUp.sa_flags = 0;
    if(sigaction(SIGUSR1, &saWakeUp, NULL) < 0) {
        perror("sigaction SIGUSR1 failed");
        exit(1);
    }
}

// checking based on a lock file
bool isAlreadyRunning() {
    // O_CREAT | O_EXCL -> file creation atomic
    int fd = open(LOCK_FILE, O_WRONLY | O_CREAT | O_EXCL, 0644);
    
    if(fd < 0) {
        // fails with EEXIST if the file exists already
        if(errno == EEXIST) {
            return true;
        }
        // some other error in errno
        perror("Failed to create lock file");
        exit(1);
    }

    // write my own pid to the lock file
    char pid_str[16];
    int len = snprintf(pid_str, sizeof(pid_str), "%d\n", getpid());
    write(fd, pid_str, len);
    close(fd);

    return false;
}

// === VALIDATION ===
bool validateAndConvertTxtToPosNum(const char* txt, int* output) {
    char *endptr;
    *output = (int) strtol(txt, &endptr, 10);
    if(*endptr != '\0' || *output <= 0){
        return false;
    }
    return true;
}

bool validateNoArgCmd(char* lineBuf) {
    char command[32];
    char garbage[32];
    if(sscanf(lineBuf, "%31s %31s", command, garbage) != 1) {
        return false;
    }
    return true;
}

// shared by the keyboard "request" command and the gerador's "pedido" messages,
// so the error messages do not mention either of them
bool validateOrderFields(char* origin, char* destination, double* weight) {
    if(*weight <= 0) {
        printf("[Error]: Weight must be a positive number.\n");
        return false;
    }
    if(strlen(origin) >= MAX_ORIGIN_DEST || strlen(destination) >= MAX_ORIGIN_DEST) {
        printf("[Error]: Origin and destination can have at most %d characters.\n", MAX_ORIGIN_DEST - 1);
        return false;
    }

    return true;
}

bool validateRequest(char* lineBuf, char* cmd, char* origin, char* destination, double* weight, char* garbage){
    if(sscanf(lineBuf, "%31s %31s %31s %lf %31s", cmd, origin, destination, weight, garbage) != 4) {
        printf("[Error]: Incorrect arguments used after Request command.\n Usage: request <origin> <destination> <weight>\n");
        return false;
    }

    return validateOrderFields(origin, destination, weight);
}

// === INITIALIZATION & SETUP ===
void initializeState(central_state_t* state) {
    snprintf(state->bindir, sizeof(state->bindir), "%s", DEFAULT_BINDIR);
    state->maxEstafetas = DEFAULT_ESTAFETAS;
    state->acceptanceWindow = DEFAULT_WINDOW;

    state->centralPipeFd = -1;
    state->fromTarifFd = -1;
    state->toTarifFd = -1;

    for(int i = 0; i < MAX_UNASSIGNED + MAX_ESTAFETAS; i++) {
        state->requests[i].courierIdx = -1;
    }

    for(int i = 0; i < MAX_ESTAFETAS; i++) {
        state->couriers[i].busyReqIdx = -1;
    }
    
    // mutexes & conds init
    int returnCode;
    returnCode = pthread_mutex_init(&state->lock, NULL);
    if(returnCode != 0) {
        printf("Mutex init failed. Code: %d\n", returnCode);
        cleanupAndExit(1, state);
    }

    returnCode = pthread_mutex_init(&state->tarifLock, NULL);
    if(returnCode != 0) {
        printf("Mutex init failed. Code: %d\n", returnCode);
        pthread_mutex_destroy(&state->lock);
        cleanupAndExit(1, state);
    }
    
    returnCode = pthread_cond_init(&state->windowCond, NULL);
    if(returnCode != 0) {
        printf("Cond init failed. Code: %d\n", returnCode);
        pthread_mutex_destroy(&state->lock);
        pthread_mutex_destroy(&state->tarifLock);
        cleanupAndExit(1, state);
    }

    returnCode = pthread_cond_init(&state->couriersDoneCond, NULL);
    if(returnCode != 0) {
        printf("Cond init failed. Code: %d\n", returnCode);
        pthread_cond_destroy(&state->windowCond);
        pthread_mutex_destroy(&state->lock);
        pthread_mutex_destroy(&state->tarifLock);
        cleanupAndExit(1, state);
    }
}

void enrichStateWithEnv(central_state_t* state) {
    char *centralPipe = getenv(ENV_CENTRAL_PIPE);
    if(centralPipe == NULL || strlen(centralPipe) == 0) {
        printf("[Error]: CENTRAL_PIPE environment variable either doesnt exist or is empty. Exiting...\n");
        cleanupAndExit(1, state);
    }
    snprintf(state->centralPipeName, sizeof(state->centralPipeName), "%s", centralPipe);

    char *bindir = getenv(ENV_BINDIR);
    if(bindir != NULL && strlen(bindir) > 0) {
        snprintf(state->bindir, sizeof(state->bindir), "%s", bindir);
    }

    char *maxEstafetas = getenv(ENV_MAXESTAFETAS);
     if(maxEstafetas != NULL) {
        int output = -1;
        if(validateAndConvertTxtToPosNum(maxEstafetas, &output)) {
            state->maxEstafetas = output;
        }
        else {
            printf("[Error]: Wrong value in %s env. var. value: non-number. Exiting...\n", ENV_MAXESTAFETAS);
            cleanupAndExit(1, state);
        }
    }

    char *window = getenv(ENV_PRAZOACEITA);
     if(window != NULL) {
        int output = -1;
        if(validateAndConvertTxtToPosNum(window, &output)) {
            state->acceptanceWindow = output;
        }
        else {
            printf("[Error]: Wrong value in %s env. var. value: non-number. Exiting...\n", ENV_PRAZOACEITA);
            cleanupAndExit(1, state);
        }
    }
}

void enrichStateWithCmdLineArgs(central_state_t* state, int argc, char* argv[]) {
    for(int i = 1; i < argc; i++) {
        if(strcmp(argv[i], "-p") == 0 && i+1 < argc) {
            i++; // shift to its argument
            int output = -1;
            if(validateAndConvertTxtToPosNum(argv[i], &output)) {
                state->acceptanceWindow = output;
            }
            else {
                printf("[Error]: Value after -p could not be converted to a number. Exiting...\n");
                cleanupAndExit(1, state);
            }
        }
        else if(strcmp(argv[i], "-m") == 0 && i+1 < argc) {
            i++; // shift to its argument
            int output = -1;
            if(validateAndConvertTxtToPosNum(argv[i], &output)) {
                state->maxEstafetas = output;
            }
            else {
                printf("[Error]: Value after -m could not be converted to a number. Exiting...\n");
                cleanupAndExit(1, state);
            }
        }

        else {
            printf("[Error]: Unknown argument. Exiting...\n");
            cleanupAndExit(1, state);
        }
    }
}

void createCentralPipe(central_state_t* state) {
    if(mkfifo(state->centralPipeName, 0666) < 0 && errno != EEXIST) {
        perror("mkfifo failed");
        cleanupAndExit(1, state);
    }
    // RDWR so read doesnt return EOF due to writer count being 0 (like if there are no geradors yet)
    int centralFd = open(state->centralPipeName, O_RDWR);
    if(centralFd < 0) {
        perror("open own pipe failed");
        cleanupAndExit(1, state);
    }   
    state->centralPipeFd = centralFd;
    state->centralPipeCreated = 1;
}

void tarifadorSetup(central_state_t* state, int* pipeToTarif, int* pipeFromTarif) {
    if(pipe(pipeToTarif) < 0) {
        printf("Creation of pipeToTarif failed. Exiting...\n");
        cleanupAndExit(1, state);
    }

    if(pipe(pipeFromTarif) < 0) {
        printf("Creation of pipeFromTarif failed. Exiting...\n");
        cleanupAndExit(1, state);
    }

    char bindirPath[BINDIR_MAX_LEN + 64];
    snprintf(bindirPath, sizeof(bindirPath), "%s/tarifador", state->bindir);
    if(access(bindirPath, X_OK) != 0) {
        printf("Tarifador execute access failed on this path: %s\n Exiting...\n", bindirPath);
        cleanupAndExit(1, state);
    }

    pid_t p = fork();
    // error
    if(p < 0) {
        perror("fork fail");
        cleanupAndExit(1, state);
    }
    // child
    else if(p == 0) {
        // redirecting stdin & stdout fds to point to the pipes instead of the terminal 
        dup2(pipeToTarif[0], STDIN_FILENO);
        dup2(pipeFromTarif[1], STDOUT_FILENO);
        
        // close the original pipe file descriptors in the child process
        // ensures the ref count is lowered so when central closes its ends, tarif receives EOF
        close(pipeToTarif[0]);
        close(pipeToTarif[1]);
        close(pipeFromTarif[0]);
        close(pipeFromTarif[1]);

        char tarifPath[300];
        snprintf(tarifPath, sizeof(tarifPath), "%s/tarifador", state->bindir);

        execl(tarifPath, "tarifador", (char*) NULL);

        perror("execl failed");
        _exit(1); // cleanup here doesnt make sense - parent does it

    }
    // parent
    else {
        // central wont use these ends - read end of toTarif and write end of fromTarif
        close(pipeToTarif[0]);
        close(pipeFromTarif[1]);

        // on the other hand we need these
        state->toTarifFd = pipeToTarif[1];
        state->fromTarifFd = pipeFromTarif[0];
        state->tarifPid = p;
    }
}

// called by the central pipe reader for every "pedido" message
void handleNewOrder(central_state_t* state, msg_gerador_t* message) {
    (void)state; // used by steps 2 and 3

    // edge case: body is char[50], copy & terminate with \0 to be sure
    char body[BODY_PAYLOAD_SIZE + 1];
    memcpy(body, message->body, BODY_PAYLOAD_SIZE);
    body[BODY_PAYLOAD_SIZE] = '\0';

    // parse "<id> <origin> <destination> <weight>" and validate it
    int id;
    char origin[32];
    char destination[32];
    double weight;
    char garbage[32];
    if(sscanf(body, "%d %31s %31s %lf %31s", &id, origin, destination, &weight, garbage) != 4 || id <= 0) {
        printf("[Error]: Invalid request from gerador discarded: %s\n", body);
        return;
    }

    if(!validateOrderFields(origin, destination, &weight)) {
        printf("[Error]: Request %d from gerador discarded\n", id);
        return;
    }

    // TODO step 2: priceRequest(...) -> holds tarifLock only, NOT state->lock
    // TODO step 3: lock state->lock, store in a free slot, announce, signal windowCond, unlock
    printf("Request %d received: %s -> %s, %.1f kg\n", id, origin, destination, weight);
}

void handleRegistration(central_state_t* state, msg_registro_estafeta_t* message) {
    (void)state;   // TODO 5.1
    (void)message;
}

// === THREADS ===
// reads the shutdown flag under the lock, inspired by lab6 Ex1/Ex4 pattern
bool shouldStop(central_state_t* state) {
    pthread_mutex_lock(&state->lock);
    int stop = state->shuttingDown;
    pthread_mutex_unlock(&state->lock);
    return stop;
}

// worker function that reads central pipe
void* centralPipeReaderThread(void* arg) {
    central_state_t *state = (central_state_t *)arg;

    while(!shouldStop(state)) {
        // read the header - blocks until a message arrives
        msg_header_t hdr;
        ssize_t readBytes = read(state->centralPipeFd, &hdr, sizeof(hdr));
        if(readBytes < 0) {
            // EINTR = woken up by SIGUSR1 from main: go forth and check shuttingDown
            if(errno == EINTR) {
                continue;
            }
            perror("[Error]: Reading central pipe failed");
            break;
        }

        // pedido
        if(strncmp(hdr.type, MSG_TYPE_NEW_ORDER, TYPE_HEADER_SIZE) == 0) {
            msg_gerador_t gerMsg;
            memcpy(gerMsg.type, hdr.type, TYPE_HEADER_SIZE);

            // read the rest of the message (already in the pipe: it was written in one write)
            ssize_t restSize = sizeof(gerMsg) - TYPE_HEADER_SIZE;
            readBytes = read(state->centralPipeFd, (char*)&gerMsg + TYPE_HEADER_SIZE, restSize);
            if(readBytes != restSize) {
                printf("[Error]: Incomplete \"%s\" message on central pipe\n", MSG_TYPE_NEW_ORDER);
                continue;
            }
            handleNewOrder(state, &gerMsg);
        }

        // registration of a new courier
        else if(strncmp(hdr.type, MSG_TYPE_RIDER_REGISTRATION, TYPE_HEADER_SIZE) == 0) {
            msg_registro_estafeta_t r;
            memcpy(r.type, hdr.type, TYPE_HEADER_SIZE);

            ssize_t restSize = sizeof(r) - TYPE_HEADER_SIZE;
            readBytes = read(state->centralPipeFd, (char*)&r + TYPE_HEADER_SIZE, restSize);
            if(readBytes != restSize) {
                printf("[Error]: Incomplete \"%s\" message on central pipe\n", MSG_TYPE_RIDER_REGISTRATION);
                continue;
            }
            handleRegistration(state, &r);
        }

        else {
            printf("[Error]: Unknown message type on central pipe\n");
        }
    }
    return NULL;
}


// === PRINT ===
void printStats(const central_state_t* state) {
    printf("Statistics:\n");
    printf("Total received: %d\n", state->totalReceived);
    printf("Total assigned: %d\n", state->totalAssigned);
    printf("Total completed: %d\n", state->totalCompleted);
    printf("Total Expired: %d\n", state->totalExpired);
    printf("Total lost: %d\n", state->totalLost);
    printf("Total value completed: %f\n", state->totalValueCompleted);
}

int main(int argc, char *argv[]) {
    setupSignalHandlers();

    if(isAlreadyRunning()) {
        printf("Another central instance is already running. Closing...\n");
        return 1;
    }

    central_state_t state = {0};
    initializeState(&state);
    enrichStateWithEnv(&state);
    enrichStateWithCmdLineArgs(&state, argc, argv);

    printf("Central instance started successfully. Press Ctrl+C to stop.\n");
    printf("Max estafetas: %d\n", state.maxEstafetas);

    createCentralPipe(&state);

    int pipeToTarif[2];
    int pipeFromTarif[2];
    tarifadorSetup(&state, pipeToTarif, pipeFromTarif);

    // block SIGINT/SIGTERM while creating the threads - they inherit the mask, this way SIGINT/SIGTERM gets resolved by main thread, not worker threads
    sigset_t blockedSigs;
    sigemptyset(&blockedSigs);
    sigaddset(&blockedSigs, SIGINT);
    sigaddset(&blockedSigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &blockedSigs, NULL);

    int returnCode = pthread_create(&state.centralPipeReaderTid, NULL, centralPipeReaderThread, &state);
    if(returnCode != 0) {
        printf("[Error]: Creating central pipe reader thread failed: %d\n", returnCode);
        cleanupAndExit(1, &state);
    }

    pthread_sigmask(SIG_UNBLOCK, &blockedSigs, NULL); // main accepts the signals again

    while(keepRunning) {
        char lineBuf[256];
        if(fgets(lineBuf, sizeof(lineBuf), stdin) == NULL) {
            // ctrl+D should just break to still end tarifador and prevent zombie 
            if(feof(stdin)) {
                break;
            }
            // after SIGINT, let the loop loop around bcs keepRunning is already 0
            if(errno == EINTR) {
                continue;
            }
            perror("fgets error");
            cleanupAndExit(1, &state);
        }
        char command[32];
        // skip invalids
        if(sscanf(lineBuf, "%31s", command) != 1) {
            continue;
        }

        // debug cmd req: <origin> <destination> <weight>
        if(strcmp(command, "request") == 0) {
            char cmd[32];
            char origin[32];
            char destination[32];
            double weight;
            char garbage[32];
            
            if(!validateRequest(lineBuf, cmd, origin, destination, &weight, garbage)) {
                continue;
            }

            char toSend[128];
            snprintf(toSend, sizeof(toSend), "%s %s %f\n", origin, destination, weight);

            if(write(state.toTarifFd, toSend, strlen(toSend)) < 0) {
                printf("Writing to tarifador pipe failed\n");
                continue;
            }

            // read the response and capture number of bytes read for manual null termination
            char toRead[256];
            ssize_t bytesRead = read(state.fromTarifFd, toRead, sizeof(toRead) - 1);
            if(bytesRead <= 0) {
                printf("Reading from tarifador pipe failed\n");
                continue;
            }
            toRead[bytesRead] = '\0';
            
            float distance;
            float valueEuros;
            if(sscanf(toRead, "%f %f", &distance, &valueEuros) == 2) {
                printf("Calculated distance: %f\nCalculated value in Euros: %f\n", distance, valueEuros);
                state.totalReceived++;
            }
        }

        else if(strcmp(command, "stats") == 0){
            if(validateNoArgCmd(lineBuf)) {
                printStats(&state);
            }
            else {
                printf("[Error]: stats command accepts no arguments. Try again\n");
            }
        }

        else if(strcmp(command, "shutdown") == 0) {
            if(validateNoArgCmd(lineBuf)) {
                printf("Shutdown command received. Shutting down...\n");
                keepRunning = 0;
            }
            else {
                printf("[Error]: shutdown command accepts no arguments. Try again\n");
            }
            
        }

        else if(strcmp(command, "requests") == 0) {
            if(validateNoArgCmd(lineBuf)) {
                printf("No active requests\n");
            }
            else {
                printf("[Error]: requests command accepts no arguments. Try again\n");
            }
        }

        else if(strcmp(command, "couriers") == 0) {
            if(validateNoArgCmd(lineBuf)) {
                printf("No connected couriers\n");
            }
            else {
                printf("[Error]: couriers command accepts no arguments. Try again\n");
            }
        }
        
        else if(strcmp(command, "window") == 0) {
            char cmd[32];
            char arg[32];
            char garbage[32];

            if(sscanf(lineBuf, "%31s %31s %31s", cmd, arg, garbage) != 2) {
                printf("[Error]: Incorrect arguments used after Window command.\n Usage: Window <n>\n");
                continue;
            }

            int output = -1;
            if(validateAndConvertTxtToPosNum(arg, &output)) {
                state.acceptanceWindow = output;
                printf("Window command processed, acceptance window has been changed to %d seconds\n", output);
            }
            else {
                printf("[Error]: Could not convert to number the argument after the Window command. Try again\n");
                continue;
            }
        }
        else {
            printf("[Error]: Unknown command\n");
        }
    }

    printf("Central shutting down\n");

    pthread_mutex_lock(&state.lock);
    // graceful shutdown of worker threads
    state.shuttingDown = 1;
    pthread_cond_broadcast(&state.windowCond); // for the timer thread
    pthread_mutex_unlock(&state.lock);

    // central pipe worker can be stuck on read -> so send SIGUSR1 signal to wake it up -> interrupt -> checks shuttingDown -> returns
    pthread_kill(state.centralPipeReaderTid, SIGUSR1);
    pthread_join(state.centralPipeReaderTid, NULL);
    close(state.centralPipeFd); // cleanupAndExit unlinks it

    // closing the tarif pipe resulting in tarifador stdin getting an EOF 
    // as there are no write ends anymore
    close(state.toTarifFd);
    close(state.fromTarifFd);

    // wait until tarifador subprocess dies - prevention of creating a zombie process
    // kernel cleanup closes fromTarifFd write end on tarifador side
    waitpid(state.tarifPid, NULL, 0);


    cleanupAndExit(0, &state);
    return 0;
}