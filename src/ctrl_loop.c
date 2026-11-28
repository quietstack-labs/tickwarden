/*
 * ctrl_loop - a periodic control task supervised by TickWarden (QNX 8.0)
 * Copyright (c) 2026 QuietStack Labs. MIT License.
 *
 * Models the inner loop of a robot joint / infusion pump controller:
 * a timer pulse releases each cycle, the task runs a small PID update
 * (plus optional synthetic work) and reports the cycle to tickwardend.
 * If the watchdog pushes a TW_PULSE_MISS pulse, the task drops into a
 * safe state (actuator output forced to zero) until it is on time again.
 *
 * Usage: ctrl_loop [-n name] [-f hz] [-w work_us] [-d deadline_us]
 *                  [-p prio] [-c crash_after_s] [-q]
 */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <sched.h>
#include <sys/neutrino.h>
#include "tickwarden.h"

#define PULSE_TICK (_PULSE_CODE_MINAVAIL + 1)

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

typedef struct { double kp, ki, kd, i, prev; } pid_t_;

static double pid_step(pid_t_ *p, double err, double dt)
{
    p->i += err * dt;
    double d = (err - p->prev) / dt;
    p->prev = err;
    return p->kp * err + p->ki * p->i + p->kd * d;
}

static void spin_until(uint64_t t_ns)
{
    while (tw_now_ns() < t_ns)
        ;
}

int main(int argc, char **argv)
{
    const char *name = "ctrl_loop";
    long hz = 1000, work_us = 50, deadline_us = 0, crash_s = 0;
    int prio = 63, quiet = 0, opt;
    while ((opt = getopt(argc, argv, "n:f:w:d:p:c:q")) != -1) {
        switch (opt) {
        case 'n': name = optarg; break;
        case 'f': hz = atol(optarg); break;
        case 'w': work_us = atol(optarg); break;
        case 'd': deadline_us = atol(optarg); break;
        case 'p': prio = atoi(optarg); break;
        case 'c': crash_s = atol(optarg); break;
        case 'q': quiet = 1; break;
        default:
            fprintf(stderr, "usage: %s [-n name] [-f hz] [-w work_us] "
                            "[-d deadline_us] [-p prio] [-c crash_after_s] [-q]\n", argv[0]);
            return 1;
        }
    }
    if (hz < 1 || hz > 20000) { fprintf(stderr, "bad -f\n"); return 1; }
    uint64_t period_ns = 1000000000ull / (uint64_t)hz;
    uint64_t deadline_ns = deadline_us ? (uint64_t)deadline_us * 1000 : period_ns / 2;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    struct sched_param sp = { .sched_priority = prio };
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) != EOK)
        fprintf(stderr, "%s: warning: could not set SCHED_FIFO %d\n", name, prio);

    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (chid == -1 || coid == -1) { perror("channel"); return 1; }

    tw_client_t tw;
    if (tw_open(&tw, name, period_ns, deadline_ns, prio, chid) < 0) {
        perror("tw_open " TW_DEVICE " (is tickwardend running?)");
        return 1;
    }

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, prio, PULSE_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) { perror("timer_create"); return 1; }
    /* Periodic release by a timer pulse. TIMER_PRECISE asks the kernel not
     * to apply timer tolerance (coalescing) to this timer. */
    struct itimerspec its = {
        .it_value    = { (time_t)(period_ns / 1000000000ull), (long)(period_ns % 1000000000ull) },
        .it_interval = { (time_t)(period_ns / 1000000000ull), (long)(period_ns % 1000000000ull) },
    };
    if (timer_settime(tid, TIMER_PRECISE, &its, NULL) == -1 &&
        timer_settime(tid, 0, &its, NULL) == -1) {
        perror("timer_settime");
        return 1;
    }

    if (!quiet)
        printf("%s: %ld Hz, work %ldus, deadline %lluus, prio %d (pid %d)\n",
               name, hz, work_us, (unsigned long long)(deadline_ns / 1000), prio, getpid());

    pid_t_ pid = { .kp = 2.0, .ki = 0.5, .kd = 0.01 };
    double setpoint = 1.0, pos = 0.0, vel = 0.0;
    int safe = 0;
    uint64_t misses_seen = 0, cycles = 0, t0 = tw_now_ns();
    uint64_t safe_entries = 0, last_log_ns = 0;
    double dt = (double)period_ns / 1e9;

    while (!g_stop) {
        struct _pulse p;
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) == -1) {
            if (errno == EINTR) continue;
            perror("MsgReceivePulse");
            break;
        }
        if (p.code == TW_PULSE_MISS) {
            misses_seen++;
            if (!safe) {
                safe_entries++;
                uint64_t now = tw_now_ns();
                if (!quiet && now - last_log_ns > 1000000000ull) {
                    printf("%s: !! watchdog: deadline miss -> SAFE STATE, actuator output 0 "
                           "(%llu safe-state entries so far)\n",
                           name, (unsigned long long)safe_entries);
                    last_log_ns = now;
                }
            }
            safe = 1;
            continue;
        }
        if (p.code != PULSE_TICK)
            continue;

        uint64_t release = tw_now_ns();
        /* plant: a damped joint; controller tracks a slow sine setpoint */
        setpoint = sin((double)cycles * dt * 0.5);
        double u = safe ? 0.0 : pid_step(&pid, setpoint - pos, dt);
        vel += (u - 0.8 * vel) * dt;
        pos += vel * dt;
        if (work_us > 0)
            spin_until(release + (uint64_t)work_us * 1000);
        uint64_t done = tw_now_ns();

        tw_beat_reply_t r;
        if (tw_beat(&tw, 0, release, done, &r) == TW_STATE_OK && safe)
            safe = 0;   /* back on time: resume normal control */
        cycles++;

        if (crash_s && done - t0 > (uint64_t)crash_s * 1000000000ull) {
            printf("%s: simulating a fault (SIGSEGV) after %llu cycles\n",
                   name, (unsigned long long)cycles);
            fflush(stdout);
            volatile int *nullp = NULL;
            *nullp = 42;   /* deliberate crash: watchdog sees DEAD at once */
        }
    }

    tw_close(&tw);
    if (!quiet)
        printf("%s: stopped after %llu cycles, %llu watchdog notifications\n",
               name, (unsigned long long)cycles, (unsigned long long)misses_seen);
    return 0;
}
