/*
 * cpu_hog - interference generator for TickWarden demos (QNX 8.0)
 * Copyright (c) 2026 QuietStack Labs. MIT License.
 *
 * Spawns N busy threads at a chosen priority/policy. With the hog below
 * the control loop's priority, QNX's preemptive priority scheduler keeps
 * the loop's jitter in the microsecond range; raise the hog above it and
 * the watchdog immediately reports misses/overruns.
 *
 * Usage: cpu_hog [-t threads] [-p prio] [-r] [-s seconds] [-b burst_ms]
 *   -r  use SCHED_RR instead of SCHED_FIFO
 *   -b  burst mode: all threads spin burst_ms together, then sleep as long
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syspage.h>
#include <sys/neutrino.h>

static int g_prio = 10, g_policy = SCHED_FIFO;
static long g_burst_ms;
static volatile int g_stop;
static pthread_barrier_t g_bar;   /* burst mode: all threads burst together */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void *hog(void *arg)
{
    (void)arg;
    struct sched_param sp = { .sched_priority = g_prio };
    pthread_setschedparam(pthread_self(), g_policy, &sp);
    volatile uint64_t x = 0;
    while (!g_stop) {
        if (g_burst_ms) {
            pthread_barrier_wait(&g_bar);
            uint64_t end = now_ms() + (uint64_t)g_burst_ms;
            while (now_ms() < end) x++;
            usleep((useconds_t)g_burst_ms * 1000);
        } else {
            for (int i = 0; i < 100000; i++) x++;
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int threads = (int)_syspage_ptr->num_cpu, opt;
    long seconds = 0;
    while ((opt = getopt(argc, argv, "t:p:rs:b:")) != -1) {
        switch (opt) {
        case 't': threads = atoi(optarg); break;
        case 'p': g_prio = atoi(optarg); break;
        case 'r': g_policy = SCHED_RR; break;
        case 's': seconds = atol(optarg); break;
        case 'b': g_burst_ms = atol(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-t threads] [-p prio] [-r] [-s seconds] [-b burst_ms]\n", argv[0]);
            return 1;
        }
    }
    if (threads < 1 || threads > 64) threads = 1;
    printf("cpu_hog: %d thread(s) at %s prio %d%s\n", threads,
           g_policy == SCHED_RR ? "RR" : "FIFO", g_prio,
           g_burst_ms ? " (burst mode)" : "");
    fflush(stdout);

    pthread_t tid[64];
    pthread_barrier_init(&g_bar, NULL, (unsigned)threads);
    for (int i = 0; i < threads; i++)
        pthread_create(&tid[i], NULL, hog, NULL);

    /* Keep the controlling thread above the hogs so -s always works. */
    struct sched_param sp = { .sched_priority = g_prio < 254 ? g_prio + 1 : 255 };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (seconds > 0) {
        sleep((unsigned)seconds);
        g_stop = 1;
        return 0;            /* exiting main ends every hog thread at once */
    }
    for (int i = 0; i < threads; i++)
        pthread_join(tid[i], NULL);
    return 0;
}
