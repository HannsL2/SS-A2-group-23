CC = gcc
CFLAGS = -Wall -g -pthread

all: chat_server chat_client

chat_server: chat_server.c chat_server.h udp.h
	$(CC) $(CFLAGS) chat_server.c -o chat_server

chat_client: chat_client.c chat_client.h udp.h
	$(CC) $(CFLAGS) chat_client.c -o chat_client

clean:
	rm -f chat_server chat_client
