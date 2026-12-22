#!/usr/bin/env python3
"""Exercise split dump input and file indexes beyond the old four-bit map."""
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

TOOL = Path(__file__).resolve().parents[1] / 'tools/nand-ftl-scan.py'
PAGE, CHUNK = 16448, 4112


def run():
    with TemporaryDirectory() as tmp:
        root = Path(tmp)
        segments = []
        for bus in range(2):
            for cau in range(4):
                for first in (0, 500, 1000):
                    fi = len(segments)
                    directory = root / ('drive' + str(fi % 3))
                    directory.mkdir(exist_ok=True)
                    name = f'bus{bus}-cau{cau}.b{first}.bin'
                    path = directory / name
                    page = bytearray([fi] * PAGE)
                    meta = bytearray(16)
                    meta[0] = 1
                    meta[2:8] = (1000 if fi == 22 else fi).to_bytes(6, 'little')
                    meta[8:12] = (0).to_bytes(4, 'little')
                    page[1024:1040] = meta
                    path.write_bytes(page)
                    status = path.with_name(name + '.st')
                    status.write_bytes(bytes([0x49 if fi == 22 else 0x40]))
                    segments.append({'data': str(path), 'status': str(status)})
        manifest = root / 'manifest.json'
        manifest.write_text(json.dumps({'segments': segments}))
        mapfile = root / 'map.bin'
        subprocess.run([sys.executable, str(TOOL), 'scan', str(manifest), str(mapfile),
                        str(8 * 4096)], check=True, capture_output=True)
        output = subprocess.check_output([sys.executable, str(TOOL), 'read',
                                          str(manifest), str(mapfile), '0'])
        assert output == bytes([23]) * 4096
        assert mapfile.read_bytes()[:8] == b'FTLMAP2\0'
        assert mapfile.stat().st_size == 32 + 8 * 16
    print('split NAND FTL scan: PASS')


if __name__ == '__main__':
    run()
