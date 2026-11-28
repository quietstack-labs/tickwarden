/*
 * libtw - client side of the TickWarden protocol (QNX 8.0)
 * Copyright (c) 2026 QuietStack Labs. MIT License.
 */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/neutrino.h>
#include "tickwarden.h"

#define TW_DCMD_CLEAN_CLOSE __DION(_DCMD_MISC, 0xD1)

#ifndef TW_NO_NOW
uint64_t tw_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#endif

const char *tw_state_name(int s)
{
    switch (s) {
    case TW_STATE_OK:   return "OK";
    case TW_STATE_LATE: return "LATE";
    case TW_STATE_DEAD: return "DEAD";
    case TW_STATE_DONE: return "DONE";
    default:            return "FREE";
    }
}

static void hdr_init(struct _io_msg *h, int op)
{
    memset(h, 0, sizeof *h);
    h->type    = _IO_MSG;
    h->mgrid   = TW_MGRID;
    h->subtype = (uint16_t)op;
}

int tw_open(tw_client_t *c, const char *name, uint64_t period_ns,
            uint64_t deadline_ns, int priority, int chid)
{
    memset(c, 0, sizeof *c);
    c->fd = open(TW_DEVICE, O_RDWR);
    if (c->fd == -1)
        return -1;

    tw_register_t r;
    memset(&r, 0, sizeof r);
    hdr_init(&r.hdr, TW_OP_REGISTER);
    strncpy(r.name, name, TW_NAME_MAX - 1);
    r.period_ns   = period_ns;
    r.deadline_ns = deadline_ns;
    r.priority    = priority;

    if (chid > 0) {
        /* Miss notifications arrive as a pulse on the caller's channel. The
         * event is registered with the kernel against this connection so
         * the server can only deliver exactly this event back to us. */
        c->chid = chid;
        c->coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
        if (c->coid == -1)
            goto fail;
        SIGEV_PULSE_INIT(&c->ev, c->coid, priority, TW_PULSE_MISS, 0);
        if (MsgRegisterEvent(&c->ev, c->fd) == -1)
            goto fail;
        r.notify = 1;
        r.ev = c->ev;
    }

    tw_beat_reply_t rep;
    if (MsgSend(c->fd, &r, sizeof r, &rep, sizeof rep) == -1)
        goto fail;
    return rep.id;

fail:
    {
        int e = errno;
        close(c->fd);
        if (c->coid > 0) ConnectDetach(c->coid);
        errno = e;
        c->fd = -1;
        return -1;
    }
}

int tw_beat(tw_client_t *c, uint64_t nominal_ns, uint64_t release_ns,
            uint64_t done_ns, tw_beat_reply_t *out)
{
    tw_beat_t b;
    hdr_init(&b.hdr, TW_OP_BEAT);
    b.seq        = ++c->seq;
    b.release_ns = release_ns;
    b.done_ns    = done_ns;
    b.nominal_ns = nominal_ns;
    tw_beat_reply_t rep;
    if (MsgSend(c->fd, &b, sizeof b, &rep, sizeof rep) == -1)
        return -1;
    if (out) *out = rep;
    return rep.state;
}

int tw_close(tw_client_t *c)
{
    if (c->fd < 0)
        return 0;
    devctl(c->fd, TW_DCMD_CLEAN_CLOSE, NULL, 0, NULL);
    close(c->fd);
    if (c->coid > 0) {
        MsgUnregisterEvent(&c->ev);
        ConnectDetach(c->coid);
    }
    c->fd = -1;
    return 0;
}

int tw_stats(tw_stats_reply_t *out)
{
    int fd = open(TW_DEVICE, O_RDONLY);
    if (fd == -1)
        return -1;
    struct _io_msg h;
    hdr_init(&h, TW_OP_STATS);
    long rc = MsgSend(fd, &h, sizeof h, out, sizeof *out);
    int e = errno;
    close(fd);
    errno = e;
    return rc == -1 ? -1 : (int)out->count;
}

int tw_reset(void)
{
    int fd = open(TW_DEVICE, O_RDWR);
    if (fd == -1)
        return -1;
    struct _io_msg h;
    hdr_init(&h, TW_OP_RESET);
    long rc = MsgSend(fd, &h, sizeof h, NULL, 0);
    close(fd);
    return rc == -1 ? -1 : 0;
}
