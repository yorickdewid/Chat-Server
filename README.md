Chat Server
=
[![CI](https://github.com/yorickdewid/Chat-Server/actions/workflows/ci.yml/badge.svg)](https://github.com/yorickdewid/Chat-Server/actions/workflows/ci.yml)

Simple chatroom in C loosely based on IRC. This project demonstrates the basic use of sockets and POSIX threads. There is no dedicated client required; any telnet or netcat client will do. Connect to the server on the specified port and address (default port `5000`). The project targets Linux and Unix-based systems.

## Build

Run GNU make in the repository:

```sh
make
```

Then start the server (optionally passing a custom port):

```sh
./chat_server [port]
```

Build an executable with debug symbols:

```sh
make debug
```

Run the automated test suite:

```sh
make test
```

## Features

* Single-file C11 codebase with zero external dependencies
* Accept multiple clients (max 100)
* Name and rename users
* Send private messages
* Easily extensible

## Chat commands

| Command | Parameter | Description |
| --- | --- | --- |
| `/quit` | | Leave the chatroom |
| `/ping` | | Test connection, responds with `pong` |
| `/topic` | `<message>` | Set the chatroom topic |
| `/nick` | `<nickname>` | Change nickname |
| `/msg` | `<reference> <message>` | Send private message |
| `/list` | | Show active clients |
| `/help` | | Show this help |

For the SSL version of the chat server check out the [Chat Server Secure](https://github.com/yorickdewid/Chat-Server-Secure "Chat Server Secure") repository.
