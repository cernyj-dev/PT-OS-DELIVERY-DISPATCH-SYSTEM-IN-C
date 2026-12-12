#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <stdbool.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>

#include "estafeta.h"
#include "common.h"

volatile sig_atomic_t keepRunning = 1;

// closes whatever is open, removes own FIFOs and ends the process
void cleanupAndExit(int code, estafeta_state_t* state) {
    if(state->settings.centralFd >= 0) close(state->settings.centralFd);
    if(state->settings.inPipeFd >= 0) close(state->settings.inPipeFd);
    if(state->settings.outPipeFd >= 0) close(state->settings.outPipeFd);

    // the central may have removed them already (ENOENT) -> harmless
    unlink(state->settings.pipeCentraltoEstafeta);
    unlink(state->settings.pipeEstafetatoCentral);

    exit(code);
}

void handleSignal(int sig) {
    (void)sig;
    keepRunning = 0;
}

// its only purpose is to interrupt a blocking call with EINTR - used by main and reader to wake each other up
void wakeUp(int sig) {
    (void)sig;
}

void setupSignalHandlers() {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handleSignal;
    sigemptyset(&sa.sa_mask);
    // no SA_RESTART -> fgets()/open()/read() return EINTR after CTRL+C instead of restarting
    sa.sa_flags = 0;
    signal(SIGPIPE, SIG_IGN); // central gone -> write returns EPIPE instead of killing

    if(sigaction(SIGINT, &sa, NULL) < 0) {
        perror("sigaction SIGINT failed");
        exit(1);
    }

    if(sigaction(SIGTERM, &sa, NULL) < 0) {
        perror("sigaction SIGTERM failed");
        exit(1);
    }

    struct sigaction saWakeUp;
    memset(&saWakeUp, 0, sizeof(saWakeUp));
    saWakeUp.sa_handler = wakeUp;
    sigemptyset(&saWakeUp.sa_mask);
    saWakeUp.sa_flags = 0;
    if(sigaction(SIGUSR1, &saWakeUp, NULL) < 0) {
        perror("sigaction SIGUSR1 failed");
        exit(1);
    }
}

// === VALIDATION ===
bool validateAndConvertTxtToPosNum(const char* txt, int* output) {
    char* endptr;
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

// === FLAGS (shared between main and reader) ===
bool isCentralGone(estafeta_state_t* state) {
    pthread_mutex_lock(&state->lock);
    bool gone = state->centralGone;
    pthread_mutex_unlock(&state->lock);
    return gone;
}

// === SETUP ===
void initializeState(estafeta_state_t* state, char* name) {
    state->settings.centralFd = -1;
    state->settings.inPipeFd = -1;
    state->settings.outPipeFd = -1;

    if(strlen(name) >= ESTAFETA_NAME_SIZE) {
        printf("[Error]: Name can have at most %d characters.\n", ESTAFETA_NAME_SIZE - 1);
        exit(1);
    }
    strncpy(state->settings.name, name, ESTAFETA_NAME_SIZE);

    char* centralPipe = getenv(ENV_CENTRAL_PIPE);
    if(centralPipe == NULL || centralPipe[0] == '\0') {
        printf("[Error]: CENTRAL_PIPE environment variable either doesnt exist or is empty. Exiting...\n");
        exit(1);
    }
    strncpy(state->settings.centralPipeName, centralPipe, CENTRAL_PIPE_NAME_SIZE - 1);

    // pid in the names -> two estafetas never clash, not even with the same (rejected) name
    snprintf(state->settings.pipeCentraltoEstafeta, PIPE_NAME_SIZE, ESTAFETA_PIPE_TEMPLATE_C2E, getpid());
    snprintf(state->settings.pipeEstafetatoCentral, PIPE_NAME_SIZE, ESTAFETA_PIPE_TEMPLATE_E2C, getpid());

    if(pthread_mutex_init(&state->lock, NULL) != 0) {
        printf("[Error]: Mutex init failed\n");
        exit(1);
    }
}

void createOwnPipes(estafeta_state_t* state) {
    if(mkfifo(state->settings.pipeCentraltoEstafeta, 0600) < 0) {
        perror("[Error]: Creating c2e pipe failed");
        exit(1);
    }
    if(mkfifo(state->settings.pipeEstafetatoCentral, 0600) < 0) {
        perror("[Error]: Creating e2c pipe failed");
        unlink(state->settings.pipeCentraltoEstafeta);
        exit(1);
    }
}

// === HANDSHAKE ===
void registerToCentral(estafeta_state_t* state) {
    // O_NONBLOCK -> fails right away instead of blocking if there is no central
    state->settings.centralFd = open(state->settings.centralPipeName, O_WRONLY | O_NONBLOCK);
    if(state->settings.centralFd < 0) {
        // ENOENT = no pipe, ENXIO = pipe exists but nobody reads it
        if(errno == ENOENT || errno == ENXIO) {
            printf("[Error]: Central is not running. Exiting...\n");
        }
        else {
            perror("[Error]: Opening central pipe failed");
        }
        cleanupAndExit(1, state);
    }
    // back to normal blocking writes - opened initially on non-blocking to return right away if it didnt exist
    int flags = fcntl(state->settings.centralFd, F_GETFL);
    fcntl(state->settings.centralFd, F_SETFL, flags & ~O_NONBLOCK);

    // create registration msg while making sure we dont exceed string bounds
    msg_registro_estafeta_t reg = {0};
    strncpy(reg.type, MSG_TYPE_RIDER_REGISTRATION, TYPE_HEADER_SIZE);
    reg.estafeta_pid = getpid();
    strncpy(reg.name, state->settings.name, COURIER_MAX_NAME_SIZE - 1);
    strncpy(reg.pipeCentraltoEstafeta, state->settings.pipeCentraltoEstafeta, PIPE_NAME_SIZE - 1);
    strncpy(reg.pipeEstafetatoCentral, state->settings.pipeEstafetatoCentral, PIPE_NAME_SIZE - 1);

    if(write(state->settings.centralFd, &reg, sizeof(reg)) != sizeof(reg)) {
        perror("[Error]: Sending registration failed");
        cleanupAndExit(1, state);
    }
    // the central pipe is only needed for the registration
    close(state->settings.centralFd);
    state->settings.centralFd = -1;

    // c2e first -> blocks until the courier thread in the central opens it for writing
    state->settings.inPipeFd = open(state->settings.pipeCentraltoEstafeta, O_RDONLY);
    if(state->settings.inPipeFd < 0) {
        // EINTR = ctrl+C while waiting for the central
        if(errno != EINTR) perror("[Error]: Opening c2e pipe failed");
        cleanupAndExit(1, state);
    }

    // first message on c2e is always the answer to the registration
    msg_resposta_t response;
    ssize_t bytesRead = read(state->settings.inPipeFd, &response, sizeof(response));
    // read failure
    if(bytesRead <= 0) {
        printf("[Error]: Central closed the connection during registration. Exiting...\n");
        cleanupAndExit(1, state);
    }
    // rejection
    if(response.code != RESP_OK) {
        response.message[MESSAGE_MAX_SIZE - 1] = '\0';
        printf("%s\n", response.message);
        cleanupAndExit(1, state);
    }

    // e2c second -> blocks until the central opens it for reading
    state->settings.outPipeFd = open(state->settings.pipeEstafetatoCentral, O_WRONLY);
    if(state->settings.outPipeFd < 0) {
        if(errno != EINTR) perror("[Error]: Opening e2c pipe failed");
        cleanupAndExit(1, state);
    }
}

// === COMMS ===
// reads the rest of a message whose header was already read into msg
bool readRest(int fd, void* msg, size_t size) {
    ssize_t bytesRead = read(fd, (char*)msg + TYPE_HEADER_SIZE, size - TYPE_HEADER_SIZE);
    return bytesRead == (ssize_t)(size - TYPE_HEADER_SIZE);
}

// one write per message -> atomic
bool sendToCentral(estafeta_state_t* state, void* msg, size_t size) {
    if(write(state->settings.outPipeFd, msg, size) != (ssize_t)size) {
        // EPIPE -> central gone, the reader thread reports it
        if(errno != EPIPE) perror("[Error]: Sending to central failed");
        return false;
    }
    return true;
}

void sendCommand(estafeta_state_t* state, enum EstCmd command) {
    msg_cmd_estafeta_t msg = {0};
    strncpy(msg.type, MSG_TYPE_COMMAND, TYPE_HEADER_SIZE);
    msg.command = command;
    sendToCentral(state, &msg, sizeof(msg));
}

// worker function that reads c2e: announcements and answers from the central
void* centralReaderThread(void* arg) {
    estafeta_state_t* state = (estafeta_state_t*)arg;
    int inPipefd = state->settings.inPipeFd;
    bool centralEnded = false;

    // runs until EOF: even when we are leaving, the centrals last reply is still in the pipe -> read them all, the central closes c2e after our quit -> EOF
    while(true) {
        msg_header_t hdr;
        ssize_t bytesRead = read(inPipefd, &hdr, sizeof(hdr));
        // EOF -> no writer on c2e anymore -> the central is gone (or done with us after quit)
        if(bytesRead == 0) {
            centralEnded = true;
            break;
        }
        if(bytesRead < 0) {
            // EINTR = a signal arrived, just read again
            if(errno == EINTR) {
                continue;
            }
            perror("[Error]: Reading from central failed");
            centralEnded = true;
            break;
        }

        // announcement of a request
        if(strncmp(hdr.type, MSG_TYPE_ANNOUNCEMENT, TYPE_HEADER_SIZE) == 0) {
            msg_anuncio_t announcement;
            memcpy(&announcement.type, &hdr, sizeof(hdr));
            if(!readRest(inPipefd, &announcement, sizeof(announcement))) {
                printf("[Error]: Incomplete announcement received\n");
                continue;
            }
            printf("New request %d: %s -> %s, %.1f kg | value: %.2f EUR | %d s left to accept\n", announcement.requestId, announcement.origin, announcement.destination, announcement.weight, announcement.price, announcement.timeLeft);
        }
        // answer to a command / shutdown notice
        else if(strncmp(hdr.type, MSG_TYPE_RESPONSE, TYPE_HEADER_SIZE) == 0) {
            msg_resposta_t response;
            memcpy(&response.type, &hdr, sizeof(hdr));
            if(!readRest(inPipefd, &response, sizeof(response))) {
                printf("[Error]: Incomplete response received\n");
                continue;
            }
            response.message[MESSAGE_MAX_SIZE - 1] = '\0';
            printf("Central: %s\n", response.message);
            // central is shutting down -> leave too
            if(response.code == RESP_SHUTDOWN) {
                centralEnded = true;
                break;
            }
        }
        else {
            printf("[Error]: Unknown message type from central\n");
        }
    }

    // ended on our own (not because main asked) -> tell main to leave
    if(centralEnded) {
        pthread_mutex_lock(&state->lock);
        // planned stop? If not, central is terminating -> wake up main with SIGUSR1
        if(!state->stopping) {
            printf("Central terminated. Exiting...\n");
            state->centralGone = 1;
            // main is probably blocked in fgets -> EINTR
            pthread_kill(state->mainTid, SIGUSR1);
        }
        pthread_mutex_unlock(&state->lock);
    }
    return NULL;
}

int main(int argc, char* argv[]) {
    if(argc != 2) {
        printf("[Error]: Usage: %s <name>\n", argv[0]);
        return 1;
    }

    setupSignalHandlers();

    estafeta_state_t state = {0};
    initializeState(&state, argv[1]);
    createOwnPipes(&state);
    registerToCentral(&state);

    printf("Registered as \"%s\". Commands: accept <id> | delivered | status | earnings | quit\n", state.settings.name);

    // block SIGINT/SIGTERM while creating the reader - it inherits the mask, so ctrl+C always goes to main
    sigset_t blockedSigs;
    sigemptyset(&blockedSigs);
    sigaddset(&blockedSigs, SIGINT);
    sigaddset(&blockedSigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &blockedSigs, NULL);

    state.mainTid = pthread_self();
    int returnCode = pthread_create(&state.readerTid, NULL, centralReaderThread, &state);
    if(returnCode != 0) {
        printf("[Error]: Creating reader thread failed: %d\n", returnCode);
        cleanupAndExit(1, &state);
    }

    pthread_sigmask(SIG_UNBLOCK, &blockedSigs, NULL); // main accepts the signals again

    while(keepRunning && !isCentralGone(&state)) {
        char lineBuf[256];
        if(fgets(lineBuf, sizeof(lineBuf), stdin) == NULL) {
            // ctrl+D behaves like quit
            if(feof(stdin)) {
                break;
            }
            // ctrl+C (keepRunning = 0) or SIGUSR1 from the reader (centralGone) -> loop condition decides
            if(errno == EINTR) {
                clearerr(stdin);
                continue;
            }
            perror("fgets error");
            break;
        }
        char command[32];
        // skip empty lines
        if(sscanf(lineBuf, "%31s", command) != 1) {
            continue;
        }

        // accept <id>
        if(strcmp(command, "accept") == 0) {
            char cmd[32];
            char idTxt[32];
            char garbage[32];
            int id;
            if(sscanf(lineBuf, "%31s %31s %31s", cmd, idTxt, garbage) != 2 || !validateAndConvertTxtToPosNum(idTxt, &id)) {
                printf("[Error]: Usage: accept <id> (positive number)\n");
                continue;
            }
            msg_accept_t msg = {0};
            strncpy(msg.type, MSG_TYPE_RIDER_ACCEPTS, TYPE_HEADER_SIZE);
            msg.requestId = id;
            sendToCentral(&state, &msg, sizeof(msg));
        }

        else if(strcmp(command, "delivered") == 0) {
            if(validateNoArgCmd(lineBuf)) sendCommand(&state, CMD_DELIVERED);
            else printf("[Error]: delivered command accepts no arguments. Try again\n");
        }

        else if(strcmp(command, "status") == 0) {
            if(validateNoArgCmd(lineBuf)) sendCommand(&state, CMD_STATUS);
            else printf("[Error]: status command accepts no arguments. Try again\n");
        }

        else if(strcmp(command, "earnings") == 0) {
            if(validateNoArgCmd(lineBuf)) sendCommand(&state, CMD_EARNINGS);
            else printf("[Error]: earnings command accepts no arguments. Try again\n");
        }

        // quit is sent below, the same way as for ctrl+C / ctrl+D
        else if(strcmp(command, "quit") == 0) {
            if(validateNoArgCmd(lineBuf)) break;
            else printf("[Error]: quit command accepts no arguments. Try again\n");
        }

        else {
            printf("[Error]: Unknown command. Commands: accept <id> | delivered | status | earnings | quit\n");
        }
    }

    // === EXIT ===
    // tell the central we are leaving (only if it is still there)
    if(!isCentralGone(&state)) {
        printf("Leaving the system...\n");
        sendCommand(&state, CMD_QUIT);
    }

    // close e2c -> the central sees EOF and closes c2e -> our reader gets EOF too
    close(state.settings.outPipeFd);
    state.settings.outPipeFd = -1;

    // wait for the reader: it prints the last replies and ends on EOF stopping = 1 -> the reader knows the EOF is our own leaving, not the central dying
    pthread_mutex_lock(&state.lock);
    state.stopping = 1;
    pthread_mutex_unlock(&state.lock);
    pthread_join(state.readerTid, NULL);

    pthread_mutex_destroy(&state.lock);

    // close c2e, remove own FIFOs
    cleanupAndExit(0, &state);
}
