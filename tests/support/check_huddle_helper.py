#!/usr/bin/env python3
"""check_huddle_helper.py MSGA-HUDDLE: does its picture come out right?

Runs the built helper on its test card (no camera, no sound, no network) and
looks at slot 0, my own preview: mirrored, so the card's white top left corner
is at the top right, and only there. Run by scripts/build-huddle-helper.sh.
"""
import mmap
import os
import select
import subprocess
import sys

SLOT = 1920 * 1080 * 4  # src/app/huddle/frames.h
mem = os.memfd_create('frames')
os.ftruncate(mem, SLOT * 12)
os.dup2(mem, 3)
os.set_inheritable(3, True)
env = dict(os.environ, MSGA_HUDDLE_SILENT='1', MSGA_HUDDLE_PICTURE='1')
p = subprocess.Popen([sys.argv[1]], stdin=subprocess.PIPE, stdout=subprocess.PIPE, pass_fds=(3,), env=env)
p.stdin.write(b'size 0 640 360\ncamera -1\n')
p.stdin.flush()
buf, frame = b'', None
while not frame and select.select([p.stdout], [], [], 10)[0]:
    chunk = os.read(p.stdout.fileno(), 4096)
    if not chunk:
        break
    buf += chunk
    frame = next((l.split() for l in buf.split(b'\n')[:-1] if l.startswith(b'frame 0 ')), None)
px = mmap.mmap(3, SLOT, prot=mmap.PROT_READ)
p.stdin.close()  # it quits
p.wait(10)
if not frame:
    sys.exit('check: no picture came')
w, h = int(frame[2]), int(frame[3])


def bright(x, y):
    at = (y * w + x) * 4
    return sum(px[at:at + 3]) / 3


corners = {'top left': bright(20, 20), 'top right': bright(w - 20, 20),
           'bottom left': bright(20, h - 20), 'bottom right': bright(w - 20, h - 20)}
white = [k for k, v in corners.items() if v > 245]
if white != ['top right']:
    sys.exit('check: the preview is not a mirror image: %s' % corners)
print('check: preview %dx%d, mirrored as it should be' % (w, h))
