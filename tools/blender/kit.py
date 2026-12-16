"""Bitling M1 kit. Dimensions are mm; placement pivots sit on the top solder mask."""

from math import cos, sin, tau

import bpy
from mathutils import Vector

from geometry import Part, UNIT, circle, finish, rect


PITCH = 2.54
MASK = finish('Petrol solder mask', '0d6055', rough=0.37)
EDGE = finish('FR4 laminate', 'b9ad74', rough=0.56)
PAD = finish('Flash gold', 'e8bc74', 0.69, 0.35)
BORE = finish('Recessed copper', '884924', 0.54)
GOLD = finish('Immersion gold', 'f5b863', 0.62, 0.31)
BRASS = finish('Plated bore', 'b56f36', 0.63)
TIN = finish('Tinned lead', 'cfdae1', 0.73, 0.25)
STEEL = finish('Turned steel', '919ba4', 0.67, 0.3)
SILK = finish('Silkscreen', 'e6f1e6')
INK = finish('Carbon', '16232a')
RUBBER = finish('Rubber', '22272d', rough=0.62)
GRAPHITE = finish('Graphite housing', '303d47', rough=0.32)
LASER = finish('Laser mark', 'c1cbca')
ORANGE = finish('Mandarin ABS', 'ff681d', rough=0.27)
IVORY = finish('Porcelain ABS', 'efe3c9', rough=0.34)
TRIM = finish('Nickel', 'c6bfaf', 0.42, 0.31)
CORAL = finish('Safety red', 'd73028', rough=0.28)


def anchor(name, x=0, y=0, z=0):
    node = bpy.data.objects.new(name, None)
    node.location = (x * UNIT, y * UNIT, z * UNIT)
    bpy.context.collection.objects.link(node)


def screen(name, w, h, z, uv_scale=1):
    p = Part()
    p.face(p.ring(rect(0, 0, w, h), z), finish(name, 'ffffff', rough=0.75))
    mesh = p.emit(name, (0, 0, z)).data
    uv = mesh.uv_layers.new()
    for corner, (u, v) in zip(uv.data, [(1, 0), (0, 0), (0, 1), (1, 1)]):
        corner.uv = (u * uv_scale, 1 - v * uv_scale)


def mat():
    screen('mat', 100, 100, 0, 10)


def screw(p, x, y, z, r):
    p.turn(x, y, [(z, r), (z + 0.27, r), (z + 0.43, r * 0.8)], STEEL, 20)
    for a, b, offset in ((1, 0.18, 0), (0.18, 0.41, 0.295), (0.18, 0.41, -0.295)):
        p.face(p.ring(rect(x, y + offset * r, a * r, b * r), z + 0.45), INK)


def board_mount(p, x, y, thick):
    # Through bolt, copper land, steel washer, domed head and recessed drive.
    p.turn(x, y, [(-thick, 0.74), (0.2, 0.74)], STEEL, 16)
    p.turn(x, y, [(0, 1.64), (0.06, 1.64)], PAD, 24)
    p.turn(x, y, [(0.06, 1.48), (0.14, 1.48), (0.19, 1.41)], STEEL, 24)
    p.turn(x, y, [(0.19, 1.19), (0.43, 1.19), (0.6, 1.07)], TIN, 24)
    drive = [(x + a, y + b) for a, b in (
        (0.75, 0.16), (0.16, 0.16), (0.16, 0.75), (-0.16, 0.75),
        (-0.16, 0.16), (-0.75, 0.16), (-0.75, -0.16), (-0.16, -0.16),
        (-0.16, -0.75), (0.16, -0.75), (0.16, -0.16), (0.75, -0.16))]
    p.bridge(p.ring(circle(x, y, 1.07, 24), 0.6), p.ring(circle(x, y, 0.9, 24), 0.7), TIN)
    p.cap(circle(x, y, 0.9, 24), [drive], 0.7, TIN)
    p.bridge(p.ring(drive, 0.7), p.ring(drive, 0.61), GRAPHITE)
    p.face(p.ring(drive, 0.61), INK)
    p.turn(x, y, [(-6, 1.35), (-5.8, 1.6), (-5.05, 1.6)], RUBBER, 16)
    p.turn(x, y, [(-5.05, 1.25), (-4.93, 1.47), (-1.9, 1.47), (-thick, 1.26)], BRASS, 6)


def perfboard(cols=20, rows=14):
    p = Part()
    w, d, thick = (cols - 1) * PITCH + 7.74, (rows - 1) * PITCH + 7.98, 1.6
    xs = [(i - (cols - 1) / 2) * PITCH for i in range(cols)]
    ys = [((rows - 1) / 2 - i) * PITCH for i in range(rows)]
    centers = [(x, y) for y in ys for x in xs]
    pads = [circle(x, y, 0.82, 16) for x, y in centers]
    mounts = [(x, y) for x in (-w / 2 + 2, w / 2 - 2) for y in (-d / 2 + 2, d / 2 - 2)]
    holes = pads + [circle(x, y, 0.78, 16) for x, y in mounts]
    outline = rect(0, 0, w, d, 2.4, 8)
    rim = rect(0, 0, w - 0.3, d - 0.3, 2.25, 8)
    p.cap(rim, holes, 0, MASK)
    p.cap(rim, holes, -thick, MASK, down=True)
    p.bridge(p.ring(outline, -0.14), p.ring(rim, 0), MASK)
    p.bridge(p.ring(outline, -thick + 0.14), p.ring(outline, -0.14), EDGE)
    p.bridge(p.ring(rim, -thick), p.ring(outline, -thick + 0.14), MASK)
    for (x, y), pad in zip(centers, pads):
        bore = circle(x, y, 0.5, 16)
        top, bottom = p.ring(bore, 0.035), p.ring(bore, -thick - 0.035)
        p.bridge(p.ring(pad, 0), top, PAD, True)
        p.bridge(top, bottom, BORE)
        p.bridge(bottom, p.ring(pad, -thick), PAD, True)
    for x, y in mounts:
        hole = circle(x, y, 0.78, 16)
        p.bridge(p.ring(hole, 0), p.ring(hole, -thick), BRASS)
        board_mount(p, x, y, thick)
    for back, z in ((False, 0.025), (True, -thick - 0.025)):
        sign = -1 if back else 1
        for i, y in enumerate(ys):
            for side in (-1, 1):
                p.text(chr(65 + i), side * (w / 2 - 1.38), y, z, 0.95, SILK, back=back)
        for i, x in enumerate(xs):
            x = min(max(x, -w / 2 + 4.25), w / 2 - 4.58)
            p.text(str(i + 1), x, sign * (d / 2 - 1.52), z, 0.95, SILK, back=back)
        # Five-column registration marks stop short of the plated area.
        for side in (-1, 1):
            for i in range(0, cols, 5):
                y = side * (d / 2 - 2.63)
                last = min(i + 4, cols - 1)
                line = p.ring(rect((xs[i] + xs[last]) / 2, y, xs[last] - xs[i] + 1.17, 0.13), z)
                p.face(line[::-1] if back else line, SILK)
                dot = p.ring(circle(xs[i], y, 0.23, 10), z)
                p.face(dot[::-1] if back else dot, SILK)
        y = -sign * (d / 2 - 1.52)
        p.text('BITLING', -16, y, z, 1.48, SILK, back=back, width=10)
        p.text(f'P{cols}   /   2.54', 15.5, y, z, 1.06, SILK, back=back, width=11)
        for side in (-1, 1):
            line = p.ring(rect(side * 4.8, y, 8, 0.13), z)
            p.face(line[::-1] if back else line, SILK)
    p.emit()


def lead(p, pin, x, y, z, *, metal=TIN):
    anchor(f'pin_{pin}', x, y)
    p.turn(x, y, [(-2.45, 0.21), (-2.38, 0.3), (z, 0.3)], metal, 10)


def chip(model, pins, rows, isa):
    p = Part()
    width, depth = pins * PITCH, (rows - 1) * PITCH - 0.12
    epoxy = finish('Moulded epoxy', '25262b', rough=0.48)
    mark = finish('Etched legend', 'aab3ac', rough=0.6)
    # The recessed datum is moulded into the top half, not painted on the legs.
    p.box(0, 0, 1.36, 3.11, width, depth, INK, 0.44, 0.24)
    p.box(0, 0, 3.11, 3.23, width + 0.09, depth + 0.09, RUBBER, 0.5)
    p.box(0, 0, 3.23, 4.04, width, depth, epoxy, 0.44)
    def cap_edge(inset):
        loop = rect(0, 0, width - 2 * inset, depth - 2 * inset, 0.44 - inset)
        notch = [(-width / 2 + inset + sin(i * tau / 24) * 0.94,
                  cos(i * tau / 24) * 0.94) for i in range(13)]
        return loop[:10] + notch + loop[10:]
    cap, bevel = cap_edge(0), cap_edge(0.22)
    p.bridge(p.ring(cap, 4.04), p.ring(cap, 4.47), epoxy)
    p.bridge(p.ring(cap, 4.47), p.ring(bevel, 4.69), epoxy)
    ejectors = [circle(side * (width/2 - 2.73), 0, 0.84, 20) for side in (-1, 1)]
    ejectors.append(circle(-width / 2 + 1.46, -depth / 2 + 1.28, 0.44, 16))
    p.cap(bevel, ejectors, 4.69, epoxy)
    for hole in ejectors:
        bottom = p.ring(hole, 4.56)
        p.bridge(p.ring(hole, 4.69), bottom, INK)
        p.face(bottom, RUBBER)
    for row, side in enumerate((-1, 1)):
        y = rows * PITCH / 2 * side
        # Socket strips and individual metal spring contacts, within the pin rows.
        p.box(0, y, 1.04, 1.99, width, 2.05, INK, 0.42, 0.19, 2)
        for i in range(pins):
            x = ((pins - 1) / 2 - i) * PITCH * side
            lead(p, row * pins + i, x, y, 1.3)
            p.box(x, y, 1.99, 2.19, 2.23, 1.83, RUBBER, 0.24, 0.08, 1)
            p.box(x, y, 2.19, 2.23, 1.43, 0.71, BRASS, 0.11, 0, 1)
            # A stamped, bent shoulder narrowing to the wire below the case.
            profiles = [(2.2, 0, 0.57), (2.42, 0, 1.06), (2.83, 0.08, 1.06),
                        (3.09, 0.24, 1.06), (3.16, 0.47, 1.06), (3.16, 1.55, 1.06)]
            prev = None
            for j, (z, inset, w) in enumerate(profiles):
                dy, dz = ((0.12, 0) if j < 3 else (0.08, 0.08) if j == 3 else (0, 0.12))
                ring = p.add((x + u * w / 2, y - side * inset + v * dy, z + v * dz * side)
                             for u, v in ((1, 1), (-1, 1), (-1, -1), (1, -1)))
                if prev:
                    p.bridge(prev, ring, TIN)
                else:
                    p.face(ring[::-1], TIN)
                prev = ring
            p.face(prev, TIN)
    if pins == 8:
        p.text(model, 0, 0.62, 4.72, 1.54, LASER, width=10.52)
        p.text(isa, 0, -1.14, 4.72, 0.72, mark, width=9.55)
    else:
        p.text(model, -0.98, 0.89, 4.72, 2.02, LASER, width=10.35 if pins == 10 else 14)
        p.text(f'{isa}    /    BITLING    2616', 0, -1.55, 4.72, 0.91, mark, width=15.89)
        for i in range(3):
            p.face(p.ring(rect(width / 2 - 6.75 + i * 0.64, 0.89, 0.34, 1.97), 4.72), mark)
    p.face(p.ring([(-width / 2 + x, -depth / 2 + y) for x, y in
                   ((2.35, 1.56), (2.84, 0.73), (3.33, 1.56))], 4.72), mark)
    p.emit()


def axial_leads(p):
    """Bent axial tails with a 0.76 mm bend radius, four grid steps apart."""
    for i, x in enumerate((-2 * PITCH, 2 * PITCH)):
        lead(p, i, x, 0, 1.04)
        side = 2 * i - 1
        prev = None
        for j in range(7):
            t = j * tau / 24
            ring = p.add((x + side * 0.76 * (cos(t)-1) + u*cos(t), v,
                          1.04 + (0.76 + side*u)*sin(t)) for u, v in circle(0, 0, 0.3, 12))
            if prev:
                p.bridge(prev, ring, TIN, True)
            prev = ring
    p.turn(0, 1.8, [(-4.32, 0.3), (4.32, 0.3)], TIN, 12, axis_x=True)


def resistor(bands=None):
    p = Part()
    porcelain = finish('Ceramic', 'ddb079', rough=0.32)
    if bands is None:
        red = finish('Red oxide', 'ab171a')
        bands = (red, red, finish('Brown enamel', '652b1a'))
    axial_leads(p)
    profile = [(-3.47, 0.56), (-3.29, 1.02), (-3.02, 1.2), (-2.26, 1.2),
               (-1.92, 1.04), (1.92, 1.04), (2.26, 1.2), (3.02, 1.2),
               (3.29, 1.02), (3.47, 0.56)]
    p.turn(0, 1.8, profile, porcelain, 20, axis_x=True)
    for x, r, color in ((-2.61, 1.22, bands[0]), (-1.34, 1.06, bands[1]),
                        (-0.09, 1.06, bands[2]), (2.61, 1.22, GOLD)):
        p.turn(0, 1.8, [(x - 0.22, r), (x + 0.22, r)], color, 20, axis_x=True)
    p.emit()


def led(lens_material=None):
    p = Part()
    for i, x in enumerate((-PITCH / 2, PITCH / 2)):
        lead(p, i, x, 0, 8.65)
        # Twin insulated spacers leave both conductors visible under the lens.
        p.turn(x, 0, [(1.21, 0.75), (1.5, 0.85), (8.52, 0.85)], INK, 14)
    p.turn(0, 0, [(8.48, 2.26), (8.78, 2.55), (9.36, 2.55),
                  (9.5, 2.22), (11.3, 2.22), (11.58, 2.03)], GRAPHITE)
    p.turn(0, 0, [(11.1, 2.32), (11.4, 2.32), (11.64, 2.02)], STEEL)
    p.emit()
    lens = Part()
    if lens_material is None:
        lens_material = finish('Ruby lens', 'ed3016', rough=0.17)
    lens.turn(0, 0, [(11.54, 1.91), (11.96, 1.91), (12.62, 1.76), (13.18, 1.43),
                     (13.55, 0.92), (13.7, 0.28)], lens_material)
    lens.emit('led_0', (0, 0, 11.8))


def button():
    p = Part()
    for index, (i, j) in enumerate(((-1, -1), (1, -1), (1, 1), (-1, 1))):
        x, y = i * PITCH, j * PITCH
        lead(p, index, x, y, 1.32)
        p.turn(x, y, [(4.72, 0.6), (4.97, 0.6), (5.14, 0.43), (5.22, 0.22)], INK, 12)
    p.box(0, 0, 0.85, 4.4, 7.05, 7.05, INK, 0.58, 0.32)
    p.box(0, 0, 4.4, 4.86, 6.92, 6.92, TIN, 0.52, 0.12)
    for side in (-1, 1):
        p.box(0, 3.54 * side, 2.42, 4.78, 2.45, 0.22, STEEL, 0.1, 0.05, 2)
        p.box(0, 3.66 * side, 2.94, 3.76, 1.48, 0.08, INK)
    p.turn(0, 0, [(4.86, 2.38), (5.36, 2.38), (5.56, 2.1), (9.5, 2.1)], RUBBER)
    p.turn(0, 0, [(5.49, 2.16), (5.83, 2.16)], GRAPHITE)
    p.emit()
    cap = Part()
    cap.turn(0, 0, [(7.8, 1.72), (11.6, 1.72), (11.65, 3.34), (11.94, 3.63),
                    (13.92, 3.63), (14.31, 3.47), (14.5, 3.03)], ORANGE, 40)
    for x in (-0.59, 0.59):
        cap.box(x, 0, 14.5, 14.53, 0.54, 2.38, IVORY, 0.09)
    cap.emit('ctrl_btn_0', (0, 0, 14.5))


def header():
    p = Part()
    for i in range(3):
        p.text(str(i + 1), (i - 1) * PITCH, 4.91, 1.3, 1.09, LASER)
    p.vertices = [(x, -z, y) for x, y, z in p.vertices]
    for i in range(3):
        x = (i - 1) * PITCH
        anchor(f'pin_{i}', x, 0)
        p.box(x, 0, -2.45, 11.5, 0.64, 0.64, GOLD, 0, 0.14)
        p.box(x, 0, 1.15, 8.28, 2.53, 2.54, INK, 0.48, 0.24, 1)
        for z in (1.56, 6.88):
            p.box(x, 0, z, z + 0.36, 2.535, 2.68, GRAPHITE, 0.48, 0.08, 1)
    p.emit()


def m0_loom():
    """Three fixed single-core links, routed in the gaps between usable pads."""
    p = Part()
    colors = [ORANGE, finish('Turquoise PVC', '15b3c1'), finish('Graphite PVC', '252632')]

    def point(x, row):
        return Vector(((x - 9.5) * PITCH, (6.5 - row) * PITCH, 0.62))

    for i, x in enumerate((7, 6, 5, 16, 17, 18)):
        v = point(x, 3 if i < 3 else 10)
        anchor(f'pin_{i}', v.x, v.y)
    for i, color in enumerate(colors):
        x, y, end = 7 - i, 2.5 - i, 16 + i
        start, stop = point(x, 3), point(end, 10)
        corners = [start, point(x, y), point(end - 0.5, y), point(end - 0.5, 9.5),
                   point(end, 9.5), stop]
        # Keep the bends round and the stripped contact sections low under the header.
        path = [start]
        if i:
            path.append(start + Vector((0, 0.66, 0)))
        for a, b, c in zip(corners, corners[1:], corners[2:]):
            r = min(1.22, (a-b).length * 0.48, (c-b).length * 0.48)
            u, v = b + (a-b).normalized() * r, b + (c-b).normalized() * r
            for j in range(6):
                t = tau * j / 20
                path.append(u + v - b + (b-v) * cos(t) + (b-u) * sin(t))
        path.append(stop.copy())
        path[0].z = path[-1].z = 0.36
        prev = None
        for j, center in enumerate(path):
            direction = ((path[min(j+1, len(path)-1)] - center).normalized()
                         + (center - path[max(0, j-1)]).normalized()).normalized()
            side = direction.cross(Vector((0, 0, 1))).normalized()
            up = direction.cross(side)
            end_segment = j in (0, len(path)-1)
            r = 0.21 if end_segment else 0.41
            ring = p.add(center + r * (cos(tau*k/10)*side + sin(tau*k/10)*up) for k in range(10))
            if prev:
                p.bridge(prev, ring, TIN if j == 1 or end_segment else color, True)
            prev = ring
    p.emit()


def oled():
    p = Part()
    for i in range(7):
        # The centred glass straddles two columns on the 20-wide perfboard.
        x = (i - 3.5) * PITCH
        lead(p, i, x, 4.5 * PITCH, 8, metal=GOLD)
        p.box(x, 4.5 * PITCH, 0.34, 7.42, 2.53, 2.4, INK, 0.35, 0.17, 1)
    p.box(0, 0, 7.42, 8.64, 47.6, 25.8, MASK, 1.3, 0.23)
    p.box(0, 0, 8.64, 9.66, 46.6, 24.45, INK, 1.13, 0.31)
    p.box(0, 0, 9.66, 11.86, 43.45, 22.45, finish('OLED edge', '091920', rough=0.15),
          0.66, 0.19)
    p.emit()
    screen('display_0', 42, 21, 11.9)


def connector(probe=False):
    p, sleeve = Part(), Part()
    anchor('pin_0')
    anchor('probe_tip')
    anchor('cable_out', z=8.2)
    p.box(0, 0, 0, 2.55, 2.1, 2.1, INK, 0.27, 0.13)
    p.box(0, 0, 0.4, 0.92, 2.18, 2.18, TRIM, 0.28)
    if probe:
        sleeve.turn(0, 0, [(2.5, 0.94), (2.78, 1.21), (5.29, 1.21), (5.91, 0.98)], CORAL, 20)
        for z in (3.07, 3.81, 4.55):
            p.turn(0, 0, [(z, 1.24), (z + 0.21, 1.24)], RUBBER, 20)
        p.turn(0, 0, [(5.85, 1.05), (6.4, 1.05)], SILK, 20)
    else:
        sleeve.box(0, 0, 2.35, 6.44, 2.4, 2.48, GRAPHITE, 0.36, 0.18)
        p.box(0, -1.23, 3.24, 4.87, 1.2, 0.1, INK)
        p.box(0, -1.29, 3.62, 4.72, 0.72, 0.12, GOLD)
    p.turn(0, 0, [(6.38, 1.17), (6.88, 1.17), (7.06, 1.03), (8.2, 1.03)], RUBBER, 20)
    sleeve.emit('sleeve')
    p.emit()


def solder():
    p = Part()
    # A flared wetting meniscus leaves the clipped lead visible at its centre.
    alloy = finish('Solder alloy', 'c8cfd1', 0.78, 0.31)
    p.turn(0, 0, [(-0.035, 0.88), (0.09, 0.91), (0.19, 0.85), (0.32, 0.62),
                  (0.5, 0.46), (0.61, 0.34), (0.66, 0.19), (0.68, 0.09)], alloy, 16)
    p.emit()


def iron():
    p = Part()
    anchor('iron_tip')
    p.turn(0, 0, [(0, 0.14), (1.82, 0.52), (12, 1.37), (16, 1.37)], TIN)
    p.turn(0, 0, [(15, 2.31), (16, 2.68), (34.5, 2.68), (35, 3.15)], STEEL)
    for z in (19, 21.5, 24, 26.5):
        p.turn(0, 0, [(z, 2.72), (z + 1.13, 2.72)], INK)
    p.turn(0, 0, [(35, 5.9), (35.64, 6.9), (39, 6.9), (41, 5.1), (78, 5.1),
                  (83, 4.57), (85, 2.43)], ORANGE)
    p.turn(0, 0, [(41, 5.12), (42.4, 5.57), (62, 5.57), (63.42, 5.12)], RUBBER)
    for i in range(6):
        z = 43.5 + i * 2.92
        p.turn(0, 0, [(z, 5.64), (z + 1.84, 5.64)], GRAPHITE)
    p.emit()


def scope_case():
    screen_y, controls_y = PITCH * 2, -PITCH * 4.5
    port, key, lamp = -7.5 * PITCH, 5.5 * PITCH, 9 * PITCH
    anchor('board_mount')
    anchor('cutout_display_0', 0, screen_y, 11)
    anchor('cutout_port_0', port, controls_y, 11)
    anchor('cutout_ctrl_0', key, controls_y, 11)
    anchor('cutout_led_0', lamp, controls_y, 11)

    shell, trim = Part(), Part()
    # Construct the front wall flat, then rotate to face the viewer. The inside and
    # outside contours meet the straight runs between the two front corner arcs.
    vents = [rect(2.8 + 2.1 * i, 4.15, 1.08, 5.4, 0.53) for i in range(11)]
    shell.cap(rect(0, 4.17, 52.4, 10.38), vents, 23.5, IVORY)
    shell.cap(rect(0, 1.9, 52.4, 15.8), vents, 22.25, IVORY, down=True)
    for hole in vents:
        shell.bridge(shell.ring(hole, 23.5), shell.ring(hole, 22.25), INK)
    trim.box(-13.6, 4.15, 23.5, 23.82, 19.4, 5.95, GRAPHITE, 0.64, 0.14)
    trim.text('BL-DSP1', -13.6, 4.15, 23.85, 2.37, IVORY, width=12.2)
    for x in (-21.4, -5.8):
        screw(trim, x, 4.15, 23.82, 0.69)
    for part in (shell, trim):
        part.vertices = [(x, -z, y) for x, y, z in part.vertices]

    # Two halves of a hollow moulding, with a recessed dark seam and a relieved base.
    outer = rect(0, 0, 62, 47, 4.8, 8)
    inner = rect(0, 0, 59.5, 44.5, 3.55, 8)
    top = rect(0, 0, 58.8, 43.8, 3.2, 8)
    seam = rect(0, 0, 61, 46, 4.3, 8)
    front = 3 * (8 + 1)  # first vertex of the fourth corner
    profile = [(-7, top), (-5.4, outer), (-2.65, outer), (-2.22, seam),
               (-1.42, seam), (-1.02, outer), (9.36, outer),
               (10.28, rect(0, 0, 61.4, 46.4, 4.5, 8)), (11, top)]
    prev = None
    for z, outline in profile:
        ring = shell.ring(outline, z)
        if prev:
            shell.bridge(prev, ring, GRAPHITE if z == -1.42 else IVORY,
                         skip=front if z == 9.36 else None)
        else:
            shell.face(ring[::-1], IVORY)
        prev = ring
    floor = shell.ring(inner, -6)
    shell.face(floor, IVORY)
    shell.bridge(shell.ring(inner, 9.8), floor, IVORY, skip=front)

    glass = rect(0, screen_y, 43.86, 22.86, 0.84, 8)
    socket = rect(port, controls_y, 8.68, 4.24, 0.72)
    openings = [glass, socket, circle(key, controls_y, 3.8, 40), circle(lamp, controls_y, 2.55)]
    for side in (-1, 1):
        for i in range(9):
            openings.append(rect(side * 26.34, screen_y + (i - 4) * 2.5, 3.52, 1.15, 0.54))
        for y in (-19.55, 19.55):
            screw(trim, side * 26.88, y, 11, 1.07)
            trim.turn(side * 25, y, [(-7.5, 1.45), (-7.25, 1.8), (-7, 1.8)], RUBBER)
    shell.cap(top, openings, 11, IVORY)
    shell.cap(inner, openings, 9.8, IVORY, down=True)
    for outline in openings:
        shell.bridge(shell.ring(outline, 11), shell.ring(outline, 9.8), INK)
    shell.emit('shell')

    # A stepped, graphite reveal sits over the OLED glass, clear of its live pixel area.
    wide = rect(0, screen_y, 47.8, 24.82, 1.63, 8)
    bezel = [(11, wide), (11.78, wide), (12.42, rect(0, screen_y, 46.4, 23.8, 1.35, 8)),
             (12.42, rect(0, screen_y, 43.53, 22.61, 0.65, 8)),
             (11.97, rect(0, screen_y, 42.47, 21.47, 0.4, 8)),
             (11.86, glass), (11, glass), (11, wide)]
    prev = None
    for z, outline in bezel:
        ring = trim.ring(outline, z)
        if prev:
            trim.bridge(prev, ring, GRAPHITE if z == 12.42 else INK)
        prev = ring
    for shape, outer_shape in ((socket, rect(port, controls_y, 10.4, 5.88, 1.27)),
                               (openings[2], circle(key, controls_y, 4.02, 40)),
                               (openings[3], circle(lamp, controls_y, 2.86))):
        trim.bridge(trim.ring(outer_shape, 11.04), trim.ring(shape, 11.04), GRAPHITE)
    trim.bridge(trim.ring(openings[2], 9.8), trim.ring(circle(key, controls_y, 2.17, 40), 9.8), RUBBER)

    # Printed legends. Lettering stays above the support surface on grazing views.
    for i in range(3):
        trim.face(trim.ring(rect(-23.1 + i * 1.11, 19.64, 0.69, 2.48), 11.035), ORANGE)
    trim.text('BITLING', -13.16, 19.62, 11.035, 2.12, INK, width=12.19)
    trim.text('S-01    /    SCOPE', 14.8, 19.58, 11.035, 1.55, INK, width=17.6)
    for x, label in ((port, 'IN'), (key, 'HOLD'), (lamp, 'RUN')):
        trim.text(label, x, -18.15, 11.035, 1.52, INK)
    trim.text('96 kHz', -2.26, -18.15, 11.035, 1.18, GRAPHITE)
    # Square-wave emblem
    for i in range(5):
        x = -9.22 + i * 3.52
        y = controls_y - 1.84 if i % 2 == 0 else controls_y + 0.76
        trim.face(trim.ring(rect(x, y, 3.95, 0.43), 11.035), GRAPHITE)
        if i < 4:
            trim.face(trim.ring(rect(x + 1.76, controls_y - 0.54, 0.43, 2.17), 11.035), GRAPHITE)
    trim.emit('trim')


KIT = {'mat': mat, 'perfboard': perfboard,
       'BL-M0': lambda: chip('BL-M0', 10, 4, 'RV32I'),
       'BL-DSP1': lambda: chip('BL-DSP1', 18, 6, 'RV32IMF'),
       'resistor': resistor, 'led': led, 'button': button, 'header': header, 'oled': oled,
       'jumper': connector, 'probe': lambda: connector(True),
       'solder': solder, 'iron': iron, 'scope_case': scope_case, 'm0_loom': m0_loom}
