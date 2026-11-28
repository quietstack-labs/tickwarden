/*
 * tickwardend - deadline watchdog resource manager for QNX 8.0
 * Copyright (c) 2026 QuietStack Labs. MIT License.
 *
 * QNX-specific mechanisms used here:
 *   - resource manager framework (resmgr_attach / iofunc) at /dev/tickwarden
 *   - native synchronous messaging: custom _IO_MSG handler (MsgSend/MsgReply)
 *   - pulses: a periodic POSIX timer delivers a pulse to the dispatch loop,
 *     and missed deadlines are pushed to clients with MsgDeliverEvent
 *   - connection lifetime: close_ocb fires when a client process dies, so
 *     crashes are detected by the kernel itself, not by a timeout
 *
 * Usage: tickwardend [-p scan_priority] [-s scan_period_us] [-o overrun_periods] [-c clock_period_us] [-v]
 *   -o N  flag an overrun when no beat arrives within N periods + deadline
 *   -c US set the system clock period (tick), e.g. 100 for 1 kHz loops
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <signal.h>
#include <pthread.h>
#include <sched.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <devctl.h>
#include "tickwarden.h"

typedef struct {
    tw_task_stats_t s;
    iofunc_ocb_t   *ocb;          /* connection that owns this slot      */
    int             rcvid;        /* for MsgDeliverEvent                 */
    int             notify;
    struct sigevent ev;
    uint64_t        prev_release_ns;
    uint64_t        expected_by_ns; /* watchdog: next beat must arrive by */
} tw_slot_t;

static tw_slot_t      g_slot[TW_MAX_TASKS];
static uint64_t       g_start_ns;
static int            g_verbose;
static uint64_t       g_overrun_periods = 2; /* -o: missed releases before overrun */
static char           g_json[TW_MAX_TASKS * 640 + 256];

static resmgr_connect_funcs_t g_connect_funcs;
static resmgr_io_funcs_t      g_io_funcs;
static iofunc_attr_t          g_attr;

uint64_t tw_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static const char *state_name(int s)
{
    switch (s) {
    case TW_STATE_OK:   return "OK";
    case TW_STATE_LATE: return "LATE";
    case TW_STATE_DEAD: return "DEAD";
    case TW_STATE_DONE: return "DONE";
    default:            return "FREE";
    }
}

static tw_slot_t *slot_for_ocb(iofunc_ocb_t *ocb)
{
    for (int i = 0; i < TW_MAX_TASKS; i++)
        if (g_slot[i].ocb == ocb && g_slot[i].s.state != TW_STATE_FREE)
            return &g_slot[i];
    return NULL;
}

static tw_slot_t *slot_alloc(void)
{
    /* Prefer a never-used slot, then recycle the oldest finished one. */
    tw_slot_t *best = NULL;
    for (int i = 0; i < TW_MAX_TASKS; i++) {
        if (g_slot[i].s.state == TW_STATE_FREE)
            return &g_slot[i];
        if (g_slot[i].ocb == NULL &&
            (best == NULL || g_slot[i].s.died_ns < best->s.died_ns))
            best = &g_slot[i];
    }
    return best;
}

static unsigned hist_bucket(uint64_t ns)
{
    uint64_t us = ns / 1000;
    unsigned b = 0;
    while (us && b < TW_HIST_BUCKETS - 1) { us >>= 1; b++; }
    return b;
}

static void notify_miss(tw_slot_t *t)
{
    if (t->notify && t->rcvid > 0)
        MsgDeliverEvent(t->rcvid, &t->ev);
}

/* ---- _IO_MSG: register / beat / stats / reset ------------------------- */
static int io_msg(resmgr_context_t *ctp, io_msg_t *msg, iofunc_ocb_t *ocb)
{
    if (msg->i.mgrid != TW_MGRID)
        return ENOSYS;

    switch (msg->i.subtype) {
    case TW_OP_REGISTER: {
        tw_register_t r;
        if (resmgr_msgread(ctp, &r, sizeof r, 0) < (ssize_t)sizeof r)
            return EBADMSG;
        if (slot_for_ocb(ocb))
            return EBUSY;
        if (r.period_ns < 50000 || r.period_ns > 10000000000ull)
            return EINVAL;
        tw_slot_t *t = slot_alloc();
        if (!t)
            return ENOSPC;
        struct _msg_info info;
        MsgInfo(ctp->rcvid, &info);
        memset(t, 0, sizeof *t);
        memcpy(t->s.name, r.name, TW_NAME_MAX);
        t->s.name[TW_NAME_MAX - 1] = '\0';
        t->s.pid         = info.pid;
        t->s.priority    = r.priority;
        t->s.period_ns   = r.period_ns;
        t->s.deadline_ns = r.deadline_ns ? r.deadline_ns : r.period_ns;
        t->s.state       = TW_STATE_OK;
        t->s.slot        = (int)(t - g_slot);
        t->ocb           = ocb;
        t->rcvid         = ctp->rcvid;
        t->notify        = r.notify;
        t->ev            = r.ev;
        t->expected_by_ns = tw_now_ns() + (g_overrun_periods + 1) * t->s.period_ns
                            + t->s.deadline_ns;
        if (g_verbose)
            printf("tickwardend: + %s pid=%d period=%lluus deadline=%lluus\n",
                   t->s.name, info.pid,
                   (unsigned long long)(t->s.period_ns / 1000),
                   (unsigned long long)(t->s.deadline_ns / 1000));
        tw_beat_reply_t rep = { .id = t->s.slot, .state = t->s.state };
        MsgReply(ctp->rcvid, EOK, &rep, sizeof rep);
        return _RESMGR_NOREPLY;
    }
    case TW_OP_BEAT: {
        tw_beat_t b;
        if (resmgr_msgread(ctp, &b, sizeof b, 0) < (ssize_t)sizeof b)
            return EBADMSG;
        tw_slot_t *t = slot_for_ocb(ocb);
        if (!t)
            return ENOENT;
        uint64_t now = tw_now_ns();
        uint64_t per = t->s.period_ns;
        /* Nominal (scheduled) release of this cycle: the previous one plus
         * a period. Re-anchor on the first beat, whenever the task wakes
         * earlier than predicted (the anchor itself was late), or after
         * the task was stalled for many periods. */
        /* Expected release of this cycle. A client that runs an absolute
         * schedule may send it (nominal_ns); otherwise it is one period
         * after the previous actual release, so lateness never accumulates
         * across cycles even if the platform timer runs slightly slow. */
        uint64_t nominal = b.nominal_ns;
        if (nominal == 0)
            nominal = t->prev_release_ns ? t->prev_release_ns + per : b.release_ns;
        if (b.release_ns < nominal)
            nominal = b.release_ns;           /* early wake-up: no lateness */
        uint64_t lat  = b.release_ns > nominal ? b.release_ns - nominal : 0;
        uint64_t resp = b.done_ns > nominal ? b.done_ns - nominal : 0;
        t->s.beats++;
        t->s.resp_last_ns = resp;
        if (resp > t->s.resp_max_ns) t->s.resp_max_ns = resp;
        if (t->s.beats > 1) {
            t->s.jitter_last_ns = lat;
            t->s.jitter_sum_ns += lat;
            if (lat > t->s.jitter_max_ns) t->s.jitter_max_ns = lat;
            t->s.hist[hist_bucket(lat)]++;
        }
        t->prev_release_ns = b.release_ns;
        t->s.last_beat_ns  = now;
        t->expected_by_ns  = nominal + g_overrun_periods * per + t->s.deadline_ns;
        if (resp > t->s.deadline_ns) {
            t->s.misses++;
            t->s.state = TW_STATE_LATE;
            notify_miss(t);
        } else {
            t->s.state = TW_STATE_OK;
        }
        tw_beat_reply_t rep = { .id = t->s.slot, .state = t->s.state };
        MsgReply(ctp->rcvid, EOK, &rep, sizeof rep);
        return _RESMGR_NOREPLY;
    }
    case TW_OP_STATS: {
        static tw_stats_reply_t rep;
        memset(&rep, 0, sizeof rep);
        rep.now_ns = tw_now_ns();
        rep.uptime_ns = rep.now_ns - g_start_ns;
        for (int i = 0; i < TW_MAX_TASKS; i++)
            if (g_slot[i].s.state != TW_STATE_FREE)
                rep.task[rep.count++] = g_slot[i].s;
        MsgReply(ctp->rcvid, EOK, &rep, sizeof rep);
        return _RESMGR_NOREPLY;
    }
    case TW_OP_RESET:
        for (int i = 0; i < TW_MAX_TASKS; i++) {
            tw_task_stats_t *s = &g_slot[i].s;
            s->beats = s->misses = s->overruns = 0;
            s->jitter_max_ns = s->jitter_sum_ns = s->resp_max_ns = 0;
            memset(s->hist, 0, sizeof s->hist);
        }
        MsgReply(ctp->rcvid, EOK, NULL, 0);
        return _RESMGR_NOREPLY;
    }
    return ENOSYS;
}

/* ---- read(): JSON snapshot so `cat /dev/tickwarden` just works -------- */
static size_t render_json(void)
{
    uint64_t now = tw_now_ns();
    size_t n = 0, cap = sizeof g_json;
    n += snprintf(g_json + n, cap - n,
                  "{\"uptime_ns\":%llu,\"now_ns\":%llu,\"tasks\":[",
                  (unsigned long long)(now - g_start_ns),
                  (unsigned long long)now);
    int first = 1;
    for (int i = 0; i < TW_MAX_TASKS && n < cap - 700; i++) {
        tw_task_stats_t *s = &g_slot[i].s;
        if (s->state == TW_STATE_FREE)
            continue;
        uint64_t avg = s->beats > 1 ? s->jitter_sum_ns / (s->beats - 1) : 0;
        n += snprintf(g_json + n, cap - n,
            "%s{\"slot\":%d,\"name\":\"%s\",\"pid\":%d,\"prio\":%d,"
            "\"state\":\"%s\",\"period_ns\":%llu,\"deadline_ns\":%llu,"
            "\"beats\":%llu,\"misses\":%llu,\"overruns\":%llu,"
            "\"jitter_last_ns\":%llu,\"jitter_avg_ns\":%llu,"
            "\"jitter_max_ns\":%llu,\"resp_last_ns\":%llu,"
            "\"resp_max_ns\":%llu,\"died_ns\":%llu,\"hist\":[",
            first ? "" : ",", s->slot, s->name, s->pid, s->priority,
            state_name(s->state),
            (unsigned long long)s->period_ns, (unsigned long long)s->deadline_ns,
            (unsigned long long)s->beats, (unsigned long long)s->misses,
            (unsigned long long)s->overruns,
            (unsigned long long)s->jitter_last_ns, (unsigned long long)avg,
            (unsigned long long)s->jitter_max_ns,
            (unsigned long long)s->resp_last_ns,
            (unsigned long long)s->resp_max_ns,
            (unsigned long long)s->died_ns);
        for (int b = 0; b < TW_HIST_BUCKETS; b++)
            n += snprintf(g_json + n, cap - n, "%s%u", b ? "," : "", s->hist[b]);
        n += snprintf(g_json + n, cap - n, "]}");
        first = 0;
    }
    n += snprintf(g_json + n, cap - n, "]}\n");
    return n;
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    if (ocb->offset == 0)
        render_json();
    size_t len = strlen(g_json);
    size_t off = (size_t)ocb->offset;
    size_t nbytes = off < len ? len - off : 0;
    if (nbytes > (size_t)_IO_READ_GET_NBYTES(msg))
        nbytes = _IO_READ_GET_NBYTES(msg);
    if (nbytes) {
        MsgReply(ctp->rcvid, (long)nbytes, g_json + off, nbytes);
        ocb->offset += nbytes;
    } else {
        MsgReply(ctp->rcvid, 0, NULL, 0);
    }
    return _RESMGR_NOREPLY;
}

/* ---- close_ocb: the kernel tells us when a supervised process dies ---- */
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, iofunc_ocb_t *ocb)
{
    tw_slot_t *t = slot_for_ocb(ocb);
    if (t) {
        /* A clean shutdown sends a final beat with seq == UINT64_MAX via
         * tw_close(); anything else means the process went away. */
        int clean = (t->s.state == TW_STATE_DONE);
        t->s.state   = clean ? TW_STATE_DONE : TW_STATE_DEAD;
        t->s.died_ns = tw_now_ns();
        t->ocb   = NULL;
        t->rcvid = 0;
        if (g_verbose || !clean)
            printf("tickwardend: %s %s pid=%d after %llu beats\n",
                   clean ? "-" : "!! DEAD", t->s.name, t->s.pid,
                   (unsigned long long)t->s.beats);
        fflush(stdout);
    }
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

/* devctl is used for the clean-close handshake (keeps _IO_MSG ops tidy) */
static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, iofunc_ocb_t *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT)
        return status;
    if (msg->i.dcmd == __DION(_DCMD_MISC, 0xD1)) {
        tw_slot_t *t = slot_for_ocb(ocb);
        if (t) t->s.state = TW_STATE_DONE;
        memset(&msg->o, 0, sizeof msg->o);
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o);
    }
    return ENOSYS;
}

/* ---- watchdog scan: driven by a timer pulse --------------------------- */
static int on_scan_pulse(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    (void)ctp; (void)code; (void)flags; (void)handle;
    uint64_t now = tw_now_ns();
    for (int i = 0; i < TW_MAX_TASKS; i++) {
        tw_slot_t *t = &g_slot[i];
        if (t->ocb == NULL || (t->s.state != TW_STATE_OK && t->s.state != TW_STATE_LATE))
            continue;
        if (now > t->expected_by_ns) {
            /* No beat arrived in time: the task is starved or hung. */
            t->s.overruns++;
            t->s.state = TW_STATE_LATE;
            t->expected_by_ns = now + t->s.period_ns;
            notify_miss(t);
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    int scan_prio = 60;
    long scan_us = 500;
    int opt;
    long clock_us = 0;
    while ((opt = getopt(argc, argv, "p:s:o:c:v")) != -1) {
        switch (opt) {
        case 'p': scan_prio = atoi(optarg); break;
        case 's': scan_us = atol(optarg); break;
        case 'o': g_overrun_periods = (uint64_t)atol(optarg); if (!g_overrun_periods) g_overrun_periods = 1; break;
        case 'c': clock_us = atol(optarg); break;
        case 'v': g_verbose = 1; break;
        default:
            fprintf(stderr, "usage: %s [-p scan_prio] [-s scan_period_us] "
                            "[-o overrun_periods] [-c clock_period_us] [-v]\n", argv[0]);
            return 1;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (clock_us > 0) {
        struct _clockperiod newp = { .nsec = (unsigned long)clock_us * 1000, .fract = 0 }, oldp;
        if (ClockPeriod(CLOCK_MONOTONIC, &newp, &oldp, 0) == -1)
            perror("tickwardend: ClockPeriod");
        else
            printf("tickwardend: clock period %luus -> %ldus\n",
                   (unsigned long)oldp.nsec / 1000, clock_us);
    }
    g_start_ns = tw_now_ns();

    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("dispatch_create"); return 1; }

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect_funcs,
                     _RESMGR_IO_NFUNCS, &g_io_funcs);
    g_io_funcs.read      = io_read;
    g_io_funcs.msg       = io_msg;
    g_io_funcs.devctl    = io_devctl;
    g_io_funcs.close_ocb = io_close_ocb;
    iofunc_attr_init(&g_attr, S_IFCHR | 0666, NULL, NULL);

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max   = 1;
    rattr.msg_max_size = sizeof(tw_stats_reply_t) + 64;

    if (resmgr_attach(dpp, &rattr, TW_DEVICE, _FTYPE_ANY, 0,
                      &g_connect_funcs, &g_io_funcs, &g_attr) == -1) {
        perror("resmgr_attach " TW_DEVICE);
        return 1;
    }

    /* Periodic scan pulse into our own dispatch loop. */
    int code = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0, on_scan_pulse, NULL);
    int coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (code == -1 || coid == -1) { perror("pulse_attach"); return 1; }
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, scan_prio, code, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) { perror("timer_create"); return 1; }
    struct itimerspec its = {
        .it_value    = { 0, scan_us * 1000 },
        .it_interval = { 0, scan_us * 1000 },
    };
    timer_settime(tid, 0, &its, NULL);

    /* Run the receive loop at a high real-time priority. */
    struct sched_param sp = { .sched_priority = scan_prio };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    printf("tickwardend: watching %s (scan %ldus, prio %d)\n", TW_DEVICE, scan_us, scan_prio);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) {
            if (errno == EINTR) continue;
            perror("dispatch_block");
            return 1;
        }
        dispatch_handler(ctp);
    }
}
