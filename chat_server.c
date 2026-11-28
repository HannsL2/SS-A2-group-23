#include "chat_server.h"

// Shared linked list of clients, and the reader-writer lock that guards it.
// See: pthread_rwlock_rdlock, pthread_rwlock_wrlock, pthread_rwlock_unlock
ClientNode *client_list_head = NULL;
pthread_rwlock_t client_list_lock = PTHREAD_RWLOCK_INITIALIZER;

// Splits "type$ content" into a request type and its content.
// Example: "sayto$ Bob hi" -> returns REQ_SAYTO, content becomes "Bob hi"
enum RequestType parse_request(char request[], char content[])
{
    // Find the first '$' in the request
    char *dollar = strchr(request, '$');
    if (dollar == NULL)
    {
        content[0] = '\0';
        return REQ_UNKNOWN;
    }

    // Replace the '$' with an end-of-string marker.
    // Now "request" on its own only reads up to there, e.g. "sayto"
    *dollar = '\0';

    // The content starts right after the '$'. Skip any spaces.
    char *rest = dollar + 1;
    while (*rest == ' ')
        rest++;
    strcpy(content, rest);

    if (strcmp(request, "conn") == 0)
        return REQ_CONN;
    if (strcmp(request, "say") == 0)
        return REQ_SAY;
    if (strcmp(request, "sayto") == 0)
        return REQ_SAYTO;
    if (strcmp(request, "mute") == 0)
        return REQ_MUTE;
    if (strcmp(request, "unmute") == 0)
        return REQ_UNMUTE;
    if (strcmp(request, "rename") == 0)
        return REQ_RENAME;
    if (strcmp(request, "disconn") == 0)
        return REQ_DISCONN;
    if (strcmp(request, "kick") == 0)
        return REQ_KICK;
    if (strcmp(request, "ret-ping") == 0)
        return REQ_RET_PING;

    return REQ_UNKNOWN;
}

// True if both addresses have the same IP and the same port
bool same_address(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

// A name must be one word (no spaces) and fit in MAX_NAME_LEN
bool valid_name(const char name[])
{
    int len = strlen(name);
    return len > 0 && len < MAX_NAME_LEN && strchr(name, ' ') == NULL;
}

// Every message the server sends goes through here
void send_to_client(int sd, struct sockaddr_in *address, char message[])
{
    udp_socket_write(sd, address, message, strlen(message) + 1);
}

// Looks up a client by chat name (used by sayto$, mute$, kick$, ...)
// Caller must hold client_list_lock.
ClientNode *find_client_by_name(const char name[])
{
    ClientNode *current = client_list_head;
    while (current != NULL)
    {
        if (strcmp(current->name, name) == 0)
            return current;
        current = current->next;
    }
    return NULL;
}

// Looks up a client by IP + port (who sent this request?)
// Caller must hold client_list_lock.
ClientNode *find_client_by_address(const struct sockaddr_in *address)
{
    ClientNode *current = client_list_head;
    while (current != NULL)
    {
        if (same_address(&current->address, address))
            return current;
        current = current->next;
    }
    return NULL;
}

// Takes a client out of the list and frees it.
// Caller must hold client_list_lock as a WRITER.
void remove_client(ClientNode *client)
{
    if (client_list_head == client)
    {
        // It's the first box: the list now starts at the second one
        client_list_head = client->next;
    }
    else
    {
        // Find the box just before it, and make that one skip over it
        ClientNode *prev = client_list_head;
        while (prev->next != client)
            prev = prev->next;
        prev->next = client->next;
    }
    free(client);
}

// Temporary helper: prints which handler ran, so we can test step 2
void log_request(const char type[], RequestArgs *args)
{
    printf("[%s] from port %d, content: \"%s\"\n",
           type, ntohs(args->client_address.sin_port), args->content);
}

// conn$ client_name  (WRITER: adds to the list)
void *handle_conn(void *arg)
{
    RequestArgs *args = arg;
    char reply[BUFFER_SIZE];

    pthread_rwlock_wrlock(&client_list_lock);

    if (!valid_name(args->content))
    {
        snprintf(reply, BUFFER_SIZE, "Name must be one word, up to %d characters: conn$ your_name",
                 MAX_NAME_LEN - 1);
    }
    else if (find_client_by_address(&args->client_address) != NULL)
    {
        snprintf(reply, BUFFER_SIZE, "You are already connected");
    }
    else if (find_client_by_name(args->content) != NULL)
    {
        snprintf(reply, BUFFER_SIZE, "The name %s is already taken, try another one", args->content);
    }
    else
    {
        // Make a new box and put it at the front of the list
        ClientNode *node = malloc(sizeof(ClientNode));
        strcpy(node->name, args->content);
        node->address = args->client_address;
        node->next = client_list_head;
        client_list_head = node;

        printf("%s connected (port %d)\n", node->name, ntohs(node->address.sin_port));
        snprintf(reply, BUFFER_SIZE, "Hi %s, you have successfully connected to the chat", node->name);
    }

    pthread_rwlock_unlock(&client_list_lock);

    send_to_client(args->sd, &args->client_address, reply);
    free(args);
    return NULL;
}

// say$ msg  (READER: only walks the list)
void *handle_say(void *arg)
{
    RequestArgs *args = arg;

    pthread_rwlock_rdlock(&client_list_lock);

    ClientNode *sender = find_client_by_address(&args->client_address);
    if (sender == NULL)
    {
        send_to_client(args->sd, &args->client_address, NOT_CONNECTED_MSG);
    }
    else
    {
        char message[BUFFER_SIZE];
        snprintf(message, BUFFER_SIZE, "%s: %s", sender->name, args->content);

        // Send it to everyone in the list (the sender too, so they see it in their chat)
        ClientNode *current = client_list_head;
        while (current != NULL)
        {
            send_to_client(args->sd, &current->address, message);
            current = current->next;
        }
    }

    pthread_rwlock_unlock(&client_list_lock);

    free(args);
    return NULL;
}

// sayto$ recipient_name msg
void *handle_sayto(void *arg)
{
    RequestArgs *args = arg;
    log_request("sayto", args);
    free(args);
    return NULL;
}

// mute$ client_name
void *handle_mute(void *arg)
{
    RequestArgs *args = arg;
    log_request("mute", args);
    free(args);
    return NULL;
}

// unmute$ client_name
void *handle_unmute(void *arg)
{
    RequestArgs *args = arg;
    log_request("unmute", args);
    free(args);
    return NULL;
}

// rename$ new_name
void *handle_rename(void *arg)
{
    RequestArgs *args = arg;
    log_request("rename", args);
    free(args);
    return NULL;
}

// disconn$  (WRITER: removes from the list)
void *handle_disconn(void *arg)
{
    RequestArgs *args = arg;

    pthread_rwlock_wrlock(&client_list_lock);

    ClientNode *client = find_client_by_address(&args->client_address);
    if (client != NULL)
    {
        printf("%s disconnected\n", client->name);
        remove_client(client);
    }

    pthread_rwlock_unlock(&client_list_lock);

    // Say bye even if they weren't connected, so their client can close
    send_to_client(args->sd, &args->client_address, DISCONNECT_MSG);
    free(args);
    return NULL;
}

// kick$ client_name (admin only: sender's port must be ADMIN_PORT)
void *handle_kick(void *arg)
{
    RequestArgs *args = arg;
    log_request("kick", args);
    free(args);
    return NULL;
}

int main(int argc, char *argv[])
{
    // Print straight away instead of saving output up
    // (otherwise output can go missing when it's sent to a file)
    setbuf(stdout, NULL);

    // Open a UDP socket on SERVER_PORT (12000), on all of this machine's IPs
    int sd = udp_socket_open(SERVER_PORT);
    assert(sd > -1);

    printf("Server is listening on port %d\n", SERVER_PORT);

    while (1)
    {
        char client_request[BUFFER_SIZE];
        struct sockaddr_in client_address;

        // Blocks until a packet arrives; fills in who sent it.
        // We read at most BUFFER_SIZE - 1 bytes to leave room for the '\0'
        int rc = udp_socket_read(sd, &client_address, client_request, BUFFER_SIZE - 1);
        if (rc <= 0)
            continue;
        client_request[rc] = '\0';

        // Give this request its own box of data, so the next
        // loop iteration can't overwrite it while the thread uses it
        RequestArgs *args = malloc(sizeof(RequestArgs));
        args->sd = sd;
        args->client_address = client_address;

        enum RequestType type = parse_request(client_request, args->content);

        // Pick which function the new thread should run
        void *(*handler)(void *) = NULL;
        switch (type)
        {
        case REQ_CONN:
            handler = handle_conn;
            break;
        case REQ_SAY:
            handler = handle_say;
            break;
        case REQ_SAYTO:
            handler = handle_sayto;
            break;
        case REQ_MUTE:
            handler = handle_mute;
            break;
        case REQ_UNMUTE:
            handler = handle_unmute;
            break;
        case REQ_RENAME:
            handler = handle_rename;
            break;
        case REQ_DISCONN:
            handler = handle_disconn;
            break;
        case REQ_KICK:
            handler = handle_kick;
            break;
        default:
            break;
        }

        if (handler == NULL)
        {
            char reply[] = "Unknown request. Use type$ content, e.g. say$ hello";
            udp_socket_write(sd, &client_address, reply, sizeof(reply));
            free(args);
            continue;
        }

        // Start the thread, then detach it: we won't wait for it to finish,
        // the system cleans it up by itself when it's done
        pthread_t tid;
        pthread_create(&tid, NULL, handler, args);
        pthread_detach(tid);
    }

    return 0;
}
