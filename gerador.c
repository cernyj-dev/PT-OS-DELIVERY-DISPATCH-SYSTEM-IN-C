#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <stdbool.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <time.h>
#include <limits.h>

#include "gerador.h"
#include "common.h"

volatile sig_atomic_t keepRunning = 1;

// places of the delivery area
const char* PLACES[] = {
    "isec", "celas", "solum", "portagem", "estadio",
    "alma_shopping", "loja_cidadao", "rua_do_brasil", "parque_manuel",
    "talho_central", "av_dias_silva", "farmacia_lopes", "restaurante_ze",
    "terminal_norte", "praca_republica", "hospital_covoes", "pastelaria_ritz"
};
#define PLACES_COUNT ((int)(sizeof(PLACES) / sizeof(PLACES[0])))

void handleSignal(int sig) {
    (void)sig;
    keepRunning = 0;
}

void setupSignalHandlers() {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handleSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    signal(SIGPIPE, SIG_IGN);

    if(sigaction(SIGTERM, &sa, NULL) < 0) {
        perror("sigaction SIGTERM failed");
        exit(1);
    }
}

// whole positive number in 1..max, nothing else on the string
bool validateAndConvertTxtToPosNum(const char* txt, int max, int* output) {
    char* endptr;
    *output = (int) strtol(txt, &endptr, 10);
    if(*endptr != '\0' || *output <= 0 || *output > max){
        return false;
    }
    return true;
}

// reads one interval env variable: not set (or empty) -> default, set -> must be a positive whole number
int readIntervalEnv(const char* envName, int defaultValue) {
    char* txt = getenv(envName);
    if(txt == NULL || txt[0] == '\0') {
        return defaultValue;
    }
    int output;
    if(!validateAndConvertTxtToPosNum(txt, INT_MAX, &output)) {
        printf("[Error]: %s must be a positive whole number of seconds (got \"%s\"). Exiting...\n", envName, txt);
        exit(1);
    }
    return output;
}

void initializeState(gerador_settings_t* state, int myId){
    state->my_id = myId;

    char* centralPipe = getenv(ENV_CENTRAL_PIPE);
    if(centralPipe == NULL || centralPipe[0] == '\0') {
        printf("[Error]: CENTRAL_PIPE environment variable either doesnt exist or is empty. Exiting...\n");
        exit(1);
    }
    strncpy(state->centralPipeName, centralPipe, CENTRAL_PIPE_NAME_SIZE - 1);

    state->intmin = readIntervalEnv(ENV_INTMIN, DEFAULT_INTMIN);
    state->intmax = readIntervalEnv(ENV_INTMAX, DEFAULT_INTMAX);
    if(state->intmin > state->intmax) {
        printf("[Error]: INTMIN (%d) cannot be greater than INTMAX (%d). Exiting...\n", state->intmin, state->intmax);
        exit(1);
    }
}

int openCentral(gerador_settings_t* state) {
    int centralFd;
    centralFd = open(state->centralPipeName, O_WRONLY | O_NONBLOCK);
    if(centralFd < 0) {
        // ENOENT = no pipe, ENXIO = pipe exists but nobody reads it
        if(errno == ENOENT || errno == ENXIO) {
            printf("[Error]: Central is not running. Exiting...\n");
        }
        else {
            perror("[Error]: Opening central pipe failed");
        }
        exit(1);
    }
    // back to normal blocking writes - opened initially on non-blocking to return right away if it didnt exist
    int flags = fcntl(centralFd, F_GETFL);
    fcntl(centralFd, F_SETFL, flags & ~O_NONBLOCK);

    return centralFd;
}

int main(int argc, char* argv[]) {
    if(argc != 2) {
        printf("[Error] Incorrect number of parameters. Use: gerador <id>\n");
        return 1;
    }
    int myId;
    if(!validateAndConvertTxtToPosNum(argv[1], MAX_GERADOR_ID, &myId)){
        printf("[Error] Incorrect id. Use: gerador <id> (where id is a whole number from 1 to %d)\n", MAX_GERADOR_ID);
        return 1;
    }
    gerador_settings_t state = {0};
    initializeState(&state, myId);
    int centralFd = openCentral(&state);

    // start child process -> the background setting
    pid_t p = fork();
    // error
    if(p < 0) {
        perror("fork fail");
        return 1;
    }
    // child
    else if(p == 0) {
        setupSignalHandlers();
        // seed once: nanoseconds + pid - testing proved nanoseconds arent enough
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        srand(now.tv_nsec ^ getpid());

        int n = 1;
        while(keepRunning) {
            sleep(state.intmin + rand()%(state.intmax - state.intmin + 1));
            if(!keepRunning) {
                break;
            }

            // random origin, and a destination that is never the same place
            int originIdx = rand() % PLACES_COUNT;
            int destinationIdx = rand() % (PLACES_COUNT - 1);
            if(destinationIdx >= originIdx) {
                destinationIdx++;
            }
            char origin[MAX_ORIGIN_DEST];
            char destination[MAX_ORIGIN_DEST];
            snprintf(origin, sizeof(origin), "%s", PLACES[originIdx]);
            snprintf(destination, sizeof(destination), "%s", PLACES[destinationIdx]);

            double weight = (double)(rand()%199 + 1) / 10;

            msg_gerador_t msg = {0};
            snprintf(msg.type, TYPE_HEADER_SIZE, "%s", MSG_TYPE_NEW_ORDER);
            snprintf(msg.body, sizeof(msg.body), "%d %s %s %.1f", myId*1000 + n, origin, destination, weight);

            // one write per request -> atomic (62 bytes < PIPE_BUF) even with several geradores
            if(write(centralFd, &msg, sizeof(msg)) != sizeof(msg)){
                // EPIPE = no reader on the central pipe anymore -> central terminated
                if(errno == EPIPE){
                    printf("gerador %d: central terminated. Exiting...\n", myId);
                }
                else {
                    perror("[Error]: Sending request to central failed");
                }
                break;
            }
            printf("msg sent: \"%s\"\n", msg.body);
            n++;
        }

        close(centralFd);
        exit(0);


    }
    // parent
    else {
        printf("gerador %d running in the background, pid %d (interval %d-%ds)\n", myId, p, state.intmin, state.intmax);
        exit(0);
    }
    
}