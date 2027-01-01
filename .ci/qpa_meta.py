#!/usr/bin/env python3
"""The Qt platform plugin's metadata (guest/src/qportux.cpp) as Qt 5.6 reads it: "QTMETADATA  "
and the plugin's JSON in Qt 5's binary JSON ("qbjs", qjson_p.h), as moc of that Qt would write
it. Qt 5.15's moc, the one CI has, writes another format, so the bytes are made here.

    qpa_meta.py <out.h> <IID> <className> <key>...
"""
import struct, sys

ALIGN = lambda n: (n + 3) & ~3
T_BOOL, T_DOUBLE, T_STRING, T_ARRAY, T_OBJECT = 1, 2, 3, 4, 5


def value(typ, latin_or_int, latin_key, v):
    return typ | (latin_or_int << 3) | (latin_key << 4) | ((v & 0x7ffffff) << 5)


def latin(s):
    b = s.encode('latin1')
    d = struct.pack('<H', len(b)) + b
    return d + b'\0' * (ALIGN(len(d)) - len(d))


def encode(obj):
    """a Base (object or array) with its table at the end; offsets are from its start"""
    is_obj = isinstance(obj, dict)
    items = list(obj.items()) if is_obj else list(enumerate(obj))   # moc's order; the table is sorted
    body = bytearray()      # after the 12-byte header
    table = []
    for k, v in items:
        start = 12 + len(body)
        key = latin(k) if is_obj else b''
        entry_len = (4 + len(key)) if is_obj else 0
        data_off = start + entry_len
        lk = int(is_obj)
        if isinstance(v, bool):
            val, data = value(T_BOOL, 0, lk, int(v)), b''
        elif isinstance(v, int):
            val, data = value(T_DOUBLE, 1, lk, v), b''
        elif isinstance(v, str):
            val, data = value(T_STRING, 1, lk, data_off), latin(v)
        else:
            sub = encode(v)
            val, data = value(T_OBJECT if isinstance(v, dict) else T_ARRAY, 0, lk, data_off), sub
        if is_obj:
            body += struct.pack('<I', val) + key + data
            table.append((k, start))
        else:
            body += data
            table.append(val)
    if is_obj:
        table = [o for _, o in sorted(table)]
    table_off = 12 + len(body)
    size = table_off + 4 * len(table)
    hdr = struct.pack('<III', size, (1 if is_obj else 0) | (len(table) << 1), table_off)
    return hdr + bytes(body) + struct.pack('<%dI' % len(table), *table)


out, iid, cls, keys = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
ver = int(__import__('os').environ.get('QPA_META_VERSION', '0x050600'), 0)
meta = {
    'IID': iid,
    'className': cls,
    'version': ver,   # Qt takes a plugin of its own major version and no later minor one
    'debug': False,
    'MetaData': {'Keys': keys},
}
blob = b'QTMETADATA  ' + b'qbjs' + struct.pack('<I', 1) + encode(meta)
with open(out, 'w') as f:
    # in the section where Qt looks for it before it loads the plugin (moc's QT_PLUGIN_METADATA_SECTION)
    f.write('/* made by .ci/qpa_meta.py */\n__attribute__((section(".qtmetadata"), used))\n'
            'static const unsigned char qt_pluginMetaData[] = {\n')
    for i in range(0, len(blob), 16):
        f.write('    ' + ', '.join('0x%02x' % c for c in blob[i:i + 16]) + ',\n')
    f.write('};\n')
