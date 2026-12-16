"""Run only in the factory-startup process launched by build_assets.py."""

import json
from pathlib import Path
import sys

import bpy

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
from kit import KIT
from devices import DEVICES
from systems import SYSTEMS
from parts import PARTS


def export(name, build, output, pin_names=None):
    for obj in list(bpy.context.scene.objects):
        bpy.data.objects.remove(obj, do_unlink=True)
    build()
    anchors = {}
    for obj in bpy.context.scene.objects:
        if obj.type == 'EMPTY' or obj.name.startswith(('led_', 'display_', 'ctrl_')):
            x, y, z = obj.location
            anchors[obj.name] = [round(v, 6) or 0 for v in (x, z, -y)]
    pins = [key for key in anchors if key.startswith('pin_')]
    descriptor = {'id': name, 'mesh': name + '.glb', 'pins': pins, 'anchors': anchors}
    if pin_names is not None:
        if pins != [f'pin_{i}' for i in range(len(pin_names))]:
            raise ValueError(f'{name}: pin names do not match the generated contact order')
        descriptor['pin_names'] = dict(zip(pins, pin_names))
    path = output / descriptor['mesh']
    status = bpy.ops.export_scene.gltf(filepath=str(path), export_format='GLB',
                                       export_yup=True, export_animations=False,
                                       export_cameras=False, export_lights=False)
    if status != {'FINISHED'} or not path.is_file():
        raise RuntimeError(f'Failed to export {path}')
    (output / f'{name}.json').write_text(json.dumps(descriptor, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    if bpy.app.version[:2] != (4, 5):
        raise RuntimeError('The kit requires Blender 4.5 LTS')
    destination = Path(sys.argv[sys.argv.index('--') + 1])
    for component_id, generator in (KIT | DEVICES | SYSTEMS).items():
        export(component_id, generator, destination)
    for component_id, (generator, pin_names) in PARTS.items():
        export(component_id, generator, destination, pin_names)
