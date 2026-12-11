#include "chat_client.h"

// Appends a line to the chat file. Open it in another terminal with
// tail -f iChat_<port>.txt to watch the chat live.
void show_message(const char log_file[], const char message[])
{
    FILE *f = fopen(log_file, "a");
    if (f == NULL)
        return;
    fprintf(f, "%s\n", message);
    fclose(f);
}

// Reads what the user types and sends it to the server as-is
void *sender_thread(void *arg)
{
    ClientContext *ctx = arg;
    char line[BUFFER_SIZE];

    while (1)
    {
        printf("> ");
        fflush(stdout);     // otherwise "> " doesn't show until later

        // NULL means input ended (Ctrl+D)
        if (fgets(line, BUFFER_SIZE, stdin) == NULL)
            break;

        // get rid of the '\n' from pressing Enter
        int len = strlen(line);
        if (len > 0 && line[len - 1] == '\n')
            line[len - 1] = '\0';

        if (strlen(line) == 0)
            continue;

        // +1 to send the '\0' too.
        // We don't stop on disconn$ here - the listener exits once the
        // server replies with bye.
        udp_socket_write(ctx->sd, &ctx->server_addr, line, strlen(line) + 1);
    }

    return NULL;
}

// Waits for messages from the server and writes them to the chat file
void *listener_thread(void *arg)
{
    ClientContext *ctx = arg;
    char message[MESSAGE_SIZE];
    struct sockaddr_in responder_addr;

    while (1)
    {
        int rc = udp_socket_read(ctx->sd, &responder_addr, message, MESSAGE_SIZE - 1);
        if (rc <= 0)
            continue;
        message[rc] = '\0';

        // Server checking if we're alive - reply quietly, don't show it
        if (strcmp(message, "ping$") == 0)
        {
            char answer[] = "ret-ping$";
            udp_socket_write(ctx->sd, &ctx->server_addr, answer, sizeof(answer));
            continue;
        }

        show_message(ctx->log_file, message);

        // We've been disconnected / kicked / timed out, so quit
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
    // Optional port, e.g. ./chat_client 6666 for the admin.
    // 0 lets the OS pick any free port.
    int port = 0;
    if (argc > 1)
        port = atoi(argv[1]);

    ClientContext ctx;
    ctx.sd = udp_socket_open(port);
    assert(ctx.sd > -1);
    set_socket_addr(&ctx.server_addr, SERVER_IP, SERVER_PORT);

    // Find out which port we actually got
    struct sockaddr_in my_addr;
    socklen_t len = sizeof(my_addr);
    getsockname(ctx.sd, (struct sockaddr *)&my_addr, &len);
    port = ntohs(my_addr.sin_port);

    // Chat file is named after the port so each client has its own
    snprintf(ctx.log_file, FILE_NAME_LEN, "iChat_%d.txt", port);

    // Clear out anything left from an old run
    FILE *f = fopen(ctx.log_file, "w");
    if (f != NULL)
        fclose(f);

    printf("Client running on port %d\n", port);
    printf("To see the chat, run in another terminal: tail -f %s\n", ctx.log_file);
    printf("Start with: conn$ your_name\n");

    pthread_t sender, listener;
    pthread_create(&sender, NULL, sender_thread, &ctx);
    pthread_create(&listener, NULL, listener_thread, &ctx);

    // Wait for the sender to finish (Ctrl+D). Returning from main
    // ends the listener thread too.
    pthread_join(sender, NULL);

    close(ctx.sd);
    return 0;
}
