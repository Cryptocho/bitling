"""M3 modules for the serial terminal, radio and open motherboard tray."""

from math import cos, radians, sin

import bpy

from devices import BRONZE, SLATE, panel, ticks
from geometry import Part, circle, finish, rect
from kit import (BRASS, EDGE, GOLD, GRAPHITE, INK, IVORY, LASER, MASK, ORANGE, PITCH,
                 RUBBER, SILK, STEEL, TIN, anchor, lead, screen, screw)


COFFEE = finish('Espresso key tops', '563d3a', rough=0.36)
BISCUIT = finish('Toasted almond', 'cca372')
VERMILION = finish('Lacquered vermilion', 'e84f31', rough=0.29)
LID = finish('Brushed aluminium', 'b9c7cf', 0.52, 0.34)
GLASS = finish('Smoked electroglass', '102732', rough=0.19)
PCB = finish('Cerulean substrate', '135580', rough=0.32)
TRACK = finish('Copper under mask', '28779d', 0.17, 0.28)
TILT = radians(25)


def tilt(vertices):
    return [(x, y * cos(TILT) - z * sin(TILT), 19.5 + y * sin(TILT) + z * cos(TILT))
            for x, y, z in vertices]


def display_riser(p, row, height, x0):
    for i in range(7):
        x = (i + x0) * PITCH
        lead(p, i, x, row, height + 0.32, metal=GOLD)
        p.box(x, row, 0.35, height, 2.53, 2.4, INK, 0.35, 0.17, 1)


def terminal_display():
    p = Part()
    p.box(0, 0, -2.43, -1.74, 37.26, 27.32, PCB, 0.84, 0.18)
    p.box(0, 0, -1.74, -0.04, 36.82, 27.06, GLASS, 0.65, 0.26)
    p.vertices = tilt(p.vertices)
    display_riser(p, 2.5 * PITCH, 6.45, -3.5)
    p.box(0, 3.3, 6.45, 7.56, 26.4, 11.26, PCB, 0.75, 0.18)
    for side in (-1, 1):
        x = side * 11.78
        p.box(x, 0.89, 7.56, 17.86, 2.03, 4.97, STEEL, 0.51, 0.2)
        screw(p, x, 6.43, 7.56, 0.88)
    p.emit()
    screen('display_0', 35.2, 26.4, 19.5)
    # The pivot is at pixel centre. Keep the tilt on this node, not in the UV map.
    bpy.data.objects['display_0'].rotation_euler.x = TILT


def tft():
    p = Part()
    display_riser(p, 3.5 * PITCH, 7.13, -3)
    p.box(0, 0, 7.13, 8.37, 25.26, 20.87, PCB, 0.86, 0.24)
    p.box(0, 0, 8.37, 9.55, 24.57, 20.32, INK, 0.73, 0.2)
    p.box(0, 0, 9.55, 11.86, 22.93, 18.61, GLASS, 0.54, 0.18)
    p.emit()
    screen('display_0', 21.6, 17.28, 11.9)


def keyboard():
    p = Part()
    for i in range(14):  # 10 columns followed by four rows
        x = (i - 6.5) * PITCH
        lead(p, i, x, -PITCH, 6.5)
        p.box(x, -PITCH, 0.45, 6.1, 2.51, 2.5, INK, 0.41, 0.2, 1)
    p.box(0, 0, 6.1, 7.56, 46.83, 15.71, MASK, 1.13, 0.25)
    p.box(0, 0, 7.56, 10.56, 46.23, 14.81, INK, 0.81, 0.35)
    p.emit()
    keys = [*'1234567890QWERTYUIOPASDFGHJKL', 'BS', *'ZXCVBNM.', 'SP', 'RET']
    for i, key in enumerate(keys):
        cap = Part()
        x, y = (i % 10 - 4.5) * 4.55, (1.5 - i // 10) * 3.5
        color = VERMILION if key == 'RET' else BISCUIT if len(key) > 1 else COFFEE
        cap.box(x, y, 10.41, 13.26, 4.19, 3.17, color, 0.54, 0.33, 2)
        if key == '.':
            cap.face(cap.ring(circle(x, y - 0.46, 0.34, 12), 13.3), IVORY)
        else:
            cap.text(key, x, y, 13.3, 1.37 if len(key) == 1 else 1.02,
                     INK if color == BISCUIT else IVORY, width=None if len(key) == 1 else 2.72)
        cap.emit(f'ctrl_btn_{i}', (x, y, 13.3))


def rf_module():
    p = Part()
    for i, (x, y) in enumerate(((-1, -1), (0, -1), (1, -1), (1, 0),
                                (1, 1), (0, 1), (-1, 1), (-1, 0))):
        lead(p, i, x * PITCH, y * PITCH, 2.74, metal=GOLD)
    p.box(0, 0, 1.9, 2.69, 9.16, 9.12, PCB, 0.53, 0.18)
    p.box(0, -0.94, 2.69, 4.93, 7.58, 5.98, STEEL, 0.57, 0.24)
    p.box(0, -0.94, 4.83, 5.16, 7.75, 6.11, LID, 0.54, 0.13)
    p.text('RF', 0, -0.06, 5.2, 1.72, INK)
    p.text('TRX1', 0, -2.12, 5.2, 1.03, GRAPHITE)
    for side in (-1, 1):
        for y in (-3, -0.9, 1.2):
            p.box(3.88 * side, y, 2.7, 3.33, 0.74, 0.95, TIN, 0.12, 0.06, 1)
        for y in (-3.15, 1.27):
            p.face(p.ring(circle(3.07 * side, y, 0.22, 10), 5.18), STEEL)
    # Exposed meander antenna on the module substrate.
    for i in range(8):
        x = (i - 3.5) * 1.01
        p.face(p.ring(rect(x, 3.22, 0.36, 1.75), 2.74), GOLD)
        if i != 7:
            p.face(p.ring(rect(x + 0.505, 3.22 + (-1)**i * 0.695, 0.65, 0.36), 2.74), GOLD)
    p.emit()


def rf_port():
    p = Part()
    lead(p, 0, 0, 0, 2.8, metal=GOLD)
    p.turn(0, 0, [(0.47, 2.22), (6.56, 2.22), (6.82, 1.84), (11.2, 1.84)], GRAPHITE, 20)
    p.turn(0, 0, [(11.06, 2.31), (12.46, 2.31), (12.59, 2.07)], GOLD, 6)
    p.turn(0, 0, [(12.59, 1.67), (13.56, 1.67), (14.17, 1.27)], INK, 20)
    start = len(p.vertices)
    for i in range(3):
        z, r = 14.17 + i * 7, 1.04 - i * 0.23
        p.turn(0, 0, [(z, r), (z + 6.75, r), (z + 7, r - 0.08)], TIN, 20)
        p.turn(0, 0, [(z + 6.41, r + 0.08), (z + 6.91, r + 0.08)], STEEL, 20)
    p.turn(0, 0, [(35.11, 0.71), (35.62, 1.18), (36.26, 1.05), (36.62, 0.47)], VERMILION, 20)
    # Angle the whip away from the tuning window.
    a = radians(15)
    p.vertices[start:] = [(x * cos(a) + (z - 14.17) * sin(a), y,
                           14.17 - x * sin(a) + (z - 14.17) * cos(a))
                          for x, y, z in p.vertices[start:]]
    anchor('antenna_tip', 22.45 * sin(a), 0, 14.17 + 22.45 * cos(a))
    p.emit()


def card_slot():
    p, card = Part(), Part()
    for i in range(6):
        x = (i - 2.5) * PITCH
        lead(p, i, x, 1.5 * PITCH, 1.86)
        p.box(x, 3.27, 0.53, 2.46, 0.94, 2.71, TIN, 0.17, 0.07, 1)
    p.box(0, 0.35, 1.87, 2.84, 13.88, 10.46, INK, 0.57, 0.18)
    for side in (-1, 1):
        p.box(side * 6.24, 0.41, 2.84, 4.81, 1.09, 10.24, STEEL, 0.31, 0.16)
    # A folded sheet cover with actual punch-outs for springs and contact inspection.
    outline = rect(0, 0.41, 13.57, 10.21, 0.55)
    cuts = [rect(x, 3.38, 3.71, 1.68, 0.16, 2) for x in (-2.06, 2.06)]
    for side in (-1, 1):
        cuts.extend(rect(side * x, -1.01, 0.33, 5.36, 0.13, 2) for x in (4.56, 5.56))
        p.box(side * 5.06, -1, 5.25, 5.45, 0.61, 4.13, STEEL, 0.21, 0.08, 2)
        for i in range(3):
            p.box(side * (0.93 + i * 1.13), 3.38, 4.73, 4.99, 0.46, 2.6, GOLD, 0.11, 0.05, 1)
    p.cap(outline, cuts, 5.25, LID)
    p.cap(outline, cuts, 4.81, LID, down=True)
    p.bridge(p.ring(outline, 4.81), p.ring(outline, 5.25), LID)
    for hole in cuts:
        p.bridge(p.ring(hole, 5.25), p.ring(hole, 4.81), STEEL)
    p.text('BLOCK', 0, 0.53, 5.28, 1.21, GRAPHITE, width=6.28)
    p.face(p.ring([(-1.43, -2.18), (1.43, -2.18), (0, -0.85)], 5.28), STEEL)
    p.emit()
    card.box(0, -2.35, 3.06, 4.54, 10.9, 13.8, RUBBER, 0.57, 0.18)
    card.box(0, -7.15, 4.54, 4.74, 9.93, 3.85, ORANGE, 0.41)
    card.text('SD', 0, -6.65, 4.77, 1.72, INK, width=3.26)
    card.box(0, -8.41, 4.74, 5.03, 9.03, 0.54, RUBBER, 0.18, 0.09)
    for i in range(8):
        pad = card.ring(rect((i - 3.5) * 1.21, 2.23, 0.85, 3.24), 3.04)
        card.face(pad[::-1], GOLD)
    card.emit('card_0', (0, -9.25, 3.8))
    anchor('slot_0', 0, -4.86, 3.8)


def soc():
    p = Part()
    # The four groups of thirteen leads run from the die carrier to the socket.
    p.box(0, 0, 2.19, 3.43, 35.52, 35.52, PCB, 1.23, 0.24)
    p.bridge(p.ring(rect(0, 0, 35.56, 35.56, 1.25), 2.48),
             p.ring(rect(0, 0, 35.56, 35.56, 1.25), 3.18), EDGE)
    side = [(i - 6.5, -6.5) for i in range(13)]
    for j in range(4):
        for i, (a, b) in enumerate(side):
            x, y = a * PITCH, b * PITCH
            lead(p, j * 13 + i, x, y, 2.66, metal=GOLD)
            p.box(x, y, 0.41, 2.19, 2.5, 2.5, INK, 0.49, 0.22, 1)
            p.turn(x, y, [(3.43, 0.82), (3.51, 0.79)], GOLD, 12)
            p.turn(x, y, [(3.51, 0.62), (3.66, 0.51), (3.88, 0.35)], TIN, 12)
            p.box(x, y, 3.72, 4.01, 0.43, 0.43, GOLD, 0, 0.06)
            if i % 4 == 0:
                # Side labels go between pins, clear of the nearby SMT footprints.
                lx, ly = ((x, y + (PITCH / 2 if j == 1 else -PITCH / 2)) if j % 2
                          else (x * 0.909, y * 0.909))
                p.text(str(j * 13 + i + 1), lx, ly, 3.49, 0.71, SILK)

            # Rotate just the escape routing and gull-wing contacts for this side.
            start = len(p.vertices)
            u, v = (i - 6.5) * PITCH, (i - 6) * 1.38
            strip = [(u, -16.51), (u, -15.59), (v, -12.28), (v, -11.18)]
            for (x0, y0), (x1, y1) in zip(strip, strip[1:]):
                p.face(p.ring([(x0 - 0.13, y0), (x0 + 0.13, y0),
                               (x1 + 0.13, y1), (x1 - 0.13, y1)], 3.46), TRACK)
            p.box(v, -11.04, 3.44, 3.63, 0.74, 1.44, STEEL, 0.14, 0.06, 1)
            p.box(v, -10.88, 3.63, 3.82, 0.45, 0.98, TIN)
            p.box(v, -10.45, 3.72, 4.31, 0.45, 0.31, TIN)
            p.box(v, -10.07, 4.19, 4.38, 0.45, 0.89, TIN)
            for _ in range(j):
                p.vertices[start:] = [(-y, x, z) for x, y, z in p.vertices[start:]]
        side = [(-b, a) for a, b in side]
    p.box(0, 0, 3.67, 4.99, 20.03, 20.03, RUBBER, 0.66, 0.29)
    p.box(0, 0, 4.99, 5.32, 18.72, 18.72, STEEL, 0.88, 0.11)
    p.box(0, 0, 5.32, 6.27, 17.91, 17.91, LID, 1.04, 0.29)
    p.text('BL-SOC1', 0, 0.81, 6.31, 2.42, INK, width=13.67)
    p.text('RV32IMA   /   Sv32', 0, -2.18, 6.31, 1.05, GRAPHITE, width=13.16)
    p.text('BITLING    2616', -2.87, -6.08, 6.31, 1.14, GRAPHITE, width=8.73)
    p.face(p.ring([(-8.19, -8.23), (-7.05, -8.23), (-8.19, -7.09)], 6.31), INK)
    for i in range(3):
        p.face(p.ring(rect(4.21 + i * 0.88, -6.08, 0.57, 1.41), 6.31), ORANGE)
    for i in range(4):
        p.box(0, 4.05 + i * 1.06, 6.27, 7.47, 14.07, 0.67, STEEL, 0.26, 0.1)
    for j in (-1, 1):
        for i in range(-4, 5):
            x, y = i * 2.97, 13.41 * j
            p.box(x, y, 3.43, 3.88, 1.94, 1.05, TIN, 0.18, 0.07, 1)
            p.box(x, y, 3.56, 4.22, 1.18, 1.13, BISCUIT if i % 3 else INK, 0.16, 0.06, 1)
            for vx, vy in ((x + 1.41, y), (y, x + 1.41)):
                p.face(p.ring(circle(vx, vy, 0.23, 10), 3.48), TRACK)
                p.face(p.ring(circle(vx, vy, 0.12, 10), 3.5), INK)
        for i in range(-1, 2):
            x, y = 13.53 * j, i * 7.25
            p.box(x, y, 3.66, 4.62, 2.19, 5.37, RUBBER, 0.34, 0.13, 2)
            for k in range(-2, 3):
                p.box(x, y + k, 3.48, 3.87, 3.18, 0.41, TIN, 0.1, 0.05, 1)
            p.face(p.ring(circle(x, y + 1.87, 0.23, 12), 4.65), LASER)
            p.text(f'U{i + (3 if j < 0 else 6)}', x, y - 3.12, 3.51, 0.58, SILK)
    p.emit()


def cabinet(w, depth, radius, color, belt, openings, *, hood=None):
    """Hollow two-piece shell; the board's feet sit on the inner floor at -6 mm."""
    anchor('board_mount')
    shell = Part()

    def rim(inset):
        return rect(0, 0, w - 2 * inset, depth - 2 * inset, radius - inset, 8)

    previous = None
    for z, inset, material in ((-7.5, 2, belt), (-6.1, 0.41, belt), (-5.28, 0, belt),
                               (-2.58, 0, belt), (-2.1, 0.4, belt), (-1.6, 0.4, INK),
                               (-1.27, 0, color), (9.42, 0, color), (10.4, 0.5, color), (11, 1.6, color)):
        ring = shell.ring(rim(inset), z)
        if previous:
            shell.bridge(previous, ring, material)
        else:
            shell.face(ring[::-1], material)
        previous = ring
    inside = rim(1.51)
    floor = shell.ring(inside, -6)
    shell.face(floor, belt)
    shell.bridge(shell.ring(inside, 9.8), floor, color)
    if hood:
        # The inclined monitor rises from the deck instead of passing through it.
        outside, window = hood
        shell.cap(rim(1.6), [outside, *openings], 11, color)
        shell.cap(inside, [window, *openings], 9.8, color, down=True)
        for loop in openings:
            shell.bridge(shell.ring(loop, 11), shell.ring(loop, 9.8), INK)
    else:
        panel(shell, rim(1.6), inside, openings, color)
    return shell


def terminal_case():
    x, y = -PITCH, 4 * PITCH
    port_x, port_y = 8.5 * PITCH, 6.5 * PITCH
    key_y = -4.5 * PITCH
    anchor('cutout_display_0', x, y, 19.5)
    anchor('cutout_ctrl_0', 0, key_y, 11)
    anchor('cutout_port_0', port_x, port_y, 11)
    hood = rect(x, y + 0.56, 39.33, 28.5, 1.44, 8)
    glass = rect(x, y + 0.86, 37.94, 26.96, 0.9, 8)
    keyboard_slot = rect(0, key_y, 46.79, 15.31, 1.08)
    port = rect(port_x, port_y, 8.49, 4.08, 0.74)
    apertures = [keyboard_slot, port]
    for i in range(10):
        apertures.append(rect(-25.49, 1.39 + 2.1 * i, 3.85, 0.89, 0.36))
    shell = cabinet(63.6, 54.4, 4.4, IVORY, COFFEE, apertures, hood=(hood, glass))
    trim = Part()

    # The hood and its opening follow the removable terminal's 25° screen plane.
    def slope(loop, lift):
        return shell.add((u, v, 19.5 + (v - y) * sin(TILT) / cos(TILT) + lift) for u, v in loop)

    outside = slope(hood, 0.99)
    inside = slope(glass, 0.26)
    shell.bridge(shell.ring(hood, 11), outside, IVORY)
    shell.bridge(inside, shell.ring(glass, 9.8), COFFEE)
    lip = slope(rect(x, y + 0.65, 38.52, 27.49, 1.12, 8), 1.34)
    shell.bridge(outside, lip, BISCUIT)
    window = slope(rect(x, y - 0.13, 35.59, 24.27, 0.46, 8), 0.27)
    shell.bridge(lip, window, COFFEE)
    shell.bridge(window, inside, INK)
    trim.bridge(trim.ring(rect(0, key_y, 47.74, 16.11, 1.43), 11.035),
                trim.ring(keyboard_slot, 11.035), COFFEE)
    trim.bridge(trim.ring(rect(port_x + 0.1, port_y, 8.91, 4.9, 1.06), 11.035),
                trim.ring(port, 11.035), COFFEE)
    trim.text('UART', port_x, 21.15, 11.035, 1.83, COFFEE)
    trim.text('BITLING    /    T-01', 0, -22.41, 11.035, 1.96, COFFEE, width=21.64)
    for side in (-1, 1):
        trim.face(trim.ring(rect(side * 17.47, -22.41, 10.16, 0.29), 11.035), BISCUIT)
        for ay in (-22, 22):
            screw(trim, side * 27.09, ay, 11, 1.13)
    trim.box(23.01, 5.41, 11, 11.46, 8.03, 10.81, COFFEE, 0.72, 0.16)
    trim.text('>_', 23.01, 6.27, 11.5, 3.13, IVORY, width=5.37)
    for i in range(3):
        trim.face(trim.ring(rect(21.13 + i * 1.88, 2.63, 1.2, 0.74), 11.5), ORANGE)
    shell.emit('shell')
    trim.emit('trim')


def radio_case():
    sx, sy = -6.5 * PITCH, 3.5 * PITCH
    tx, ty = 3.5 * PITCH, 3 * PITCH
    ax, control_y = 8.5 * PITCH, -4.5 * PITCH
    anchor('cutout_sound_0', sx, sy, 11)
    anchor('cutout_display_0', tx, ty, 11)
    anchor('cutout_port_0', ax, control_y, 11)
    glass = rect(tx, ty, 23.29, 18.97, 0.68, 8)
    sound = circle(sx, sy, 6.89, 44)
    trim = Part()
    openings = [glass, sound, circle(ax, control_y, 2.16)]
    for i, (x, label) in enumerate(((sx, 'VOL'), (2.5 * PITCH, 'TUNE'))):
        anchor(f'cutout_ctrl_{i}', x, control_y, 11)
        openings.append(circle(x, control_y, 2.37))
        ticks(trim, x, control_y, 11.035, 19, 6.71, 7.65, 0.25, IVORY, limit=135)
        trim.text(label, x, -19.89, 11.035, 1.97, IVORY)
    shell = cabinet(63, 49.87, 8.75, VERMILION, COFFEE, openings)

    # Slotted raised speaker grille. Under it the entire cone can be removed intact.
    cover = circle(sx, sy, 7.92, 44)
    outer = circle(sx, sy, 8.54, 44)
    trim.bridge(trim.ring(outer, 11), trim.ring(outer, 13.39), COFFEE, True)
    trim.bridge(trim.ring(outer, 13.39), trim.ring(cover, 14.55), GOLD, True)
    trim.bridge(trim.ring(cover, 13.62), trim.ring(sound, 11), COFFEE, True)
    slots = []
    for i in range(-3, 4):
        slots.append(rect(sx, sy + 1.96 * i, 2 * (6.8**2 - (i * 1.96)**2)**0.5, 1.09, 0.52))
    trim.cap(cover, slots, 14.55, IVORY)
    trim.cap(cover, slots, 13.62, IVORY, down=True)
    for hole in slots:
        trim.bridge(trim.ring(hole, 14.55), trim.ring(hole, 13.62), COFFEE)
    bezel = rect(tx, ty, 26.5, 22.18, 2.28, 8)
    previous = trim.ring(bezel, 11)
    for outline, z, material in ((bezel, 11.86, BRONZE),
                                 (rect(tx, ty, 25.41, 21.09, 1.77, 8), 12.49, GOLD),
                                 (rect(tx, ty, 22.89, 18.57, 0.66, 8), 12.49, COFFEE),
                                 (rect(tx, ty, 21.97, 17.65, 0.36, 8), 12, INK),
                                 (glass, 11.87, INK), (glass, 11, INK), (bezel, 11, BRONZE)):
        ring = trim.ring(outline, z)
        trim.bridge(previous, ring, material)
        previous = ring
    trim.text('BITLING   RADIO', tx, 20.96, 11.035, 1.97, IVORY, width=19.64)
    trim.text('RF', ax, -19.89, 11.035, 1.54, IVORY)
    for i in range(4):
        trim.box(-5.41, -13.93 + i * 1.74, 11, 11.38, 4.42, 0.89, BISCUIT, 0.35, 0.12)
    for side in (-1, 1):
        for y in (-17.75, 17.75):
            screw(trim, side * 26.82, y, 11, 1.13)
    shell.emit('shell')
    trim.emit('trim')


def motherboard_tray():
    anchor('board_mount')
    for i, x in enumerate((5.5, 8.5)):
        anchor(f'cutout_port_{i}', x * PITCH, 6.5 * PITCH, 11.5)
    anchor('cutout_port_2', 9.5 * PITCH, 2.5 * PITCH, 11.5)
    anchor('cutout_slot_0', 7 * PITCH, -4 * PITCH - 4.86, 3.8)
    shell, trim = Part(), Part()
    acrylic = finish('Glacier acrylic', '6bd2e7', rough=0.16)
    acrylic.surface_render_method = 'BLENDED'
    acrylic.node_tree.nodes['Principled BSDF'].inputs['Alpha'].default_value = 0.52
    shell.box(0, 0, -7.5, -6, 65.3, 50.31, acrylic, 3.82, 0.48)
    for side in (-1, 1):
        # Removable aluminium rails sit outside the board; the SD card slides above them.
        x = side * 30.83
        rail = rect(x, 0, 4.57, 48.31, 1.96)
        vents = [rect(x, i * 4.16, 2.39, 2.24, 0.98) for i in range(-4, 5)]
        shell.cap(rail, vents, 0.94, LID)
        shell.cap(rail, vents, -6, LID, down=True)
        for hole in vents:
            shell.bridge(shell.ring(hole, 0.94), shell.ring(hole, -6), STEEL)
        shell.bridge(shell.ring(rail, -6), shell.ring(rail, 0.94), LID)
        for end in (-1, 1):
            y = end * 21.51
            trim.turn(x, y, [(0.94, 1.94), (1.52, 1.94), (1.8, 1.63)], BRASS, 6)
            screw(trim, x, y, 1.8, 1.11)
        shell.box(0, side * 22.63, -6, -1.12, 57.03, 3.57, STEEL, 0.75, 0.41)
    trim.text('BITLING    /    ATLAS', -11.41, -22.65, -1.08, 1.65, INK, width=22.84)
    trim.text('UART 0', 5.5 * PITCH, 22.65, -1.08, 1.32, INK, width=6.13)
    trim.text('UART 1', 8.5 * PITCH, 22.65, -1.08, 1.32, INK, width=6.13)
    for i in range(3):
        trim.face(trim.ring(rect(2.43 + i * 1.29, -22.65, 0.84, 1.94), -1.08), ORANGE)
    shell.emit('shell')
    trim.emit('trim')


SYSTEMS = {'BL-SOC1': soc, 'RF-TRX1': rf_module, 'rf_port': rf_port, 'card_slot': card_slot,
           'keyboard': keyboard, 'terminal_display': terminal_display, 'tft': tft,
           'terminal_case': terminal_case, 'radio_case': radio_case, 'motherboard_tray': motherboard_tray}
