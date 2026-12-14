"""Check the downloadable packages against their standalone images."""
import hashlib
import json
import struct
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[2]
for name in sys.argv[1:] or ['esp32']:
    build = root / '.pio/build' / name
    for kind, images in [('update', ['firmware', 'thermostat-ui']), ('recovery', ['littlefs'])]:
        raw = (build / (kind + '.aura')).read_bytes()
        magic, size = struct.unpack_from('<8sI', raw)
        assert magic == b'AURAOTA1' and size <= 4096
        manifest = json.loads(raw[12:12+size])
        assert manifest['type'] == kind
        assert manifest['profile'] == {'esp32':'esp32dev', 'esp32-c3':'esp32-c3-devkitm-1'}[name]
        pos = 12 + size
        for image in images:
            data = (build / (image + '.bin')).read_bytes()
            assert raw[pos:pos+len(data)] == data
            assert manifest[image]['size'] == len(data)
            assert manifest[image]['sha256'] == hashlib.sha256(data).hexdigest()
            if image == 'firmware':
                assert data[328:332] == b'THV1' and data[332:348].split(b'\0')[0]
                assert hashlib.sha256(data[:-32]).digest() == data[-32:]
            pos += len(data)
        assert pos == len(raw)
        print(name, kind, 'ok')
