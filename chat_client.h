#ifndef _CHAT_CLIENT_H_
#define _CHAT_CLIENT_H_

// See reference for what these libraries provide
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <pthread.h>
#include "udp.h"

// Constants, defined for clarity and code readability
// (SERVER_PORT and BUFFER_SIZE come from udp.h)
#define SERVER_IP "127.0.0.1"       // localhost while developing
#define FILE_NAME_LEN 64
#define DISCONNECT_MSG "Disconnected. Bye!"  // must match the server's reply
#define KICKED_MSG "You have been removed from the chat"   // same
#define INACTIVE_MSG "You have been removed for inactivity" // same

// Everything the two client threads share.
// Both threads only read these after main sets them up,
// so no lock is needed.
typedef struct ClientContext
{
    int sd;                         // Client socket
    struct sockaddr_in server_addr; // Where the server is
    char log_file[FILE_NAME_LEN];   // Chat file, e.g. iChat_52572.txt
} ClientContext;

// Thread functions
void *sender_thread(void *arg);     // Reads user input, sends request to server
void *listener_thread(void *arg);   // Waits for server messages, shows them

#endif
