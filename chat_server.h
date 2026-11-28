#ifndef _CHAT_SERVER_H_
#define _CHAT_SERVER_H_

//See reference for what these libraries provide
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <assert.h>
#include <time.h>
#include <pthread.h>
#include "udp.h"

//Constants, defined for clarity and code readability
//(SERVER_PORT and BUFFER_SIZE come from udp.h)
#define MAX_NAME_LEN 64
#define ADMIN_PORT 6666             //Only a client on this port may use kick$
#define HISTORY_SIZE 15             //Section 3: last 15 broadcasts shown on connect
#define INACTIVITY_LIMIT_SEC 300    //Section 4: 5 minutes
#define DISCONNECT_MSG "Disconnected. Bye!"   //the client quits when it gets this
#define NOT_CONNECTED_MSG "Please connect first: conn$ your_name"

//Enum for readable request types (the text before the first '$')
enum RequestType
{
    REQ_CONN,
    REQ_SAY,
    REQ_SAYTO,
    REQ_MUTE,
    REQ_UNMUTE,
    REQ_RENAME,
    REQ_DISCONN,
    REQ_KICK,
    REQ_RET_PING,
    REQ_UNKNOWN,
};

//One node of the shared linked list of clients.
//The spec requires (at least) IP, port number and chat name.
//TODO: add any other client-specific fields you need
//(e.g. who this client has muted, last active time).
typedef struct ClientNode
{
    char name[MAX_NAME_LEN];
    struct sockaddr_in address;     //Holds both the client's IP and port
    struct ClientNode *next;
} ClientNode;

//Everything a request-servicing thread needs to do its job.
//TODO: decide what else to pass in.
typedef struct RequestArgs
{
    int sd;                         //Server socket
    struct sockaddr_in client_address;
    char content[BUFFER_SIZE];      //The text after the first '$'
} RequestArgs;

//Request parsing (add more as appropriate)
enum RequestType parse_request(char request[], char content[]);

//Helpers
bool same_address(const struct sockaddr_in *a, const struct sockaddr_in *b);
bool valid_name(const char name[]);
void send_to_client(int sd, struct sockaddr_in *address, char message[]);

//Client list functions.
//These do NOT lock by themselves: the caller must already hold
//client_list_lock (read lock to find, write lock to remove).
ClientNode *find_client_by_name(const char name[]);
ClientNode *find_client_by_address(const struct sockaddr_in *address);
void remove_client(ClientNode *client);

//Request-servicing thread functions: one per request type
//(see "Design note" in the spec). Each runs in its own thread.
void *handle_conn(void *arg);
void *handle_say(void *arg);
void *handle_sayto(void *arg);
void *handle_mute(void *arg);
void *handle_unmute(void *arg);
void *handle_rename(void *arg);
void *handle_disconn(void *arg);
void *handle_kick(void *arg);

#endif
