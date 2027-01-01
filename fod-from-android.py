#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Take the FOD values of a phone with a P9412 from its own Android device tree

  fod-from-android.py dtbo.img            an image of the partition dtbo, from the phone or from the factory image
  fod-from-android.py vendor_boot.img     or any other file that has device trees in it
  fod-from-android.py /proc/device-tree   on the phone, while Android runs

It prints the properties for the device tree of Linux. The values depend on the coil and the housing: use only those of
your own model. If the file has several models with other values, it prints all of them with their names.
"""
import os
import struct
import sys

CHIP = b'idt,p9412'
NAMES = {'fod': 'idt,fod-bpp', 'fod_epp': 'idt,fod-epp', 'google,q_value': 'idt,q-factor'}


def nodes(tree):
    """The nodes of one device tree: (path, {property: value})"""
    pos, strings = struct.unpack_from('>II', tree, 8)
    path, open_nodes = [], []
    while True:
        token, = struct.unpack_from('>I', tree, pos)
        pos += 4
        if token == 1:
            end = tree.index(b'\0', pos)
            path.append(tree[pos:end].decode('ascii', 'replace'))
            open_nodes.append({})
            pos = end + 4 & ~3
        elif token == 2:
            yield '/'.join(path), open_nodes.pop()
            path.pop()
        elif token == 3:
            size, name = struct.unpack_from('>II', tree, pos)
            name = tree[strings + name:tree.index(b'\0', strings + name)].decode('ascii', 'replace')
            open_nodes[-1][name] = tree[pos + 8:pos + 8 + size]
            pos += 8 + size + 3 & ~3
        elif token == 9:
            return
        elif token != 4:
            raise ValueError('not a device tree')


def trees(data):
    """All device trees in a file, whatever is around them"""
    pos = 0
    while (pos := data.find(b'\xd0\x0d\xfe\xed', pos)) >= 0:
        size = struct.unpack_from('>I', data, pos + 4)[0] if pos + 8 <= len(data) else 0
        if 40 < size <= len(data) - pos:
            yield data[pos:pos + size]
        pos += 4


def values(props):
    """The properties for Linux, or None if this is not the charger or something is strange"""
    if CHIP not in props.get('compatible', b'').split(b'\0'):
        return None
    found = {NAMES[k]: v for k, v in props.items() if k in NAMES}
    if 'idt,q-factor' in found:
        q = int.from_bytes(found['idt,q-factor'], 'big')
        if not 0 < q < 256:
            return None
        found['idt,q-factor'] = bytes((q,))
    good = all(len(v) == (1 if k == 'idt,q-factor' else 16) and any(v) for k, v in found.items())
    return found if good and 'idt,fod-bpp' in found else None


def from_folder(top):
    for folder, _, files in os.walk(top):
        if 'compatible' in files:
            props = {}
            for name in ('compatible', *NAMES):
                if name in files:
                    with open(os.path.join(folder, name), 'rb') as f:
                        props[name] = f.read()
            if values(props):
                with open(os.path.join(top, 'model'), 'rb') as f:
                    yield f.read(), values(props)


def from_file(path):
    with open(path, 'rb') as f:
        data = f.read()
    for tree in trees(data):
        model, found, loose = b'', [], {}
        try:
            for where, props in nodes(tree):
                model = props.get('model', model) if where.count('/') == 0 else model
                found += [values(props)] if values(props) else []
        except (ValueError, struct.error, IndexError):
            continue
        for v in found:
            yield model, v


def main():
    if len(sys.argv) != 2 or sys.argv[1].startswith('-'):
        sys.exit(__doc__.strip())
    sets = {}
    for model, found in from_folder(sys.argv[1]) if os.path.isdir(sys.argv[1]) else from_file(sys.argv[1]):
        sets.setdefault(tuple(sorted(found.items())), set()).add(model.rstrip(b'\0').decode('ascii', 'replace') or 'no name')
    if not sets:
        sys.exit('no FOD values of a P9412 in there. The partition may be empty, then take it from the factory image')
    if len(sets) > 1:
        print('/* More than one set. Take only the one of your model */')
    for found, models in sets.items():
        print(f'/* {", ".join(sorted(models))} */\n&wireless_charger {{')
        for name, value in found:
            print(f'\t{name} = /bits/ 8 <{" ".join(f"{b:#04x}" for b in value)}>;')
        print('\tstatus = "okay";\n};')


if __name__ == '__main__':
    main()
