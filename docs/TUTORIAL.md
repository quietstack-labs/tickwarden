# QNX 8.0 tutorial: catch missed deadlines and crashes with a resource manager

You will build and run a small watchdog on QNX 8.0 (QEMU, no board needed) that:

- exposes `/dev/tickwarden`, where **one `open()` is one supervised periodic task**
- receives one `MsgSend()` per control cycle and measures lateness and response time
- pushes a pulse back to a task that misses its deadline
- learns that a task crashed from the closing of its connection, not from a heartbeat timeout

All code is from [TickWarden](https://github.com/quietstack-labs/tickwarden) (MIT). Excerpts are copied unchanged from commit `607830b`; line numbers are in each heading. The steps in sections 1 and 6 were re-run from a fresh clone on 2026-12-01.

## 1. Build and boot

You need QNX SDP 8.0 (free [QNX Everywhere](https://qnx.software/en/developers/get-started/qnx-everywhere) non-commercial license), a Linux host or WSL2, and `qemu-system-x86_64`. Tested on Ubuntu on WSL2.

```bash
source ~/qnx800/qnxsdp-env.sh
git clone https://github.com/quietstack-labs/tickwarden.git
cd tickwarden
make                           # five binaries in build/x86_64/
target/build-image.sh          # mkqnximage QEMU image in ~/tickwarden-vm
target/run-qemu.sh --console   # exit QEMU with Ctrl-a x
```

`build-image.sh` adds the binaries to the image through `local/snippets/system_files.custom` and starts the services through this boot snippet (`target/post_start.custom`):

```sh
# Appended to the mkqnximage post-startup script (local/snippets/post_start.custom)
echo "Starting TickWarden watchdog"
tickwardend -p 200 -v &
waitfor /dev/tickwarden 5
twbridge -P 7777 -i 100 &
```

`waitfor /dev/tickwarden 5` holds the boot script until the server has registered its path. At the `#` prompt, check it:

```sh
cat /dev/tickwarden
# {"uptime_ns":44145922668,"now_ns":47735755919,"tasks":[]}
```

## 2. The server: a resource manager plus a timer pulse (`src/tickwardend.c`, lines 376-423)

```c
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
```

Three things happen on one dispatch loop:

1. `resmgr_attach()` registers the path, so `open`, `read`, `_IO_MSG`, `devctl` and close arrive as callbacks.
2. `pulse_attach()` and `timer_create()` deliver a scan pulse every 500 µs (by default) to that same loop, so no second thread or lock is needed.
3. The thread gets a `SCHED_FIFO` priority (the boot snippet passes `-p 200`). Under QNX's default priority inheritance, the thread runs at the sender's priority while it handles a client's message; the scan pulse carries priority `scan_prio`.

`main()` defaults to priority 60 if you omit `-p`.

## 3. The protocol: one `_IO_MSG` per cycle

Messages are fixed-size structs that start with `struct _io_msg` (`include/tickwarden.h`, lines 59-65):

```c
typedef struct {
    struct _io_msg  hdr;
    uint64_t        seq;
    uint64_t        release_ns;    /* CLOCK_MONOTONIC when the cycle woke */
    uint64_t        done_ns;       /* CLOCK_MONOTONIC when work finished  */
    uint64_t        nominal_ns;    /* scheduled release (0 = unknown)     */
} tw_beat_t;
```

The client fills the header and sends on the same file descriptor it opened (`src/libtw.c`, lines 36-42 and 91-105):

```c
static void hdr_init(struct _io_msg *h, int op)
{
    memset(h, 0, sizeof *h);
    h->type    = _IO_MSG;
    h->mgrid   = TW_MGRID;
    h->subtype = (uint16_t)op;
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
```

The server accounts for the beat and replies with the task's state (`src/tickwardend.c`, lines 151-196):

```c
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
```

What the numbers mean: `ctrl_loop` sends `nominal_ns = 0`, so the expected release is the previous actual release plus one period. "Release latency" is therefore how late this wake-up was relative to the last one (early wake-ups count as 0), and slow clock drift does not pile up. A miss is `done - nominal > deadline`. Latencies go into 16 log2 microsecond buckets (`<1us`, `<2us`, `<4us`, ...).

## 4. Safe-state pulses: register the event first

The server may only deliver an event the client has registered with the kernel for this connection (`src/libtw.c`, lines 60-73):

```c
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
```

When a deadline is missed, the server delivers exactly that event (`src/tickwardend.c`, lines 101-105):

```c
static void notify_miss(tw_slot_t *t)
{
    if (t->notify && t->rcvid > 0)
        MsgDeliverEvent(t->rcvid, &t->ev);
}
```

On the client, the periodic timer and the miss notification arrive on one channel. The release timer is armed with `TIMER_PRECISE` so that timer tolerance is not applied (`src/ctrl_loop.c`, lines 89-103):

```c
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
```

In the receive loop, `TW_PULSE_MISS` sets `safe = 1`, the next control step outputs `u = 0.0`, and an on-time beat clears the flag.

## 5. Crash versus clean exit: `io_close_ocb()`

When a process dies, the system closes its file descriptors, and your resource manager's `close_ocb` runs. To tell a clean shutdown from a crash, `tw_close()` sends a private `devctl()` before `close()` (`src/tickwardend.c`, lines 288-321):

```c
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
```

(The comment about `seq == UINT64_MAX` is outdated: the handshake is the `devctl()`.)

A task that is alive but starved or hung never closes anything, so the 500 µs scan covers that case (lines 323-341):

```c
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
```

So crash detection needs no timeout, while hang detection does: a task is flagged when no beat arrives by `expected_by_ns`.

## 6. Break it on purpose

```sh
STAGE_S=6 twdemo
```

`twdemo` runs two loops (1 kHz at priority 63, 200 Hz at priority 50), then adds CPU hogs below them, then synchronized 8 ms bursts above them, then starts a task that dereferences NULL. Output from the 2026-12-01 run (`MISSES` / `OVERRUN`, 6 s stages, counters reset between stages 1-3):

| Stage | `joint_ctrl` (prio 63) | `infusion_pump` (prio 50) |
|---|---|---|
| 1, idle | 13 / 5, avg 31.0 µs | 0 / 0, avg 23.9 µs |
| 2, hogs at prio 10 | 4 / 0, avg 20.4 µs | 0 / 0, avg 19.2 µs |
| 3, bursts at prio 70 | **356 / 1481**, avg 425.5 µs | **353 / 34**, avg 1.58 ms |

Stage 4 printed:

```text
arm_planner: simulating a fault (SIGSEGV) after 2001 cycles
tickwardend: !! DEAD arm_planner pid=675863 after 2001 beats
```

Then stop the remaining loops with `slay -f ctrl_loop` and run `twtop -1`. They show `DONE`, not `DEAD`: `ctrl_loop` handles `SIGTERM`, leaves its loop and calls `tw_close()`. `arm_planner` stays `DEAD`.

These figures come from QEMU under WSL2, where even the idle stage has millisecond spikes. They show how the watchdog behaves; they are not QNX real-time benchmarks, and your numbers will differ. A longer run (12 s stages) is in [`docs/twdemo-output.txt`](https://github.com/quietstack-labs/tickwarden/blob/main/docs/twdemo-output.txt).

## 7. Try your own task

```sh
ctrl_loop -n mine -f 100 -w 200 -d 5000 -p 30 &
twtop -1
```

Flags: `-f` rate in Hz, `-w` busy work in µs, `-d` deadline in µs, `-p` priority, `-c` crash after N seconds. Raise `-w` above `-d` and watch `MISSES` climb. To watch from the host, run `python3 host/dashboard.py --target 127.0.0.1:7777` and open `http://127.0.0.1:8080`.

*MIT License, QuietStack Labs. QNX is a trademark of BlackBerry Limited. This is an independent tutorial.*
