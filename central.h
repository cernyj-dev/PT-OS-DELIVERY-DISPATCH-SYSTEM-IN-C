#ifndef CENTRAL_H
#define CENTRAL_H

#include <time.h>
#include <pthread.h>
#include "common.h"

#define DEFAULT_ESTAFETAS 10
#define MAX_ESTAFETAS 20
#define DEFAULT_WINDOW 30
#define MAX_UNASSIGNED 30 // request arriving when > 30 -> discarded with a record on the administrators terminal
#define DEFAULT_BINDIR "."
#define LOCK_FILE "./central.lock" // to ensure no two centrals running at the same time

#define ENV_MAXESTAFETAS "MAXESTAFETAS"
#define ENV_PRAZOACEITA "PRAZOACEITA"
#define ENV_BINDIR "BINDIR"
#define BINDIR_MAX_LEN 256

#define REG_REJ_DUPLICATE (-1)
#define REG_REJ_MAX_CAP (-2)
#define REG_REJ_SHUTDOWN (-3)


// estafeta struct to track its properties, including the name, pipes and status
typedef struct {
    int id;
    char name[COURIER_MAX_NAME_SIZE];
    char pipeCentraltoEstafeta[PIPE_NAME_SIZE];
    char pipeEstafetatoCentral[PIPE_NAME_SIZE];
    int isActive;
    int completedCount;
    double totalEarned;

    int toCourierFd; // write end of c2e
    int fromCourierFd; // read end of e2c
    int busyReqIdx; // request idx, -1 = free 
    pthread_t threadTid;
} estafeta_t;

// status enum for request_t
enum Status {
    UNASSIGNED,
    IN_PROGRESS,
    COMPLETED,
    EXPIRED,
    LOST
};

// request struct to track its properties
typedef struct {
    int requestId; // 
    char origin[MAX_ORIGIN_DEST];
    char destination[MAX_ORIGIN_DEST];
    double weight;
    double price;
    enum Status status;
    time_t timestamp; // arrival time

    int inUse; // marks occupied slot
    time_t deadline; // expire time -> arrival + window
    int remainingWindow; // window seconds left when courier accepts
    int courierIdx; // what courier is resolving this request at the moment 
} request_t;

// overall central state
typedef struct {
    // env setup
    int maxEstafetas;
    int acceptanceWindow;
    char bindir[BINDIR_MAX_LEN];
    char centralPipeName[CENTRAL_PIPE_NAME_SIZE];

    // tarifador
    pid_t tarifPid;
    int toTarifFd;
    int fromTarifFd;

    // stats
    int totalReceived;
    int totalAssigned;
    int totalCompleted;
    int totalExpired;
    int totalLost;
    double totalValueCompleted;

    // central pipe
    int centralPipeFd; // open central pipe fd
    int centralPipeCreated; // indicator
    
    // threads
    pthread_mutex_t lock, tarifLock; // locks for this struct and the tarifador comms
    pthread_cond_t windowCond, couriersDoneCond; // timer, courier done (shutdown use case)
    int shuttingDown; // stop flag
    int activeCourierThreads; // counter for running courier threads
    pthread_t centralPipeReaderTid, timerTid; // thread for reading from central, timer thread
    
    // arrays
    request_t requests[MAX_UNASSIGNED + MAX_ESTAFETAS];
    estafeta_t couriers[MAX_ESTAFETAS];
} central_state_t;

typedef struct {
    central_state_t* state; // state ptr to reach critical info
    int slotIdx; // own entry in state->couriers, negative values correspond to error types
    char c2e[PIPE_NAME_SIZE];  // comm

} courier_arg_t;

#endif /* CENTRAL_H */
