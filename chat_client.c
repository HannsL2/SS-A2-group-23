#include "chat_client.h"

// Adds one line to the end of the chat file.
// Watch it live in another terminal with: tail -f iChat_<port>.txt
void show_message(const char log_file[], const char message[])
{
    FILE *f = fopen(log_file, "a");     // "a" = append to the end
    if (f == NULL)
        return;
    fprintf(f, "%s\n", message);
    fclose(f);
}

// Sender thread: reads a line typed by the user (e.g. "say$ Hello")
// and sends the full request string to the server.
void *sender_thread(void *arg)
{
    ClientContext *ctx = arg;
    char line[BUFFER_SIZE];

    while (1)
    {
        printf("> ");
        fflush(stdout);     // make "> " show up before we wait for input

        // fgets reads one line of typing (like getline in C++).
        // It returns NULL if input ends (e.g. Ctrl+D)
        if (fgets(line, BUFFER_SIZE, stdin) == NULL)
            break;

        // fgets keeps the Enter key ('\n') at the end - remove it
        int len = strlen(line);
        if (len > 0 && line[len - 1] == '\n')
            line[len - 1] = '\0';

        // Ignore empty lines
        if (strlen(line) == 0)
            continue;

        // Send the text plus its '\0' end marker.
        // (After disconn$ we keep going: the listener ends the
        // program once the server's goodbye arrives.)
        udp_socket_write(ctx->sd, &ctx->server_addr, line, strlen(line) + 1);
    }

    return NULL;
}

// Listener thread: waits for incoming messages from the server
// and appends them to the chat file.
void *listener_thread(void *arg)
{
    ClientContext *ctx = arg;
    char message[BUFFER_SIZE];
    struct sockaddr_in responder_addr;

    while (1)
    {
        int rc = udp_socket_read(ctx->sd, &responder_addr, message, BUFFER_SIZE - 1);
        if (rc <= 0)
            continue;
        message[rc] = '\0';

        // The server is checking we're still here: answer automatically,
        // and don't show it in the chat
        if (strcmp(message, "ping$") == 0)
        {
            char answer[] = "ret-ping$";
            udp_socket_write(ctx->sd, &ctx->server_addr, answer, sizeof(answer));
            continue;
        }

        show_message(ctx->log_file, message);

        // The server said goodbye (or removed us): end the whole program
        if (strcmp(message, DISCONNECT_MSG) == 0 || strcmp(message, KICKED_MSG) == 0 ||
            strcmp(message, INACTIVE_MSG) == 0)
        {
            printf("\nDisconnected from the server.\n");
            exit(0);
        }
    }

    return NULL;
}

int main(int argc, char *argv[])
{
    // The admin client runs as: ./chat_client 6666
    int port = 0;
    if (argc > 1)
        port = atoi(argv[1]);

    ClientContext ctx;
    ctx.sd = udp_socket_open(port);
    assert(ctx.sd > -1);
    set_socket_addr(&ctx.server_addr, SERVER_IP, SERVER_PORT);

    // Ask the OS which port we actually got (useful when port was 0)
    struct sockaddr_in my_addr;
    socklen_t len = sizeof(my_addr);
    getsockname(ctx.sd, (struct sockaddr *)&my_addr, &len);
    port = ntohs(my_addr.sin_port);

    // Each client gets its own chat file, so clients don't mix up their chats
    snprintf(ctx.log_file, FILE_NAME_LEN, "iChat_%d.txt", port);

    // Start with an empty chat file ("w" wipes it)
    FILE *f = fopen(ctx.log_file, "w");
    if (f != NULL)
        fclose(f);

    printf("Client running on port %d\n", port);
    printf("To see the chat, run in another terminal: tail -f %s\n", ctx.log_file);
    printf("Start with: conn$ your_name\n");

    pthread_t sender, listener;
    pthread_create(&sender, NULL, sender_thread, &ctx);
    pthread_create(&listener, NULL, listener_thread, &ctx);

    // Wait until the user is done typing (disconn$ or Ctrl+D).
    // When main returns, the whole program ends, listener thread included.
    pthread_join(sender, NULL);

    close(ctx.sd);
    return 0;
}
