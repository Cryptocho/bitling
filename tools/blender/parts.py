"""Additional loose components. The pin order is left to right unless noted."""

from functools import partial
from math import cos, sin, tau

from devices import AMBER, MINT, SLATE, TURQUOISE, luminous, ticks
from geometry import Part, circle, finish, rect
from kit import (GOLD, GRAPHITE, INK, IVORY, LASER, MASK, ORANGE, PITCH, RUBBER,
                 SILK, STEEL, TIN, anchor, axial_leads, chip, lead, led, perfboard, resistor)


BLUE = finish('Cobalt moulding', '204eb7', rough=0.31)
VIOLET = finish('Violet moulding', '8144cb', rough=0.32)


def female_header():
    p = Part()
    housing = rect(0, 0, 7.57, 2.54, 0.31, 2)
    mouths = []
    for i in range(3):
        x = (i - 1) * PITCH
        lead(p, i, x, 0, 1.25, metal=GOLD)
        mouth = rect(x, 0, 1.76, 1.76)
        mouths.append(mouth)
        throat = p.ring(rect(x, 0, 1.03, 1.03), 8.37)
        bottom = p.ring(rect(x, 0, 1.03, 1.03), 3.34)
        p.bridge(p.ring(mouth, 8.83), throat, GRAPHITE)
        p.bridge(throat, bottom, INK)
        p.face(bottom, RUBBER)
        for side in (-1, 1):
            p.box(x, side * 0.47, 3.34, 7.96, 0.86, 0.18, GOLD)
    floor = p.ring(housing, 0.74)
    p.face(floor[::-1], INK)
    p.bridge(floor, p.ring(housing, 8.83), INK)
    p.cap(housing, mouths, 8.83, INK)
    p.emit()


def capacitor():
    p = Part()
    for i, x in enumerate((-PITCH/2, PITCH/2)):
        lead(p, i, x, 0, 1.36)
    p.turn(0, 0, [(0.97, 2.57), (1.21, 2.94), (1.68, 2.94), (1.97, 2.7),
                  (2.42, 2.94), (10.48, 2.94), (10.83, 2.69)], SLATE)
    p.turn(0, 0, [(10.81, 2.39), (10.9, 2.32)], TIN)
    # Scored aluminium vent and a sleeved cathode stripe next to pin_1.
    for i in range(3):
        a = tau * i / 3
        p.face(p.ring([(u*cos(a) - v*sin(a), u*sin(a) + v*cos(a))
                       for u, v in rect(0, 1.07, 0.13, 1.89)], 10.92), STEEL)
    for z, h, material in ((2.37, 8.12, LASER), (4.24, 0.36, SLATE), (7.51, 0.36, SLATE)):
        r = 2.97 if material == LASER else 3.01
        stripe = [(r * cos(i * tau / 32), r * sin(i * tau / 32)) for i in range(-5, 0)]
        low, high = (p.ring(stripe, v) for v in (z, z + h))
        for i in range(4):
            p.face((low[i], low[i+1], high[i+1], high[i]), material)
    p.emit()


def diode():
    p = Part()
    axial_leads(p)
    p.turn(0, 1.8, [(-2.72, 0.97), (-2.54, 1.22), (2.54, 1.22), (2.72, 0.97)],
           RUBBER, 20, axis_x=True)
    p.turn(0, 1.8, [(1.53, 1.24), (2.23, 1.24)], LASER, 20, axis_x=True)
    p.emit()


def rgb_led():
    p, lens = Part(), Part()
    # Common cathode, R K G B. The legs fan out to fit a 2.54 mm grid.
    for i in range(4):
        x = (i - 1.5) * PITCH
        lead(p, i, x, 0, 2.47)
        p.bridge(p.ring(circle(x, 0, 0.3, 10), 2.47),
                 p.ring(circle(x * 0.47, 0, 0.3, 10), 7.47), TIN, True)
    p.turn(0, 0, [(7.4, 2.87), (7.94, 2.87), (8.23, 2.51)], LASER)
    lens.turn(0, 0, [(8.22, 2.51), (11.24, 2.51), (12.29, 2.28), (13.04, 1.77),
                     (13.51, 1.02), (13.7, 0.21)], finish('Diffuser', 'e2eaf0', rough=0.3))
    p.emit()
    lens.emit('led_0', (0, 0, 11.8))


def regulator():
    p, slider = Part(), Part()
    for i, label in enumerate(('GND', '5V', '3V3')):
        x = (i - 1) * PITCH
        lead(p, i, x, 0, 4.13, metal=GOLD)
        p.box(x, 0, 0.39, 2.73, 2.49, 2.44, RUBBER, 0.4, 0.16, 1)
        p.turn(x, 0, [(3.67, 0.77), (3.79, 0.61), (4.09, 0.32)], TIN, 12)
        p.text(label, x * 1.32, -5.43, 3.71, 0.95, SILK)
    p.box(0, 0, 2.73, 3.67, 15.02, 13.07, MASK, 0.93, 0.22)
    p.box(-3.64, 3.21, 3.67, 6.83, 5.66, 4.28, GRAPHITE, 0.72, 0.29, 2)
    p.text('2R2', -3.64, 3.21, 6.87, 1.38, LASER)
    for x in (1.92, 5.29):
        p.box(x, 3.12, 3.67, 4.17, 3.26, 3.26, RUBBER, 0.5, 0.13, 1)
        p.turn(x, 3.12, [(4.17, 1.48), (6.57, 1.48), (6.74, 1.33)], TIN, 20)
        p.text('47', x, 3.12, 6.77, 0.81, INK)
    for side in (-1, 1):
        for i in range(3):
            x, y = 5.58 * side, -1.18 + i * 0.82
            p.box(x, y, 3.67, 3.94, 1.69, 0.57, TIN)
            p.box(x, y, 3.94, 4.21, 0.93, 0.58, IVORY)
    p.box(0, -2.98, 3.67, 5.31, 6.51, 2.88, TIN, 0.32, 0.14)
    p.box(0, -2.98, 5.31, 5.46, 5.18, 1.98, INK, 0.18)
    p.text('0', -4.92, -2.98, 3.71, 1.24, SILK)
    p.text('1', 4.92, -2.98, 3.71, 1.24, SILK)
    p.emit()
    slider.box(-1.22, -2.98, 5.46, 7.22, 2.61, 1.9, ORANGE, 0.29, 0.16)
    for dx in (-0.63, 0, 0.63):
        slider.box(-1.22 + dx, -2.98, 7.22, 7.43, 0.24, 1.58, ORANGE)
    slider.emit('ctrl_sw_0', (-1.22, -2.98, 7.43))  # On: translate +X 2.44 mm.


def toggle():
    p, lever = Part(), Part()
    for i, x in enumerate((-PITCH, PITCH)):
        lead(p, i, x, 0, 1.81)
    p.box(0, 0, 1.2, 6.09, 8.48, 5.69, BLUE, 0.54, 0.28)
    p.box(0, 0, 6.09, 6.71, 8.57, 5.83, TIN, 0.43, 0.14)
    for side in (-1, 1):
        p.box(0, 2.91 * side, 4.17, 6.28, 6.27, 0.24, STEEL, 0.1)
    p.turn(0, 0, [(6.71, 2.82), (7.08, 2.82)], STEEL, 24)
    p.turn(0, 0, [(7.08, 2.72), (8.12, 2.72), (8.32, 2.42)], TIN, 6)
    p.turn(0, 0, [(8.32, 1.84), (10.5, 1.84)], STEEL, 20)
    for z in (8.48, 9.03, 9.58, 10.13):
        p.turn(0, 0, [(z, 1.85), (z + 0.1, 2), (z + 0.24, 1.85)], TIN, 20)
    p.turn(0, 0, [(10.5, 1.34), (10.68, 1.15)], INK, 20)
    p.emit()
    lever.turn(0, 0, [(10.41, 0.77), (16.71, 1.05), (17.37, 0.91)], TIN, 20)
    lever.turn(0, 0, [(15.38, 1.12), (17.34, 1.12), (17.79, 0.86), (18, 0.34)], ORANGE, 20)
    lever.emit('ctrl_sw_0', (0, 0, 10.55))  # ±18° about local glTF Z.


def encoder():
    p, dial = Part(), Part()
    for i, x in enumerate((-PITCH, 0, PITCH)):
        lead(p, i, x, 0, 2.09)
        p.box(x, -1.9, 1.41, 1.89, 0.72, 4.4, TIN)
    p.box(0, 0, 1.78, 3.16, 9.12, 8.7, MASK, 0.84, 0.13)
    p.box(0, 0, 3.16, 5.74, 9.36, 8.91, STEEL, 0.65, 0.27)
    for x in (-3.59, 3.59):
        for y in (-3.38, 3.38):
            p.turn(x, y, [(5.74, 0.57), (5.92, 0.48)], INK, 12)
    p.turn(0, 0, [(5.74, 3.39), (6.06, 3.39), (6.37, 3.1), (7.62, 2.17)], TIN)
    p.emit()
    dial.turn(0, 0, [(7.6, 5.01), (7.89, 5.31), (8.69, 5.31), (9.03, 4.91),
                     (14.92, 4.91), (15.43, 4.37)], TURQUOISE)
    for i in range(16):
        t = tau * i / 16
        dial.turn(4.91*cos(t), 4.91*sin(t), [(9, 0.23), (14.61, 0.23), (14.84, 0.09)], MINT, 8)
    dial.turn(0, 0, [(15.43, 3.87), (15.61, 3.74)], SLATE)
    ticks(dial, 0, 0, 15.64, 12, 2.85, 3.4, 0.27, MINT)
    dial.face(dial.ring(circle(0, 1.57, 0.65, 16), 15.65), AMBER)
    dial.emit('ctrl_knob_0', (0, 0, 15.65))


def logic_gate(kind):
    p = Part()
    for i, x in enumerate((-1, 1) if kind == 'not' else (-1, 0, 1)):
        lead(p, i, x * PITCH, 0, 1.71)
    p.box(0, 0, 1.4, 4.69, 7.68, 4.61, RUBBER, 0.48, 0.26)
    p.box(0, 0, 2.82, 2.98, 7.81, 4.74, GRAPHITE, 0.49)
    p.text(kind.upper(), 0, 0.54, 4.72, 1.54, IVORY)
    for x, label in enumerate('A Y' if kind == 'not' else 'ABY'):
        if label != ' ':
            p.text(label, (x-1) * PITCH, -1.17, 4.72, 0.71, ORANGE if label == 'Y' else LASER)
    p.emit()


def ether_sense():
    p, light = Part(), Part()
    lead(p, 0, 0, 0, 2.21, metal=GOLD)
    p.turn(0, 0, [(1.81, 2.47), (2.21, 2.92), (3.36, 2.92)], GOLD, 8)
    p.turn(0, 0, [(3.36, 2.62), (4.11, 2.62), (6.8, 1.58), (8.07, 1.58)], SLATE, 20)
    p.turn(0, 0, [(8.07, 2.2), (8.73, 2.97), (11.37, 2.97), (11.84, 2.61)], VIOLET)
    p.turn(0, 0, [(11.84, 2.48), (12.11, 2.25)], INK)
    for y in (-1.21, 0, 1.21):
        p.box(0, y, 12.1, 12.35, 3.84 - abs(y)*0.74, 0.41, GOLD, 0.18, 0.06, 2)
    p.emit()
    light.turn(0, 0, [(9.43, 3.01), (10.39, 3.01)], luminous('Telemetry', '6afcf1', 1.23))
    light.emit('led_0', (0, 0, 9.91))


def host_uart():
    p = Part()
    for i, x in enumerate((-PITCH/2, PITCH/2)):
        lead(p, i, x, PITCH/2, 2.57)
        p.text('RX' if i else 'TX', x, -2.49, 3.13, 0.83, SILK)
    p.box(0, 0, 2.33, 3.09, 10.31, 7.14, SLATE, 0.86, 0.16)
    opening = rect(0, 0.74, 7.52, 2.89, 1.37, 6)
    outside = rect(0, 0.74, 8.54, 3.91, 1.86, 6)
    p.bridge(p.ring(outside, 3.09), p.ring(outside, 8.74), STEEL)
    p.bridge(p.ring(outside, 8.74), p.ring(opening, 8.74), TIN)
    p.bridge(p.ring(opening, 8.74), p.ring(opening, 3.09), INK)
    p.box(0, 0.74, 3.09, 7.98, 5.93, 0.68, VIOLET, 0.27, 0.11)
    for x in (-1.27, 1.27):
        p.box(x, 0.41, 4.29, 7.72, 0.61, 0.18, GOLD, 0.08)
    anchor('port_0', 0, 0.74, 8.74)
    p.emit()


def host_audio_out():
    """Vertical 3.5 mm jack with a recessed sleeve and a threaded nickel bushing."""
    p = Part()
    p.text('OUT', 0, 5.25, 4.23, 1.38, IVORY)
    p.vertices = [(x, -z, y) for x, y, z in p.vertices]
    lead(p, 0, 0, 0, 1.52)
    anchor('sound_0', z=14.6)
    body = rect(0, 0, 8.02, 8.4, 0.54, 3)
    foot = p.ring(body, 0.93)
    p.face(foot[::-1], INK)
    p.bridge(foot, p.ring(body, 9.82), RUBBER)
    for side in (-1, 1):
        p.box(4.03 * side, 0, 1.63, 9.49, 0.27, 6.74, STEEL, 0.1, 0.05, 1)
    p.box(0, -4.21, 7.55, 8.21, 5.71, 0.13, ORANGE)

    rim = circle(0, 0, 3.71, 24)
    p.cap(body, [rim], 9.82, RUBBER)
    ring = p.ring(rim, 9.82)
    nut = [(10.31, 3.71, INK), (10.31, 4.14, STEEL), (10.69, 4.14, TIN),
           (10.69, 3.92, TIN), (11.88, 3.92, STEEL), (12.11, 3.67, TIN),
           (12.11, 2.85, TIN)]
    for z, radius, metal in nut:
        next_ring = p.ring(circle(0, 0, radius, 24), z)
        p.bridge(ring, next_ring, metal)
        ring = next_ring
    for i in range(4):
        z = 12.11 + i * 0.54
        crest = p.ring(circle(0, 0, 3.04, 24), z + 0.22)
        root = p.ring(circle(0, 0, 2.85, 24), z + 0.54)
        p.bridge(ring, crest, STEEL)
        p.bridge(crest, root, TIN)
        ring = root
    # The bore stays hollow all the way down to the tip contact.
    for z, radius, metal in ((14.6, 2.61, TIN), (14.6, 2.16, TIN), (14.23, 1.81, STEEL),
                             (11.24, 1.81, STEEL), (1.51, 1.81, INK)):
        next_ring = p.ring(circle(0, 0, radius, 24), z)
        p.bridge(ring, next_ring, metal)
        ring = next_ring
    p.face(ring, INK)
    p.box(0, 0, 1.51, 1.68, 1.72, 1.15, GOLD, 0.24)
    p.emit()


# First two digits, multiplier, then the common gold tolerance band in kit.resistor.
BROWN = finish('Brown', '652b1a')
RED = finish('Red', 'ab171a')
YELLOW = finish('Yellow', 'f8db17')
# Physical terminal names in pin_0, pin_1, ... order. These are not net assignments.
PARTS = {
    'perfboard_36x24': (partial(perfboard, 36, 24), ()),
    'header_female': (female_header, ('1', '2', '3')),
    'regulator': (regulator, ('GND', '5V', '3V3')),
    'toggle': (toggle, ('A', 'B')),
    'encoder': (encoder, ('A', 'Common', 'B')),
    'capacitor': (capacitor, ('+', '-')),
    'diode': (diode, ('A', 'K')),
    'resistor_1k': (partial(resistor, (BROWN, RUBBER, RED)), ('A', 'B')),
    'resistor_4k7': (partial(resistor, (YELLOW, VIOLET, RED)), ('A', 'B')),
    'resistor_10k': (partial(resistor, (BROWN, RUBBER, ORANGE)), ('A', 'B')),
    'resistor_100k': (partial(resistor, (BROWN, RUBBER, YELLOW)), ('A', 'B')),
    'led_green': (partial(led, finish('Emerald lens', '11bc56', rough=0.17)), ('A', 'K')),
    'led_amber': (partial(led, finish('Amber lens', 'ffac18', rough=0.17)), ('A', 'K')),
    'led_cyan': (partial(led, finish('Aqua lens', '00c5ed', rough=0.17)), ('A', 'K')),
    'led_white': (partial(led, finish('White lens', 'f4f9ef', rough=0.17)), ('A', 'K')),
    'led_rgb': (rgb_led, ('R', 'K', 'G', 'B')),
    '74HC595': (partial(chip, '74HC595', 8, 3, 'SIPO  /  8 BIT'),
                ('QB', 'QC', 'QD', 'QE', 'QF', 'QG', 'QH', 'GND',
                 "QH'", '/SRCLR', 'SRCLK', 'RCLK', '/OE', 'SER', 'QA', 'VCC')),
    **{f'gate_{name}': (partial(logic_gate, name), ('A', 'Y') if name == 'not' else ('A', 'B', 'Y'))
       for name in ('and', 'or', 'xor', 'not', 'nand', 'nor')},
    'ether_sense': (ether_sense, ('A',)),
    'host_uart': (host_uart, ('Tx', 'Rx')),
    'host_audio_out': (host_audio_out, ('IN',)),
}
