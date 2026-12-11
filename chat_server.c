#include "chat_server.h"

// Linked list of connected clients + its rwlock.
// Read lock if you're only looking, write lock if you change the list.
ClientNode *client_list_head = NULL;
pthread_rwlock_t client_list_lock = PTHREAD_RWLOCK_INITIALIZER;

// All the chat rooms (each keeps its own history).
// Just a mutex here since nearly every access writes (every say$ adds history).
Room rooms[MAX_ROOMS];
int room_count = 0;
pthread_mutex_t rooms_lock = PTHREAD_MUTEX_INITIALIZER;

// Protects the files in state/
pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;

// Number of clients in the list (protected by client_list_lock)
int client_count = 0;

// Min-heap of who was active when, sorted by last_active.
// It's just an array: children of heap[i] are heap[2i+1] and heap[2i+2].
HeapEntry heap[MAX_CLIENTS];
int heap_size = 0;
pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;

// How long someone can be quiet before we ping them (main can override it)
int inactivity_limit = INACTIVITY_LIMIT_SEC;

// Turns "sayto$ Bob hi" into REQ_SAYTO, and puts "Bob hi" into content
enum RequestType parse_request(char request[], char content[])
{
    char *dollar = strchr(request, '$');
    if (dollar == NULL)
    {
        content[0] = '\0';
        return REQ_UNKNOWN;
    }

    // Cut the string at the '$' so request is just the type, e.g. "sayto"
    *dollar = '\0';

    // Content is whatever comes after the '$' (minus leading spaces)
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
    if (strcmp(request, "join") == 0)
        return REQ_JOIN;
    if (strcmp(request, "rooms") == 0)
        return REQ_ROOMS;
    if (strcmp(request, "ret-ping") == 0)
        return REQ_RET_PING;

    return REQ_UNKNOWN;
}

// Same IP and same port = same client
bool same_address(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

// Only letters, digits and '_' allowed. Names end up as file names in
// state/, so we can't let things like '/' or '.' through.
bool valid_name(const char name[])
{
    int len = strlen(name);
    if (len == 0 || len >= MAX_NAME_LEN)
        return false;

    for (int i = 0; i < len; i++)
    {
        // cast needed, isalnum() can misbehave on negative chars
        if (!isalnum((unsigned char)name[i]) && name[i] != '_')
            return false;
    }
    return true;
}

bool is_muted(ClientNode *client, const char name[])
{
    for (int i = 0; i < client->muted_count; i++)
    {
        if (strcmp(client->muted[i], name) == 0)
            return true;
    }
    return false;
}

// strcat but won't overflow a MESSAGE_SIZE buffer
void append(char buffer[], const char text[])
{
    strncat(buffer, text, MESSAGE_SIZE - strlen(buffer) - 1);
}

// Use this for every message we send out (+1 so the '\0' goes too)
void send_to_client(int sd, struct sockaddr_in *address, char message[])
{
    udp_socket_write(sd, address, message, strlen(message) + 1);
}

// ---------- Chat rooms and history ----------

// NULL if no such room. Hold rooms_lock before calling.
Room *find_room(const char name[])
{
    for (int i = 0; i < room_count; i++)
    {
        if (strcmp(rooms[i].name, name) == 0)
            return &rooms[i];
    }
    return NULL;
}

// Creates the room if it isn't there yet.
// Returns false only when we've hit MAX_ROOMS.
bool open_room(const char name[])
{
    pthread_mutex_lock(&rooms_lock);

    bool ok = true;
    if (find_room(name) == NULL)
    {
        if (room_count == MAX_ROOMS)
        {
            ok = false;
        }
        else
        {
            Room *room = &rooms[room_count];
            strcpy(room->name, name);
            room->history_next = 0;
            room->history_count = 0;
            room_count++;
        }
    }

    pthread_mutex_unlock(&rooms_lock);
    return ok;
}

// Circular buffer: once all 15 slots are used, the oldest gets overwritten
void add_to_history(const char room_name[], const char message[])
{
    pthread_mutex_lock(&rooms_lock);

    Room *room = find_room(room_name);
    if (room != NULL)
    {
        strcpy(room->history[room->history_next], message);
        room->history_next = (room->history_next + 1) % HISTORY_SIZE;   // wraps around to 0
        if (room->history_count < HISTORY_SIZE)
            room->history_count++;
    }

    pthread_mutex_unlock(&rooms_lock);
}

// Messages look like "Bob: hi". Copies the name before the ':' into sender.
void get_sender(const char message[], char sender[])
{
    snprintf(sender, MESSAGE_SIZE, "%s", message);
    char *colon = strchr(sender, ':');
    if (colon != NULL)
        *colon = '\0';
}

// Sends the client's room history to them, oldest message first,
// skipping anyone they've muted.
// Hold client_list_lock before calling (we read their mute list).
void send_history(int sd, ClientNode *client)
{
    pthread_mutex_lock(&rooms_lock);

    Room *room = find_room(client->room);
    if (room != NULL && room->history_count > 0)
    {
        // Not full yet -> oldest is slot 0.
        // Full -> oldest is the slot we'd write to next.
        int oldest;
        if (room->history_count < HISTORY_SIZE)
            oldest = 0;
        else
            oldest = room->history_next;

        char header[MESSAGE_SIZE];
        snprintf(header, MESSAGE_SIZE, "--- Recent messages in %s ---", room->name);
        send_to_client(sd, &client->address, header);

        for (int i = 0; i < room->history_count; i++)
        {
            int slot = (oldest + i) % HISTORY_SIZE;

            char sender[MESSAGE_SIZE];
            get_sender(room->history[slot], sender);
            if (!is_muted(client, sender))
                send_to_client(sd, &client->address, room->history[slot]);
        }

        send_to_client(sd, &client->address, "--- End of history ---");
    }

    pthread_mutex_unlock(&rooms_lock);
}

// ---------- Saved user state (reconnection) ----------

// e.g. "state/Alice.settings"
void settings_path(char path[], const char name[])
{
    snprintf(path, FILE_PATH_LEN, "%s/%s.settings", STATE_DIR, name);
}

// e.g. "state/Alice.messages"
void messages_path(char path[], const char name[])
{
    snprintf(path, FILE_PATH_LEN, "%s/%s.messages", STATE_DIR, name);
}

// fgets keeps the '\n', this chops it off
void remove_newline(char line[])
{
    int len = strlen(line);
    if (len > 0 && line[len - 1] == '\n')
        line[len - 1] = '\0';
}

// If they have a settings file, they've been here before
bool user_known(const char name[])
{
    char path[FILE_PATH_LEN];
    settings_path(path, name);

    pthread_mutex_lock(&state_lock);
    FILE *f = fopen(path, "r");     // NULL if the file isn't there
    bool known = (f != NULL);
    if (f != NULL)
        fclose(f);
    pthread_mutex_unlock(&state_lock);

    return known;
}

// Saves room + mute list. Called from remove_client, so every way of
// leaving (disconn, kick, inactive) gets saved.
// Hold client_list_lock before calling.
void save_state(ClientNode *client)
{
    char path[FILE_PATH_LEN];
    settings_path(path, client->name);

    pthread_mutex_lock(&state_lock);

    FILE *f = fopen(path, "w");     // overwrite, the file should match what they have now
    if (f != NULL)
    {
        fprintf(f, "room %s\n", client->room);
        for (int i = 0; i < client->muted_count; i++)
            fprintf(f, "mute %s\n", client->muted[i]);
        fclose(f);
    }

    pthread_mutex_unlock(&state_lock);
}

// Loads room + mute list back in. Returns false for first-timers.
// Hold client_list_lock before calling.
bool load_state(ClientNode *client)
{
    char path[FILE_PATH_LEN];
    settings_path(path, client->name);

    pthread_mutex_lock(&state_lock);

    FILE *f = fopen(path, "r");
    bool found = (f != NULL);
    if (f != NULL)
    {
        char line[BUFFER_SIZE];

        while (fgets(line, BUFFER_SIZE, f) != NULL)
        {
            remove_newline(line);

            // line + 5 = skip past "room " / "mute "
            if (strncmp(line, "room ", 5) == 0)
            {
                if (valid_name(line + 5))   // also checks it fits in MAX_NAME_LEN
                    strcpy(client->room, line + 5);
            }
            else if (strncmp(line, "mute ", 5) == 0 && client->muted_count < MAX_MUTED)
            {
                if (valid_name(line + 5))
                {
                    strcpy(client->muted[client->muted_count], line + 5);
                    client->muted_count++;
                }
            }
        }
        fclose(f);
    }

    pthread_mutex_unlock(&state_lock);
    return found;
}

// Appends one private message to their messages file
void save_private_message(const char name[], const char message[])
{
    char path[FILE_PATH_LEN];
    messages_path(path, name);

    pthread_mutex_lock(&state_lock);

    FILE *f = fopen(path, "a");     // append, keep the old ones
    if (f != NULL)
    {
        fprintf(f, "%s\n", message);
        fclose(f);
    }

    pthread_mutex_unlock(&state_lock);
}

// Replays their saved private messages. Muted senders are filtered out
// here instead of when saving, so muting someone later still hides them.
// Hold client_list_lock before calling.
void send_private_messages(int sd, struct sockaddr_in *address, ClientNode *client)
{
    char path[FILE_PATH_LEN];
    messages_path(path, client->name);

    pthread_mutex_lock(&state_lock);

    FILE *f = fopen(path, "r");
    if (f != NULL)
    {
        send_to_client(sd, address, "--- Your private messages ---");

        char line[MESSAGE_SIZE];
        while (fgets(line, MESSAGE_SIZE, f) != NULL)
        {
            remove_newline(line);

            // Lines are "Bob: hi" - grab the name before the ':'
            char sender[MESSAGE_SIZE];
            get_sender(line, sender);

            if (!is_muted(client, sender))
                send_to_client(sd, address, line);
        }
        fclose(f);

        send_to_client(sd, address, "--- End of private messages ---");
    }

    pthread_mutex_unlock(&state_lock);
}

// For rename$: move their saved files over to the new name
void rename_state(const char old_name[], const char new_name[])
{
    char old_path[FILE_PATH_LEN], new_path[FILE_PATH_LEN];

    pthread_mutex_lock(&state_lock);

    settings_path(old_path, old_name);
    settings_path(new_path, new_name);
    rename(old_path, new_path);     // fine if the file doesn't exist, it just fails

    messages_path(old_path, old_name);
    messages_path(new_path, new_name);
    rename(old_path, new_path);

    pthread_mutex_unlock(&state_lock);
}

// ---------- Activity min-heap ----------
// heap_swap, sift_up, sift_down and heap_find don't lock,
// so hold heap_lock before calling them.

void heap_swap(int a, int b)
{
    HeapEntry temp = heap[a];
    heap[a] = heap[b];
    heap[b] = temp;
}

// Bubble up while smaller than the parent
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

// Push down while bigger than a child (swap with the smaller child)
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
            break;      // in the right spot already
        heap_swap(i, smallest);
        i = smallest;
    }
}

// Index in the heap, or -1. Just a linear search, fine for 100 clients.
int heap_find(const struct sockaddr_in *address)
{
    for (int i = 0; i < heap_size; i++)
    {
        if (same_address(&heap[i].address, address))
            return i;
    }
    return -1;
}

// New client, counts as active right now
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

void heap_remove(const struct sockaddr_in *address)
{
    pthread_mutex_lock(&heap_lock);

    int i = heap_find(address);
    if (i != -1)
    {
        // Move the last entry into the hole, then fix its position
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

// They sent something, so reset their timer
void heap_touch(const struct sockaddr_in *address)
{
    pthread_mutex_lock(&heap_lock);

    int i = heap_find(address);
    if (i != -1)
    {
        heap[i].last_active = time(NULL);
        heap[i].pinged = false;
        sift_down(i);   // time only went up, so it can only move down
    }

    pthread_mutex_unlock(&heap_lock);
}

// Kicks out someone who never answered the ping and lets everyone know
void remove_inactive_client(int sd, struct sockaddr_in *address)
{
    pthread_rwlock_wrlock(&client_list_lock);

    ClientNode *client = find_client_by_address(address);
    if (client != NULL)
    {
        send_to_client(sd, &client->address, INACTIVE_MSG);
        printf("%s removed for inactivity\n", client->name);

        char notice[MESSAGE_SIZE];
        snprintf(notice, MESSAGE_SIZE, "%s has been removed from the chat (inactive)",
                 client->name);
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

// Looks at heap[i] and its children, pinging or marking for removal
// everyone who has been quiet too long.
// Because a parent is never newer than its children, if heap[i] isn't
// overdue then nobody below it is either, so we can stop there.
// Hold heap_lock before calling.
void check_inactive(int sd, int i, time_t now, struct sockaddr_in to_remove[], int *remove_count)
{
    if (i >= heap_size)
        return;
    if (now - heap[i].last_active < inactivity_limit)
        return;     // not overdue, and neither is anyone below

    if (!heap[i].pinged)
    {
        // Been quiet too long, see if they're still around
        send_to_client(sd, &heap[i].address, "ping$");
        heap[i].pinged = true;
        heap[i].ping_time = now;
    }
    else if (now - heap[i].ping_time >= PING_TIMEOUT_SEC)
    {
        // No ret-ping$ back. Don't remove them here - we're holding
        // heap_lock and removing needs client_list_lock (lock order!)
        to_remove[*remove_count] = heap[i].address;
        (*remove_count)++;
    }

    check_inactive(sd, 2 * i + 1, now, to_remove, remove_count);   // left child
    check_inactive(sd, 2 * i + 2, now, to_remove, remove_count);   // right child
}

// Runs in the background, checks the heap every second
void *monitor_thread(void *arg)
{
    int sd = *(int *)arg;

    while (1)
    {
        sleep(1);

        time_t now = time(NULL);
        struct sockaddr_in to_remove[MAX_CLIENTS];
        int remove_count = 0;

        pthread_mutex_lock(&heap_lock);
        check_inactive(sd, 0, now, to_remove, &remove_count);   // start at the top
        pthread_mutex_unlock(&heap_lock);

        // Lock released, now it's safe to take client_list_lock
        for (int i = 0; i < remove_count; i++)
            remove_inactive_client(sd, &to_remove[i]);
    }

    return NULL;
}

// ---------- Client list ----------
// None of these lock, the caller needs client_list_lock.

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

// Who sent this? (look up by IP + port)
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

// Unlinks the client, saves their state and frees them.
// Needs the WRITE lock.
void remove_client(ClientNode *client)
{
    if (client_list_head == client)
    {
        client_list_head = client->next;
    }
    else
    {
        // Find the node before it and point it past this one
        ClientNode *prev = client_list_head;
        while (prev->next != client)
            prev = prev->next;
        prev->next = client->next;
    }

    // Has to happen before free(), the data is gone after that
    save_state(client);

    heap_remove(&client->address);
    client_count--;
    free(client);
}

void send_to_room(int sd, const char room[], char message[])
{
    ClientNode *current = client_list_head;
    while (current != NULL)
    {
        if (strcmp(current->room, room) == 0)
            send_to_client(sd, &current->address, message);
        current = current->next;
    }
}

// conn$ name  (write lock, adds to the list)
void *handle_conn(void *arg)
{
    RequestArgs *args = arg;
    char reply[MESSAGE_SIZE];
    bool connected = false;

    pthread_rwlock_wrlock(&client_list_lock);

    if (!valid_name(args->content))
    {
        snprintf(reply, MESSAGE_SIZE,
                 "Name can only use letters, numbers and _ (up to %d characters): conn$ your_name",
                 MAX_NAME_LEN - 1);
    }
    else if (find_client_by_address(&args->client_address) != NULL)
    {
        snprintf(reply, MESSAGE_SIZE, "You are already connected");
    }
    else if (find_client_by_name(args->content) != NULL)
    {
        snprintf(reply, MESSAGE_SIZE, "The name %s is already taken, try another one",
                 args->content);
    }
    else if (client_count == MAX_CLIENTS)
    {
        snprintf(reply, MESSAGE_SIZE, "Sorry, the chat is full");
    }
    else
    {
        // New node goes at the front of the list
        ClientNode *node = malloc(sizeof(ClientNode));
        strcpy(node->name, args->content);
        node->address = args->client_address;
        node->muted_count = 0;
        strcpy(node->room, DEFAULT_ROOM);

        // Returning user? Bring back their old room and mutes.
        // Their room might be gone after a server restart, so open it again
        // (and fall back to the lobby if we're out of rooms).
        bool returning = load_state(node);
        if (!open_room(node->room))
            strcpy(node->room, DEFAULT_ROOM);

        node->next = client_list_head;
        client_list_head = node;
        client_count++;
        heap_insert(&node->address);

        if (returning)
        {
            printf("%s reconnected (port %d)\n", node->name, ntohs(node->address.sin_port));
            snprintf(reply, MESSAGE_SIZE,
                     "Welcome back %s, you have successfully connected to the chat\n"
                     "You are in room %s",
                     node->name, node->room);
        }
        else
        {
            printf("%s connected (port %d)\n", node->name, ntohs(node->address.sin_port));
            snprintf(reply, MESSAGE_SIZE, "Hi %s, you have successfully connected to the chat",
                     node->name);
        }
        connected = true;
    }

    pthread_rwlock_unlock(&client_list_lock);

    send_to_client(args->sd, &args->client_address, reply);

    if (connected)
    {
        // History and private messages need their mute list, so lock again
        // and look them up again. Don't reuse node, they could've left and
        // been freed by now.
        pthread_rwlock_rdlock(&client_list_lock);
        ClientNode *me = find_client_by_address(&args->client_address);
        if (me != NULL)
        {
            send_history(args->sd, me);
            send_private_messages(args->sd, &args->client_address, me);
        }
        pthread_rwlock_unlock(&client_list_lock);
    }

    free(args);
    return NULL;
}

// say$ msg  (read lock)
void *handle_say(void *arg)
{
    RequestArgs *args = arg;

    pthread_rwlock_rdlock(&client_list_lock);

    ClientNode *sender = find_client_by_address(&args->client_address);
    if (sender == NULL)
    {
        send_to_client(args->sd, &args->client_address, NOT_CONNECTED_MSG);
    }
    else if (strlen(args->content) == 0)
    {
        send_to_client(args->sd, &args->client_address, EMPTY_MSG);
    }
    else
    {
        char message[MESSAGE_SIZE];
        snprintf(message, MESSAGE_SIZE, "%s: %s", sender->name, args->content);
        add_to_history(sender->room, message);

        // Everyone in the same room gets it (sender included, so it shows
        // up in their own chat), unless they've muted the sender
        ClientNode *current = client_list_head;
        while (current != NULL)
        {
            if (strcmp(current->room, sender->room) == 0 && !is_muted(current, sender->name))
                send_to_client(args->sd, &current->address, message);
            current = current->next;
        }
    }

    pthread_rwlock_unlock(&client_list_lock);

    free(args);
    return NULL;
}

// sayto$ name msg  (read lock)
void *handle_sayto(void *arg)
{
    RequestArgs *args = arg;

    // "Bob How are you?" -> split at the first space
    char *message = strchr(args->content, ' ');
    if (message == NULL)
    {
        send_to_client(args->sd, &args->client_address, "Usage: sayto$ name message");
        free(args);
        return NULL;
    }
    *message = '\0';    // content is now just "Bob"
    message++;          // and message is "How are you?"
    char *recipient_name = args->content;

    char reply[MESSAGE_SIZE];
    char private_message[MESSAGE_SIZE];

    pthread_rwlock_rdlock(&client_list_lock);

    ClientNode *sender = find_client_by_address(&args->client_address);
    ClientNode *recipient = find_client_by_name(recipient_name);

    if (sender == NULL)
    {
        strcpy(reply, NOT_CONNECTED_MSG);
    }
    else if (strlen(message) == 0)
    {
        strcpy(reply, EMPTY_MSG);
    }
    else if (!valid_name(recipient_name))
    {
        // not a real name (e.g. "../x"), so never use it as a file name
        snprintf(reply, MESSAGE_SIZE, "No user named %s", recipient_name);
    }
    else if (recipient == NULL && user_known(recipient_name))
    {
        // Offline but we know them - save it, they'll see it when they're back
        snprintf(private_message, MESSAGE_SIZE, "%s: %s", sender->name, message);
        save_private_message(recipient_name, private_message);
        snprintf(reply, MESSAGE_SIZE,
                 "%s is offline, they will get your message when they are back",
                 recipient_name);
    }
    else if (recipient == NULL)
    {
        snprintf(reply, MESSAGE_SIZE, "No user named %s", recipient_name);
    }
    else
    {
        // Skip it if they've muted the sender. Otherwise send it and also
        // save it so it's in their history next time.
        if (!is_muted(recipient, sender->name))
        {
            snprintf(private_message, MESSAGE_SIZE, "%s: %s", sender->name, message);
            send_to_client(args->sd, &recipient->address, private_message);
            save_private_message(recipient->name, private_message);
        }

        // Echo back to the sender so they can see it went through
        snprintf(reply, MESSAGE_SIZE, "[to %s] %s", recipient->name, message);
    }

    pthread_rwlock_unlock(&client_list_lock);

    send_to_client(args->sd, &args->client_address, reply);
    free(args);
    return NULL;
}

// mute$ name  (write lock, edits the requester's mute list)
void *handle_mute(void *arg)
{
    RequestArgs *args = arg;
    char reply[MESSAGE_SIZE] = "";   // empty = nothing to send back

    pthread_rwlock_wrlock(&client_list_lock);

    ClientNode *client = find_client_by_address(&args->client_address);

    if (client == NULL)
    {
        strcpy(reply, NOT_CONNECTED_MSG);
    }
    else if (!valid_name(args->content) ||
             (find_client_by_name(args->content) == NULL && !user_known(args->content)))
    {
        // Online users and offline users we have saved state for can both
        // be muted. valid_name first, so a too-long name can't overflow muted[]
        snprintf(reply, MESSAGE_SIZE, "No user named %s", args->content);
    }
    else if (strcmp(client->name, args->content) == 0)
    {
        strcpy(reply, "You can't mute yourself");
    }
    else if (is_muted(client, args->content))
    {
        // already muted, nothing to do
    }
    else if (client->muted_count == MAX_MUTED)
    {
        snprintf(reply, MESSAGE_SIZE, "You can't mute more than %d people", MAX_MUTED);
    }
    else
    {
        strcpy(client->muted[client->muted_count], args->content);
        client->muted_count++;
    }

    pthread_rwlock_unlock(&client_list_lock);

    if (strlen(reply) > 0)
        send_to_client(args->sd, &args->client_address, reply);
    free(args);
    return NULL;
}

// unmute$ name  (write lock)
void *handle_unmute(void *arg)
{
    RequestArgs *args = arg;
    char reply[MESSAGE_SIZE] = "";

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
                // Move the last name into this slot and shrink by one.
                // Don't strcpy if it's already the last one - copying onto
                // itself is undefined and actually crashed on macOS.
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

// rename$ new_name  (write lock)
void *handle_rename(void *arg)
{
    RequestArgs *args = arg;
    char reply[MESSAGE_SIZE];

    pthread_rwlock_wrlock(&client_list_lock);

    ClientNode *client = find_client_by_address(&args->client_address);

    if (client == NULL)
    {
        strcpy(reply, NOT_CONNECTED_MSG);
    }
    else if (!valid_name(args->content))
    {
        snprintf(reply, MESSAGE_SIZE,
                 "Name can only use letters, numbers and _ (up to %d characters)",
                 MAX_NAME_LEN - 1);
    }
    else if (find_client_by_name(args->content) != NULL || user_known(args->content))
    {
        // Offline users' names count as taken too, otherwise you could
        // rename to Bob and get all of Bob's saved stuff
        snprintf(reply, MESSAGE_SIZE, "The name %s is already taken, try another one",
                 args->content);
    }
    else
    {
        char old_name[MAX_NAME_LEN];
        strcpy(old_name, client->name);
        strcpy(client->name, args->content);

        rename_state(old_name, client->name);

        // Update everyone's mute lists so they still have this person muted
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
        snprintf(reply, MESSAGE_SIZE, "You are now known as %s", client->name);
    }

    pthread_rwlock_unlock(&client_list_lock);

    send_to_client(args->sd, &args->client_address, reply);
    free(args);
    return NULL;
}

// disconn$  (write lock)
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

    // Always send bye, even if they weren't connected, so their client exits
    send_to_client(args->sd, &args->client_address, DISCONNECT_MSG);
    free(args);
    return NULL;
}

// kick$ name  (write lock). Admin only, i.e. sender is on ADMIN_PORT.
void *handle_kick(void *arg)
{
    RequestArgs *args = arg;
    char reply[MESSAGE_SIZE] = "";

    pthread_rwlock_wrlock(&client_list_lock);

    ClientNode *target = find_client_by_name(args->content);

    if (ntohs(args->client_address.sin_port) != ADMIN_PORT)
    {
        strcpy(reply, "Only the admin can use kick$");
    }
    else if (target == NULL)
    {
        snprintf(reply, MESSAGE_SIZE, "No user named %s", args->content);
    }
    else if (same_address(&target->address, &args->client_address))
    {
        strcpy(reply, "You can't kick yourself");
    }
    else
    {
        // Tell them before remove_client frees their address
        send_to_client(args->sd, &target->address, KICKED_MSG);
        printf("%s was kicked\n", target->name);

        char notice[MESSAGE_SIZE];
        snprintf(notice, MESSAGE_SIZE, "%s has been removed from the chat", target->name);
        remove_client(target);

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

// join$ room  (write lock, changes their room)
void *handle_join(void *arg)
{
    RequestArgs *args = arg;
    char reply[MESSAGE_SIZE];
    bool joined = false;

    pthread_rwlock_wrlock(&client_list_lock);

    ClientNode *client = find_client_by_address(&args->client_address);

    if (client == NULL)
    {
        strcpy(reply, NOT_CONNECTED_MSG);
    }
    else if (!valid_name(args->content))
    {
        snprintf(reply, MESSAGE_SIZE,
                 "Room name can only use letters, numbers and _ (up to %d characters)",
                 MAX_NAME_LEN - 1);
    }
    else if (strcmp(client->room, args->content) == 0)
    {
        snprintf(reply, MESSAGE_SIZE, "You are already in room %s", client->room);
    }
    else if (!open_room(args->content))
    {
        snprintf(reply, MESSAGE_SIZE, "Sorry, no more rooms can be created (max %d)", MAX_ROOMS);
    }
    else
    {
        char notice[MESSAGE_SIZE];

        // The order here matters: announce to the new room BEFORE moving
        // them, and to the old room AFTER, so they don't see either notice
        snprintf(notice, MESSAGE_SIZE, "%s joined the room", client->name);
        send_to_room(args->sd, args->content, notice);

        char old_room[MAX_NAME_LEN];
        strcpy(old_room, client->room);
        strcpy(client->room, args->content);

        snprintf(notice, MESSAGE_SIZE, "%s left the room", client->name);
        send_to_room(args->sd, old_room, notice);

        printf("%s moved from %s to %s\n", client->name, old_room, client->room);
        snprintf(reply, MESSAGE_SIZE, "You joined room %s", client->room);
        joined = true;
    }

    pthread_rwlock_unlock(&client_list_lock);

    send_to_client(args->sd, &args->client_address, reply);

    // Catch them up on the new room. Needs their mute list, so lock again
    // and look them up again (same as in handle_conn).
    if (joined)
    {
        pthread_rwlock_rdlock(&client_list_lock);
        ClientNode *me = find_client_by_address(&args->client_address);
        if (me != NULL)
            send_history(args->sd, me);
        pthread_rwlock_unlock(&client_list_lock);
    }

    free(args);
    return NULL;
}

// rooms$  (read lock)
// Lists rooms that have people in them, like:
//   lobby: Alice Eve
//   games: Bob
void *handle_rooms(void *arg)
{
    RequestArgs *args = arg;
    char reply[MESSAGE_SIZE];

    pthread_rwlock_rdlock(&client_list_lock);

    ClientNode *me = find_client_by_address(&args->client_address);

    if (me == NULL)
    {
        strcpy(reply, NOT_CONNECTED_MSG);
    }
    else
    {
        snprintf(reply, MESSAGE_SIZE, "You are in %s. Rooms:", me->room);

        ClientNode *a = client_list_head;
        while (a != NULL)
        {
            // Skip a's room if someone earlier in the list already had it,
            // so each room only gets printed once
            bool seen_before = false;
            for (ClientNode *b = client_list_head; b != a; b = b->next)
            {
                if (strcmp(b->room, a->room) == 0)
                    seen_before = true;
            }

            if (!seen_before)
            {
                append(reply, "\n  ");
                append(reply, a->room);
                append(reply, ":");
                for (ClientNode *b = a; b != NULL; b = b->next)
                {
                    if (strcmp(b->room, a->room) == 0)
                    {
                        append(reply, " ");
                        append(reply, b->name);
                    }
                }
            }
            a = a->next;
        }
    }

    pthread_rwlock_unlock(&client_list_lock);

    send_to_client(args->sd, &args->client_address, reply);
    free(args);
    return NULL;
}

// Receives every request and hands it off to a new handler thread
void *listener_thread(void *arg)
{
    int sd = *(int *)arg;

    while (1)
    {
        char client_request[BUFFER_SIZE];
        struct sockaddr_in client_address;

        // Waits here until something arrives.
        // BUFFER_SIZE - 1 leaves space to add the '\0' ourselves.
        int rc = udp_socket_read(sd, &client_address, client_request, BUFFER_SIZE - 1);
        if (rc <= 0)
            continue;
        client_request[rc] = '\0';

        // Each request gets its own malloc'd copy, otherwise the next loop
        // would overwrite it while the handler thread is still using it.
        // The handler frees it when done.
        RequestArgs *args = malloc(sizeof(RequestArgs));
        args->sd = sd;
        args->client_address = client_address;

        enum RequestType type = parse_request(client_request, args->content);

        // Anything they send counts as activity (no-op if not connected)
        heap_touch(&client_address);

        // ret-ping$ is only there to reset the timer, which we just did
        if (type == REQ_RET_PING)
        {
            free(args);
            continue;
        }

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
        case REQ_JOIN:
            handler = handle_join;
            break;
        case REQ_ROOMS:
            handler = handle_rooms;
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

        // Detached because we never join these, they clean up on their own
        pthread_t tid;
        pthread_create(&tid, NULL, handler, args);
        pthread_detach(tid);
    }

    return NULL;
}

int main(int argc, char *argv[])
{
    // No stdout buffering, otherwise logs go missing when redirected to a file
    setbuf(stdout, NULL);

    int sd = udp_socket_open(SERVER_PORT);
    assert(sd > -1);

    // set pinging time instead of 5 minutes for easier testing
    if (argc > 1)
        inactivity_limit = atoi(argv[1]);

    open_room(DEFAULT_ROOM);

    // Fails if the folder's already there, which is fine
    mkdir(STATE_DIR, 0755);

    printf("Server is listening on port %d\n", SERVER_PORT);
    printf("Inactive clients are pinged after %d seconds\n", inactivity_limit);

    pthread_t monitor, listener;
    pthread_create(&monitor, NULL, monitor_thread, &sd);
    pthread_create(&listener, NULL, listener_thread, &sd);

    // Listener never returns, so this keeps main (and the server) running
    pthread_join(listener, NULL);

    return 0;
}
