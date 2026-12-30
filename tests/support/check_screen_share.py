#!/usr/bin/env python3
"""check_screen_share.py MSGA-HUDDLE: sharing a screen, without a desktop.

Runs the built helper on a bus, a PipeWire and a screen picker of its own (the
user's session is never touched): the picker "picks" a generated picture, is
cancelled, and stops the sharing. Needs dbus-run-session, pipewire,
wireplumber, python3-gi, and fake-screen
(fake_screen.c) built beside the helper.
"""
import mmap
import os
import select
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

if len(sys.argv) < 3:
    run = tempfile.mkdtemp(prefix='msga-screen-')
    os.chmod(run, 0o700)
    env = {k: v for k, v in os.environ.items()
           if k not in ('DISPLAY', 'WAYLAND_DISPLAY', 'DBUS_SESSION_BUS_ADDRESS')}
    env.update(XDG_RUNTIME_DIR=run, PIPEWIRE_RUNTIME_DIR=run, XDG_STATE_HOME=run, XDG_CONFIG_HOME=run)
    sys.exit(subprocess.run(['dbus-run-session', '--', sys.executable, '-I', __file__, sys.argv[1], 'in'],
                            env=env, timeout=80).returncode)

import gi  # noqa: E402
from gi.repository import Gio, GLib  # noqa: E402

RUN = os.environ['XDG_RUNTIME_DIR']
XML = '''<node><interface name="org.freedesktop.portal.ScreenCast">
<method name="CreateSession"><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
<method name="SelectSources"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
<method name="Start"><arg type="o" direction="in"/><arg type="s" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/></method>
<method name="OpenPipeWireRemote"><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="h" direction="out"/></method>
</interface><interface name="org.freedesktop.portal.Session"><method name="Close"/></interface></node>'''
portal = {'node': 0, 'cancel': False, 'session': '', 'closed': 0, 'asked': {}}
bus = Gio.bus_get_sync(Gio.BusType.SESSION)


def called(conn, sender, path, iface, method, args, inv):
    if method == 'Close':
        portal['closed'] += 1
        return inv.return_value(None)
    if method == 'OpenPipeWireRemote':
        s = socket.socket(socket.AF_UNIX)
        s.connect(RUN + '/pipewire-0')
        fds = Gio.UnixFDList.new()
        n = fds.append(s.fileno())
        return inv.return_value_with_unix_fd_list(GLib.Variant('(h)', (n,)), fds)
    opts = args.unpack()[-1]
    me = sender[1:].replace('.', '_')
    req = '/org/freedesktop/portal/desktop/request/%s/%s' % (me, opts['handle_token'])
    inv.return_value(GLib.Variant('(o)', (req,)))
    code, res = 0, {}
    if method == 'CreateSession':
        portal['session'] = '/org/freedesktop/portal/desktop/session/%s/%s' % (me, opts['session_handle_token'])
        conn.register_object(portal['session'], node.interfaces[1], called, None, None)
        res = {'session_handle': GLib.Variant('s', portal['session'])}
    elif method == 'SelectSources':
        portal['asked'] = opts
    elif portal['cancel']:
        code = 1
    else:
        res = {'streams': GLib.Variant('a(ua{sv})', [(portal['node'], {
            'source_type': GLib.Variant('u', 1), 'position': GLib.Variant('(ii)', (-2560, 0)),
            'size': GLib.Variant('(ii)', (2560, 1440))})])}
    GLib.timeout_add(150, lambda: conn.emit_signal(
        sender, req, 'org.freedesktop.portal.Request', 'Response', GLib.Variant('(ua{sv})', (code, res))) and False)


node = Gio.DBusNodeInfo.new_for_xml(XML)
bus.register_object('/org/freedesktop/portal/desktop', node.interfaces[0], called, None, None)
Gio.bus_own_name_on_connection(bus, 'org.freedesktop.portal.Desktop', 0, None, None)
threading.Thread(target=GLib.MainLoop().run, daemon=True).start()

SLOT = 1920 * 1080 * 4
children = []


def spawn(*cmd, **kw):
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **kw)
    children.append(p)
    return p


class Helper:
    def __init__(self):
        self.mem = os.memfd_create('frames')
        os.ftruncate(self.mem, SLOT * 12)
        os.dup2(self.mem, 3)
        os.set_inheritable(3, True)
        self.p = subprocess.Popen([sys.argv[1], '--silent'], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  pass_fds=(3,))
        children.append(self.p)
        self.px = mmap.mmap(self.mem, SLOT, prot=mmap.PROT_READ)
        self.buf = b''

    def tell(self, line):
        self.p.stdin.write(line.encode() + b'\n')
        self.p.stdin.flush()

    def wait(self, word, secs=12):
        end = time.time() + secs
        while time.time() < end:
            while b'\n' in self.buf:
                line, self.buf = self.buf.split(b'\n', 1)
                if line.startswith(word.encode()):
                    return line.decode()
            if select.select([self.p.stdout], [], [], .2)[0]:
                got = os.read(self.p.stdout.fileno(), 65536)
                if not got:
                    break
                self.buf += got
        raise SystemExit('check: never heard "%s"' % word)


def check(ok, what):
    if not ok:
        raise SystemExit('check: ' + what)
    print('check: ' + what, flush=True)


try:
    spawn('pipewire')
    for _ in range(50):
        if os.path.exists(RUN + '/pipewire-0'):
            break
        time.sleep(.1)
    spawn('wireplumber')
    time.sleep(1)
    def screen(*args):
        p = subprocess.Popen([os.path.join(os.path.dirname(sys.argv[1]), 'fake-screen'), *args], stdout=subprocess.PIPE)
        children.append(p)
        line = p.stdout.readline().split() if select.select([p.stdout], [], [], 8)[0] else [b'', b'0']
        return int(line[1])

    whole, window = screen(), screen('window')
    check(whole and window, 'a stand-in screen and window exist')

    portal['cancel'] = True
    h = Helper()
    h.tell('screen')
    check(h.wait('screen-off') == 'screen-off cancelled', 'cancelling the picker is told apart')
    check(portal['asked'].get('types') == 3 and portal['asked'].get('cursor_mode') == 2,
          'monitors and windows are offered, with the pointer')
    h.p.stdin.close()
    h.p.wait(10)

    portal.update(cancel=False, node=whole)
    h = Helper()
    h.tell('size 0 1920 1080')
    h.tell('screen')
    check(h.wait('screen-on') == 'screen-on 1 -2560 0 2560 1440', 'it says which monitor it is')
    f = h.wait('frame 0').split()
    check((int(f[2]), int(f[3])) == (1920, 1080), 'a 2560x1440 screen arrives as %sx%s' % (f[2], f[3]))
    def grey(x, y, w=1920):
        return h.px[(y * w + x) * 4 + 1]
    check(grey(960, 100) > 200 and grey(960, 1000) < 60, 'the picture is the one that was shared')
    n, t = 0, time.time()
    while time.time() - t < 2:
        h.tell('got 0')
        h.wait('frame 0')
        n += 1
    check(10 <= n <= 40, '%d pictures in 2 s: neither stalled nor flooding' % n)
    bus.emit_signal(None, portal['session'], 'org.freedesktop.portal.Session', 'Closed', GLib.Variant('(a{sv})', ({},)))
    check(h.wait('screen-off') == 'screen-off ended', 'stopping it from the desktop ends it')
    h.p.stdin.close()
    check(h.p.wait(10) == 0, 'the helper leaves cleanly')

    portal['node'] = window
    h = Helper()
    h.tell('size 0 1920 1080')
    h.tell('screen')
    f = h.wait('frame 0').split()
    check((int(f[2]), int(f[3])) == (800, 600), 'a window arrives cropped to itself')
    check(grey(400, 5, 800) > 200 and grey(400, 300, 800) < 60, 'and is the right part')
    h.p.stdin.close()
    h.p.wait(10)
finally:
    for c in reversed(children):
        if c.poll() is None:
            c.send_signal(signal.SIGTERM)
    for c in children:
        try:
            c.wait(3)
        except subprocess.TimeoutExpired:
            c.kill()
