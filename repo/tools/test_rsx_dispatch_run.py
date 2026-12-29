#!/usr/bin/env python3
"""rsx_dispatch_run writes a run of registers exactly as rsx_dispatch_method does word by word
(libs/video/tests/test_rsx_dispatch_run.c)."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
rounds = sys.argv[1] if len(sys.argv) > 1 else '100000'
with tempfile.TemporaryDirectory(prefix='rsx-dispatch-run-') as tmp:
    binary = Path(tmp) / 'test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O2', '-I' + str(root / 'include'), '-I' + str(root / 'libs/video'),
                    str(root / 'libs/video/tests/test_rsx_dispatch_run.c'), str(root / 'libs/video/rsx_dispatch.c'), '-lm', '-o', str(binary)], check=True)
    result = subprocess.run([str(binary), rounds], timeout=120, capture_output=True, text=True)
    print(result.stdout.strip())
    if result.returncode:
        raise SystemExit('test_rsx_dispatch_run failed')
