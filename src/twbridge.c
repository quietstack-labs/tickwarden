/*
 * twbridge - stream TickWarden snapshots to a host over TCP (QNX 8.0)
 * Copyright (c) 2026 QuietStack Labs. MIT License.
 *
 * Each connected client receives one JSON line per interval, read from
 * /dev/tickwarden (the resource manager renders it on read()).
 * Usage: twbridge [-P port] [-i interval_ms]
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <sys/syspage.h>
#include "tickwarden.h"

static long g_interval_ms = 100;

static int send_all(int s, const char *buf, size_t len)
{
    while (len) {
        ssize_t n = send(s, buf, len, 0);
        if (n <= 0) return -1;
        buf += n; len -= (size_t)n;
    }
    return 0;
}

static void *client(void *arg)
{
    int s = (int)(intptr_t)arg;
    static __thread char buf[TW_MAX_TASKS * 700 + 512];
    struct utsname u;
    uname(&u);
    int n = snprintf(buf, sizeof buf,
        "{\"hello\":\"tickwarden\",\"sysname\":\"%s\",\"release\":\"%s\","
        "\"version\":\"%s\",\"machine\":\"%s\",\"cpus\":%d}\n",
        u.sysname, u.release, u.version, u.machine, (int)_syspage_ptr->num_cpu);
    if (send_all(s, buf, (size_t)n) == 0) {
        for (;;) {
            int fd = open(TW_DEVICE, O_RDONLY);
            if (fd == -1) break;
            ssize_t got = 0, r;
            while ((r = read(fd, buf + got, sizeof buf - 1 - (size_t)got)) > 0)
                got += r;
            close(fd);
            if (got <= 0 || send_all(s, buf, (size_t)got) == -1)
                break;
            usleep((useconds_t)g_interval_ms * 1000);
        }
    }
    close(s);
    return NULL;
}

int main(int argc, char **argv)
{
    int port = 7777, opt;
    while ((opt = getopt(argc, argv, "P:i:")) != -1) {
        switch (opt) {
        case 'P': port = atoi(optarg); break;
        case 'i': g_interval_ms = atol(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-P port] [-i interval_ms]\n", argv[0]);
            return 1;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) == -1 || listen(ls, 4) == -1) {
        perror("twbridge bind/listen");
        return 1;
    }
    printf("twbridge: streaming %s on tcp/%d every %ldms\n", TW_DEVICE, port, g_interval_ms);
    fflush(stdout);
    for (;;) {
        int s = accept(ls, NULL, NULL);
        if (s == -1) { if (errno == EINTR) continue; perror("accept"); return 1; }
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        pthread_t t;
        pthread_create(&t, NULL, client, (void *)(intptr_t)s);
        pthread_detach(t);
    }
}
