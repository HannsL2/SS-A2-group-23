# UDP Chat Server and Client (Software Systems Assignment 2)

## Table of Contents

- [1. Introduction](#1-introduction)
- [2. Build and run](#2-build-and-run)
- [3. Features and code overview](#3-features-and-code-overview)
- [4. Requests](#4-requests)
- [5. Message history](#5-message-history)
- [6. Removing inactive clients](#6-removing-inactive-clients)
- [7. Synchronisation](#7-synchronisation)
- [8. Chat rooms](#8-chat-rooms)
- [9. Reconnection with saved state](#9-reconnection-with-saved-state)
- [10. Testing](#10-testing)
- [11. Limitations](#11-limitations)

## 1. Introduction

This is Group 23's multithreaded chat server and client for Software Systems Assignment 2. They talk over UDP. It covers every core request in the brief, the message history and the inactivity check, plus two extensions: chat rooms and reconnection with saved state.

| File | Contents |
|---|---|
| [chat_server.c](chat_server.c) / [chat_server.h](chat_server.h) | Server: client list, request handlers, history, activity heap, saved state |
| [chat_client.c](chat_client.c) / [chat_client.h](chat_client.h) | Client: sender and listener threads |
| [udp.h](udp.h) | The provided UDP wrappers (`udp_socket_open`, `udp_socket_read`, `udp_socket_write`, `set_socket_addr`) |
| [Makefile](Makefile) | Builds both programs with `-pthread` |

## 2. Build and run

```sh
make                      # builds chat_server and chat_client
./chat_server             # server on UDP port 12000
./chat_client             # client on any free port
./chat_client 6666        # admin client (the only one allowed to use kick$)
```

Without `make`:

```sh
gcc -pthread chat_server.c -o chat_server
gcc -pthread chat_client.c -o chat_client
```

Each client writes the chat it receives to its own file, `iChat_<port>.txt`. Watch it in a second terminal:

```sh
tail -f iChat_<port>.txt
```

The client prints the exact command when it starts. We use one file per client, instead of a single `iChat.txt`, so that several clients on the same machine don't write to the same file.

To test inactivity without waiting 5 minutes, give the server a timeout in seconds: `./chat_server 15`.

## 3. Features and code overview

### 3.1 Features

| Section | What it does | Status |
|---|---|---|
| 1 · Client-server communication | Server on port 12000, clients on any free port | Done |
| 2 · Client | Sender and listener threads, two-terminal interface | Done |
| 2 · Server | Listener thread, one thread per request, linked list with a reader-writer lock | Done |
| 2 · Requests | `conn$`, `say$`, `sayto$`, `mute$`, `unmute$`, `rename$`, `disconn$`, `kick$` | Done |
| 3 · History at connection | Last 15 broadcasts in a circular buffer | Done |
| 4 · Remove inactive clients | Min-heap of activity times, `ping$` / `ret-ping$` | Done |
| 5 · Chat rooms | `join$` and `rooms$`, per-room broadcasts and history | Done (extension) |
| 5 · Reconnection with saved state | Rooms, mutes and private messages kept in files | Done (extension) |

### 3.2 Main functions

| Function | File | What it does |
|---|---|---|
| `sender_thread` | `chat_client.c` | Reads what the user types and sends it to the server |
| `listener_thread` (client) | `chat_client.c` | Receives messages, answers `ping$`, writes the chat file |
| `listener_thread` (server) | `chat_server.c` | Receives every packet and starts a handler thread for it |
| `parse_request` | `chat_server.c` | Splits `type$ content` and returns the request type |
| `handle_*` | `chat_server.c` | One handler per request type, e.g. `handle_say`, `handle_kick` |
| `remove_client` | `chat_server.c` | Unlinks, saves and frees a client. Every way of leaving goes through here |
| `add_to_history` / `send_history` | `chat_server.c` | Write to and replay a room's circular buffer |
| `monitor_thread` / `check_inactive` | `chat_server.c` | Ping quiet clients and remove those that don't answer |
| `save_state` / `load_state` | `chat_server.c` | Save and restore a user's room and mutes |

## 4. Requests

### 4.1 Try it

Start the server, then two clients in two terminals, and watch each client's chat file with `tail -f`:

1. In the first client type `conn$ Alice`, and in the second `conn$ Bob`. Each gets a welcome message.
2. Alice types `say$ hello everyone`. Both chat files show `Alice: hello everyone`.
3. Alice types `sayto$ Bob just for you`. Only Bob sees `Alice: just for you`. Alice sees `[to Bob] just for you`.
4. Bob types `mute$ Alice`. Alice's next `say$` no longer shows up for Bob. `unmute$ Alice` brings it back.
5. Bob types `disconn$`. He gets `Disconnected. Bye!` and his client exits.

### 4.2 Request list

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
| `join$ room` | Move to a room, creating it if needed (extension, see [section 8](#8-chat-rooms)). |
| `rooms$` | List the rooms that have people in them, and who is in each (extension). |

### 4.3 How a request is handled

1. The client's sender thread sends the typed line, for example `say$ hi`, as it is.
2. The server's listener thread receives it and copies it into a new `RequestArgs` (socket, sender address, content).
3. `parse_request` splits it at the first `$` into a request type and its content.
4. `heap_touch` marks the sender as active. A `ret-ping$` stops here.
5. A detached thread runs the matching `handle_*` function. The handler takes the lock it needs, does the work, replies, and frees its `RequestArgs`.

### 4.4 Implementation

- Clients are kept in a linked list. Each node holds the client's name, address (IP and port), mute list and room. Clients are found by address, since names can change.
- The client binds to any free port (or the one given on the command line) and finds out which port it got with `getsockname`. Its listener thread exits when it gets the disconnect, kick or inactivity message.
- Incoming requests use `BUFFER_SIZE` (1024 bytes). Outgoing messages use `MESSAGE_SIZE` (`BUFFER_SIZE + 128`), because they add a name and some text of our own to the request's content.

| Handler | Lock | Notes |
|---|:---:|---|
| `handle_conn` | write | Checks the name, creates the node and loads any saved state. Then it takes a read lock and looks the client up again before sending history and private messages, because the client may have left in between. |
| `handle_say` | read | Formats `name: msg`, adds it to the room history, and sends it to everyone in the room who hasn't muted the sender. |
| `handle_sayto` | read | Delivers and saves the message, or only saves it if the recipient is offline. Nothing is sent if the recipient has muted the sender. |
| `handle_mute` / `handle_unmute` | write | Add or remove a name in the client's mute list. |
| `handle_rename` | write | Changes the name, moves the saved files, and updates other clients' mute lists. |
| `handle_disconn` | write | Removes the client and always replies `Disconnected. Bye!`. |
| `handle_kick` | write | Only works from port 6666. Tells the target, removes them, and tells everyone else. |
| `handle_join` | write | Tells the new room, moves the client, tells the old room, then sends the new room's history. |
| `handle_rooms` | read | Lists each room with people in it, once, with its members. |

## 5. Message history

### 5.1 Overview

Each room keeps its last 15 broadcasts in a circular buffer. A new client sees them when connecting, and again when joining a room, without messages from anyone they have muted.

### 5.2 Implementation

| Function | What it does |
|---|---|
| `add_to_history` | Writes a message at `history_next`, then moves it on, wrapping round after 15. Once the buffer is full this overwrites the oldest message. |
| `send_history` | Sends the buffer oldest first, skipping muted senders. The oldest message is in slot 0 until the buffer fills, and at `history_next` after that. |
| `open_room` / `find_room` | Create and look up rooms (up to 20). |

These take `rooms_lock` themselves.

## 6. Removing inactive clients

### 6.1 Try it

Start the server with `./chat_server 15`, connect a client, and leave it alone. After 15 seconds the server sends `ping$`, which the client answers by itself, so it stays connected. A client that doesn't answer within 5 seconds (for example one that was killed) is removed, and everyone is told.

### 6.2 How it works

- A min-heap of `(last_active, address)` entries keeps the quietest client at the top. Every request updates the sender's time.
- Once a second, the monitor thread starts at the top of the heap and walks down only while entries are overdue. A parent is never newer than its children, so every idle client is found in one pass without looking at the rest of the heap.

### 6.3 Implementation

| Function | What it does |
|---|---|
| `heap_insert` / `heap_touch` / `heap_remove` | Add a client, update its time (it can only move down), or take it out. |
| `sift_up` / `sift_down` / `heap_swap` | Normal array-heap steps (parent `(i-1)/2`, children `2i+1` and `2i+2`). |
| `check_inactive` | Pings overdue clients and marks those who missed the ping, then checks both children. |
| `monitor_thread` | Every second, runs `check_inactive` from the top, releases `heap_lock`, then removes the marked clients. |
| `remove_inactive_client` | Takes the write lock, tells the client, removes them and tells everyone. |

## 7. Synchronisation

| Lock | Type | Protects |
|---|---|---|
| `client_list_lock` | rwlock | client list, client count |
| `rooms_lock` | mutex | rooms and their history |
| `heap_lock` | mutex | activity heap |
| `state_lock` | mutex | files in `state/` |

- `say$`, `sayto$` and `rooms$` take the read lock on the client list. Requests that change a client (connect, disconnect, mute, unmute, rename, kick, join) take the write lock.
- To avoid deadlock, `client_list_lock` is always taken first, and no thread asks for it while holding another lock. That's why the monitor thread copies the addresses it wants to remove, releases `heap_lock`, and only then removes them.

## 8. Chat rooms

### 8.1 Try it

1. With Alice and Bob connected, Bob types `join$ games`. Alice sees `Bob left the room`.
2. Alice's `say$` now only reaches the lobby, and Bob's only reaches `games`.
3. Either of them types `rooms$` to see `lobby: Alice` and `games: Bob`.

### 8.2 How it works

Everyone starts in `lobby`. Each client stores its room name, so broadcasts and history are per room. Other members are told when someone joins or leaves. Up to 20 rooms can exist.

## 9. Reconnection with saved state

### 9.1 Try it

1. Bob mutes Alice, joins `games`, then types `disconn$`.
2. Carol sends `sayto$ Bob see you later` while he's offline. Carol is told he'll get it when he's back.
3. Bob connects again with `conn$ Bob`. He's welcomed back into `games`, Alice is still muted, and Carol's message is replayed.

### 9.2 How it works

State is kept in text files in `state/`:

- `<name>.settings` holds the user's room and mute list. It's written whenever the user leaves, whether they disconnect, are kicked or are removed for being inactive.
- `<name>.messages` holds every private message sent to the user, including ones sent while they were offline.

Messages from muted users are filtered out when they're replayed, so muting someone later also hides their older messages. Renaming moves the files to the new name. Names are limited to letters, digits and `_` because they're used as file names, which stops input like `../x` escaping the folder.

| Function | What it does |
|---|---|
| `settings_path` / `messages_path` | Build `state/<name>.settings` and `state/<name>.messages`. |
| `user_known` | A name is known if it has a settings file. |
| `save_state` / `load_state` | Write and read the `room` and `mute` lines. |
| `save_private_message` / `send_private_messages` | Add one private message to the file, or replay the file. |
| `rename_state` | Rename both files when the user renames. |

These take `state_lock` themselves.

## 10. Testing

We tested by running the server with several clients and checking every request, the history, the inactivity ping (including several clients going idle at once) and both extensions. We also ran these tests against a server built with ThreadSanitizer (`gcc -fsanitize=thread`), which reported no data races.

## 11. Limitations

- **No authentication:** anyone can connect as an existing name and get that user's saved state. Anyone who can bind port 6666 is the admin.
- **UDP is unreliable:** a lost `ping$` or `ret-ping$` removes an active client, and chat messages can be lost.
- **Fixed limits:** 100 clients, 20 rooms, 20 mutes per client, 63-character names.
- **State is saved on leave:** if the server crashes, mute and room changes from that session are lost (private messages are saved straight away).
- **Old messages keep the old name:** saved private messages keep the sender's name from when they were sent.
- **Empty rooms are never deleted.**
