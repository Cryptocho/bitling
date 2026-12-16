"""M2 sound and time devices. Same 2.54 mm grid, board-top origin and axes as kit.py."""

from math import cos, pi, radians, sin, tan, tau

from geometry import Part, circle, finish, rect
from kit import (GOLD, GRAPHITE, INK, IVORY, MASK, ORANGE, PITCH, RUBBER, STEEL, TIN,
                 anchor, lead, screw)


SLATE = finish('Midnight slate', '242f46', rough=0.38)
AMBER = finish('Anodised saffron', 'f6b633', 0.14, 0.4)
BRONZE = finish('Oxidised bronze', '88522e', 0.54, 0.31)
TEAL = finish('Jade candy', '0cb39c', rough=0.22)
TEAL.surface_render_method = 'BLENDED'
TEAL.node_tree.nodes['Principled BSDF'].inputs['Alpha'].default_value = 0.88
TURQUOISE = finish('Lagoon', '067583', rough=0.28)
MINT = finish('Mint', '9af2de', rough=0.23)
MELON = finish('Watermelon', 'fb5c67', rough=0.24)


def luminous(name, rgb, intensity):
    material = finish(name, rgb, rough=0.22)
    inputs = material.node_tree.nodes['Principled BSDF'].inputs
    inputs['Emission Color'].default_value = inputs['Base Color'].default_value
    inputs['Emission Strength'].default_value = intensity
    return material


def ticks(p, x, y, z, count, inner, outer, width, material, *, limit=180):
    for i in range(count):
        theta = radians(2 * limit * i / (count if limit == 180 else count - 1) - limit)
        points = rect(0, (inner + outer) / 2, width, outer - inner)
        p.face(p.ring([(x + u * cos(theta) - v * sin(theta),
                        y + u * sin(theta) + v * cos(theta)) for u, v in points], z), material)


def pot():
    base, knob = Part(), Part()
    for i in range(3):
        x = (i - 1) * PITCH
        # Peened eyelets on the phenolic terminal strip.
        base.turn(x, 2.44, [(3.91, 0.69), (4.05, 0.64), (4.12, 0.42)], TIN, 12)
        base.face(base.ring(circle(x, 2.44, 0.31, 12), 4.14), INK)
    base.vertices = [(x, -z, y) for x, y, z in base.vertices]
    for i in range(3):
        x = (i - 1) * PITCH
        lead(base, i, x, 0, 1.38)
        base.box(x, -1.92, 1.03, 1.39, 0.84, 4.16, TIN, 0.15, 0.06, 1)
    base.box(0, 0, 1.29, 3.6, 8, 7.83, BRONZE, 0.73, 0.35)
    base.turn(0, 0, [(3.6, 4), (6.4, 4), (6.72, 3.7)], STEEL)
    base.turn(0, 0, [(6.72, 2.14), (12.4, 2.14)], GOLD, 20)
    for z in (7.04, 7.61, 8.18, 8.75, 9.32):
        base.turn(0, 0, [(z, 2.15), (z + 0.12, 2.28), (z + 0.23, 2.16)], GOLD, 20)
    base.turn(0, 0, [(11.04, 3.84), (11.23, 3.84), (11.29, 3.74)], STEEL)
    base.turn(0, 0, [(11.29, 3.46), (11.75, 3.46), (11.86, 3.25)], TIN, 6)
    base.emit()
    # Straight vertical flutes with a radiused foot and a contrasting index stripe.
    grip = []
    for i in range(56):
        r = 5.49 if i % 2 else 5.06
        grip.append((r * cos(tau * i / 56), r * sin(tau * i / 56)))
    knob.turn(0, 0, [(11.97, 5.32), (12.24, 5.6), (12.95, 5.6)], INK, 48)
    a, b = knob.ring(grip, 12.95), knob.ring(grip, 17.79)
    knob.bridge(a, b, SLATE)
    knob.bridge(b, knob.ring(circle(0, 0, 4.67, 56), 18.38), GRAPHITE)
    knob.turn(0, 0, [(18.33, 4.7), (18.48, 4.55)], INK, 40)
    knob.turn(0, 0, [(18.48, 3.9), (18.54, 3.86)], IVORY, 40)
    # Wrap the index stripe over the shoulder, so the setting reads edge-on too.
    knob.box(0, 2.52, 18.54, 18.6, 0.96, 4.37, ORANGE, 0.24)
    knob.box(0, 5.17, 12.9, 17.8, 0.95, 0.55, ORANGE, 0.16, 0.06, 2)
    knob.bridge(knob.ring(rect(0, 5.17, 0.95, 0.55), 17.8),
                knob.ring(rect(0, 4.56, 0.95, 0.28), 18.58), ORANGE)
    knob.turn(0, 0, [(18.54, 0.94), (18.6, 0.81)], BRONZE, 20)
    knob.emit('ctrl_knob_0', (0, 0, 18.6))


def bridge_mount(p, pins):
    # Straddle a DIP on two tall risers; all leads land on the free rear row.
    rear = 3 * PITCH
    for i, x in enumerate(pins):
        lead(p, i, x * PITCH, rear, 6.98, metal=GOLD)
        p.box(x * PITCH, rear, 0.35, 5.45, 2.3, 2.34, INK, 0.44, 0.24, 1)
        p.turn(x * PITCH, rear, [(6.42, 0.78), (6.52, 0.65), (6.78, 0.38)], TIN, 14)
    p.box(0, 1.05, 5.45, 6.42, 12.94, 16.24, MASK, 1.25, 0.25)
    p.face(p.ring(rect(0, 8.68, 10.89, 0.14), 6.45), IVORY)
    p.text('1', pins[0] * PITCH + 1.19, rear, 6.46, 0.77, IVORY)
    p.text(str(len(pins)), pins[-1] * PITCH + 1.19, rear, 6.46, 0.77, IVORY)


def speaker():
    p = Part()
    bridge_mount(p, [-1, 1])
    anchor('sound_0', z=11.8)
    p.turn(0, 0, [(6.42, 5.7), (7.22, 6.63), (11.46, 6.63), (11.84, 6.34)], SLATE, 44)
    p.turn(0, 0, [(7.37, 6.67), (7.82, 6.67)], STEEL, 44)
    # A recessed cone, rolled surround and contrasting dust cap.
    rim = p.ring(circle(0, 0, 6.42, 44), 11.84)
    for z, r, color in [(12.18, 6.5, GOLD), (12.43, 6.16, GOLD), (12.46, 5.54, GOLD),
                        (12.89, 5.3, RUBBER), (13.01, 4.91, RUBBER), (12.92, 4.62, RUBBER),
                        (12.47, 4.29, RUBBER), (11.9, 2.02, GRAPHITE)]:
        ring = p.ring(circle(0, 0, r, 44), z)
        p.bridge(rim, ring, color, True)
        rim = ring
    p.turn(0, 0, [(11.87, 2.16), (12.19, 2.21), (12.28, 2.06)], RUBBER)
    p.turn(0, 0, [(12.28, 1.97), (12.52, 1.87), (13.08, 1.26), (13.28, 0.42)], AMBER)
    p.emit()


def echo_crystal():
    p, light = Part(), Part()
    bridge_mount(p, [-2, -1, 0, 1])
    p.turn(0, 0, [(6.42, 5.4), (8.8, 5.4), (9, 5.15), (11.43, 5.15)], SLATE)
    p.turn(0, 0, [(11.06, 5.82), (11.42, 6.12), (12.23, 6.12), (12.51, 5.77)], GOLD, 12)
    p.turn(0, 0, [(12.51, 5.33), (13.56, 5.33)], BRONZE, 12)
    p.turn(0, 0, [(13.56, 5.56), (14.18, 5.56), (14.54, 5.2)], GOLD, 12)
    p.turn(0, 0, [(14.54, 4.75), (14.7, 4.66)], INK, 24)
    for i in range(6):
        x, y = 5.31 * cos(i * pi / 3), 5.31 * sin(i * pi / 3)
        p.turn(x, y, [(12.46, 0.37), (14.26, 0.37)], TIN, 10)
    # Offset crown and alternating triangular facets keep depth at overhead angles.
    violet = luminous('Echo amethyst', '7053f5', 0.52)
    azure = luminous('Echo sapphire', '247ced', 0.65)
    ice = luminous('Echo ice', '74f8fb', 1.45)
    foot = p.ring(circle(0, 0, 3.86, 6), 14.7)
    waist = p.add((x, y, 21.25 + x * 0.23) for x, y in circle(0, 0, 4.25, 6))
    crown = p.add((x, y, 23.55 + y * 0.23) for x, y in circle(-0.52, 0.58, 2.95, 6))
    tip = p.add([(-1.63, 0.91, 26.81)])[0]
    for i in range(6):
        p.face((foot[i-1], foot[i], waist[i]), violet)
        p.face((waist[i-1], foot[i-1], waist[i]), azure)
        p.face((waist[i-1], waist[i], crown[i]), azure if i % 2 else violet)
        p.face((waist[i-1], crown[i], crown[i-1]), ice if i % 2 else azure)
        p.face((crown[i-1], crown[i], tip), (ice, azure, violet)[i % 3])
    light.turn(0, 0, [(14.71, 4.48), (15.03, 4.48), (15.36, 4.09)], ice, 12)
    p.emit()
    light.emit('led_0', (0, 0, 15.03))


def piezo():
    p = Part()
    for i in range(2):
        lead(p, i, (2 * i - 1) * PITCH, 0, 1.03)
    anchor('sound_0', z=11.74)
    p.turn(0, 0, [(0.9, 3.22), (1.35, 3.49), (9.22, 3.49), (9.57, 3.64),
                  (11.52, 3.64), (11.89, 3.33)], TURQUOISE)
    p.turn(0, 0, [(1.45, 3.53), (1.87, 3.53)], INK)
    for side in (-1, 1):
        p.box(side * 3.39, 0, 1.26, 3.4, 0.28, 1.32, INK, 0.1)
    p.turn(0, 0, [(11.53, 3.66), (11.82, 3.55), (11.92, 3.34)], MINT)
    p.turn(0, 0, [(11.89, 3.16), (12.02, 2.92)], INK)
    for i in range(-1, 2):
        p.box(0, i * 1.56, 12.01, 12.34, 5.94 - abs(i) * 1.27, 0.9, MINT, 0.39, 0.15)
    p.emit()


def pet_button():
    p, cap = Part(), Part()
    for i, x in enumerate((-PITCH, PITCH)):
        lead(p, i, x, 0, 1.21)
    p.box(0, 0, 1.1, 4.2, 6.4, 6.4, INK, 0.73, 0.36)
    p.box(0, 0, 4.2, 4.6, 6.1, 6.1, TIN, 0.71, 0.1)
    for x in (-2.18, 2.18):
        for y in (-2.18, 2.18):
            p.turn(x, y, [(4.6, 0.42), (4.78, 0.38), (4.87, 0.22)], INK, 10)
    p.turn(0, 0, [(4.6, 2.35), (8.3, 2.35), (8.75, 2.02)], RUBBER)
    p.turn(0, 0, [(8.75, 3.53), (9.25, 3.95), (9.58, 3.78)], TURQUOISE)
    p.emit()
    cap.turn(0, 0, [(7.48, 1.74), (11.37, 1.74), (11.4, 3.63), (11.72, 3.9),
                    (12.57, 3.9), (13.43, 3.48), (14, 2.58), (14.2, 1.06)], MELON, 40)
    cap.emit('ctrl_btn_0', (0, 0, 14.2))


def chrono_cell():
    p, light = Part(), Part()
    for i in range(3):
        lead(p, i, (i - 1) * PITCH, 0, 1.3)
    p.turn(0, 0, [(1, 3.27), (1.43, 3.39), (9.42, 3.39), (10.26, 3.5), (11.1, 3.5)], BRONZE)
    for z in (2.4, 4.5, 6.6, 8.7):
        p.turn(0, 0, [(z, 3.49), (z + 0.49, 3.49)], GOLD, 20)
    p.turn(0, 0, [(11.02, 3.66), (11.4, 3.91), (12.4, 3.91), (12.65, 3.57)], GOLD)
    p.turn(0, 0, [(12.65, 3.2), (12.74, 3.1)], SLATE)
    ticks(p, 0, 0, 12.77, 12, 2.19, 2.78, 0.26, GOLD)
    glow = luminous('Time filament', 'ff7f2d', 2.25)
    light.box(0, 0.8, 12.77, 12.99, 0.43, 2.35, glow, 0.16)
    light.box(0.67, 0, 12.77, 12.99, 1.39, 0.43, glow, 0.16)
    light.turn(0, 0, [(12.99, 0.46), (13.22, 0.35)], glow, 16)
    p.emit()
    light.emit('led_0', (0, 0, 13))


def entangled_pin():
    p, light = Part(), Part()
    lead(p, 0, 0, 0, 1.12, metal=GOLD)
    p.turn(0, 0, [(0.61, 2.21), (1.04, 2.65), (2.55, 2.65)], SLATE, 12)
    p.turn(0, 0, [(2.55, 2.68), (3.17, 2.68), (3.45, 2.3)], GOLD, 12)
    p.turn(0, 0, [(3.45, 0.56), (11.4, 0.56)], TIN, 16)
    p.turn(0, 0, [(11.4, 1.06), (11.83, 1.29), (12.48, 0.92)], GOLD, 16)
    for side, color in ((-1, '31fff1'), (1, 'ef59de')):
        glow = luminous('Entangled filament', color, 1.58)
        prev = None
        for i in range(41):
            a = tau * i / 20
            ring = light.ring(circle(side * cos(a) * 1.4, side * sin(a) * 1.4, 0.36, 8), 3.45 + 0.2 * i)
            if prev:
                light.bridge(prev, ring, glow, True)
            prev = ring
    p.emit()
    light.emit('led_0', (0, 0, 7.45))


def panel(p, outside, inside, openings, color):
    p.cap(outside, openings, 11, color)
    p.cap(inside, openings, 9.8, color, down=True)
    for hole in openings:
        p.bridge(p.ring(hole, 11), p.ring(hole, 9.8), INK)


def synth_case():
    shell, trim = Part(), Part()
    anchor('board_mount')
    speaker_x, echo_x, top_y = -6.5 * PITCH, 6.5 * PITCH, 3.5 * PITCH
    knob_y = -4.5 * PITCH
    anchor('cutout_sound_0', speaker_x, top_y, 11)
    anchor('cutout_crystal_0', echo_x, top_y, 11)
    holes = [circle(speaker_x, top_y, 6.83, 48), circle(echo_x, top_y, 5.56, 40)]
    for i, label in enumerate(('PITCH', 'ECHO', 'MIX')):
        x = (i * 6 - 6.5) * PITCH
        anchor(f'cutout_ctrl_{i}', x, knob_y, 11)
        holes.append(circle(x, knob_y, 2.34))
        ticks(trim, x, knob_y, 11.035, 25, 6.53, 7.02, 0.17, SLATE, limit=135)
        ticks(trim, x, knob_y, 11.035, 9, 5.95, 6.53, 0.34, SLATE, limit=135)
        trim.text(label, x, -19.22, 11.035, 1.95, INK)

    # A wedge which stands level when the entire assembly is tilted 9 degrees.
    # The floor and moulded feet all follow the same desk plane.
    angle = radians(9)

    def floor(p, loop, lift):
        return p.add((x, y, (lift - 11.5) / cos(angle) - y * tan(angle)) for x, y in loop)

    # A slotted grille on the front wall follows the shape of an audio waveform.
    vents = []
    for i in range(-10, 11):
        h = 2.2 + 4.9 * abs(cos(i * 0.69)) * (1 - abs(i) / 14)
        vents.append(rect(i * 1.89, 2, 1.07, h, 0.53))
    for depth, lift in ((24, 1.84), (22.3, 1.71)):
        z = (lift - 11.5) / cos(angle) + depth * tan(angle)
        shell.cap(rect(0, (9.8 + z) / 2, 55.92, 9.8 - z), vents, depth, SLATE, down=depth < 24)
    for vent in vents:
        shell.bridge(shell.ring(vent, 24), shell.ring(vent, 22.3), BRONZE)
    shell.vertices = [(x, -z, y) for x, y, z in shell.vertices]
    front = 3 * (6 + 1)
    outside = rect(0, 0, 62, 48, 3.04, 6)
    inside = rect(0, 0, 58.6, 44.6, 1.34, 6)
    fascia = rect(0, 0, 59.6, 45.6, 1.84, 6)
    foot = floor(shell, fascia, 0.6)
    base = floor(shell, outside, 1.84)
    shell.face(foot[::-1], SLATE)
    shell.bridge(foot, base, GRAPHITE)
    shell.bridge(base, shell.ring(outside, 9.8), SLATE, skip=front)
    shell.bridge(shell.ring(outside, 9.8), shell.ring(fascia, 11), GRAPHITE)
    bottom = floor(shell, inside, 1.71)
    shell.face(bottom, SLATE)
    shell.bridge(shell.ring(inside, 9.8), bottom, SLATE, skip=front)
    for x in (-21, 21):
        holes.extend(rect(x + (i - 1) * 2.8, 19.54, 2.13, 0.94, 0.43) for i in range(3))
    panel(shell, fascia, inside, holes, AMBER)
    for side in (-1, 1):
        # Radiused cheek rails and exposed hardware.
        rail = rect(side * 30.35, 0, 4.64, 47.92, 1.53, 6)
        rim = rect(side * 30.35, 0, 3.24, 46.52, 0.83, 6)
        foot = floor(shell, rim, 0)
        low = floor(shell, rail, 0.83)
        high = shell.ring(rail, 11.46)
        top = shell.ring(rim, 12.16)
        shell.face(foot[::-1], RUBBER)
        shell.bridge(foot, low, RUBBER)
        shell.bridge(low, high, SLATE)
        shell.bridge(high, top, GRAPHITE)
        shell.face(top, SLATE)
        for y in (-19.8, 19.8):
            screw(trim, side * 30.35, y, 12.16, 1.15)
        for i in range(-4, 5):
            trim.box(side * 30.35, 2 * i, 12.13, 12.49, 2.82, 0.91, GRAPHITE, 0.39, 0.14)
        trim.face(trim.ring(rect(side * 14, -1.58, 23.5, 0.24), 11.035), INK)
    trim.bridge(trim.ring(circle(speaker_x, top_y, 7.41, 48), 11.035),
                trim.ring(holes[0], 11.035), SLATE)
    trim.bridge(trim.ring(circle(echo_x, top_y, 6.59, 40), 11.035),
                trim.ring(holes[1], 11.035), INK)
    trim.box(0, 9.23, 11.02, 11.42, 15.72, 12.5, SLATE, 1.12, 0.17)
    trim.text('SYNTH', 0, 9.22, 11.45, 2.76, IVORY, width=12.16)
    trim.text('BITLING', 0, 5.77, 11.45, 1.38, AMBER, width=8.61)
    for i, h in enumerate((1, 2.3, 1.37, 0.68, 1.4, 2.3, 1)):
        trim.face(trim.ring(rect((i - 3) * 1.35, 12.94, 0.67, h), 11.45), ORANGE)
    shell.emit('shell')
    trim.emit('trim')


def pet_case():
    shell, trim = Part(), Part()
    anchor('board_mount')
    oled_y, button_y = 2 * PITCH, -4.5 * PITCH
    anchor('cutout_display_0', 0, oled_y, 11)
    anchor('cutout_sound_0', -7.5 * PITCH, button_y, 11)
    anchor('cutout_cell_0', 8.5 * PITCH, button_y, 11)
    glass = rect(0, oled_y, 43.86, 22.86, 0.84, 8)
    openings = [glass, circle(-7.5 * PITCH, button_y, 3.79), circle(8.5 * PITCH, button_y, 3.73)]
    for i, label in enumerate(('FEED', 'PLAY', 'REST')):
        x = (i * 4 - 3.5) * PITCH
        anchor(f'cutout_ctrl_{i}', x, button_y, 11)
        openings.append(circle(x, button_y, 4.05, 40))
        trim.bridge(trim.ring(circle(x, button_y, 4.32, 40), 11.035),
                    trim.ring(openings[-1], 11.035), TURQUOISE)
        trim.text(label, x, -18.5, 11.035, 1.73, INK)
    # Two rounded halves with an elastomer waist seam and generous palm radii.
    profile = [(-7.5, 4, TURQUOISE), (-7.18, 2.54, TURQUOISE), (-6.17, 1.11, TURQUOISE),
               (-4.52, 0.26, TURQUOISE), (-3.26, 0, TURQUOISE), (-0.47, 0, TURQUOISE),
               (0, 0.38, TURQUOISE), (0.74, 0.38, MINT), (1.1, 0, TEAL),
               (6.84, 0, TEAL), (8.42, 0.36, TEAL), (9.75, 1.28, TEAL),
               (10.68, 2.58, TEAL), (11, 4, TEAL)]
    previous = None
    for z, inset, color in profile:
        face = rect(0, 0, 66 - 2 * inset, 52 - 2 * inset, 12 - inset, 12)
        ring = shell.ring(face, z)
        if previous:
            shell.bridge(previous, ring, color)
        else:
            shell.face(ring[::-1], color)
        previous = ring
    inside = rect(0, 0, 61.4, 47.4, 9.7, 12)
    floor = shell.ring(inside, -6)
    shell.face(floor, TURQUOISE)
    shell.bridge(shell.ring(inside, 9.8), floor, TURQUOISE)
    panel(shell, face, inside, openings, TEAL)

    # The bezel overhangs only the black border of the glass, never a pixel.
    bezel = rect(0, oled_y, 48.2, 24.61, 2.46, 8)
    rim = rect(0, oled_y, 47.12, 23.95, 2.03, 8)
    window = rect(0, oled_y, 42.38, 21.38, 0.41, 8)
    previous = trim.ring(bezel, 11)
    for outline, z, color in [(bezel, 11.67, TURQUOISE), (rim, 12.35, MINT),
                               (rect(0, oled_y, 43.6, 22.6, 0.84, 8), 12.35, IVORY),
                               (window, 11.97, INK), (glass, 11.86, INK),
                               (glass, 11, TURQUOISE), (bezel, 11, TURQUOISE)]:
        ring = trim.ring(outline, z)
        trim.bridge(previous, ring, color)
        previous = ring
    trim.text('BITLING', 0, 19.78, 11.035, 2.02, IVORY, width=11.83)
    for side in (-1, 1):
        # Embossed paw prints give the lower corners a thumb rest.
        px = side * 20.6
        trim.turn(px, -19, [(11, 1.1), (11.26, 1)], MINT, 16)
        for i in range(3):
            x = side * (8.15 + i * 1.82)
            trim.face(trim.ring(circle(x, 19.78, 0.58 - i * 0.11, 12), 11.035), MINT)
            trim.box(side * 26.43, 1.78 + i * 2.77, 10.99, 11.4, 2.95, 1.05, MINT, 0.48, 0.18)
            trim.turn(px + (i - 1) * 1.34, -16.95 - 0.53 * abs(i - 1),
                      [(11, 0.51), (11.21, 0.42)], MINT, 12)
    # Rolled wrist-strap loop; the bore remains clear of the outer shell.
    outer = circle(35.3, 10.91, 4.4)
    bore = circle(35.3, 10.91, 2.05)
    a = trim.ring(outer, 1.49)
    for loop, z, color in ((outer, 4.65, TURQUOISE), (circle(35.3, 10.91, 3.8), 5.24, TEAL),
                           (bore, 5.24, MINT), (bore, 1.49, TURQUOISE), (outer, 1.49, TURQUOISE)):
        b = trim.ring(loop, z)
        trim.bridge(a, b, color)
        a = b
    shell.emit('shell')
    trim.emit('trim')


DEVICES = {'pot': pot, 'speaker': speaker, 'echo_crystal': echo_crystal, 'piezo': piezo,
           'pet_button': pet_button, 'chrono_cell': chrono_cell, 'entangled_pin': entangled_pin,
           'synth_case': synth_case, 'pet_case': pet_case}
