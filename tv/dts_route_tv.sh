#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# dts_route_tv.sh: run dts_route.ko on the LG C1 (root, busybox sh). See README.md.
# Layout on the TV (README.md, "Install"): $DR/dts_route.ko and $DR/tv/{dts_route_tv.sh,patches_only.py}, DR=/tmp/dts_route.
# Optional: $DR/tv/earc_early.sh, a Dolby start helper that drives the module's `hold` (not part of this repository);
# it is started when present. An earc_hold.ko or 35-earc-early boot hook from that helper is handled by prep / undo.
#
#   prep     before the reboot: lg-hdmi-dts's service off (stock files back, its boot start disabled) and a
#            35-earc-early boot hook (if any) moved aside, so the next boot loads neither earc_hold.ko nor the watcher
#   start    after the reboot: lg-hdmi-dts's three patches without its watcher (dts-route-patches.service), dts_route.ko
#            dry run then armed with enabled=0; earc_early.sh started if present (drives dts_route's hold)
#   on       enabled=1, one mode for every title (docs/DESIGN.md 6): DTS-HD MA / DTS:X -> DTS-HD route, plain DTS -> core
#            route with the compressed label (core=1 es_label=1); the module picks per stream (H status: route)
#   on hd    the old DTS-HD-only setting (core=0 es_label=0): rollback if the core side misbehaves
#   on core [es]     the old spellings: `on core es` = `on`; `on core` = core with the PCM label (es_label=0)
#   off      enabled=0 (every hook passes through; hold, if used, stays with earc_early)
#   status   module parameters, units, mounts, watchers, last dmesg lines
#   undo     enabled=0, patches-only unit stopped (stock files), 35-earc-early hook back (if moved), lg-hdmi-dts
#            re-enabled; then reboot: dts_route.ko cannot be unloaded (no rmmod by design)
# Nothing here writes outside /run, /tmp and the two hook moves; every step can be undone with `undo` + reboot.
DR=${DR:-/tmp/dts_route}
WB=/var/lib/webosbrew
LGD=$WB/lg-hdmi-dts
HOOK35=$WB/init.d/35-earc-early
OFF35=$WB/35-earc-early.off-dts-route
UNIT=dts-route-patches.service
UNIT_PATH=/run/systemd/system/$UNIT
PLOG=/tmp/dts_route_patches.log
P=/sys/module/dts_route/parameters
say() { echo "dts_route_tv: $*"; }
die() { echo "dts_route_tv: ERROR: $*" >&2; exit 1; }
[ "$(id -u)" = 0 ] || die "run as root on the TV"
early_pids() { for p in $(ls /proc 2>/dev/null | grep -E '^[0-9]+$'); do case "$(tr '\0' ' ' 2>/dev/null < /proc/$p/cmdline)" in "sh "*earc_early.sh*) echo $p;; esac; done; }

case "${1:-}" in
prep)
    [ -d $LGD ] || die "lg-hdmi-dts not installed at $LGD"
    touch $LGD/disabled                                   # its boot hook then does nothing
    systemctl stop lg-hdmi-dts.service 2>/dev/null        # ExecStopPost restores the stock files
    sleep 2
    grep -qE ' (/usr/sbin/arccontroller|/usr/lib/libextinput-service.so.1.0.0|/usr/lib/element/libelement-audio-ahdmi.so.1.0.0) ' /proc/self/mountinfo &&
        say "warning: a patched file is still bind-mounted (check: python -B $LGD/lg-hdmi-dts.py status)"
    if [ -f $HOOK35 ]; then mv $HOOK35 $OFF35 && say "moved $HOOK35 -> $OFF35"; else say "35-earc-early hook already off"; fi
    for p in $(early_pids); do kill $p 2>/dev/null; done
    say "prepared. Reboot now (reboot). earc_hold.ko is still loaded until then; dts_route.ko refuses to load next to it."
    ;;
start)
    [ -d /sys/module/earc_hold ] && die "earc_hold.ko is loaded: run prep and reboot first"
    [ -f $DR/dts_route.ko ] && [ -f $DR/tv/patches_only.py ] || die "copy dts_route.ko and tv/ to $DR (README.md, Install)"
    systemctl is-active -q lg-hdmi-dts.service && die "lg-hdmi-dts.service is running: run prep"
    if ! systemctl is-active -q $UNIT; then
        : > $PLOG                                          # the TV keeps no journal: the unit logs to this file
        printf '[Unit]\nDescription=lg-hdmi-dts patches without its watcher (dts_route.ko routes)\n[Service]\nType=simple\nExecStart=/bin/sh -c "exec /usr/bin/python -Bu %s/tv/patches_only.py serve >>%s 2>&1"\nExecStopPost=/bin/sh -c "exec /usr/bin/python -Bu %s/tv/patches_only.py restore >>%s 2>&1"\nTimeoutStopSec=75s\nRestart=no\n' "$DR" "$PLOG" "$DR" "$PLOG" > $UNIT_PATH
        systemctl daemon-reload && systemctl start --no-block $UNIT || die "cannot start $UNIT"
        i=0; while [ $i -lt 90 ]; do grep -q 'Patches only: no watcher' $PLOG && break; systemctl is-active -q $UNIT || break; sleep 2; i=$((i+1)); done
        tail -4 $PLOG
        grep -q 'Patched audio services active' $PLOG || die "patches not active ($PLOG, systemctl status $UNIT)"
    fi
    if [ ! -d /sys/module/dts_route ]; then
        mark="dts_route_tv: dry run $$ $(date +%s)"        # kernel log kept as it is (no dmesg -c: captures need it);
        echo "$mark" > /dev/kmsg                          # the buffer is full, so new lines are found after a marker
        insmod $DR/dts_route.ko dry=1 2>/dev/null
        dmesg | sed -n "/$mark/,\$p" | grep 'dts_route:' | tail -3
        dmesg | sed -n "/$mark/,\$p" | grep -q 'dts_route: dry run: nothing written' || die "dry run did not pass (dmesg above); nothing loaded"
        insmod $DR/dts_route.ko || die "insmod failed (dmesg | grep dts_route)"
        dmesg | grep 'dts_route:' | tail -2
    fi
    [ "$(cat $P/armed)" = 1 ] || die "dts_route not armed (armed=$(cat $P/armed)); reboot to clear"
    [ -f $DR/tv/earc_early.sh ] && [ -z "$(early_pids)" ] && { setsid nohup sh $DR/tv/earc_early.sh >/dev/null 2>&1 </dev/null & sleep 2; }
    say "running: dts_route armed, enabled=$(cat $P/enabled); earc_early pids $(echo $(early_pids)); hold path $( [ -w $P/hold ] && echo dts_route )"
    say "next: sh $0 on   (DTS-HD, DTS:X and plain DTS, chosen per stream)"
    ;;
on)
    [ -d $P ] || die "dts_route not loaded: run start"
    shift; c=1; e=1
    case "$*" in
        "") ;;                                  # auto: DTS-HD and core, chosen per stream
        hd) c=0; e=0 ;;                         # DTS-HD only (the setting before 2026-12-07)
        core) e=0 ;;                            # core with the PCM label
        "core es"|"es core") ;;                 # = auto (the old spelling)
        *) die "on [hd | core [es]]" ;;
    esac
    echo $c > $P/core; echo $e > $P/es_label; echo 1 > $P/enabled
    say "enabled=1 core=$c es_label=$e hd_lead_ms=$(cat $P/hd_lead_ms) b1_mo0=$(cat $P/b1_mo0) e1_type=$(cat $P/e1_type) hd_hold_ms=$(cat $P/hd_hold_ms) fresh_ms=$(cat $P/fresh_ms) debug=$(cat $P/debug)"
    ;;
off)
    [ -d $P ] && echo 0 > $P/enabled; say "enabled=0"
    ;;
status)
    if [ -d $P ]; then for f in $P/*; do printf '%s=%s ' "${f##*/}" "$(cat $f)"; done; echo; else say "dts_route not loaded"; fi
    say "earc_hold loaded: $( [ -d /sys/module/earc_hold ] && echo yes || echo no ); earc_early pids: $(echo $(early_pids))"
    say "units: lg-hdmi-dts $(systemctl is-active lg-hdmi-dts.service) / $UNIT $(systemctl is-active $UNIT)"
    say "hooks: 35-earc-early $( [ -f $HOOK35 ] && echo on || echo off ); lg-hdmi-dts boot $( [ -f $LGD/disabled ] && echo disabled || echo enabled )"
    say "eARC output type (numid 85): $(amixer -c0 cget numid=85 2>/dev/null | sed -n 's/^  : values=//p')"
    [ -d $P ] && say "route $(cat $P/route) (0 none, 1 DTS-HD, 2 core); starts: DTS-HD $(cat $P/hd_starts), core $(cat $P/core_starts); last reading type $(cat $P/last_type) Fs $(cat $P/last_fs)"
    dmesg | grep 'dts_route:' | tail -8
    ;;
undo)
    [ -d $P ] && { echo 0 > $P/enabled; echo 0 > $P/hold; }
    for p in $(early_pids); do kill $p 2>/dev/null; done
    systemctl is-active -q $UNIT && systemctl stop $UNIT
    rm -f $UNIT_PATH; systemctl daemon-reload
    [ -f $OFF35 ] && mv $OFF35 $HOOK35 && say "35-earc-early hook back"
    rm -f $LGD/disabled
    say "undone. Reboot now: dts_route.ko stays loaded (inert) until then; the boot brings back lg-hdmi-dts (and any earc_early hook)"
    ;;
*)
    sed -n '3,20p' "$0"; exit 2 ;;
esac
