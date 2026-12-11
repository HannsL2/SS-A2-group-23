#ifndef _CHAT_SERVER_H_
#define _CHAT_SERVER_H_

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <assert.h>
#include <time.h>
#include <pthread.h>
#include <ctype.h>                  // isalnum()
#include <sys/stat.h>               // mkdir()
#include "udp.h"

// SERVER_PORT and BUFFER_SIZE are in udp.h
// Messages we send are a request's content (up to BUFFER_SIZE) plus a name
// and some of our own text, so they get a bigger buffer.
// Must match MESSAGE_SIZE in chat_client.h.
#define MESSAGE_SIZE (BUFFER_SIZE + 128)
#define MAX_NAME_LEN 64
#define MAX_MUTED 20                // max people one client can mute
#define ADMIN_PORT 6666             // kick$ only works from this port
#define HISTORY_SIZE 15             // messages kept per room
#define MAX_ROOMS 20
#define DEFAULT_ROOM "lobby"        // where everyone lands after conn$
#define STATE_DIR "state"           // saved user files go here
// fits "state/<name>.messages" even for a full-length name
#define FILE_PATH_LEN (BUFFER_SIZE + 32)
#define INACTIVITY_LIMIT_SEC 300    // 5 min, or pass a number: ./chat_server 15
#define PING_TIMEOUT_SEC 5          // how long to wait for ret-ping$
#define MAX_CLIENTS 100             // also the heap size

// The client checks for these exact strings to know when to quit,
// so if you change one, change it in chat_client.h too
#define INACTIVE_MSG "You have been removed for inactivity"
#define DISCONNECT_MSG "Disconnected. Bye!"
#define KICKED_MSG "You have been removed from the chat"
#define NOT_CONNECTED_MSG "Please connect first: conn$ your_name"
#define EMPTY_MSG "Message can't be empty"

// The part before the '$'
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
    REQ_JOIN,       // extension
    REQ_ROOMS,      // extension
    REQ_RET_PING,
    REQ_UNKNOWN,
};

// One connected client
typedef struct ClientNode
{
    char name[MAX_NAME_LEN];
    struct sockaddr_in address;     // IP + port
    char muted[MAX_MUTED][MAX_NAME_LEN];
    int muted_count;
    char room[MAX_NAME_LEN];        // e.g. "lobby"
    struct ClientNode *next;
} ClientNode;

// A chat room with its own circular history buffer
typedef struct Room
{
    char name[MAX_NAME_LEN];
    char history[HISTORY_SIZE][MESSAGE_SIZE];
    int history_next;               // next slot to write to
    int history_count;              // how many slots are used (up to HISTORY_SIZE)
} Room;

// One heap entry. Smallest last_active (quietest person) sits at heap[0].
typedef struct HeapEntry
{
    time_t last_active;
    struct sockaddr_in address;     // using address not name, since names can change
    bool pinged;                    // true while we wait for their ret-ping$
    time_t ping_time;
} HeapEntry;

// What the listener passes to each handler thread
typedef struct RequestArgs
{
    int sd;
    struct sockaddr_in client_address;
    char content[BUFFER_SIZE];      // everything after the '$'
} RequestArgs;

enum RequestType parse_request(char request[], char content[]);

// Helpers
bool same_address(const struct sockaddr_in *a, const struct sockaddr_in *b);
bool valid_name(const char name[]);
bool is_muted(ClientNode *client, const char name[]);
void append(char buffer[], const char text[]);
void get_sender(const char message[], char sender[]);

// LOCK ORDER (important, or we can deadlock):
// always take client_list_lock first. Never ask for client_list_lock
// while you're holding rooms_lock, heap_lock or state_lock.

// Rooms + history. These take rooms_lock themselves.
bool open_room(const char name[]);
void add_to_history(const char room[], const char message[]);
void send_history(int sd, ClientNode *client);   // hold client_list_lock too (reads mutes)

// Activity heap. These take heap_lock themselves.
void heap_insert(const struct sockaddr_in *address);
void heap_remove(const struct sockaddr_in *address);
void heap_touch(const struct sockaddr_in *address);
void check_inactive(int sd, int i, time_t now, struct sockaddr_in to_remove[], int *remove_count);
void *monitor_thread(void *arg);
void remove_inactive_client(int sd, struct sockaddr_in *address);
void send_to_client(int sd, struct sockaddr_in *address, char message[]);

// Client list. These DON'T lock - grab client_list_lock first
// (read lock to look things up, write lock for remove_client).
ClientNode *find_client_by_name(const char name[]);
ClientNode *find_client_by_address(const struct sockaddr_in *address);
void remove_client(ClientNode *client);
void send_to_room(int sd, const char room[], char message[]);

// Saved state for reconnecting. These take state_lock themselves.
//   state/<name>.settings - room + mute list, rewritten when they leave
//   state/<name>.messages - all private messages sent to them
bool user_known(const char name[]);
void save_state(ClientNode *client);
bool load_state(ClientNode *client);
void save_private_message(const char name[], const char message[]);
void send_private_messages(int sd, struct sockaddr_in *address, ClientNode *client);
void rename_state(const char old_name[], const char new_name[]);

void *listener_thread(void *arg);

// One handler per request type, each runs in its own thread
void *handle_conn(void *arg);
void *handle_say(void *arg);
void *handle_sayto(void *arg);
void *handle_mute(void *arg);
void *handle_unmute(void *arg);
void *handle_rename(void *arg);
void *handle_disconn(void *arg);
void *handle_kick(void *arg);
void *handle_join(void *arg);
void *handle_rooms(void *arg);

#endif
