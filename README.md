# TickWarden

**A deadline watchdog and jitter observatory for QNX 8.0, built from QNX's own primitives.**

TickWarden supervises periodic real-time tasks, such as a robot joint controller or an infusion-pump loop.
It measures every cycle's release latency and response time, flags deadline misses the moment they happen, and pushes a pulse back to the late task so it can enter a safe state.
When a supervised process crashes, the **kernel** tells the watchdog right away, with no heartbeat timeout.

![dashboard under interference](docs/dashboard-stress.png)

It is a native QNX design, not a port:

| QNX mechanism | How TickWarden uses it | Where |
|---|---|---|
| **Resource manager** (`resmgr_attach`, `iofunc_*`) | `tickwardend` owns `/dev/tickwarden`. Every `open()` is one supervised task. `cat /dev/tickwarden` returns a live JSON snapshot. | `src/tickwardend.c` |
| **Synchronous message passing** (`MsgSend` / `MsgReply`, `_IO_MSG`) | register / beat / stats / reset are custom `_IO_MSG` messages. Each beat is one MsgSend, and the server runs at the client's priority (priority inheritance). | `src/libtw.c`, `io_msg()` |
| **Pulses + timers** (`SIGEV_PULSE_INIT`, `timer_create`, `pulse_attach`) | Control loops are released by timer pulses. The watchdog scan is driven by a 500 µs timer pulse into its own dispatch loop. | `src/ctrl_loop.c`, `on_scan_pulse()` |
| **Secure event delivery** (`MsgRegisterEvent` / `MsgDeliverEvent`) | Each client registers a `TW_PULSE_MISS` event on its connection. The watchdog can deliver exactly that event and nothing else. | `tw_open()`, `notify_miss()` |
| **Connection lifetime** (`close_ocb`) | When a process dies, the process manager closes its connections, and `io_close_ocb()` fires within microseconds. A crash is reported as `DEAD` right away, with no polling or timeout. | `io_close_ocb()` |
| **Real-time scheduling** (`SCHED_FIFO`, priorities, `TIMER_PRECISE`, `ClockPeriod`) | The watchdog runs at priority 200. The loops run at 40–63. `cpu_hog` shows priority preemption protecting the loops, or breaking them when misconfigured. | all |
| **mkqnximage** | A reproducible QNX 8.0 QEMU image with TickWarden built in and started at boot. | `target/` |

**Tutorial:** [catch missed deadlines and crashes with a QNX 8.0 resource manager](docs/TUTORIAL.md)

## Why

Medical devices (IEC 62304), robots and vehicles all need an *independent* monitor that proves the control loops met their timing.
Usually that is a hardware watchdog, which only knows "alive or not", or ad-hoc logging, which is too late and too slow.
TickWarden sits in between. It is a separate, high-priority process with per-task deadlines, latency histograms and a safe-state signal. Because it uses the microkernel's message passing and connection tracking, it adds one `MsgSend` per cycle and detects crashes without any timeout.

## What is in the repo

```
include/tickwarden.h   wire protocol + client API
src/tickwardend.c      the watchdog resource manager (/dev/tickwarden)
src/libtw.c            client library: tw_open / tw_beat / tw_close / tw_stats
src/ctrl_loop.c        example supervised task: PID loop, timer-pulse released, safe state
src/cpu_hog.c          interference generator (priority / policy / synchronized bursts)
src/twtop.c            top-like console view on the target
src/twbridge.c         streams /dev/tickwarden snapshots over TCP to the host
target/                mkqnximage snippets, build-image.sh, run-qemu.sh, twdemo.sh
host/dashboard.py      host dashboard (Python stdlib only) + dashboard.html
docs/                  screenshots and a captured twdemo run
```

## Build and run

**Tested with:** QNX SDP 8.0 (QNX Everywhere non-commercial license), toolchain `qcc -Vgcc_ntox86_64` (GCC 12), target **QEMU x86_64** built with `mkqnximage` 0.6, host Ubuntu 24.04 on WSL2 (Windows 11), QEMU 8.2 with KVM.
The same sources build for `aarch64le` (e.g. Raspberry Pi 5): `make ARCH=aarch64le`.

```bash
# 1. QNX SDP 8.0 environment (installed with QNX Software Center)
source ~/qnx800/qnxsdp-env.sh

# 2. Build the five target binaries -> build/x86_64/
make

# 3. Build a QNX 8.0 QEMU image that contains TickWarden and starts
#    tickwardend + twbridge at boot (needs qemu-system-x86 on the host)
target/build-image.sh            # image in ~/tickwarden-vm

# 4. Boot it (user-mode networking, no bridge/root needed)
target/run-qemu.sh --console     # serial console in this terminal
#   or headless: target/run-qemu.sh   and   nc 127.0.0.1 4444
```

On the QNX target:

```sh
cat /dev/tickwarden                       # JSON snapshot from the resource manager
ctrl_loop -n joint_ctrl -f 1000 -w 100 -d 800 -p 63 &
twtop                                     # live view, Ctrl-C to quit
twdemo                                    # the scripted 4-stage demo below
```

On the host (Windows/macOS/Linux, Python 3.8+):

```bash
python3 host/dashboard.py --target 127.0.0.1:7777
# open http://127.0.0.1:8080
```

## The demo (`twdemo`)

| Stage | What happens | Result on QNX 8.0 / QEMU (see `docs/twdemo-output.txt`) |
|---|---|---|
| 1 | 1 kHz `joint_ctrl` (prio 63) + 200 Hz `infusion_pump` (prio 50) | avg release latency **~20–40 µs** |
| 2 | 2 CPU hogs at prio 10 | loops unaffected: avg **24 µs**, misses do not increase |
| 3 | synchronized 8 ms bursts at prio **70**, above the loop (a priority bug) | **719 deadline misses, 3011 overruns** in 12 s. Each miss delivers a pulse and the loop drops to safe state (actuator output 0). |
| 4 | `arm_planner` segfaults | `!! DEAD arm_planner` printed by the watchdog **at once**. The kernel closed its connection. |

> Numbers come from QEMU on WSL2 (nested virtualization), so occasional 1–3 ms host-induced spikes show up even at idle.
> TickWarden reports them honestly, and they are exactly the kind of platform noise it exists to catch. On bare metal the tail is much shorter.

## Protocol in one screen

```c
tw_client_t tw;
tw_open(&tw, "joint_ctrl", 1000000 /*period ns*/, 800000 /*deadline ns*/, 63, my_chid);
for (;;) {
    MsgReceivePulse(my_chid, &p, sizeof p, NULL);      // timer pulse or TW_PULSE_MISS
    if (p.code == TW_PULSE_MISS) { enter_safe_state(); continue; }
    uint64_t rel = tw_now_ns();  control_step();
    tw_beat(&tw, 0, rel, tw_now_ns(), NULL);           // one MsgSend per cycle
}
```

## License

MIT, see [LICENSE](LICENSE). QNX and QNX SDP are trademarks of BlackBerry Limited. This project is an independent hackathon entry built with the free QNX Everywhere non-commercial license.
