#!/usr/bin/env python3
"""tools/qemu/touch.py: where the fingers of a step go, told to a QEMU that only writes it down."""
import importlib.util
import math
import sys
import unittest
from pathlib import Path
from unittest import mock

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('touch', ROOT / 'tools/qemu/touch.py')
touch = importlib.util.module_from_spec(spec)
spec.loader.exec_module(touch)


class Fake(touch.Qmp):
    """Writes down what would be sent: ('at', x, y), ('left', down) and ('side', down), in order."""
    def __init__(self):
        self.said = []

    def command(self, name, **arguments):
        events = arguments['events']
        if events[0]['type'] == 'abs':
            self.said.append(('at', *(event['data']['value'] / 0x7fff for event in events[:2])))
            events = events[2:]
        for event in events:
            self.said.append((event['data']['button'], event['data']['down']))


def run(*steps):
    fake = Fake()
    with mock.patch.object(touch, 'Qmp', lambda: fake), mock.patch.object(touch.time, 'sleep'), \
            mock.patch.object(sys, 'argv', ['touch.py', *steps]):
        touch.main()
    return fake.said


def positions(said):
    return [what[1:] for what in said if what[0] == 'at']


def from_middle(x, y):
    """pixels right and down of the middle of the screen"""
    return (x - 0.5) * touch.SCREEN[0], (y - 0.5) * touch.SCREEN[1]


class Steps(unittest.TestCase):
    def assertNear(self, got, want):
        for a, b in zip(got, want):
            self.assertAlmostEqual(a, b, delta=1e-4)

    def test_swipe_has_one_finger(self):
        said = run('swipe', '0.1', '0.2', '0.9', '0.8', '80')
        self.assertNotIn(('side', True), said)
        self.assertNear(positions(said)[0], (0.1, 0.2))
        self.assertNear(positions(said)[-1], (0.9, 0.8))
        self.assertEqual(len(positions(said)), 13)      # (where it begins, as it touches, ten on the way, lifted)

    def test_both_fingers_are_down_for_the_whole_step(self):
        for steps in (('pinch', '0.6', '0.4', '0.9', '0.1'), ('turn', '0.7', '0.5', '90')):
            said = run(*steps)
            buttons = [what for what in said if what[0] != 'at']
            self.assertEqual(buttons, [('side', True), ('left', True), ('left', False), ('side', False)], steps)

    def test_turn_is_a_circle_in_pixels(self):
        points = positions(run('turn', '0.8', '0.5', '90', '400'))
        radius = 0.3 * touch.SCREEN[0]
        for point in points:
            self.assertAlmostEqual(math.hypot(*from_middle(*point)), radius, delta=0.2)
        self.assertNear(points[0], (0.8, 0.5))
        # clockwise from the right of the middle: below it
        self.assertNear(points[-1], (0.5, 0.5 + radius / touch.SCREEN[1]))
        angles = [math.atan2(down, right) for right, down in map(from_middle, *zip(*points))]
        self.assertEqual(angles, sorted(angles))

    def test_turn_the_other_way_and_all_round(self):
        self.assertLess(positions(run('turn', '0.8', '0.5', '-90'))[-1][1], 0.5)
        points = positions(run('turn', '0.8', '0.5', '360', '800'))
        self.assertNear(points[-1], points[0])
        self.assertLess(min(x for x, _y in points), 0.21)

    def test_what_follows_is_still_read(self):
        said = run('turn', '0.7', '0.5', '-45', '100', '50', 'tap', '0.1', '0.1')
        self.assertNear(positions(said)[-1], (0.1, 0.1))

    def test_no_finger_leaves_the_screen(self):
        with self.assertRaisesRegex(SystemExit, 'leave the screen'):
            run('turn', '0.5', '0.9', '90')             # (far below the middle: the screen is not that wide)


if __name__ == '__main__':
    unittest.main()
