#!/usr/bin/env python3
"""The walker's short path hands the draw engine the same words in the same order as the long one, and a drain gives way to a
flip (libs/video/tests/test_gcm_quick_path.c, which compiles cellGcmSys.c in)."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
if os.name == 'nt':
    print('SKIP: this fixture uses POSIX linking')
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix='gcm-quick-path-') as tmp:
    binary = Path(tmp) / 'test'
    linker = ['-Wl,-dead_strip'] if sys.platform == 'darwin' else ['-Wl,--gc-sections', '-pthread', '-lm']
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-UNDEBUG',
                    '-ffunction-sections', '-fdata-sections',
                    '-I' + str(root / 'include'), '-I' + str(root / 'libs/video'),
                    str(root / 'libs/video/tests/test_gcm_quick_path.c'), *linker,
                    '-o', str(binary)], check=True)
    seen = []
    for quick in '10':
        result = subprocess.run([str(binary)], timeout=60, capture_output=True, text=True, env={**os.environ, 'GCM_QUICK': quick, 'PS3_FPS_LIMIT': '0'})
        print(f'GCM_QUICK={quick}', result.stdout.strip())
        if result.returncode:
            print(result.stderr[-2000:])
            raise SystemExit('test_gcm_quick_path failed')
        seen += [l for l in result.stdout.splitlines() if l.startswith('hash')]
    if len(set(seen)) != 1:
        raise SystemExit('FAIL: the two paths differ')
    print('[PASS] both paths agree')
