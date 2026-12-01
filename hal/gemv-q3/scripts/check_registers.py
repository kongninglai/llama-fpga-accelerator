#!/usr/bin/env python3
"""Check the exported HLS *_hw.h against the fixed driver ABI before deployment."""
import re
import sys
from pathlib import Path

expected = dict(PAGE_TABLE=0x10, ACTIVATION=0x20, OUTPUT=0x30, WEIGHT_OFFSET=0x40,
                START_BLOCK=0x50, NB=0x60, ROWS=0x70, STATUS=0x80,
                WEIGHT_MEMORY=0x90, WEIGHT_MEMORY_ODD=0xa0)
text = Path(sys.argv[1]).read_text()
failed = False
for name, address in expected.items():
    match = re.search(r'#define\s+\w+_ADDR_' + name + r'_DATA\s+(0x[0-9a-fA-F]+|\d+)\b', text)
    if not match or int(match[1], 0) != address:
        print(f'FAIL: {name} needs offset {address:#x}; got {match[1] if match else "missing"}')
        failed = True
if failed:
    sys.exit(1)
print('PASS: all control register offsets match q3_abi.h')
