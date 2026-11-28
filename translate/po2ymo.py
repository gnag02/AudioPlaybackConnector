#!/usr/bin/env python
import re
import sys

FNV1_32_INIT = 0x811c9dc5
FNV_32_PRIME = 0x01000193

def fnv1a_32(data, hval=FNV1_32_INIT):
    for byte in data:
        hval ^= byte
        hval = (hval * FNV_32_PRIME) & 0xffffffff
    return hval

_ESCAPES = {
    'n': '\n',
    't': '\t',
    'r': '\r',
    '\\': '\\',
    '"': '"',
    'a': '\a',
    'b': '\b',
    'f': '\f',
    'v': '\v',
}

def _unescape(value):
    out = []
    i = 0
    while i < len(value):
        if value[i] == '\\' and i + 1 < len(value):
            nxt = value[i + 1]
            if nxt in _ESCAPES:
                out.append(_ESCAPES[nxt])
                i += 2
                continue
        out.append(value[i])
        i += 1
    return ''.join(out)

def _unquote(block):
    parts = re.findall(r'"(?:\\.|[^"\\])*"', block)
    return _unescape(''.join(part[1:-1] for part in parts))

def _parse_po(text):
    # Only non-empty msgid/msgstr pairs. The header entry has an empty msgid.
    pattern = re.compile(
        r'msgid\s+((?:"(?:\\.|[^"\\])*"\s*)+)\s*msgstr\s+((?:"(?:\\.|[^"\\])*"\s*)+)',
        re.M,
    )
    for source_block, target_block in pattern.findall(text):
        source = _unquote(source_block)
        target = _unquote(target_block)
        if source and target:
            yield source, target

def po2ymo(infile, outfile, includefuzzy=False, encoding='utf-16le'):
    del includefuzzy  # These catalogs have no fuzzy entries.
    text = infile.read().decode('utf-8')

    units = {}
    for source, target in _parse_po(text):
        digest = fnv1a_32(source.encode(encoding))
        units[digest] = target.encode(encoding) + bytes(2)

    byteorder='little'
    outfile.write(len(units).to_bytes(2, byteorder)) # len

    offset = 2 + len(units) * (4 + 2)
    for hash, data in units.items():
        outfile.write(hash.to_bytes(4, byteorder))
        outfile.write(offset.to_bytes(2, byteorder))
        offset += len(data)

    for data in units.values():
        outfile.write(data)

if __name__ == '__main__':
    if len(sys.argv) != 3:
        print("uasge: po2ymo.py <infile> <outfile>")
        sys.exit()
    infile = open(sys.argv[1], 'rb')
    outfile = open(sys.argv[2], 'wb')
    po2ymo(infile, outfile)
