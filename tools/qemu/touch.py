#!/usr/bin/env python3
"""Touch the screen of the system running under QEMU (qemu/run-darwin.sh), through QMP.

usage: touch.py STEP...
  tap X Y                     a short touch
  hold X Y MS                 touch and stay
  swipe X0 Y0 X1 Y1 [MS [STAY]]  drag in MS milliseconds (default 300), and stay there for STAY before lifting
  pinch X0 Y0 X1 Y1 [MS [STAY]]  the same with two fingers: the second is always opposite to the first, as far from the
                              middle of the screen. Away from the middle zooms in, towards it out
  turn X Y DEGREES [MS [STAY]]  two fingers, at X Y and opposite to it, go round the middle of the screen by
                              DEGREES, clockwise (below 0: the other way), and stay as far apart
  key NAME [MS]               press a button: lock, home, volup, voldown; fivefingers = five fingers on the
                              screen for MS (held 1500 ms they end the run)
  stacks PROCESS              have the kernel print where the threads of that process are (the
                              addresses come out in the log; qemu/symstack.py names them).
                              "stacks top" is something else: which processes have had the processor
                              since it was last asked ("top:" lines in the log)
  wait SECONDS
QEMU_QMP=PATH: QEMU's QMP as a socket at PATH (tools/qemu-kernel.sh --qmp), instead of its TCP port.
Positions are fractions of the screen: 0 0 is the top left corner, 1 1 the bottom right.
Example, the "swipe up to open" gesture:  touch.py swipe 0.5 0.98 0.5 0.4 250
"""
import json
import math
import os
import socket
import sys
import time


def instance():
    """Which QEMU: QEMU_INSTANCE, or the number in the file "instance" next to this script, or 0."""
    try:
        return int(os.environ.get('QEMU_INSTANCE') or
                   open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'instance')).read())
    except (OSError, ValueError):
        return 0

SCREEN = (1125, 2436)       # pixels; only its shape matters here, and iPhones without a home button share it nearly

KEYS = {'lock': 'l', 'home': 'h', 'volup': 'up', 'voldown': 'down', 'fivefingers': 'f11'}


def turned(x, y, degrees):
    """where X Y is after going round the middle of the screen, clockwise. A circle in pixels, not in fractions."""
    a = math.radians(degrees)
    right, down = (x - 0.5) * SCREEN[0], (y - 0.5) * SCREEN[1]
    return (0.5 + (right * math.cos(a) - down * math.sin(a)) / SCREEN[0],
            0.5 + (right * math.sin(a) + down * math.cos(a)) / SCREEN[1])


class Qmp:
    def __init__(self, port=None):
        if os.environ.get('QEMU_QMP'):
            self.sock = socket.socket(socket.AF_UNIX)
            self.sock.settimeout(120)               # (QEMU talks to one client at a time: another may never let go)
            self.sock.connect(os.environ['QEMU_QMP'])
        else:
            self.sock = socket.create_connection(('127.0.0.1', port or 4445 + 10 * instance()))
        self.file = self.sock.makefile('rw')
        try:
            self.file.readline()                    # the greeting
        except TimeoutError:
            sys.exit('touch.py: QEMU does not answer: is something else connected to it?')
        self.command('qmp_capabilities')

    def close(self):
        self.file.close()
        self.sock.close()

    def command(self, name, **arguments):
        self.file.write(json.dumps({'execute': name, 'arguments': arguments}) + '\n')
        self.file.flush()
        while True:
            reply = json.loads(self.file.readline())
            if 'return' in reply or 'error' in reply:
                if 'error' in reply:
                    sys.exit(f'touch.py: {name}: {reply["error"]["desc"]}')
                return reply['return']

    def events(self, *events):
        self.command('input-send-event', events=list(events))

    def second_finger(self, on):
        self.events({'type': 'btn', 'data': {'button': 'side', 'down': on}})

    def pointer(self, x, y, down=None):
        events = [{'type': 'abs', 'data': {'axis': 'x', 'value': round(x * 0x7fff)}},
                  {'type': 'abs', 'data': {'axis': 'y', 'value': round(y * 0x7fff)}}]
        if down is not None:
            events.append({'type': 'btn', 'data': {'button': 'left', 'down': down}})
        self.events(*events)

    def key(self, name, down):
        self.events({'type': 'key', 'data': {'key': {'type': 'qcode', 'data': name}, 'down': down}})


def main():
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    qmp = Qmp()
    while args:
        step = args.pop(0)
        if step == 'wait':
            time.sleep(float(args.pop(0)))
        elif step in ('tap', 'hold'):
            x, y = float(args.pop(0)), float(args.pop(0))
            ms = float(args.pop(0)) if step == 'hold' else 60
            qmp.pointer(x, y)
            qmp.pointer(x, y, True)
            time.sleep(ms / 1000)
            qmp.pointer(x, y, False)
        elif step in ('swipe', 'pinch', 'turn'):
            x0, y0 = float(args.pop(0)), float(args.pop(0))
            if step == 'turn':
                degrees = float(args.pop(0))
                def path(part):
                    return turned(x0, y0, degrees * part)
            else:
                x1, y1 = float(args.pop(0)), float(args.pop(0))
                def path(part):
                    return x0 + (x1 - x0) * part, y0 + (y1 - y0) * part
            ms = float(args.pop(0)) if args and args[0][0].isdigit() else 300
            stay = float(args.pop(0)) if args and args[0][0].isdigit() else 16
            # as often as a phone's own screen says it, on time: fewer, and a refresh of the screen has nothing new
            steps = max(2, int(ms / 8))
            points = [path(i / steps) for i in range(steps + 1)]
            # (before a finger is down: a circle from near one edge can reach past another, as the screen is tall)
            if step == 'turn' and not all(0 <= part <= 1 for point in points for part in point):
                sys.exit('touch.py: turn: the fingers would leave the screen: start nearer to the middle')
            qmp.pointer(*points[0])
            if step != 'swipe':
                qmp.second_finger(True)
            qmp.pointer(*points[0], True)
            start = time.monotonic()
            for i in range(1, steps + 1):
                time.sleep(max(0, start + ms / 1000 * i / steps - time.monotonic()))
                qmp.pointer(*points[i])
            time.sleep(stay / 1000)
            qmp.pointer(*points[-1], False)
            if step != 'swipe':
                qmp.second_finger(False)
        elif step == 'stacks':
            # F12, the name, Enter: the kernel's virtio keyboard driver takes it as a command
            special = {'.': 'dot', '-': 'minus', '_': 'minus', ' ': 'spc'}
            qmp.key('f12', True)
            qmp.key('f12', False)
            for ch in args.pop(0):
                shifted = ch.isupper() or ch == '_'
                code = special.get(ch, ch.lower())
                if shifted:
                    qmp.key('shift', True)
                qmp.key(code, True)
                qmp.key(code, False)
                if shifted:
                    qmp.key('shift', False)
                time.sleep(0.02)
            qmp.key('ret', True)
            qmp.key('ret', False)
        elif step == 'key':
            name = KEYS.get(args.pop(0))
            if name is None:
                sys.exit('touch.py: buttons are: ' + ' '.join(KEYS))
            ms = float(args.pop(0)) if args and args[0][0].isdigit() else 80
            qmp.key(name, True)
            time.sleep(ms / 1000)
            qmp.key(name, False)
        else:
            sys.exit(f'touch.py: bad step "{step}"')
        time.sleep(0.05)


if __name__ == '__main__':
    main()
