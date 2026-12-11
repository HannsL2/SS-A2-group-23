#ifndef _CHAT_CLIENT_H_
#define _CHAT_CLIENT_H_

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <pthread.h>
#include "udp.h"

// SERVER_PORT and BUFFER_SIZE are in udp.h
// Biggest message the server sends us. Must match chat_server.h.
#define MESSAGE_SIZE (BUFFER_SIZE + 128)
#define SERVER_IP "127.0.0.1"       // localhost for now
#define FILE_NAME_LEN 64

// These have to match the server's messages exactly (see chat_server.h)
#define DISCONNECT_MSG "Disconnected. Bye!"
#define KICKED_MSG "You have been removed from the chat"
#define INACTIVE_MSG "You have been removed for inactivity"

// Shared by both threads. main sets it up and after that it's only
// read, so no lock needed.
typedef struct ClientContext
{
    int sd;
    struct sockaddr_in server_addr;
    char log_file[FILE_NAME_LEN];   // e.g. iChat_52572.txt
} ClientContext;

void *sender_thread(void *arg);     // keyboard -> server
void *listener_thread(void *arg);   // server -> chat file

#endif
