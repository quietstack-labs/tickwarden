/*
 * twtop - live console view of TickWarden (QNX 8.0)
 * Copyright (c) 2026 QuietStack Labs. MIT License.
 *
 * Pulls binary stats from tickwardend with a single MsgSend per refresh.
 * Usage: twtop [-i interval_ms] [-1] [-R]
 *   -1  print once and exit     -R  reset counters and exit
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/utsname.h>
#include "tickwarden.h"

static void fmt_us(char *buf, size_t n, uint64_t ns)
{
    if (ns >= 1000000ull)
        snprintf(buf, n, "%7.2fms", (double)ns / 1e6);
    else
        snprintf(buf, n, "%7.1fus", (double)ns / 1e3);
}

int main(int argc, char **argv)
{
    long interval_ms = 500;
    int once = 0, opt;
    while ((opt = getopt(argc, argv, "i:1R")) != -1) {
        switch (opt) {
        case 'i': interval_ms = atol(optarg); break;
        case '1': once = 1; break;
        case 'R':
            if (tw_reset() == -1) { perror("tw_reset"); return 1; }
            puts("twtop: counters reset");
            return 0;
        default:
            fprintf(stderr, "usage: %s [-i interval_ms] [-1] [-R]\n", argv[0]);
            return 1;
        }
    }
    struct utsname u;
    uname(&u);
    static tw_stats_reply_t st;
    for (;;) {
        if (tw_stats(&st) < 0) { perror("tw_stats " TW_DEVICE); return 1; }
        if (!once)
            printf("\033[H\033[2J");
        printf("TickWarden on %s %s (%s)   uptime %.1fs   tasks %u\n\n",
               u.sysname, u.release, u.machine,
               (double)st.uptime_ns / 1e9, st.count);
        printf("%-14s %6s %4s %-5s %9s %8s %7s %8s %10s %10s %10s\n",
               "TASK", "PID", "PRIO", "STATE", "PERIOD", "BEATS", "MISSES",
               "OVERRUN", "JIT avg", "JIT max", "RESP max");
        for (unsigned i = 0; i < st.count; i++) {
            tw_task_stats_t *s = &st.task[i];
            char per[16], ja[16], jm[16], rm[16];
            uint64_t avg = s->beats > 1 ? s->jitter_sum_ns / (s->beats - 1) : 0;
            fmt_us(per, sizeof per, s->period_ns);
            fmt_us(ja, sizeof ja, avg);
            fmt_us(jm, sizeof jm, s->jitter_max_ns);
            fmt_us(rm, sizeof rm, s->resp_max_ns);
            const char *col = s->state == TW_STATE_OK ? "\033[32m"
                            : s->state == TW_STATE_LATE ? "\033[33m"
                            : s->state == TW_STATE_DEAD ? "\033[31m" : "";
            printf("%-14s %6d %4d %s%-5s\033[0m %9s %8llu %7llu %8llu %10s %10s %10s\n",
                   s->name, s->pid, s->priority, col, tw_state_name(s->state),
                   per, (unsigned long long)s->beats,
                   (unsigned long long)s->misses,
                   (unsigned long long)s->overruns, ja, jm, rm);
        }
        printf("\nrelease-latency histogram (count per bucket: <1us <2 <4 <8 <16 <32 <64 <128 <256 <512 <1ms ...)\n");
        for (unsigned i = 0; i < st.count; i++) {
            printf("%-14s", st.task[i].name);
            for (int b = 0; b < TW_HIST_BUCKETS; b++)
                printf(" %6u", st.task[i].hist[b]);
            printf("\n");
        }
        fflush(stdout);
        if (once)
            return 0;
        usleep((useconds_t)interval_ms * 1000);
    }
}
