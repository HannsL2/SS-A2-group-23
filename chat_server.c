#include "chat_server.h"

// Shared linked list of clients, and the reader-writer lock that guards it.
// See: pthread_rwlock_rdlock, pthread_rwlock_wrlock, pthread_rwlock_unlock
ClientNode *client_list_head = NULL;
pthread_rwlock_t client_list_lock = PTHREAD_RWLOCK_INITIALIZER;

// Shared circular buffer of the last HISTORY_SIZE broadcasts, and its lock.
// A plain mutex is enough here: almost every access is a write (each say$).
char history[HISTORY_SIZE][BUFFER_SIZE];
int history_next = 0;       // slot where the next message goes
int history_count = 0;      // how many slots are filled (max HISTORY_SIZE)
pthread_mutex_t history_lock = PTHREAD_MUTEX_INITIALIZER;

// How many clients are in the list (guarded by client_list_lock)
int client_count = 0;

// Shared min-heap of (last_active, client), and its lock.
// Stored in a plain array: the children of heap[i] are heap[2i+1] and heap[2i+2].
HeapEntry heap[MAX_CLIENTS];
int heap_size = 0;
pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;

// Seconds of silence before we ping someone (set in main)
int inactivity_limit = INACTIVITY_LIMIT_SEC;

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

// True if this client has muted the given name
bool is_muted(ClientNode *client, const char name[])
{
    for (int i = 0; i < client->muted_count; i++)
    {
        if (strcmp(client->muted[i], name) == 0)
            return true;
    }
    return false;
}

// Every message the server sends goes through here
void send_to_client(int sd, struct sockaddr_in *address, char message[])
{
    udp_socket_write(sd, address, message, strlen(message) + 1);
}

// Saves a broadcast message, overwriting the oldest one when full
void add_to_history(const char message[])
{
    pthread_mutex_lock(&history_lock);

    strcpy(history[history_next], message);
    history_next = (history_next + 1) % HISTORY_SIZE;   // wrap back to 0 after the last slot
    if (history_count < HISTORY_SIZE)
        history_count++;

    pthread_mutex_unlock(&history_lock);
}

// Sends the saved messages to one client, oldest first
void send_history(int sd, struct sockaddr_in *address)
{
    pthread_mutex_lock(&history_lock);

    if (history_count > 0)
    {
        // If the buffer isn't full yet, the oldest message is in slot 0.
        // If it is full, the oldest is the one we'd overwrite next.
        int oldest;
        if (history_count < HISTORY_SIZE)
            oldest = 0;
        else
            oldest = history_next;

        char header[BUFFER_SIZE];
        snprintf(header, BUFFER_SIZE, "--- Last %d messages ---", history_count);
        send_to_client(sd, address, header);

        for (int i = 0; i < history_count; i++)
        {
            int slot = (oldest + i) % HISTORY_SIZE;
            send_to_client(sd, address, history[slot]);
        }

        send_to_client(sd, address, "--- End of history ---");
    }

    pthread_mutex_unlock(&history_lock);
}

// ---------- Activity min-heap ----------
// The helpers below (heap_swap, sift_up, sift_down, heap_find)
// expect the caller to already hold heap_lock.

void heap_swap(int a, int b)
{
    HeapEntry temp = heap[a];
    heap[a] = heap[b];
    heap[b] = temp;
}

// Move entry i up while it is smaller than its parent
void sift_up(int i)
{
    while (i > 0)
    {
        int parent = (i - 1) / 2;
        if (heap[parent].last_active <= heap[i].last_active)
            break;
        heap_swap(i, parent);
        i = parent;
    }
}

// Move entry i down while it is bigger than one of its children
void sift_down(int i)
{
    while (1)
    {
        int left = 2 * i + 1;
        int right = 2 * i + 2;
        int smallest = i;

        if (left < heap_size && heap[left].last_active < heap[smallest].last_active)
            smallest = left;
        if (right < heap_size && heap[right].last_active < heap[smallest].last_active)
            smallest = right;

        if (smallest == i)
            break;      // both children are bigger: it's in the right place
        heap_swap(i, smallest);
        i = smallest;
    }
}

// Returns where this client is in the heap, or -1 if they're not in it
int heap_find(const struct sockaddr_in *address)
{
    for (int i = 0; i < heap_size; i++)
    {
        if (same_address(&heap[i].address, address))
            return i;
    }
    return -1;
}

// A new client joined: add them with "active right now"
void heap_insert(const struct sockaddr_in *address)
{
    pthread_mutex_lock(&heap_lock);

    if (heap_size < MAX_CLIENTS)
    {
        int i = heap_size;
        heap[i].last_active = time(NULL);
        heap[i].address = *address;
        heap[i].pinged = false;
        heap[i].ping_time = 0;
        heap_size++;
        sift_up(i);
    }

    pthread_mutex_unlock(&heap_lock);
}

// A client left: take them out of the heap
void heap_remove(const struct sockaddr_in *address)
{
    pthread_mutex_lock(&heap_lock);

    int i = heap_find(address);
    if (i != -1)
    {
        // Fill the gap with the last entry, then put that one in its right place
        heap_size--;
        if (i != heap_size)
        {
            heap[i] = heap[heap_size];
            sift_up(i);
            sift_down(i);
        }
    }

    pthread_mutex_unlock(&heap_lock);
}

// A client sent something: they are active now
void heap_touch(const struct sockaddr_in *address)
{
    pthread_mutex_lock(&heap_lock);

    int i = heap_find(address);
    if (i != -1)
    {
        heap[i].last_active = time(NULL);
        heap[i].pinged = false;
        sift_down(i);   // their time got bigger, so they can only move down
    }

    pthread_mutex_unlock(&heap_lock);
}

// Removes a client who didn't answer our ping, and tells everyone
void remove_inactive_client(int sd, struct sockaddr_in *address)
{
    pthread_rwlock_wrlock(&client_list_lock);

    ClientNode *client = find_client_by_address(address);
    if (client != NULL)
    {
        send_to_client(sd, &client->address, INACTIVE_MSG);
        printf("%s removed for inactivity\n", client->name);

        char notice[BUFFER_SIZE];
        snprintf(notice, BUFFER_SIZE, "%s has been removed from the chat (inactive)", client->name);
        remove_client(client);

        ClientNode *current = client_list_head;
        while (current != NULL)
        {
            send_to_client(sd, &current->address, notice);
            current = current->next;
        }
    }

    pthread_rwlock_unlock(&client_list_lock);
}

// Background thread: once a second, checks the least recently active client
void *monitor_thread(void *arg)
{
    int sd = *(int *)arg;   // the server socket, passed in from main

    while (1)
    {
        sleep(1);

        time_t now = time(NULL);
        bool remove_them = false;
        struct sockaddr_in address;

        pthread_mutex_lock(&heap_lock);

        if (heap_size > 0)
        {
            HeapEntry *top = &heap[0];      // the one who's been quiet the longest

            if (!top->pinged && now - top->last_active >= inactivity_limit)
            {
                // Quiet for too long: check if they're still there
                send_to_client(sd, &top->address, "ping$");
                top->pinged = true;
                top->ping_time = now;
            }
            else if (top->pinged && now - top->ping_time >= PING_TIMEOUT_SEC)
            {
                // No ret-ping$ in time. Copy their address and remove them
                // AFTER unlocking the heap (lock order rule, see chat_server.h)
                address = top->address;
                remove_them = true;
            }
        }

        pthread_mutex_unlock(&heap_lock);

        if (remove_them)
            remove_inactive_client(sd, &address);
    }

    return NULL;
}

// ---------- Client list ----------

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

    heap_remove(&client->address);
    client_count--;
    free(client);
}

// conn$ client_name  (WRITER: adds to the list)
void *handle_conn(void *arg)
{
    RequestArgs *args = arg;
    char reply[BUFFER_SIZE];
    bool connected = false;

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
    else if (client_count == MAX_CLIENTS)
    {
        snprintf(reply, BUFFER_SIZE, "Sorry, the chat is full");
    }
    else
    {
        // Make a new box and put it at the front of the list
        ClientNode *node = malloc(sizeof(ClientNode));
        strcpy(node->name, args->content);
        node->address = args->client_address;
        node->muted_count = 0;
        node->next = client_list_head;
        client_list_head = node;
        client_count++;
        heap_insert(&node->address);

        printf("%s connected (port %d)\n", node->name, ntohs(node->address.sin_port));
        snprintf(reply, BUFFER_SIZE, "Hi %s, you have successfully connected to the chat", node->name);
        connected = true;
    }

    pthread_rwlock_unlock(&client_list_lock);

    send_to_client(args->sd, &args->client_address, reply);

    // Help the new person catch up on the conversation
    if (connected)
        send_history(args->sd, &args->client_address);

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
        add_to_history(message);

        // Send it to everyone in the list (the sender too, so they see it in their chat),
        // except people who have muted the sender
        ClientNode *current = client_list_head;
        while (current != NULL)
        {
            if (!is_muted(current, sender->name))
                send_to_client(args->sd, &current->address, message);
            current = current->next;
        }
    }

    pthread_rwlock_unlock(&client_list_lock);

    free(args);
    return NULL;
}

// sayto$ recipient_name msg  (READER: only looks things up)
void *handle_sayto(void *arg)
{
    RequestArgs *args = arg;

    // Split "Bob How are you?" at the first space
    char *message = strchr(args->content, ' ');
    if (message == NULL)
    {
        send_to_client(args->sd, &args->client_address, "Usage: sayto$ name message");
        free(args);
        return NULL;
    }
    *message = '\0';    // args->content is now just "Bob"
    message++;          // message now points at "How are you?"
    char *recipient_name = args->content;

    char reply[BUFFER_SIZE];

    pthread_rwlock_rdlock(&client_list_lock);

    ClientNode *sender = find_client_by_address(&args->client_address);
    ClientNode *recipient = find_client_by_name(recipient_name);

    if (sender == NULL)
    {
        strcpy(reply, NOT_CONNECTED_MSG);
    }
    else if (recipient == NULL)
    {
        snprintf(reply, BUFFER_SIZE, "No user named %s", recipient_name);
    }
    else
    {
        // Only deliver if the recipient hasn't muted the sender
        if (!is_muted(recipient, sender->name))
        {
            char private_message[BUFFER_SIZE];
            snprintf(private_message, BUFFER_SIZE, "%s: %s", sender->name, message);
            send_to_client(args->sd, &recipient->address, private_message);
        }

        // Show the sender a copy so they know it was sent
        snprintf(reply, BUFFER_SIZE, "[to %s] %s", recipient->name, message);
    }

    pthread_rwlock_unlock(&client_list_lock);

    send_to_client(args->sd, &args->client_address, reply);
    free(args);
    return NULL;
}

// mute$ client_name  (WRITER: changes the requester's muted list)
void *handle_mute(void *arg)
{
    RequestArgs *args = arg;
    char reply[BUFFER_SIZE] = "";   // stays empty if all goes well (no reply needed)

    pthread_rwlock_wrlock(&client_list_lock);

    ClientNode *client = find_client_by_address(&args->client_address);

    if (client == NULL)
    {
        strcpy(reply, NOT_CONNECTED_MSG);
    }
    else if (find_client_by_name(args->content) == NULL)
    {
        snprintf(reply, BUFFER_SIZE, "No user named %s", args->content);
    }
    else if (is_muted(client, args->content))
    {
        // Already muted: nothing to do
    }
    else if (client->muted_count == MAX_MUTED)
    {
        snprintf(reply, BUFFER_SIZE, "You can't mute more than %d people", MAX_MUTED);
    }
    else
    {
        // Add the name to the next free slot
        strcpy(client->muted[client->muted_count], args->content);
        client->muted_count++;
    }

    pthread_rwlock_unlock(&client_list_lock);

    if (strlen(reply) > 0)
        send_to_client(args->sd, &args->client_address, reply);
    free(args);
    return NULL;
}

// unmute$ client_name  (WRITER: changes the requester's muted list)
void *handle_unmute(void *arg)
{
    RequestArgs *args = arg;
    char reply[BUFFER_SIZE] = "";

    pthread_rwlock_wrlock(&client_list_lock);

    ClientNode *client = find_client_by_address(&args->client_address);

    if (client == NULL)
    {
        strcpy(reply, NOT_CONNECTED_MSG);
    }
    else
    {
        for (int i = 0; i < client->muted_count; i++)
        {
            if (strcmp(client->muted[i], args->content) == 0)
            {
                // Move the last name into this slot, then shrink the list by one.
                // (Skip the copy if it IS the last one: copying a string
                // onto itself is not allowed and crashes on macOS)
                int last = client->muted_count - 1;
                if (i != last)
                    strcpy(client->muted[i], client->muted[last]);
                client->muted_count--;
                break;
            }
        }
    }

    pthread_rwlock_unlock(&client_list_lock);

    if (strlen(reply) > 0)
        send_to_client(args->sd, &args->client_address, reply);
    free(args);
    return NULL;
}

// rename$ new_name  (WRITER: changes a name in the list)
void *handle_rename(void *arg)
{
    RequestArgs *args = arg;
    char reply[BUFFER_SIZE];

    pthread_rwlock_wrlock(&client_list_lock);

    ClientNode *client = find_client_by_address(&args->client_address);

    if (client == NULL)
    {
        strcpy(reply, NOT_CONNECTED_MSG);
    }
    else if (!valid_name(args->content))
    {
        snprintf(reply, BUFFER_SIZE, "Name must be one word, up to %d characters", MAX_NAME_LEN - 1);
    }
    else if (find_client_by_name(args->content) != NULL)
    {
        snprintf(reply, BUFFER_SIZE, "The name %s is already taken, try another one", args->content);
    }
    else
    {
        char old_name[MAX_NAME_LEN];
        strcpy(old_name, client->name);
        strcpy(client->name, args->content);

        // Anyone who muted the old name should still have this person muted
        ClientNode *current = client_list_head;
        while (current != NULL)
        {
            for (int i = 0; i < current->muted_count; i++)
            {
                if (strcmp(current->muted[i], old_name) == 0)
                    strcpy(current->muted[i], client->name);
            }
            current = current->next;
        }

        printf("%s is now known as %s\n", old_name, client->name);
        snprintf(reply, BUFFER_SIZE, "You are now known as %s", client->name);
    }

    pthread_rwlock_unlock(&client_list_lock);

    send_to_client(args->sd, &args->client_address, reply);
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

// kick$ client_name  (WRITER: removes from the list)
// Admin only: the sender's port must be ADMIN_PORT
void *handle_kick(void *arg)
{
    RequestArgs *args = arg;
    char reply[BUFFER_SIZE] = "";

    pthread_rwlock_wrlock(&client_list_lock);

    ClientNode *target = find_client_by_name(args->content);

    if (ntohs(args->client_address.sin_port) != ADMIN_PORT)
    {
        strcpy(reply, "Only the admin can use kick$");
    }
    else if (target == NULL)
    {
        snprintf(reply, BUFFER_SIZE, "No user named %s", args->content);
    }
    else
    {
        // Tell them first, while we still have their address
        send_to_client(args->sd, &target->address, KICKED_MSG);
        printf("%s was kicked\n", target->name);

        char notice[BUFFER_SIZE];
        snprintf(notice, BUFFER_SIZE, "%s has been removed from the chat", target->name);
        remove_client(target);

        // Let everyone who is left know
        ClientNode *current = client_list_head;
        while (current != NULL)
        {
            send_to_client(args->sd, &current->address, notice);
            current = current->next;
        }
    }

    pthread_rwlock_unlock(&client_list_lock);

    if (strlen(reply) > 0)
        send_to_client(args->sd, &args->client_address, reply);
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

    // set pinging time instead of 5 minutes for easier testing
    if (argc > 1)
        inactivity_limit = atoi(argv[1]);

    printf("Server is listening on port %d\n", SERVER_PORT);
    printf("Inactive clients are pinged after %d seconds\n", inactivity_limit);

    // Start the thread that watches for inactive clients
    pthread_t monitor;
    pthread_create(&monitor, NULL, monitor_thread, &sd);
    pthread_detach(monitor);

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

        // Any message counts as activity (does nothing if they're not connected)
        heap_touch(&client_address);

        // ret-ping$ only exists to show activity, which we just recorded
        if (type == REQ_RET_PING)
        {
            free(args);
            continue;
        }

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
