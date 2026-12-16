#!/usr/bin/env python3
"""Rebuild Bitling's starter kit in a clean, headless Blender 4.5 process."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--blender', default='blender-4.5', help='Blender 4.5 executable')
    parser.add_argument('--output', type=Path, default=ROOT / 'assets/components')
    args = parser.parse_args()
    blender = shutil.which(args.blender)
    if not blender:
        parser.error(f'Blender not found: {args.blender}')
    try:
        output = args.output.resolve()
        output.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=output, prefix='.kit-') as tmp:
            stage = Path(tmp)
            env = os.environ.copy()
            # A host venv can shadow the Blender glTF add-on's own Python packages.
            if venv := env.pop('VIRTUAL_ENV', None):
                env['PATH'] = os.pathsep.join(p for p in env['PATH'].split(os.pathsep)
                                              if Path(p) != Path(venv) / 'bin')
            for name in ('DISPLAY', 'WAYLAND_DISPLAY', 'PYTHONPATH', 'PYTHONHOME'):
                env.pop(name, None)
            for name in ('CONFIG', 'SCRIPTS', 'EXTENSIONS', 'DATAFILES'):
                env['BLENDER_USER_' + name] = str(stage / name)
            env.update(PYTHONHASHSEED='0', PYTHONDONTWRITEBYTECODE='1', OPENBLAS_NUM_THREADS='1')
            subprocess.run([blender, '--background', '--factory-startup', '--disable-autoexec',
                            '--threads', '1', '--python-exit-code', '1',
                            '--python', ROOT / 'tools/blender/export.py', '--', stage],
                           env=env, check=True)
            # Do not publish anything until Blender finishes the entire kit.
            files = sorted(stage.glob('*.glb')) + sorted(stage.glob('*.json'))
            if not files:
                parser.error('Blender did not export any components')
            for path in files:
                path.replace(output / path.name)
    except (OSError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
