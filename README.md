# Multithreaded UDP Chat Server and Client

## Table of Contents

- [1. Introduction](#1-introduction)
- [2. Build and run](#2-build-and-run)
- [3. Requests](#3-requests)
- [4. Client](#4-client)
- [5. Server](#5-server)
- [6. Message history](#6-message-history)
- [7. Removing inactive clients](#7-removing-inactive-clients)
- [8. Synchronisation](#8-synchronisation)
- [9. Extensions](#9-extensions)
- [10. Testing](#10-testing)
- [11. Limitations](#11-limitations)

## 1. Introduction

This project is a multithreaded chat server and client written in C, communicating over UDP, developed for Software Systems Assignment 2. It implements every core request, the message history and the inactivity check from the brief, plus two extensions: chat rooms and reconnection with saved state.

| File | Contents |
|---|---|
| `chat_server.c` / `.h` | Server: data structures, locks, request handlers, threads |
| `chat_client.c` / `.h` | Client: sender and listener threads |
| `udp.h` | Provided UDP wrappers (`udp_socket_open`, `udp_socket_read`, `udp_socket_write`, `set_socket_addr`) |
| `Makefile` | Builds both programs with `-pthread` |

## 2. Build and run

```
make                      # builds chat_server and chat_client
./chat_server             # server on UDP port 12000
./chat_client             # client on any free port
./chat_client 6666        # admin client (the only one allowed to use kick$)
make clean
```

Each client writes incoming chat to its own file, `iChat_<port>.txt`. View it in a second terminal:

```
tail -f iChat_<port>.txt
```

The client prints the exact command on startup. We use one file per client instead of a single `iChat.txt` so that several clients on the same machine don't write to the same file.

For testing inactivity, pass the timeout in seconds to the server (the default is 300):

```
./chat_server 15
```

## 3. Requests

The part before the first `$` is the request type and the part after it is the content.

| Request | Effect |
|---|---|
| `conn$ name` | Connect. Names are 1–63 characters: letters, digits and `_` only. |
| `say$ msg` | Send to everyone in your room (including yourself). |
| `sayto$ name msg` | Private message. If the user is offline, it is saved for them. |
| `mute$ name` / `unmute$ name` | Hide or show messages from that user (online or offline). No reply. |
| `rename$ new_name` | Change your name. Names of online and offline users are taken. |
| `disconn$` | Disconnect. The client exits. |
| `kick$ name` | Admin only (port 6666). The user is told, removed, and everyone else is notified. |
| `join$ room` | Move to a room, creating it if needed (extension). |
| `rooms$` | List the rooms that have people in them, with who is in each (extension). |

## 4. Client

### 4.1 Overview

The client binds to any free UDP port (or the port given on the command line) and runs two threads:

- **Sender thread** reads what the user types and sends it to the server as-is.
- **Listener thread** receives messages from the server and appends them to the chat file. `ping$` is answered with `ret-ping$` automatically and not shown.

The client exits when it is disconnected, kicked or removed for inactivity.

### 4.2 Functions

| Function | Purpose |
|---|---|
| `main` | Binds to the port given on the command line or to any free port, finds the actual port with `getsockname`, creates an empty `iChat_<port>.txt`, starts both threads, and waits for the sender to finish. |
| `sender_thread` | Reads lines with `fgets`, strips the newline, and sends non-empty lines to the server. |
| `listener_thread` | Answers `ping$` with `ret-ping$` without showing it, writes every other message to the chat file, and exits when it receives the disconnect, kick or inactivity message. |
| `show_message` | Appends one line to the chat file. |

## 5. Server

### 5.1 Overview

The server binds to UDP port 12000 and runs two long-lived threads:

- **Listener thread** receives every packet and starts a detached request-servicing thread for it, with one handler function per request type.
- **Monitor thread** checks for inactive clients once a second (see [section 7](#7-removing-inactive-clients)).

Connected clients are kept in a linked list. Each node holds the client's name, address (IP and port), mute list and room. The list is protected by a `pthread_rwlock`.

### 5.2 Life of a request

1. The client's sender thread sends the typed line, for example `say$ hi`, as-is.
2. The server's `listener_thread` receives it and copies it into a newly allocated `RequestArgs` (socket, sender address, content).
3. `parse_request` splits it at the first `$` into a request type and its content.
4. `heap_touch` marks the sender as active. A `ret-ping$` stops here.
5. A detached thread is started on the matching `handle_*` function. The handler takes the lock it needs, does the work, replies, and frees its `RequestArgs`.

### 5.3 Request handlers

Each handler runs in its own thread. Handlers that only read the list take the read lock, and handlers that change a client take the write lock.

| Handler | Lock | Notes |
|---|:---:|---|
| `handle_conn` | write | Validates the name, creates the node, and loads any saved state. After unlocking it re-takes a read lock and looks the client up again before sending history and private messages (both need the mute list), because the client may have left in between. |
| `handle_say` | read | Formats `name: msg`, adds it to the room history, and sends it to everyone in the room who hasn't muted the sender. |
| `handle_sayto` | read | Delivers the message and saves it, or only saves it if the recipient is offline but known. It does nothing if the recipient has muted the sender. The sender gets an `[to name]` echo. |
| `handle_mute` / `handle_unmute` | write | Add the name to, or remove it from, the client's fixed-size mute array. Mute accepts online users and offline users with saved state. Unmute moves the last entry into the freed slot. |
| `handle_rename` | write | Changes the name, moves the user's state files, and updates other clients' mute lists so existing mutes still apply. |
| `handle_disconn` | write | Removes the client. It always replies `Disconnected. Bye!` so the client exits. |
| `handle_kick` | write | Only works from port 6666. Notifies the target, removes them, and tells everyone. |
| `handle_join` | write | Announces the arrival to the new room, changes the client's room, announces the departure to the old room, then (under a read lock) sends the new room's history. This order means the client doesn't receive its own notices. |
| `handle_rooms` | read | Lists each occupied room once along with its members. It skips a room if an earlier client in the list is already in it. |

### 5.4 Client list

These functions do not lock, so the caller must hold `client_list_lock`.

| Function | Purpose |
|---|---|
| `find_client_by_name` | Linear search by chat name (used by `sayto$`, `mute$`, `kick$`). |
| `find_client_by_address` | Linear search by IP and port, to find who sent a request. |
| `remove_client` | Unlinks the node, saves the user's state, removes them from the heap, and frees the node. Every way of leaving (disconnect, kick, inactivity) goes through this one function. |
| `send_to_room` | Sends a message to every client in a given room. |

### 5.5 Parsing and helpers

| Function | Purpose |
|---|---|
| `parse_request` | Splits `type$ content`, strips leading spaces from the content, and returns a `RequestType`. |
| `valid_name` | Checks a user or room name: 1–63 characters, letters, digits and `_` only. |
| `same_address` | Compares two addresses by IP and port. Clients are identified by address, since names can change. |
| `is_muted` | Checks whether a client has muted a given name. |
| `send_to_client` | Sends one message, including its `'\0'`. All server output goes through this function. |
| `append` | Length-checked `strcat` into a `MESSAGE_SIZE` buffer. `handle_rooms` uses it to build its reply. |
| `get_sender` | Copies the name before the `:` in a message such as `Bob: hi`. Used to skip muted senders in history and private messages. |

Incoming requests use `BUFFER_SIZE` (1024 bytes). Outgoing messages use `MESSAGE_SIZE` (`BUFFER_SIZE + 128`), because they add a name and some text of our own to the request's content.

## 6. Message history

### 6.1 Overview

Each room keeps its last 15 broadcasts in a circular buffer protected by `rooms_lock`. A client sees the history when connecting and when joining a room, without messages from anyone they have muted.

### 6.2 Implementation

These functions lock `rooms_lock` themselves.

| Function | Purpose |
|---|---|
| `find_room` | Returns the room with a given name, or `NULL` if there is none. |
| `open_room` | Creates the room if it doesn't exist. Returns false when the 20-room limit is reached. |
| `add_to_history` | Writes a message into the room's circular buffer at `history_next`, then advances it modulo 15. Once the buffer is full, this overwrites the oldest message. |
| `send_history` | Sends the client's room buffer oldest-first, skipping senders they have muted. The oldest message is in slot 0 until the buffer is full, and in slot `history_next` after that. The caller also holds `client_list_lock`, since it reads the mute list. |

## 7. Removing inactive clients

### 7.1 Overview

A min-heap of `(last_active, address)` entries, protected by `heap_lock`, keeps the least recently active client at the top. Every request updates the sender's timestamp.

Once a second, the monitor thread starts at the top of the heap and walks down only while entries are overdue. A parent is never newer than its children, so every idle client is found in the same pass without visiting the rest of the heap. After the timeout it sends `ping$`, and if no `ret-ping$` arrives within 5 seconds the client is removed and everyone is notified.

### 7.2 Implementation

`heap_insert`, `heap_remove` and `heap_touch` lock `heap_lock`. The other heap functions expect the caller to hold it.

| Function | Purpose |
|---|---|
| `heap_insert` | Adds a new client with the current time, then sifts it up. |
| `heap_touch` | Updates the timestamp and clears the ping flag. The timestamp only increases, so it only sifts down. |
| `heap_remove` | Moves the last entry into the removed slot, then sifts up and down to restore heap order. |
| `sift_up` / `sift_down` / `heap_swap` | Standard array-heap operations (parent `(i-1)/2`, children `2i+1` and `2i+2`). |
| `heap_find` | Linear search by address. This is fine at 100 clients, though an index map would make it O(1). |
| `check_inactive` | Starting from an index, sends `ping$` to each client silent past the limit and flags them for removal if 5 seconds pass with no reply. It then checks both children, but stops at any entry that isn't overdue, because nothing below it can be overdue either. |
| `monitor_thread` | Every second, calls `check_inactive` from the top of the heap, releases `heap_lock`, then removes every flagged client. |
| `remove_inactive_client` | Takes the write lock, notifies the client, removes them and tells everyone. It is called after `heap_lock` is released. |

## 8. Synchronisation

| Lock | Type | Protects |
|---|---|---|
| `client_list_lock` | rwlock | client list, client count |
| `rooms_lock` | mutex | rooms and their history |
| `heap_lock` | mutex | activity heap |
| `state_lock` | mutex | files in `state/` |

`say$`, `sayto$` and `rooms$` take the read lock on `client_list_lock`. Requests that change a client (connect, disconnect, mute, unmute, rename, kick, join) take the write lock.

To avoid deadlock, `client_list_lock` is always taken first, and no thread requests it while holding another lock. For this reason the monitor thread copies the inactive clients' addresses, releases `heap_lock`, and only then removes them.

## 9. Extensions

### 9.1 Chat rooms

Everyone starts in `lobby`. Each client stores its room name, so broadcasts and history are per room. Other members are told when someone joins or leaves a room. Up to 20 rooms can exist.

### 9.2 Reconnection with saved state

State is kept in text files in `state/`:

- `<name>.settings` holds the user's room and mute list. It is written whenever the user leaves, whether by disconnecting, being kicked or being removed for inactivity.
- `<name>.messages` holds every private message sent to the user, including ones sent while they were offline.

When a known name connects, the room and mutes are restored and the private message history is replayed. Messages from muted users are filtered out at replay time, so muting someone later also hides their older messages. Renaming moves the files to the new name.

Names are limited to letters, digits and `_` because they are used as file names, which stops input like `../x` escaping the folder.

These functions lock `state_lock` themselves.

| Function | Purpose |
|---|---|
| `settings_path` / `messages_path` | Build `state/<name>.settings` and `state/<name>.messages`. |
| `user_known` | A name is known if it has a settings file. `sayto$` uses this to decide whether to save a message for an offline user, and `rename$` uses it to refuse names that are taken. |
| `save_state` / `load_state` | Write and read the `room <name>` line and the `mute <name>` lines. |
| `save_private_message` | Appends one line, such as `Bob: hi`, to the recipient's messages file. |
| `send_private_messages` | Replays the messages file, skipping lines whose sender (found with `get_sender`) is muted. |
| `rename_state` | Renames both files when the user renames. |

## 10. Testing

We tested by running the server with several clients and checking every request, the history, the inactivity ping (including several clients going idle at once) and both extensions. We also ran these tests against a server built with ThreadSanitizer (`gcc -fsanitize=thread`), which reported no data races.

## 11. Limitations

- **No authentication.** Anyone can connect as an existing name and receive that user's saved state. Anyone who can bind port 6666 is the admin.
- **UDP is unreliable.** A lost `ping$` or `ret-ping$` removes an active client, and chat messages can be lost.
- **Fixed limits:** 100 clients, 20 rooms, 20 mutes per client, 63-character names.
- **State is saved on leave.** If the server crashes, changes to mutes and rooms made during the session are lost (private messages are saved immediately).
- **Old messages keep the old name.** Saved private messages keep the sender's name from when they were sent.
- **Empty rooms are never deleted.**
