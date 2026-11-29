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
#define MAX_MUTED 20                //Each client can mute up to 20 people
#define ADMIN_PORT 6666             //Only a client on this port may use kick$
#define HISTORY_SIZE 15             //Section 3: last 15 broadcasts shown on connect
#define INACTIVITY_LIMIT_SEC 300    //Section 4: 5 minutes (can be changed: ./chat_server 15)
#define PING_TIMEOUT_SEC 5          //How long we wait for ret-ping$ before removing someone
#define MAX_CLIENTS 100             //Size of the activity heap
#define INACTIVE_MSG "You have been removed for inactivity"   //the client quits when it gets this
#define DISCONNECT_MSG "Disconnected. Bye!"   //the client quits when it gets this
#define NOT_CONNECTED_MSG "Please connect first: conn$ your_name"
#define KICKED_MSG "You have been removed from the chat"   //the client quits when it gets this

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
typedef struct ClientNode
{
    char name[MAX_NAME_LEN];
    struct sockaddr_in address;     //Holds both the client's IP and port
    char muted[MAX_MUTED][MAX_NAME_LEN];   //Names this client has muted
    int muted_count;                //How many slots of muted[] are in use
    struct ClientNode *next;
} ClientNode;

//One entry of the activity min-heap (Section 4).
//The client with the smallest last_active is always at heap[0].
typedef struct HeapEntry
{
    time_t last_active;             //When they last sent anything (in seconds)
    struct sockaddr_in address;     //Who it is (IP + port never change, the name can)
    bool pinged;                    //Have we sent them ping$ and are waiting?
    time_t ping_time;               //When we sent the ping
} HeapEntry;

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
bool is_muted(ClientNode *client, const char name[]);

//History of the last HISTORY_SIZE broadcasts (circular buffer).
//These lock history_lock by themselves.
void add_to_history(const char message[]);
void send_history(int sd, struct sockaddr_in *address);

//Activity min-heap (Section 4). These lock heap_lock by themselves.
//Lock order rule: never ask for client_list_lock while holding heap_lock.
void heap_insert(const struct sockaddr_in *address);
void heap_remove(const struct sockaddr_in *address);
void heap_touch(const struct sockaddr_in *address);
void *monitor_thread(void *arg);
void remove_inactive_client(int sd, struct sockaddr_in *address);
void send_to_client(int sd, struct sockaddr_in *address, char message[]);

//Client list functions (remove_client also takes them out of the heap).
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
