/*
 * Copyright 2014 - 2026
 *
 * Author:      Yorick de Wid
 * Description: Simple chatroom in C
 * License:     GPLv3
 * Version:     2.0
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#define MAX_CLIENTS 100
#define BUFFER_SZ 2048
#define LINE_SZ (BUFFER_SZ / 2)
#define NAME_SZ 32
#define TOPIC_SZ (BUFFER_SZ / 2)
#define DEFAULT_PORT 5000
#define WRITE_TIMEOUT_SEC 5

/* Client structure */
typedef struct {
    struct sockaddr_in addr;  /* Client remote address */
    int connfd;               /* Connection file descriptor */
    unsigned int uid;         /* Client unique identifier */
    char name[NAME_SZ];       /* Client name */
    pthread_mutex_t send_mutex;
    int refcount;             /* Guarded by clients_mutex */
} client_t;

typedef struct {
    unsigned int uid;
    char name[NAME_SZ];
} client_snapshot_t;

enum telnet_state {
    TELNET_DATA = 0,
    TELNET_IAC,
    TELNET_OPT,
    TELNET_SB,
    TELNET_SB_IAC
};

static const char HELP_MSG[] =
    "<< /quit     Quit chatroom\r\n"
    "<< /ping     Server test\r\n"
    "<< /topic    <message> Set chat topic\r\n"
    "<< /nick     <name> Change nickname\r\n"
    "<< /msg      <reference> <message> Send private message\r\n"
    "<< /list     Show active clients\r\n"
    "<< /help     Show help\r\n";

static unsigned int active_threads = 0;  /* Guarded by clients_mutex */
static unsigned int next_uid = 10;       /* Guarded by clients_mutex */
static client_t *clients[MAX_CLIENTS];   /* Guarded by clients_mutex */
static pthread_mutex_t clients_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t threads_done_cond = PTHREAD_COND_INITIALIZER;

static char topic[TOPIC_SZ];             /* Guarded by topic_mutex */
static pthread_mutex_t topic_mutex = PTHREAD_MUTEX_INITIALIZER;

static int signal_pipe[2] = {-1, -1};

static void handle_signal(int sig) {
    (void)sig;
    int saved_errno = errno;
    char byte = 1;
    ssize_t n = write(signal_pipe[1], &byte, 1);
    (void)n;
    errno = saved_errno;
}

static void format_client_addr(const struct sockaddr_in *addr, char *buf, size_t sz) {
    if (!inet_ntop(AF_INET, &addr->sin_addr, buf, (socklen_t)sz)) {
        snprintf(buf, sz, "unknown");
    }
}

static bool parse_uint(const char *s, unsigned int *out) {
    if (!s || !isdigit((unsigned char)s[0])) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long val = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || val > UINT_MAX) {
        return false;
    }
    *out = (unsigned int)val;
    return true;
}

static const char *skip_spaces(const char *s) {
    while (*s == ' ') {
        s++;
    }
    return s;
}

static bool cmd_eq(const char *cmd, size_t len, const char *lit) {
    return strlen(lit) == len && memcmp(cmd, lit, len) == 0;
}

/* Strip ASCII control characters (including NUL and ESC) while keeping UTF-8 */
static size_t sanitize_line(char *buf, size_t len) {
    size_t out = 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)buf[i];
        if (c >= 0x20 && c != 0x7f) {
            buf[out++] = (char)c;
        }
    }
    buf[out] = '\0';
    return out;
}

/* Write complete buffer, retrying on EINTR */
static int write_all(int fd, const char *buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        ssize_t n = write(fd, buf + total, len - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        total += (size_t)n;
    }
    return 0;
}

/* Release a reference to client_t; closes fd and frees when last ref drops */
static void client_release(client_t *cli) {
    bool should_free = false;
    pthread_mutex_lock(&clients_mutex);
    if (--cli->refcount == 0) {
        should_free = true;
    }
    pthread_mutex_unlock(&clients_mutex);

    if (should_free) {
        close(cli->connfd);
        pthread_mutex_destroy(&cli->send_mutex);
        free(cli);
    }
}

/* Add client to queue atomically; returns 0 on success or -1 if full */
static int queue_add(client_t *cli) {
    int slot = -1;
    pthread_mutex_lock(&clients_mutex);
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        if (!clients[i]) {
            slot = i;
            break;
        }
    }
    if (slot >= 0) {
        unsigned int candidate = next_uid;
        for (;;) {
            if (candidate == 0) {
                candidate = 10;
            }
            bool in_use = false;
            for (int i = 0; i < MAX_CLIENTS; ++i) {
                if (clients[i] && clients[i]->uid == candidate) {
                    in_use = true;
                    break;
                }
            }
            if (!in_use) {
                break;
            }
            candidate++;
        }
        cli->uid = candidate;
        next_uid = candidate + 1;
        snprintf(cli->name, sizeof(cli->name), "%u", cli->uid);
        clients[slot] = cli;
        active_threads++;
    }
    pthread_mutex_unlock(&clients_mutex);
    return slot >= 0 ? 0 : -1;
}

/* Remove client from queue and shut down its socket to unblock any peer I/O */
static void queue_delete(unsigned int target_uid) {
    pthread_mutex_lock(&clients_mutex);
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        if (clients[i] && clients[i]->uid == target_uid) {
            shutdown(clients[i]->connfd, SHUT_RDWR);
            clients[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&clients_mutex);
}

static void mark_thread_done(void) {
    pthread_mutex_lock(&clients_mutex);
    active_threads--;
    if (active_threads == 0) {
        pthread_cond_signal(&threads_done_cond);
    }
    pthread_mutex_unlock(&clients_mutex);
}

/* Send message to sender without terminating the server on error */
static int send_message_self(client_t *cli, const char *s) {
    int rc;
    pthread_mutex_lock(&cli->send_mutex);
    rc = write_all(cli->connfd, s, strlen(s));
    pthread_mutex_unlock(&cli->send_mutex);
    if (rc < 0) {
        perror("Write to descriptor failed");
    }
    return rc;
}

/* Broadcast helper: snapshots refs under lock, performs I/O outside lock */
static void send_message_filtered(const char *s, bool exclude_uid, unsigned int excluded_uid) {
    client_t *targets[MAX_CLIENTS];
    size_t count = 0;
    size_t len = strlen(s);

    pthread_mutex_lock(&clients_mutex);
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        if (clients[i] && (!exclude_uid || clients[i]->uid != excluded_uid)) {
            clients[i]->refcount++;
            targets[count++] = clients[i];
        }
    }
    pthread_mutex_unlock(&clients_mutex);

    for (size_t i = 0; i < count; ++i) {
        pthread_mutex_lock(&targets[i]->send_mutex);
        int rc = write_all(targets[i]->connfd, s, len);
        pthread_mutex_unlock(&targets[i]->send_mutex);
        if (rc < 0) {
            perror("Write to descriptor failed");
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                shutdown(targets[i]->connfd, SHUT_RDWR);
            }
        }
        client_release(targets[i]);
    }
}

/* Send message to all clients except the sender */
static void send_message(const char *s, unsigned int sender_uid) {
    send_message_filtered(s, true, sender_uid);
}

/* Send message to all clients */
static void send_message_all(const char *s) {
    send_message_filtered(s, false, 0);
}

/* Send message to a specific client; returns true if target UID existed */
static bool send_message_client(const char *s, unsigned int target_uid) {
    client_t *target = NULL;

    pthread_mutex_lock(&clients_mutex);
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        if (clients[i] && clients[i]->uid == target_uid) {
            clients[i]->refcount++;
            target = clients[i];
            break;
        }
    }
    pthread_mutex_unlock(&clients_mutex);

    if (!target) {
        return false;
    }

    pthread_mutex_lock(&target->send_mutex);
    int rc = write_all(target->connfd, s, strlen(s));
    pthread_mutex_unlock(&target->send_mutex);
    if (rc < 0) {
        perror("Write to descriptor failed");
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            shutdown(target->connfd, SHUT_RDWR);
        }
    }
    client_release(target);
    return true;
}

/* Send consistent count and list of active clients */
static int send_active_clients(client_t *cli) {
    client_snapshot_t snapshot[MAX_CLIENTS];
    size_t count = 0;
    char line[NAME_SZ + 32];

    pthread_mutex_lock(&clients_mutex);
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        if (clients[i]) {
            snapshot[count].uid = clients[i]->uid;
            memcpy(snapshot[count].name, clients[i]->name, NAME_SZ);
            count++;
        }
    }
    pthread_mutex_unlock(&clients_mutex);

    snprintf(line, sizeof(line), "<< clients %zu\r\n", count);
    if (send_message_self(cli, line) < 0) {
        return -1;
    }
    for (size_t i = 0; i < count; ++i) {
        snprintf(line, sizeof(line), "<< [%u] %s\r\n", snapshot[i].uid, snapshot[i].name);
        if (send_message_self(cli, line) < 0) {
            return -1;
        }
    }
    return 0;
}

/* Process a single sanitized line; returns false if client should disconnect */
static bool process_line(client_t *cli, const char *line, char *buff_out, size_t buff_out_sz) {
    if (line[0] == '\0') {
        return true;
    }

    if (line[0] != '/') {
        snprintf(buff_out, buff_out_sz, "[%s] %s\r\n", cli->name, line);
        send_message(buff_out, cli->uid);
        return true;
    }

    const char *cmd_end = line;
    while (*cmd_end != '\0' && *cmd_end != ' ') {
        cmd_end++;
    }
    size_t cmd_len = (size_t)(cmd_end - line);
    const char *args = skip_spaces(cmd_end);

    if (cmd_eq(line, cmd_len, "/quit")) {
        return false;
    } else if (cmd_eq(line, cmd_len, "/ping")) {
        return send_message_self(cli, "<< pong\r\n") == 0;
    } else if (cmd_eq(line, cmd_len, "/topic")) {
        size_t tlen = strlen(args);
        while (tlen > 0 && args[tlen - 1] == ' ') {
            tlen--;
        }
        if (tlen == 0) {
            return send_message_self(cli, "<< message cannot be null\r\n") == 0;
        }
        if (tlen >= sizeof(topic)) {
            tlen = sizeof(topic) - 1;
        }
        pthread_mutex_lock(&topic_mutex);
        memcpy(topic, args, tlen);
        topic[tlen] = '\0';
        snprintf(buff_out, buff_out_sz, "<< topic changed to: %s\r\n", topic);
        pthread_mutex_unlock(&topic_mutex);
        send_message_all(buff_out);
    } else if (cmd_eq(line, cmd_len, "/nick")) {
        if (*args == '\0') {
            return send_message_self(cli, "<< name cannot be null\r\n") == 0;
        }
        const char *tok_end = args;
        while (*tok_end != '\0' && *tok_end != ' ') {
            tok_end++;
        }
        size_t nlen = (size_t)(tok_end - args);
        if (nlen >= NAME_SZ) {
            nlen = NAME_SZ - 1;
        }
        char new_name[NAME_SZ];
        memcpy(new_name, args, nlen);
        new_name[nlen] = '\0';

        bool taken = false;
        pthread_mutex_lock(&clients_mutex);
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            if (clients[i] && clients[i] != cli && strcmp(clients[i]->name, new_name) == 0) {
                taken = true;
                break;
            }
        }
        if (!taken) {
            char old_name[NAME_SZ];
            memcpy(old_name, cli->name, sizeof(old_name));
            memcpy(cli->name, new_name, sizeof(cli->name));
            snprintf(buff_out, buff_out_sz, "<< %s is now known as %s\r\n", old_name, cli->name);
        }
        pthread_mutex_unlock(&clients_mutex);

        if (taken) {
            return send_message_self(cli, "<< name already taken\r\n") == 0;
        }
        send_message_all(buff_out);
    } else if (cmd_eq(line, cmd_len, "/msg")) {
        if (*args == '\0') {
            return send_message_self(cli, "<< reference cannot be null\r\n") == 0;
        }
        const char *tok_end = args;
        while (*tok_end != '\0' && *tok_end != ' ') {
            tok_end++;
        }
        size_t ulen = (size_t)(tok_end - args);
        char uid_str[32];
        if (ulen == 0 || ulen >= sizeof(uid_str)) {
            return send_message_self(cli, "<< invalid reference\r\n") == 0;
        }
        memcpy(uid_str, args, ulen);
        uid_str[ulen] = '\0';

        unsigned int target_uid = 0;
        if (!parse_uint(uid_str, &target_uid)) {
            return send_message_self(cli, "<< invalid reference\r\n") == 0;
        }

        const char *msg = skip_spaces(tok_end);
        if (*msg == '\0') {
            return send_message_self(cli, "<< message cannot be null\r\n") == 0;
        }

        snprintf(buff_out, buff_out_sz, "[PM][%s] %s\r\n", cli->name, msg);
        if (!send_message_client(buff_out, target_uid)) {
            return send_message_self(cli, "<< reference not found\r\n") == 0;
        }
    } else if (cmd_eq(line, cmd_len, "/list")) {
        return send_active_clients(cli) == 0;
    } else if (cmd_eq(line, cmd_len, "/help")) {
        return send_message_self(cli, HELP_MSG) == 0;
    } else {
        return send_message_self(cli, "<< unknown command\r\n") == 0;
    }

    return true;
}

/* Handle all communication with the client */
static void *handle_client(void *arg) {
    client_t *cli = (client_t *)arg;
    char buff_out[BUFFER_SZ];
    char raw_in[LINE_SZ];
    char line_buf[LINE_SZ];
    size_t line_len = 0;
    bool discarding = false;
    enum telnet_state tstate = TELNET_DATA;
    char ip[INET_ADDRSTRLEN];

    format_client_addr(&cli->addr, ip, sizeof(ip));
    printf("<< accept %s referenced by %u\n", ip, cli->uid);
    fflush(stdout);

    snprintf(buff_out, sizeof(buff_out), "<< %s has joined\r\n", cli->name);
    send_message_all(buff_out);

    bool ok = true;
    buff_out[0] = '\0';
    pthread_mutex_lock(&topic_mutex);
    if (topic[0] != '\0') {
        snprintf(buff_out, sizeof(buff_out), "<< topic: %s\r\n", topic);
    }
    pthread_mutex_unlock(&topic_mutex);
    if (buff_out[0] != '\0' && send_message_self(cli, buff_out) < 0) {
        ok = false;
    }

    if (ok && send_message_self(cli, "<< see /help for assistance\r\n") < 0) {
        ok = false;
    }

    /* Receive stream from client with proper line framing and Telnet IAC filtering */
    while (ok) {
        ssize_t rlen = read(cli->connfd, raw_in, sizeof(raw_in));
        if (rlen < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (rlen == 0) {
            if (!discarding && line_len > 0) {
                sanitize_line(line_buf, line_len);
                process_line(cli, line_buf, buff_out, sizeof(buff_out));
            }
            break;
        }

        for (ssize_t i = 0; i < rlen && ok; ++i) {
            unsigned char c = (unsigned char)raw_in[i];
            switch (tstate) {
                case TELNET_DATA:
                    if (c == 0xff) {
                        tstate = TELNET_IAC;
                        continue;
                    }
                    break;
                case TELNET_IAC:
                    if (c >= 0xfb && c <= 0xfe) {
                        tstate = TELNET_OPT;
                    } else if (c == 0xfa) {
                        tstate = TELNET_SB;
                    } else {
                        tstate = TELNET_DATA;
                    }
                    continue;
                case TELNET_OPT:
                    tstate = TELNET_DATA;
                    continue;
                case TELNET_SB:
                    if (c == 0xff) {
                        tstate = TELNET_SB_IAC;
                    }
                    continue;
                case TELNET_SB_IAC:
                    if (c == 0xf0) {
                        tstate = TELNET_DATA;
                    } else if (c != 0xff) {
                        tstate = TELNET_SB;
                    }
                    continue;
            }

            if (c == '\n') {
                if (discarding) {
                    discarding = false;
                    line_len = 0;
                } else {
                    sanitize_line(line_buf, line_len);
                    ok = process_line(cli, line_buf, buff_out, sizeof(buff_out));
                    line_len = 0;
                }
            } else if (!discarding) {
                if (line_len < sizeof(line_buf) - 1) {
                    line_buf[line_len++] = (char)c;
                } else {
                    discarding = true;
                    line_len = 0;
                    if (send_message_self(cli, "<< message too long\r\n") < 0) {
                        ok = false;
                    }
                }
            }
        }
    }

    /* Remove client before closing fd, then notify remaining clients */
    snprintf(buff_out, sizeof(buff_out), "<< %s has left\r\n", cli->name);
    unsigned int leaving_uid = cli->uid;
    queue_delete(leaving_uid);
    send_message_all(buff_out);

    printf("<< quit %s referenced by %u\n", ip, leaving_uid);
    fflush(stdout);

    client_release(cli);
    mark_thread_done();
    return NULL;
}

int main(int argc, char *argv[]) {
    unsigned int port = DEFAULT_PORT;
    if (argc > 2) {
        fprintf(stderr, "Usage: %s [port]\n", argv[0]);
        return EXIT_FAILURE;
    }
    if (argc == 2) {
        if (!parse_uint(argv[1], &port) || port < 1 || port > 65535) {
            fprintf(stderr, "Invalid port: %s (expected 1-65535)\n", argv[1]);
            return EXIT_FAILURE;
        }
    }

    /* Create non-blocking self-pipe for async-signal-safe shutdown wakeup */
    if (pipe(signal_pipe) < 0) {
        perror("Failed to create signal pipe");
        return EXIT_FAILURE;
    }
    for (int i = 0; i < 2; ++i) {
        int pflags = fcntl(signal_pipe[i], F_GETFL, 0);
        if (pflags < 0 || fcntl(signal_pipe[i], F_SETFL, pflags | O_NONBLOCK) < 0) {
            perror("Failed to configure signal pipe");
            close(signal_pipe[0]);
            close(signal_pipe[1]);
            return EXIT_FAILURE;
        }
    }

    /* Configure signal handlers */
    struct sigaction sa_ign;
    memset(&sa_ign, 0, sizeof(sa_ign));
    sa_ign.sa_handler = SIG_IGN;
    sigemptyset(&sa_ign.sa_mask);
    if (sigaction(SIGPIPE, &sa_ign, NULL) < 0) {
        perror("Failed to ignore SIGPIPE");
        close(signal_pipe[0]);
        close(signal_pipe[1]);
        return EXIT_FAILURE;
    }

    struct sigaction sa_stop;
    memset(&sa_stop, 0, sizeof(sa_stop));
    sa_stop.sa_handler = handle_signal;
    sigemptyset(&sa_stop.sa_mask);
    if (sigaction(SIGINT, &sa_stop, NULL) < 0 || sigaction(SIGTERM, &sa_stop, NULL) < 0) {
        perror("Failed to install shutdown signal handlers");
        close(signal_pipe[0]);
        close(signal_pipe[1]);
        return EXIT_FAILURE;
    }

    /* Socket settings */
    int listenfd = socket(AF_INET, SOCK_STREAM, 0);
    if (listenfd < 0) {
        perror("Socket creation failed");
        close(signal_pipe[0]);
        close(signal_pipe[1]);
        return EXIT_FAILURE;
    }

    int opt = 1;
    if (setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &opt, (socklen_t)sizeof(opt)) < 0) {
        perror("Setting SO_REUSEADDR failed");
    }

    int flags = fcntl(listenfd, F_GETFL, 0);
    if (flags < 0 || fcntl(listenfd, F_SETFL, flags | O_NONBLOCK) < 0) {
        perror("Failed to set listen socket non-blocking");
        close(listenfd);
        close(signal_pipe[0]);
        close(signal_pipe[1]);
        return EXIT_FAILURE;
    }

    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    serv_addr.sin_port = htons((uint16_t)port);

    /* Bind */
    if (bind(listenfd, (struct sockaddr *)&serv_addr, (socklen_t)sizeof(serv_addr)) < 0) {
        perror("Socket binding failed");
        close(listenfd);
        close(signal_pipe[0]);
        close(signal_pipe[1]);
        return EXIT_FAILURE;
    }

    /* Listen */
    if (listen(listenfd, SOMAXCONN) < 0) {
        perror("Socket listening failed");
        close(listenfd);
        close(signal_pipe[0]);
        close(signal_pipe[1]);
        return EXIT_FAILURE;
    }

    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0 ||
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED) != 0) {
        fprintf(stderr, "Failed to initialize thread attributes\n");
        close(listenfd);
        close(signal_pipe[0]);
        close(signal_pipe[1]);
        return EXIT_FAILURE;
    }

    printf("<[ SERVER STARTED ]>\n");
    fflush(stdout);

    /* Accept clients */
    for (;;) {
        struct pollfd pfds[2];
        pfds[0].fd = listenfd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = signal_pipe[0];
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;

        int ready = poll(pfds, 2, -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll failed");
            break;
        }
        if (pfds[1].revents & POLLIN) {
            break;
        }
        if (!(pfds[0].revents & POLLIN)) {
            continue;
        }

        struct sockaddr_in cli_addr;
        socklen_t clilen = (socklen_t)sizeof(cli_addr);
        int connfd = accept(listenfd, (struct sockaddr *)&cli_addr, &clilen);
        if (connfd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            perror("Socket accept failed");
            continue;
        }

        /* Ensure accepted socket is blocking (BSD/macOS inherit O_NONBLOCK) */
        int cflags = fcntl(connfd, F_GETFL, 0);
        if (cflags >= 0 && (cflags & O_NONBLOCK)) {
            (void)fcntl(connfd, F_SETFL, cflags & ~O_NONBLOCK);
        }

        struct timeval tv;
        tv.tv_sec = WRITE_TIMEOUT_SEC;
        tv.tv_usec = 0;
        if (setsockopt(connfd, SOL_SOCKET, SO_SNDTIMEO, &tv, (socklen_t)sizeof(tv)) < 0) {
            perror("Setting SO_SNDTIMEO failed");
        }

        client_t *cli = calloc(1, sizeof(*cli));
        if (!cli) {
            perror("Cannot allocate client");
            close(connfd);
            continue;
        }
        cli->addr = cli_addr;
        cli->connfd = connfd;
        cli->refcount = 1;
        if (pthread_mutex_init(&cli->send_mutex, NULL) != 0) {
            fprintf(stderr, "Failed to initialize client mutex\n");
            free(cli);
            close(connfd);
            continue;
        }

        if (queue_add(cli) < 0) {
            char ip[INET_ADDRSTRLEN];
            format_client_addr(&cli_addr, ip, sizeof(ip));
            printf("<< max clients reached\n<< reject %s\n", ip);
            fflush(stdout);
            pthread_mutex_destroy(&cli->send_mutex);
            free(cli);
            close(connfd);
            continue;
        }

        pthread_t tid;
        int rc = pthread_create(&tid, &attr, &handle_client, cli);
        if (rc != 0) {
            fprintf(stderr, "Failed to create client thread: %s\n", strerror(rc));
            queue_delete(cli->uid);
            client_release(cli);
            mark_thread_done();
            continue;
        }
    }

    /* Graceful shutdown */
    struct sigaction sa_dfl;
    memset(&sa_dfl, 0, sizeof(sa_dfl));
    sa_dfl.sa_handler = SIG_DFL;
    sigemptyset(&sa_dfl.sa_mask);
    (void)sigaction(SIGINT, &sa_dfl, NULL);
    (void)sigaction(SIGTERM, &sa_dfl, NULL);

    pthread_attr_destroy(&attr);
    close(listenfd);

    pthread_mutex_lock(&clients_mutex);
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        if (clients[i]) {
            shutdown(clients[i]->connfd, SHUT_RDWR);
        }
    }
    while (active_threads > 0) {
        pthread_cond_wait(&threads_done_cond, &clients_mutex);
    }
    pthread_mutex_unlock(&clients_mutex);

    close(signal_pipe[0]);
    close(signal_pipe[1]);

    printf("<[ SERVER STOPPED ]>\n");
    fflush(stdout);
    return EXIT_SUCCESS;
}
