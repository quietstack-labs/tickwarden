/*
 * TickWarden - deadline watchdog and jitter observatory for QNX 8.0
 * Copyright (c) 2026 QuietStack Labs. MIT License.
 *
 * Wire protocol between tickwardend (a QNX resource manager mounted at
 * /dev/tickwarden) and its clients. Clients open() the device - one open
 * file descriptor is one supervised periodic task - and talk to the manager
 * with QNX native synchronous message passing (_IO_MSG via MsgSend).
 *
 * Because every task is bound to its own connection, the kernel tells the
 * watchdog the instant a supervised process dies (its connection is closed
 * by the process manager), with no polling and no heartbeat timeout needed.
 */
#ifndef TICKWARDEN_H
#define TICKWARDEN_H

#include <stdint.h>
#include <sys/neutrino.h>
#include <sys/iomsg.h>

#define TW_DEVICE        "/dev/tickwarden"
#define TW_MGRID         (_IOMGR_PRIVATE_BASE + 0x0D1)
#define TW_NAME_MAX      24
#define TW_MAX_TASKS     32
#define TW_HIST_BUCKETS  16   /* log2 microsecond buckets: <1us,<2us,<4us ... */

/* Pulse code delivered to a client when its task misses a deadline. */
#define TW_PULSE_MISS    (_PULSE_CODE_MINAVAIL + 7)

enum tw_op {
    TW_OP_REGISTER = 1,   /* bind this fd to a periodic task              */
    TW_OP_BEAT     = 2,   /* one cycle completed                          */
    TW_OP_STATS    = 3,   /* fetch binary stats for all tasks             */
    TW_OP_RESET    = 4,   /* clear counters (all tasks)                   */
};

enum tw_state {
    TW_STATE_FREE = 0,
    TW_STATE_OK,          /* beating on time                              */
    TW_STATE_LATE,        /* most recent deadline was missed              */
    TW_STATE_DEAD,        /* process exited/crashed without unregistering */
    TW_STATE_DONE,        /* closed cleanly                               */
};

typedef struct {
    struct _io_msg hdr;   /* hdr.mgrid = TW_MGRID, hdr.subtype = tw_op    */
} tw_hdr_t;

typedef struct {
    struct _io_msg  hdr;
    char            name[TW_NAME_MAX];
    uint64_t        period_ns;     /* nominal release period              */
    uint64_t        deadline_ns;   /* relative deadline (<= period)       */
    int32_t         priority;      /* informational, shown in dashboards  */
    int32_t         notify;        /* 1 = deliver ev on every miss        */
    struct sigevent ev;            /* registered with MsgRegisterEvent    */
} tw_register_t;

typedef struct {
    struct _io_msg  hdr;
    uint64_t        seq;
    uint64_t        release_ns;    /* CLOCK_MONOTONIC when the cycle woke */
    uint64_t        done_ns;       /* CLOCK_MONOTONIC when work finished  */
    uint64_t        nominal_ns;    /* scheduled release (0 = unknown)     */
} tw_beat_t;

typedef struct {
    int32_t   id;
    int32_t   state;               /* enum tw_state                       */
} tw_beat_reply_t;

typedef struct {
    char      name[TW_NAME_MAX];
    int32_t   pid;
    int32_t   priority;
    int32_t   state;
    int32_t   slot;
    uint64_t  period_ns;
    uint64_t  deadline_ns;
    uint64_t  beats;
    uint64_t  misses;              /* response time > deadline           */
    uint64_t  overruns;            /* watchdog saw no beat in a period   */
    uint64_t  jitter_last_ns;      /* |release interval - period|        */
    uint64_t  jitter_max_ns;
    uint64_t  jitter_sum_ns;
    uint64_t  resp_last_ns;        /* done - release                     */
    uint64_t  resp_max_ns;
    uint64_t  last_beat_ns;
    uint64_t  died_ns;             /* when the kernel closed the link    */
    uint32_t  hist[TW_HIST_BUCKETS];
} tw_task_stats_t;

typedef struct {
    uint32_t        count;
    uint32_t        _pad;
    uint64_t        now_ns;
    uint64_t        uptime_ns;
    tw_task_stats_t task[TW_MAX_TASKS];
} tw_stats_reply_t;

/* ---- client library (libtw.c) ---------------------------------------- */
typedef struct {
    int             fd;
    int             chid;          /* channel receiving TW_PULSE_MISS      */
    int             coid;
    struct sigevent ev;
    uint64_t        seq;
} tw_client_t;

int  tw_open(tw_client_t *c, const char *name, uint64_t period_ns,
             uint64_t deadline_ns, int priority, int chid);
int  tw_beat(tw_client_t *c, uint64_t nominal_ns, uint64_t release_ns,
             uint64_t done_ns, tw_beat_reply_t *out);
int  tw_close(tw_client_t *c);
int  tw_stats(tw_stats_reply_t *out);   /* opens its own connection       */
int  tw_reset(void);
uint64_t tw_now_ns(void);
const char *tw_state_name(int state);

#endif /* TICKWARDEN_H */
