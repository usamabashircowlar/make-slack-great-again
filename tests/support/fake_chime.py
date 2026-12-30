#!/usr/bin/env python3
"""Both ends of a huddle for the tests (test_huddle.cpp), stdlib only.

  fake_chime.py serve LOG   a signaling server on 127.0.0.1 ("PORT n"). The
                            URL's path picks what happens once I am in:
                              /ok      Mira talks, then mutes, then leaves
                              /drop    the first connection dies when live
                              /video   U2 has a camera on (two sizes) and shares
                                       a screen; the screen ends on my "leave"-less
                                       mute
                              /ended   the meeting ends (audio status 410)
                              /refuse  the token is refused (close 4403)
  fake_chime.py             msga-huddle's stand-in: answers "go" with an offer
                            and an answer with "state connected"

Everything either end hears is a line in LOG ($FAKE_HUDDLE_LOG for the helper).
"""
import base64
import hashlib
import os
import socketserver
import struct
import sys
import threading
import time

GUID = b'258EAFA5-E914-47DA-95CA-C5AB0DC85B11'


def log(path, text):
    with open(path, 'a') as f:
        f.write(text + '\n')


def varint(n):
    out = b''
    while n > 127:
        out += bytes([n & 127 | 128])
        n >>= 7
    return out + bytes([n])


def f(field, v):
    if isinstance(v, int):
        return varint(field << 3) + varint(v)
    v = v.encode() if isinstance(v, str) else v
    return varint(field << 3 | 2) + varint(len(v)) + v


def parse(b):
    out, i = {}, 0

    def num():
        nonlocal i
        x = s = 0
        while True:
            c = b[i]
            i += 1
            x |= (c & 127) << s
            s += 7
            if c < 128:
                return x
    while i < len(b):
        key = num()
        if key & 7 == 0:
            v = num()
        else:
            n = num()
            v = b[i:i + n]
            i += n
        out[key >> 3] = v
    return out


drops = set()


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


class Handler(socketserver.StreamRequestHandler):
    def out(self, op, data):
        n = len(data)
        self.wfile.write(bytes([128 | op]) + (bytes([n]) if n < 126 else b'\x7e' + struct.pack('>H', n)) + data)
        self.wfile.flush()

    def frame(self, kind, body=b''):
        self.out(2, b'\x05' + f(1, 1) + f(2, kind) + body)

    def person(self, stream, user, muted=0, **more):
        return f(1, f(1, stream) + f(2, 'att-' + user) + f(3, muted) + f(4, 'T1-R1-' + user))

    def video(self, stream, group, user, w, h, tail=''):
        user = os.environ.get('FAKE_HUDDLE_USERS', 'U1,U2').split(',')[int(user[1]) - 1]
        return f(2, f(1, stream) + f(3, w) + f(6, group) + f(8, 'att-' + user + tail) + f(9, 2)
                 + f(10, 'T1-R1-' + user) + f(11, w) + f(12, h))

    def peer(self, data):  # from U2, as Slack's own schema wrote it
        self.frame(22, f(23, f(1, f(1, 'data-channel') + f(2, bytes.fromhex(data)) + f(4, 'att-U2'))))

    def handle(self):
        path = self.server.log
        head = self.rfile.readline().decode()
        hdr = {}
        while True:
            line = self.rfile.readline().decode().strip()
            if not line:
                break
            k, v = line.split(':', 1)
            hdr[k.lower()] = v.strip()
        mode = head.split(' ')[1].split('?')[0]
        self.content = '#content' in hdr.get('sec-websocket-protocol', '')
        log(path, 'open ' + head.split(' ')[1] + ' ' + hdr.get('sec-websocket-protocol', ''))
        accept = base64.b64encode(hashlib.sha1(hdr['sec-websocket-key'].encode() + GUID).digest()).decode()
        self.wfile.write(('HTTP/1.1 101 x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                          'Sec-WebSocket-Protocol: _aws_wt_session\r\n'
                          'Sec-WebSocket-Accept: %s\r\n\r\n' % accept).encode())
        self.wfile.flush()
        while True:
            h = self.rfile.read(2)
            if len(h) < 2:
                return log(path, 'gone')
            n = h[1] & 127
            if n == 126:
                n = struct.unpack('>H', self.rfile.read(2))[0]
            mask = self.rfile.read(4)
            data = bytes(c ^ mask[i & 3] for i, c in enumerate(self.rfile.read(n)))
            if h[0] & 15 == 8:
                log(path, 'close')
                self.out(8, data)
                return
            m = parse(data[1:])
            self.on(path, mode, m[2], m)

    def on(self, path, mode, kind, m):
        if kind == 1:
            log(path, 'join')
            if mode == '/refuse':
                self.out(8, struct.pack('>H', 4403))
                return
            self.frame(2, f(5, f(1, f(1, 'tu') + f(2, 'tp') + f(3, 60) + f(4, 'turn:x:1?transport=udp'))))
            self.frame(5, f(8, b''))
            self.frame(5, f(8, b''))  # later ones change nothing
        elif kind == 3:
            s = parse(m[6])
            log(path, 'subscribe %s host=%s muted=%d' % (s[4].decode().strip(), s[5].decode(), s[7]))
            self.frame(4, f(7, f(3, 'v=0 the answer')))
            who = os.environ.get('FAKE_HUDDLE_USERS', 'U1,U2').split(',')
            self.frame(18, f(19, b''.join(self.person(i + 1, u, i == 3) for i, u in enumerate(who))))
            if len(who) > 2:  # the demo: the second talks
                self.frame(17, f(18, f(1, f(1, 2) + f(2, 20))))
            threading.Thread(target=self.play, args=(mode,), daemon=True).start()
        elif kind == 16:
            on = parse(m[17])[1]
            log(path, 'mute %d' % on)
            if mode == '/video':  # the screen goes
                self.frame(5, f(8, self.video(11, 5, 'U2', 1280, 720)))
            self.frame(18, f(19, f(1, f(1, 1) + f(3, on))))  # the stream's number alone, as Chime does
        elif kind == 22:
            d = parse(parse(m[23])[1])
            log(path, 'peer %s %s' % (d[1].decode(), d[2].hex()))
            if d[2][:1] == b'\x0a':  # I react: so does U2
                self.peer('0a080a0474616461100222066174742d5532')
            if d[2][:1] == b'\x12':  # a line of mine: U2 answers with one on my screen
                self.peer('120a080322066174742d553122066174742d5532')
        elif kind == 19:
            p = parse(m[20])
            log(path, 'ping' if p[1] == 1 else 'pong %d' % p[2])
            if p[1] == 1:
                self.frame(19, f(20, f(1, 2) + f(2, p[2])))
        elif kind == 9:
            log(path, 'leave')

    def play(self, mode):
        try:
            time.sleep(.15)
            if mode == '/video':
                self.frame(5, f(8, self.video(10, 5, 'U2', 320, 180) + self.video(11, 5, 'U2', 1280, 720)
                                + self.video(20, 6, 'U2', 1600, 900, '#content')
                                + self.video(9, 4, 'U1', 640, 360)))  # my own: not for me
                self.peer('22066174742d55322a020801')  # draw on my screen, if you like
            elif mode == '/drop' and (mode not in drops or self.content):
                drops.add(mode)
                self.connection.shutdown(2)
            elif mode == '/ended':
                self.frame(20, f(21, f(1, 410)))
            elif mode == '/ok':
                self.frame(19, f(20, f(1, 1) + f(2, 7)))
                self.frame(17, f(18, f(1, f(1, 2) + f(2, 20))))
                time.sleep(.15)
                self.frame(17, f(18, f(1, f(1, 1) + f(2, 90))))  # who is left out is silent
                time.sleep(.15)
                self.frame(18, f(19, f(1, f(1, 2) + f(3, 1))))
                time.sleep(.15)
                self.frame(18, f(19, f(1, f(1, 2))))
        except OSError:
            pass


def picture(slot, colour, w=320, h=180):
    try:
        os.pwrite(3, struct.pack('=I', colour) * (w * h), slot * 1920 * 1080 * 4)
        print('frame %d %d %d' % (slot, w, h), flush=True)
    except OSError:
        pass  # not given any memory


def offer():
    print('offer ' + base64.b64encode(b'v=0\no=- 1 2').decode() + ' 0 -', flush=True)


def repeat():
    while True:
        time.sleep(.3)
        picture(0, 0xFF11AA44)


def helper():
    path = os.environ['FAKE_HUDDLE_LOG']
    log(path, 'engine-start ' + ' '.join(sys.argv[1:]))
    print(os.environ.get('FAKE_DEVICES', 'mic 1 Headset;speaker 2 Speakers;camera 0 Webcam')
          .replace(';', '\n') + '\ndevices-end', flush=True)
    picked = held = False
    for line in sys.stdin:
        line = line.strip()
        log(path, 'engine ' + line)
        if line == 'go' and '--silent' in sys.argv and not picked:
            held = True
        elif line == 'go':
            offer()
        elif line.startswith('answer '):
            print('state connected\nlevel 40', flush=True)
            if '--silent' in sys.argv:  # the real one repeats the screen's picture
                threading.Thread(target=repeat, daemon=True).start()
        elif line.startswith('watch '):  # a red picture for each, once
            for one in filter(None, line[6:].split(',')):
                picture(int(one.split(':')[0]), 0xFFCC2200)
        elif line == 'screen':
            how = os.environ.get('FAKE_SCREEN', '')
            time.sleep(float(os.environ.get('FAKE_CHOICE', '.1')))  # the user chooses
            print('screen-off ' + how if how else 'screen-on', flush=True)
            if not how:
                picked = True
                if held:
                    offer()
                picture(0, 0xFF11AA44)
        elif line == 'camera 7':
            print('camera-off busy', flush=True)
        elif line.startswith('camera ') and line != 'camera off':
            picture(0, 0xFF2255CC)
        elif line == 'mic 9':  # a crash
            os._exit(3)
    log(path, 'engine-end')


if len(sys.argv) > 2 and sys.argv[1] == 'serve':
    srv = Server(('127.0.0.1', 0), Handler)
    srv.log = sys.argv[2]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    print('PORT %d' % srv.server_address[1], flush=True)
    sys.stdin.read()
else:
    helper()
