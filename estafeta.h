#ifndef ESTAFETA_H
#define ESTAFETA_H

#include <pthread.h>

#include "common.h"

#define ESTAFETA_NAME_SIZE 30
#define PIPE_PREFIX "estafeta_" // for later pipe comm

// settings only, no state
typedef struct {
    char name[ESTAFETA_NAME_SIZE]; // cannot be duplicities
    char centralPipeName[CENTRAL_PIPE_NAME_SIZE];
    char pipeCentraltoEstafeta[PIPE_NAME_SIZE];
    char pipeEstafetatoCentral[PIPE_NAME_SIZE];
    int centralFd; // central pipe
    int inPipeFd; //pipeCentraltoEstafeta (read)
    int outPipeFd; // pipeEstafetatoCentral (write)
} estafeta_settings_t;

// runtime state shared by main and the reader thread
typedef struct {
    estafeta_settings_t settings;

    // threads
    pthread_mutex_t lock; // protects the two flags below
    int stopping; // main -> reader: we are leaving, the coming EOF is expected (not the central dying)
    int centralGone; // reader -> main: central terminated, leave
    pthread_t mainTid, readerTid; // for waking each other up with SIGUSR1
} estafeta_state_t;

#endif /* ESTAFETA_H */
