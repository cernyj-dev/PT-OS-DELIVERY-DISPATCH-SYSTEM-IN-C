#ifndef COMMON_H
#define COMMON_H

#include <sys/types.h>


// some shared constants
#define TYPE_HEADER_SIZE 12
#define BODY_PAYLOAD_SIZE 50
#define MAX_ORIGIN_DEST 16 // +1 for \0
#define COURIER_MAX_NAME_SIZE 30
#define PIPE_NAME_SIZE 64
#define CENTRAL_PIPE_NAME_SIZE 256
#define MESSAGE_MAX_SIZE 256

// pipes
#define ENV_CENTRAL_PIPE "CENTRAL_PIPE"
#define ESTAFETA_PIPE_TEMPLATE_C2E "/tmp/estafeta_%d_c2e"
#define ESTAFETA_PIPE_TEMPLATE_E2C "/tmp/estafeta_%d_e2c"

// msg type ids
#define MSG_TYPE_NEW_ORDER "pedido"
#define MSG_TYPE_RIDER_REGISTRATION "RegistoEst"
#define MSG_TYPE_ANNOUNCEMENT "anuncio"
#define MSG_TYPE_RIDER_ACCEPTS "aceitar"
#define MSG_TYPE_COMMAND "comando"
#define MSG_TYPE_RESPONSE "resposta"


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

// ESTAFETA <-> CENTRAL COMMS
// [comms] rider registering to central pipe of central
typedef struct {
    char type[TYPE_HEADER_SIZE]; // "RegistoEst" = MSG_TYPE_RIDER_REGISTRATION
    int estafeta_pid;
    char name[COURIER_MAX_NAME_SIZE];
    char pipeCentraltoEstafeta[PIPE_NAME_SIZE];
    char pipeEstafetatoCentral[PIPE_NAME_SIZE];
} msg_registro_estafeta_t;

// [comms] central -> estafeta - announcement/broadcast
typedef struct {
    char type[TYPE_HEADER_SIZE]; // "anuncio" = MSG_TYPE_ANNOUNCEMENT
    int requestId;
    char origin[MAX_ORIGIN_DEST];
    char destination[MAX_ORIGIN_DEST];
    double weight;
    double price;
    int timeLeft;
} msg_anuncio_t;

// [comms] estafeta -> central - to accept broadcasted request ... accept <id> 
typedef struct {
    char type[TYPE_HEADER_SIZE]; // "aceitar" = MSG_TYPE_RIDER_ACCEPTS
    int requestId;
} msg_accept_t;

// [comms] estafeta -> central - to send cmds (w/o parametres) like delivered / status / earnings / quit
// cmds for msg_cmd_estafeta_t
enum EstCmd {
    CMD_DELIVERED,
    CMD_STATUS,
    CMD_EARNINGS,
    CMD_QUIT
};

typedef struct {
    char type[TYPE_HEADER_SIZE]; // "comando" = MSG_TYPE_COMMAND
    enum EstCmd command;
} msg_cmd_estafeta_t;

// [comms] central -> estafeta (command reply / shutdown notice)
// responses from central to estafeta
enum EstResp {
    RESP_OK,
    RESP_TAKEN,
    RESP_EXPIRED,
    RESP_NOT_FOUND,
    RESP_BUSY,
    RESP_REJECTED,
    RESP_SHUTDOWN
};

typedef struct {
    char type[TYPE_HEADER_SIZE]; // "resposta" = MSG_TYPE_RESPONSE
    enum EstResp code;
    char message[MESSAGE_MAX_SIZE];
} msg_resposta_t;

#endif /* COMMON_H */
