#!/bin/sh
# twdemo - scripted TickWarden demonstration for QNX 8.0 (runs on the target)
# Copyright (c) 2026 QuietStack Labs. MIT License.
#
# Stage 1  two supervised control loops on an idle system
# Stage 2  low-priority CPU interference: priority scheduling protects them
# Stage 3  a misbehaving task ABOVE the control loop: watchdog flags misses
# Stage 4  a supervised process crashes: kernel-reported death, no timeout
STAGE_S=${STAGE_S:-12}

banner() { echo; echo "=================== $* ==================="; }

slay -f ctrl_loop cpu_hog >/dev/null 2>&1
twtop -R >/dev/null

banner "STAGE 1: 1 kHz joint controller + 200 Hz infusion pump"
ctrl_loop -n joint_ctrl    -f 1000 -w 100 -d 800 -p 63 &
ctrl_loop -n infusion_pump -f 200  -w 300 -p 50 &
sleep $STAGE_S
twtop -1

banner "STAGE 2: 2 CPU hogs at priority 10 (below the loops)"
twtop -R >/dev/null
cpu_hog -t 2 -p 10 -s $STAGE_S
twtop -1

banner "STAGE 3: bursty task at priority 70 (ABOVE joint_ctrl)"
twtop -R >/dev/null
cpu_hog -t 4 -p 70 -b 8 -s $STAGE_S
twtop -1

banner "STAGE 4: supervised process crashes (SIGSEGV)"
ctrl_loop -n arm_planner -f 500 -w 50 -p 40 -c 4 &
sleep 6
twtop -1

banner "done - leaving joint_ctrl and infusion_pump running"
