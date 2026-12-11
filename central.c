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
#include <limits.h>

#include "central.h"
#include "common.h"

volatile sig_atomic_t keepRunning = 1;

void cleanupAndExit(int sig, central_state_t* state) {
    // const char* msg = "\ncleanupAndExit executed\n";
    // write(STDOUT_FILENO, msg, strlen(msg));
    
    // unlink (therefore delete after end of this process) our link file so future runs can run
    unlink(LOCK_FILE);

    if(state->centralPipeCreated) {
        unlink(state->centralPipeName);
    }

    exit(sig);
}

void handleSignal(int sig) {
    // const char* msg = "\nhandleSignal executed";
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
    char* centralPipe = getenv(ENV_CENTRAL_PIPE);
    if(centralPipe == NULL || strlen(centralPipe) == 0) {
        printf("[Error]: CENTRAL_PIPE environment variable either doesnt exist or is empty. Exiting...\n");
        cleanupAndExit(1, state);
    }
    snprintf(state->centralPipeName, sizeof(state->centralPipeName), "%s", centralPipe);

    char* bindir = getenv(ENV_BINDIR);
    if(bindir != NULL && strlen(bindir) > 0) {
        snprintf(state->bindir, sizeof(state->bindir), "%s", bindir);
    }

    char* maxEstafetas = getenv(ENV_MAXESTAFETAS);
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

    char* window = getenv(ENV_PRAZOACEITA);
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


// === THREADS ===
// reads the shutdown flag under the lock, inspired by lab6 Ex1/Ex4 pattern
bool shouldStop(central_state_t* state) {
    pthread_mutex_lock(&state->lock);
    int stop = state->shuttingDown;
    pthread_mutex_unlock(&state->lock);
    return stop;
}

bool priceRequest(central_state_t* state, char* origin, char* destination, double* weight, double* distance, double* price) {
    pthread_mutex_lock(&state->tarifLock);
    
    char toSend[128];
    snprintf(toSend, sizeof(toSend), "%s %s %f\n", origin, destination, *weight);

    if(write(state->toTarifFd, toSend, strlen(toSend)) < 0) {
        printf("Writing to tarifador pipe failed\n");
        kill(getpid(), SIGTERM); // dead tarifador -> let main thread know (as worker threads have SIGTERM blocked)
        pthread_mutex_unlock(&state->tarifLock);
        return false;
    }

    // read the response and capture number of bytes read for manual null termination
    char toRead[256];
    ssize_t bytesRead = read(state->fromTarifFd, toRead, sizeof(toRead) - 1);
    if(bytesRead <= 0) {
        printf("Reading from tarifador pipe failed\n");
        kill(getpid(), SIGTERM);
        pthread_mutex_unlock(&state->tarifLock);
        return false;
    }
    toRead[bytesRead] = '\0';

    if(sscanf(toRead, "%lf %lf", distance, price) != 2) {
        printf("Tarifador returned the wrong number of results (not 2)\n");
        pthread_mutex_unlock(&state->tarifLock);
        return false;
    }

    pthread_mutex_unlock(&state->tarifLock);
    return true;
}

// announce all unassigned, in use and without past deadline requests to one specific courier. 
// called with state.lock held
void announceAllReqToCour(central_state_t* state, int courierIdx) {
    msg_anuncio_t msg = {0};

    for(int i = 0; i < MAX_ESTAFETAS + MAX_UNASSIGNED; i++) {
        request_t* request = &state->requests[i];
        // if unassigned & inUse & unexpired (meaning no assigned request)
        if(request->status == UNASSIGNED && request->inUse == 1 && request->deadline > time(NULL)) {
            int reqIdx = i;
            strncpy(msg.type, MSG_TYPE_ANNOUNCEMENT, TYPE_HEADER_SIZE); 
            memcpy(msg.origin, state->requests[reqIdx].origin, MAX_ORIGIN_DEST);
            memcpy(msg.destination, state->requests[reqIdx].destination, MAX_ORIGIN_DEST);
            msg.weight = state->requests[reqIdx].weight;
            msg.price = state->requests[reqIdx].price;
            msg.requestId = state->requests[reqIdx].requestId;
            msg.timeLeft = state->requests[reqIdx].deadline - time(NULL);

            write(state->couriers[courierIdx].toCourierFd, &msg, sizeof(msg));
        }
    }
}

// announce one requests to all active and free couriers 
// called with state.lock held
void announceReqToFreeCouriers(central_state_t* state, int reqIdx){
    msg_anuncio_t msg = {0};

    strncpy(msg.type, MSG_TYPE_ANNOUNCEMENT, TYPE_HEADER_SIZE); 
    memcpy(msg.origin, state->requests[reqIdx].origin, MAX_ORIGIN_DEST);
    memcpy(msg.destination, state->requests[reqIdx].destination, MAX_ORIGIN_DEST);
    msg.weight = state->requests[reqIdx].weight;
    msg.price = state->requests[reqIdx].price;
    msg.requestId = state->requests[reqIdx].requestId;
    msg.timeLeft = state->requests[reqIdx].deadline - time(NULL);

    for(int i = 0; i < MAX_ESTAFETAS; i++) {
        estafeta_t* courier = &state->couriers[i];
        // if active & free (meaning no assigned request)
        if(courier->isActive == 1 && courier->busyReqIdx == -1) {
            write(courier->toCourierFd, &msg, sizeof(msg));
        }
    }
}

// called by the central pipe reader for every "pedido" message
void handleNewOrder(central_state_t* state, msg_gerador_t* message) {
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
        printf("[Error]: Request %d from gerador discarded. Field validation error\n", id);
        return;
    }
    double distance, price;
    if(!priceRequest(state, origin, destination, &weight, &distance, &price)) {
        printf("[Error]: Request %d from gerador discarded. Price request error\n", id);
        return;
    }


    pthread_mutex_lock(&state->lock);
    int counter = 0;
    int flag = 0; // 0 if under, 1 if equal or over
    int firstFreeSlot = -1;
    for(int i = 0; i < MAX_ESTAFETAS + MAX_UNASSIGNED; i++) {
        if(state->requests[i].inUse == 1 && state->requests[i].status == UNASSIGNED){
            counter++;
        }
        else if(state->requests[i].inUse == 0 && firstFreeSlot == -1) {
            firstFreeSlot = i;
        }
        if(counter >= MAX_UNASSIGNED) {
            flag = 1;
        }
    }
    
    if(flag == 1) {
        printf("Request %d discarded: %s -> %s, %.1f kg | Number of unassigned requests has been exceeded (%d/%d)\n", id, origin, destination, weight, counter, MAX_UNASSIGNED);
        pthread_mutex_unlock(&state->lock);
        return;
    }

    state->requests[firstFreeSlot].inUse = 1;
    state->requests[firstFreeSlot].status = UNASSIGNED;
    state->requests[firstFreeSlot].deadline = time(NULL) + state->acceptanceWindow;
    state->requests[firstFreeSlot].courierIdx = -1;
    state->requests[firstFreeSlot].requestId = id;
    state->requests[firstFreeSlot].weight = weight;
    state->requests[firstFreeSlot].price = price;
    state->requests[firstFreeSlot].timestamp = time(NULL);
    memcpy(state->requests[firstFreeSlot].origin, origin,  MAX_ORIGIN_DEST);
    memcpy(state->requests[firstFreeSlot].destination, destination, MAX_ORIGIN_DEST);
    

    state->totalReceived++;
    
    printf("Request %d received: %s -> %s, %.1f kg | calculated price: %f & distance: %f\n", id, origin, destination, weight, price, distance);

    announceReqToFreeCouriers(state, firstFreeSlot);

    pthread_cond_signal(&state->windowCond);

    pthread_mutex_unlock(&state->lock);    
}

void handleAccept(central_state_t* state, int courierIdx, int requestId){

}

void *courierThread(void* arg){
    courier_arg_t* pkg = (courier_arg_t*) arg;
    central_state_t* state = pkg->state;
    char c2e[PIPE_NAME_SIZE];
    char e2c[PIPE_NAME_SIZE];
    strncpy(c2e, pkg->c2e, PIPE_NAME_SIZE);

    estafeta_t* courier = NULL;
    

    int slotIdx = pkg->slotIdx;
    free(pkg);

    if(slotIdx >= 0) {
        pthread_mutex_lock(&state->lock);
        state->couriers[slotIdx].threadTid = pthread_self();
        courier = &state->couriers[slotIdx];
        strncpy(e2c, state->couriers[slotIdx].pipeEstafetatoCentral, PIPE_NAME_SIZE);
        pthread_mutex_unlock(&state->lock);
    }

    int c2eFd = -1, e2cFd = -1;
    int ok = 1;

    c2eFd = open(c2e, O_WRONLY); 
    if(c2eFd < 0) ok = 0;

    msg_resposta_t response = {0};
    strncpy(response.type, MSG_TYPE_RESPONSE, TYPE_HEADER_SIZE);
    
    // rejection path
    if(ok && slotIdx < 0){
        ok = 0;
        response.code = RESP_REJECTED;
        switch (slotIdx) {
            case REG_REJ_SHUTDOWN:
                snprintf(response.message, sizeof(response.message), "Registration rejected: system shutting down.");
                break;  
            case REG_REJ_MAX_CAP:
                snprintf(response.message, sizeof(response.message), "Registration rejected: maximum capacity");
                break;
            case REG_REJ_DUPLICATE:
                snprintf(response.message, sizeof(response.message), "Registration rejected: name already in use.");
                break;
        }
        write(c2eFd, &response, sizeof(response));
    }
    // acceptance path
    else if (ok){
        response.code = RESP_OK;
        if(write(c2eFd, &response, sizeof(response)) != sizeof(response)) ok = 0;

        if(ok) e2cFd = open(e2c, O_RDONLY);
        if (e2cFd < 0) ok = 0;
    }
    // acceptance path after write succeeds
    if(ok) {
        pthread_mutex_lock(&state->lock);
        courier->fromCourierFd = e2cFd; 
        courier->toCourierFd = c2eFd;
        announceAllReqToCour(state, slotIdx);
        printf("courier \"%s\" registered\n", courier->name);
        pthread_mutex_unlock(&state->lock);

        // read loop of designated estafeta process
        while(!shouldStop(state)){
            msg_header_t header;
            ssize_t bytesRead = read(e2cFd, &header, sizeof(header));
            // EOF returned -> kernel closed pipe from writers end - no estafeta anymore -> death
            if (bytesRead == 0) {
                printf("courier \"%s\" disconnected\ny", courier->name);
                break;
            }
            // read error
            else if(bytesRead < 0){
                // interrupt error -> caused by SIGUSR1 -> shutdown
                if(errno == EINTR) continue;
                // something else
                else break;
            }
            if(strncmp(header.type, MSG_TYPE_COMMAND, TYPE_HEADER_SIZE) == 0){
                msg_cmd_estafeta_t cmdMsg;
                memcpy(cmdMsg.type, header.type, TYPE_HEADER_SIZE);

                ssize_t restSize = sizeof(cmdMsg) - TYPE_HEADER_SIZE;
                bytesRead = read(e2cFd, (char*)&cmdMsg + TYPE_HEADER_SIZE, restSize);
                if(bytesRead != restSize){
                    printf("[Error]: Incomplete \"%s\" command on e2c pipe\n", header.type);
                    continue;
                }
            }
            if(strncmp(header.type, MSG_TYPE_RIDER_ACCEPTS, TYPE_HEADER_SIZE) == 0){
                msg_accept_t acceptMsg;
                memcpy(acceptMsg.type, header.type, TYPE_HEADER_SIZE);

                ssize_t restSize = sizeof(acceptMsg) - TYPE_HEADER_SIZE;
                bytesRead = read(e2cFd, (char*)&acceptMsg + TYPE_HEADER_SIZE, restSize);
                if(bytesRead != restSize){
                    printf("[Error]: Incomplete \"%s\" accept on e2c pipe\n", header.type);
                    continue;
                }
            }
            // success
            printf("message \"%s\" from \"%s\"\n", header.type, courier->name);
        }
    }

    // cleanup
    pthread_mutex_lock(&state->lock);
    if(slotIdx >= 0) {
        // take slot out of use -> no other thread writes to an fd about to be closed
        courier->isActive = 0;
        courier->busyReqIdx = -1;
        courier->toCourierFd = -1;
        courier->fromCourierFd = -1;
        unlink(courier->pipeCentraltoEstafeta);
        unlink(courier->pipeEstafetatoCentral);
    }

    if(c2eFd >= 0) close(c2eFd);
    if(e2cFd >= 0) close(e2cFd);

    state->activeCourierThreads--;
    pthread_cond_signal(&state->couriersDoneCond); // main waiting for 0 at shutdown
    pthread_mutex_unlock(&state->lock);

    return NULL;
    
}

void handleRegistration(central_state_t* state, msg_registro_estafeta_t* message) {
    // precaution to have strings null terminated
    message->name[COURIER_MAX_NAME_SIZE - 1] = '\0';
    message->pipeCentraltoEstafeta[PIPE_NAME_SIZE - 1] = '\0';
    message->pipeEstafetatoCentral[PIPE_NAME_SIZE - 1] = '\0';

    pthread_mutex_lock(&state->lock);

    int duplicate = 0;
    int activeCouriersCounter = 0;
    int firstFreeSlot = -1;

    // check for name duplicities
    for(int i = 0; i < MAX_ESTAFETAS; i++) {
        // reject same name couriers
        if(state->couriers[i].isActive == 1){
            activeCouriersCounter++;
            if(strncmp(message->name, state->couriers[i].name, COURIER_MAX_NAME_SIZE) == 0){
                duplicate = 1;
            }
        }
        else if (firstFreeSlot == -1){
            firstFreeSlot = i;
        }
    }
    // error decision
    int slot;
    if(state->shuttingDown) {
        slot = REG_REJ_SHUTDOWN;
        printf("[Error]: Registration of \"%s\" rejected: system shutting down.\n", message->name);
    }
    else if(duplicate) {
        slot = REG_REJ_DUPLICATE;
        printf("[Error]: Registration of \"%s\" rejected: name already in use.\n", message->name);
    }
    else if(activeCouriersCounter >= state->maxEstafetas || firstFreeSlot == -1) {
        slot = REG_REJ_MAX_CAP;
        printf("[Error]: Registration of \"%s\" rejected: maximum capacity (%d/%d).\n", message->name, activeCouriersCounter, state->maxEstafetas);
    }
    // no errors -> reserve
    else {
        slot = firstFreeSlot;
        estafeta_t* courier = &state->couriers[slot];
        courier->id = slot;
        courier->completedCount = 0;
        courier->totalEarned = 0;
        courier->fromCourierFd = -1;
        courier->toCourierFd = -1;
        courier->busyReqIdx = -1;
        courier->isActive = 1;
        memcpy(courier->name, message->name, COURIER_MAX_NAME_SIZE);
        memcpy(courier->pipeCentraltoEstafeta, message->pipeCentraltoEstafeta, PIPE_NAME_SIZE);
        memcpy(courier->pipeEstafetatoCentral, message->pipeEstafetatoCentral, PIPE_NAME_SIZE);
    }
    
    // accepted or rejcted - stil lcount
    state->activeCourierThreads++;
    pthread_mutex_unlock(&state->lock);


    // create the detached worker thread for a courier
    int failed = 0;
    pthread_t courierThreadTid;
    pthread_attr_t attr;
    courier_arg_t* courPkg = NULL;

    int err = pthread_attr_init(&attr);
    if(err != 0) {
        failed = 1;
    }
    else {
        err = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if(err != 0){
            failed = 1;
        }
        else {
            courPkg = malloc(sizeof(courier_arg_t));
            if (courPkg == NULL) {
                failed = 1;
            }
            else {
                courPkg->state = state;
                courPkg->slotIdx = slot;
                memcpy(courPkg->c2e, message->pipeCentraltoEstafeta, PIPE_NAME_SIZE);
                err = pthread_create(&courierThreadTid, &attr, courierThread, courPkg);
                if(err != 0) {
                    failed = 1;
                }
                // success - courPkg now belongs to the courier thread
            }
            
        }
        pthread_attr_destroy(&attr);
    }
    if(failed == 1){
        printf("[Error]: Creating courier thread for \"%s\" failed: %d\n", message->name, err);
        free(courPkg);
        pthread_mutex_lock(&state->lock);
        if(slot >= 0) {
            state->couriers[slot].isActive = 0; // slot release
        }
        state->activeCourierThreads--;
        pthread_cond_signal(&state->couriersDoneCond);
        pthread_mutex_unlock(&state->lock);
    }
}

// worker function that reads central pipe
void* centralPipeReaderThread(void* arg) {
    central_state_t* state = (central_state_t*)arg;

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

// worker function that works as a timer for requests
void *windowTimerThread(void* arg) {
    central_state_t* state = (central_state_t*) arg;
    
    pthread_mutex_lock(&state->lock);
    while(!state->shuttingDown) {
        time_t now = time(NULL);
        time_t soonest = LONG_MAX;

        for(int i = 0; i < MAX_ESTAFETAS + MAX_UNASSIGNED; i++) {
            request_t* req = &state->requests[i]; 
            if(req->status == UNASSIGNED && req->inUse == 1){
                // filter expried
                if(req->deadline <= now) {
                    req->status = EXPIRED;
                    state->totalExpired++;
                    printf("request %d expired\n", req->requestId);
                    req->inUse = 0;
                }
                // from the non-expired, find the soonest deadline
                else if(req->deadline < soonest && req->inUse == 1){
                    soonest = req->deadline;
                }
            }
        }
        // if there arent any unassigned requests at the moment
        if(soonest == LONG_MAX){
            // then wait until smth about a request changes
            pthread_cond_wait(&state->windowCond, &state->lock);
        }

        // if there are some unassigned requests -> soonest found something smaller than LONG_MAX
        else{
            struct timespec ts;
            ts.tv_sec = soonest;
            ts.tv_nsec = 0;
            
            // then wait until either smth about a request changes or the deadline runs out for the soonest request
            pthread_cond_timedwait(&state->windowCond, &state->lock, &ts);
        }
    }
    pthread_mutex_unlock(&state->lock);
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

int main(int argc, char* argv[]) {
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

    returnCode = pthread_create(&state.timerTid, NULL, windowTimerThread, &state);
    if(returnCode != 0){
        printf("[Error]: Creating timer thread failed: %d\n", returnCode);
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

            double distance;
            double price;
            if(!priceRequest(&state, origin, destination, &weight, &distance, &price)){
                continue;
            }
            printf("Calculated distance: %f\nCalculated value in Euros: %f\n", distance, price);
        }

        else if(strcmp(command, "stats") == 0){
            if(validateNoArgCmd(lineBuf)) {
                pthread_mutex_lock(&state.lock);
                printStats(&state);
                pthread_mutex_unlock(&state.lock);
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
                pthread_mutex_lock(&state.lock);
                printf("All requests:\n");
                for(int i = 0; i < MAX_ESTAFETAS + MAX_UNASSIGNED; i++) {
                    request_t* req = &state.requests[i];
                    if(req->inUse == 0) {
                        continue;
                    } 

                    if(req->status == UNASSIGNED) {
                        printf("UNASSIGNED | Idx: %d | Origin: %s | Destination: %s | Value: %f | Time left: %ld\n", req->requestId, req->origin, req->destination, req->price, req->deadline - time(NULL));
                    }

                    else {
                        printf("IN PROGRESS | Idx: %d | Courier: %s | Origin: %s | Destination: %s | Value: %f\n", req->requestId, state.couriers[req->courierIdx].name, req->origin, req->destination, req->price);
                    }
                }
                pthread_mutex_unlock(&state.lock);
            }
            else {
                printf("[Error]: requests command accepts no arguments. Try again\n");
            }
        }

        else if(strcmp(command, "couriers") == 0) {
            if(validateNoArgCmd(lineBuf)) {
                pthread_mutex_lock(&state.lock);
                printf("All courier slots:\n");
                for(int i = 0; i < MAX_ESTAFETAS; i++) {
                    estafeta_t* cr = &state.couriers[i]; 
                    if(!cr->isActive){
                        continue;
                    }
                    if(cr->busyReqIdx == -1) {
                        printf("Idx: %d | Name: %s | Is Active: %d | Completed Count: %d | Total Earned: %f | Free: Yes\n", cr->id, cr->name, cr->isActive, cr->completedCount, cr->totalEarned);
                    }
                    else {
                        printf("Idx: %d | Name: %s | Is Active: %d | Completed Count: %d | Total Earned: %f | Busy with Request ID: %d\n", cr->id, cr->name, cr->isActive, cr->completedCount, cr->totalEarned, state.requests[cr->busyReqIdx].requestId);
                    }
                }
                pthread_mutex_unlock(&state.lock);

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
                pthread_mutex_lock(&state.lock);
                state.acceptanceWindow = output;
                pthread_mutex_unlock(&state.lock);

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
    pthread_join(state.timerTid, NULL);
    close(state.centralPipeFd); // cleanupAndExit unlinks it

    // closing the tarif pipe resulting in tarifador stdin getting an EOF 
    // as there are no write ends anymore
    close(state.toTarifFd);
    close(state.fromTarifFd);

    // wait until tarifador subprocess dies - prevention of creating a zombie process
    // kernel cleanup closes fromTarifFd write end on tarifador side
    while(1){
        int code = waitpid(state.tarifPid, NULL, 0);
        if(!(code == -1 && errno == EINTR)){
            break;
        }
    }

    pthread_mutex_destroy(&state.lock);
    pthread_mutex_destroy(&state.tarifLock);
    pthread_cond_destroy(&state.windowCond);
    pthread_cond_destroy(&state.couriersDoneCond);

    cleanupAndExit(0, &state);
    return 0;
}