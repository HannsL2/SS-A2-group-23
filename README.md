# SS-A2-group-23

Multithreaded chat server and client in C, communicating over UDP.

## Build and run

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

## Requests

| Request | Effect |
|---|---|
| `conn$ name` | Connect. Names are 1–63 characters: letters, digits and `_` only. |
| `say$ msg` | Send to everyone in your room (including yourself). |
| `sayto$ name msg` | Private message. If the user is offline, it is saved for them. |
| `mute$ name` / `unmute$ name` | Hide or show messages from that user. No reply. |
| `rename$ new_name` | Change your name. Names of online and offline users are taken. |
| `disconn$` | Disconnect. The client exits. |
| `kick$ name` | Admin only (port 6666). The user is told, removed, and everyone else is notified. |
| `join$ room` | Move to a room, creating it if needed. |
| `rooms$` | List the rooms that have people in them, with who is in each. |

## Core features

- **Client**: a sender thread reads input and a listener thread receives messages. `ping$` is answered automatically and not shown. The client exits when it is disconnected, kicked or removed for inactivity.
- **Server**: a listener thread receives every packet and starts a detached request-servicing thread for it, with one handler function per request type.
- **Client list**: a linked list of clients holding name, address (IP and port), mute list and room. It is protected by a `pthread_rwlock`. `say$`, `sayto$` and `rooms$` take the read lock. Requests that change a client (connect, disconnect, mute, unmute, rename, kick, join) take the write lock.
- **History**: each room keeps its last 15 broadcasts in a circular buffer protected by a mutex. A client sees the history when connecting and when joining a room.
- **Inactivity**: a min-heap of `(last_active, address)` entries, protected by a mutex, keeps the least recently active client at the top. Every request updates the sender's timestamp. A monitor thread checks the top entry once a second. After the timeout it sends `ping$`, and if no `ret-ping$` arrives within 5 seconds the client is removed and everyone is notified.

## Extensions

### Chat rooms

Everyone starts in `lobby`. Each client stores its room name, so broadcasts and history are per room. Other members are told when someone joins or leaves a room. Up to 20 rooms can exist.

### Reconnection with state

State is kept in text files in `state/`:

- `<name>.settings` holds the user's room and mute list. It is written whenever the user leaves, whether by disconnecting, being kicked or being removed for inactivity.
- `<name>.messages` holds every private message sent to the user, including ones sent while they were offline.

When a known name connects, the room and mutes are restored and the private message history is replayed. Messages from muted users are filtered out at replay time, so muting someone later also hides their older messages. Renaming moves the files to the new name.

Names are limited to letters, digits and `_` because they are used as file names, which stops input like `../x` escaping the folder.

## Synchronisation

| Lock | Type | Protects |
|---|---|---|
| `client_list_lock` | rwlock | client list, client count |
| `rooms_lock` | mutex | rooms and their history |
| `heap_lock` | mutex | activity heap |
| `state_lock` | mutex | files in `state/` |

To avoid deadlock, `client_list_lock` is always taken first, and no thread requests it while holding another lock. For this reason the monitor thread copies the inactive client's address, releases `heap_lock`, and only then removes the client.

## Testing

We tested with a script that runs the server and several clients and checks every request and section above (48 checks). We also ran a stress test of 30 clients sending 3,600 mixed requests at the same time against a server built with ThreadSanitizer (`-fsanitize=thread`). All checks passed, with no data races reported.

## Limitations

- **No authentication.** Anyone can connect as an existing name and receive that user's saved state. Anyone who can bind port 6666 is the admin.
- **UDP is unreliable.** A lost `ping$` or `ret-ping$` removes an active client, and chat messages can be lost.
- **Only the top of the heap is checked each second.** If several clients go idle at once, they are pinged one after another rather than together.
- **Fixed limits:** 100 clients, 20 rooms, 20 mutes per client, 63-character names.
- **State is saved on leave.** If the server crashes, changes to mutes and rooms made during the session are lost (private messages are saved immediately).
- **Old messages keep the old name.** Saved private messages keep the sender's name from when they were sent.
- Empty rooms are never deleted.
