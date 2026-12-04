#!/usr/bin/env python3
"""Embed an explicitly selected NevFS seed in an EL0-private writable segment."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

compiler, source, output = sys.argv[1:]
source = Path(source).resolve()
size = source.stat().st_size
if size == 0 or size > 14 * 1024 * 1024 or size % 512:
    raise ValueError('RAM seed must be sector aligned and at most 14 MiB')
with tempfile.TemporaryDirectory() as temporary:
    assembly = Path(temporary) / 'ram.S'
    assembly.write_text('.section .data.ram_seed,"aw"\n.balign 4096\n'
                        '.global silt_ram_start, silt_ram_end\n'
                        'silt_ram_start:\n.incbin ' + json.dumps(str(source)) + '\n'
                        'silt_ram_end:\n.section .note.GNU-stack,"",%progbits\n')
    subprocess.run([compiler, '-c', str(assembly), '-o', output], check=True)
