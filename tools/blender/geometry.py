"""Board-local construction in millimetres. Blender +Y is the back of the bench."""

from math import cos, pi, sin, tau

import bpy
from mathutils.geometry import delaunay_2d_cdt


UNIT = 0.01  # glTF/Wyrm units per mm; Blender exports (x, y, z) as (x, z, -y).


def finish(name, rgb, metal=0.0, rough=0.4):
    material = bpy.data.materials.new(name)
    material.use_nodes = True
    material.use_backface_culling = True
    inputs = material.node_tree.nodes['Principled BSDF'].inputs
    channels = [int(rgb[i:i + 2], 16) / 255 for i in (0, 2, 4)]
    linear = [c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4 for c in channels]
    inputs['Base Color'].default_value = (*linear, 1.0)
    inputs['Metallic'].default_value = metal
    inputs['Roughness'].default_value = rough
    return material


def circle(x, y, r, n=32):
    return [(x + r * cos(tau * i / n), y + r * sin(tau * i / n)) for i in range(n)]


def rect(x, y, w, d, r=0, n=4):
    corners = ((1, 1), (-1, 1), (-1, -1), (1, -1))
    if r == 0:
        return [(x + i * w / 2, y + j * d / 2) for i, j in corners]
    points = []
    for k, (i, j) in enumerate(corners):
        for a in range(n + 1):
            t = (k + a / n) * pi / 2
            points.append((x + i * (w / 2 - r) + r * cos(t), y + j * (d / 2 - r) + r * sin(t)))
    return points


class Part:
    """Batch disconnected details by material in one node, with a movable local pivot."""

    def __init__(self):
        self.vertices = []
        self.faces = []
        self.finishes = []
        self.smooth = []

    def add(self, points):
        start = len(self.vertices)
        self.vertices.extend(points)
        return list(range(start, len(self.vertices)))

    def ring(self, outline, z):
        return self.add((x, y, z) for x, y in outline)

    def face(self, vertices, material, smooth=False):
        self.faces.append(vertices)
        self.finishes.append(material)
        self.smooth.append(smooth)

    def bridge(self, low, high, material, smooth=False, *, skip=None):
        assert len(low) == len(high)
        for i in range(len(low)):
            if i != skip:
                self.face((low[i - 1], low[i], high[i], high[i - 1]), material, smooth)

    def cap(self, outline, holes, z, material, *, down=False):
        # Constrained planar triangulation: a real opening, not a dark decal.
        verts, loops = [], []
        for shape in (outline, *holes):
            loops.append(list(range(len(verts), len(verts) + len(shape))))
            verts.extend(shape)
        points, _, faces, _, _, sources = delaunay_2d_cdt(verts, [], loops, 1, 0.00001)
        base = len(self.vertices)
        self.ring(points, z)
        for face, owners in zip(faces, sources):
            if owners == [0]:  # triangles inside the rim, outside all apertures
                ids = [base + i for i in face]
                self.face(ids[::-1] if down else ids, material)

    def box(self, x, y, z0, z1, w, d, material, r=0, bevel=0, n=4):
        def rim(z, b):
            return self.ring(rect(x, y, w - 2*b, d - 2*b, max(0, r - b), n), z)

        low, high = rim(z0 + bevel, 0), rim(z1 - bevel, 0)
        self.bridge(low, high, material)
        if bevel:
            bottom, top = rim(z0, bevel), rim(z1, bevel)
            self.bridge(bottom, low, material)
            self.bridge(high, top, material)
            low, high = bottom, top
        self.face(low[::-1], material)
        self.face(high, material)

    def turn(self, x, y, profile, material, n=32, *, axis_x=False):
        """Lathe a sequence of (height, radius), around +Z or along +X at (Y,Z)."""
        prev = None
        for z, r in profile:
            ring = (self.add((z, u, v) for u, v in circle(x, y, r, n)) if axis_x
                    else self.ring(circle(x, y, r, n), z))
            if prev is None:
                self.face(ring[::-1], material)
            else:
                self.bridge(prev, ring, material, True)
            prev = ring
        self.face(prev, material)

    def text(self, label, x, y, z, height, material, *, back=False, width=None):
        # Tessellate Blender's bundled Bfont once; no external font or texture files.
        font = bpy.data.curves.new('silk', 'FONT')
        font.body, font.align_x, font.align_y = label, 'CENTER', 'CENTER'
        font.resolution_u, font.fill_mode = 3, 'FRONT'
        obj = bpy.data.objects.new('silk', font)
        bpy.context.collection.objects.link(obj)
        evaluated = obj.evaluated_get(bpy.context.evaluated_depsgraph_get())
        mesh = evaluated.to_mesh()
        sx = width / evaluated.dimensions.x if width else height / evaluated.dimensions.y
        sy = (-height if back else height) / evaluated.dimensions.y
        start = len(self.vertices)
        self.add((x + p.co.x * sx, y + p.co.y * sy, z) for p in mesh.vertices)
        for triangle in mesh.loop_triangles:
            if triangle.area > 1e-8:  # Bfont can emit collinear points on flat stems.
                self.face([i + start for i in triangle.vertices], material)
        evaluated.to_mesh_clear()
        bpy.data.objects.remove(obj, do_unlink=True)
        bpy.data.curves.remove(font)

    def emit(self, name='body', pivot=(0, 0, 0)):
        mesh = bpy.data.meshes.new(name)
        mesh.from_pydata([tuple((p - o) * UNIT for p, o in zip(v, pivot)) for v in self.vertices],
                         [], self.faces)
        indices = {}
        for poly, material, smooth in zip(mesh.polygons, self.finishes, self.smooth):
            if material not in indices:
                indices[material] = len(mesh.materials)
                mesh.materials.append(material)
            poly.material_index = indices[material]
            poly.use_smooth = smooth
        mesh.update()
        obj = bpy.data.objects.new(name, mesh)
        obj.location = tuple(p * UNIT for p in pivot)
        bpy.context.collection.objects.link(obj)
        return obj
