# SPDX-License-Identifier: GPL-3.0-or-later
# (imports lg-hdmi-dts.py, GPL-3.0, at run time; the rest of this repository is GPL-2.0-only)
"""lg-hdmi-dts's three binary patches (EDID / arccontroller, libextinput, ahdmi deferral) WITHOUT its kmsg watcher,
for dts_route.ko, which does the routing in the kernel. Runs as the transient unit dts-route-patches.service
(dts_route_tv.sh start); stopping the unit restores the stock files exactly as lg-hdmi-dts's own stop does.

It loads the installed lg-hdmi-dts.py from /var/lib/webosbrew/lg-hdmi-dts and calls its own serve() / restore(), with
only the watcher loop (watcher.run) replaced by an idle wait: same checks (model, firmware, stock hashes, receiver),
same bind mounts and service restarts, same restore. Nothing of lg-hdmi-dts is modified on disk.

usage (root on the TV, from the unit): python -B patches_only.py serve|restore"""
from __future__ import print_function
import os
import sys
import time

BASE = os.environ.get('LGHD_BASE', '/var/lib/webosbrew/lg-hdmi-dts')   # env: desk test only


def load():
    sys.path.insert(0, BASE)
    path = os.path.join(BASE, 'lg-hdmi-dts.py')
    try:
        import importlib.util
        spec = importlib.util.spec_from_file_location('lg_hdmi_dts', path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
    except (ImportError, AttributeError):   # Python 2, or 3 before 3.5 (no module_from_spec)
        import imp
        mod = imp.load_source('lg_hdmi_dts', path)
    return mod


def idle():
    print('Patches only: no watcher (dts_route.ko routes DTS)')
    sys.stdout.flush()
    while True:
        time.sleep(3600)


def main(args):
    if len(args) != 1 or args[0] not in ('serve', 'restore'):
        raise SystemExit('usage: patches_only.py serve|restore')
    if os.geteuid() != 0:
        raise SystemExit('run as root on the TV')
    m = load()
    if args[0] == 'serve':
        m.w.run = idle
        # serve() refuses while lg-hdmi-dts is marked disabled; that marker is ours (dts_route_tv.sh prep) and only
        # means "lg-hdmi-dts's own service must not start", so look past it for this call
        disabled = m.DISABLED
        m.DISABLED = os.path.join(m.w.RUN, '.never')
        try:
            m.serve()
        finally:
            m.DISABLED = disabled
    else:
        m.restore()


if __name__ == '__main__':
    main(sys.argv[1:])
