"""Write quests_list.txt: every quest of a plugin with its form ID, name and stages.

Read-only parser of the TES4 file format (Oblivion.esm / .esp). Use the IDs for
client\\send_quest.py tests and for [Quests] Exclude= in OblivionLAN.ini.

Usage: py -3 tools\\list_quests.py "C:\\GOG Games\\Oblivion\\Data\\Oblivion.esm" [mod index]
The mod index is the plugin's position in the load order (Oblivion.esm = 00).
"""
import struct
import sys
import zlib


def iter_records(data, start, end):
    pos = start
    while pos + 20 <= end:
        rtype = data[pos:pos + 4]
        size, = struct.unpack_from('<I', data, pos + 4)
        if rtype == b'GRUP':
            yield from iter_records(data, pos + 20, pos + size)
            pos += size
            continue
        flags, form_id = struct.unpack_from('<II', data, pos + 8)
        body = data[pos + 20:pos + 20 + size]
        if flags & 0x00040000:  # compressed record
            body = zlib.decompress(body[4:])
        yield rtype, form_id, body
        pos += 20 + size


def subrecords(body):
    pos = 0
    while pos + 6 <= len(body):
        stype = body[pos:pos + 4]
        size, = struct.unpack_from('<H', body, pos + 4)
        yield stype, body[pos + 6:pos + 6 + size]
        pos += 6 + size


def cstr(raw):
    return raw.split(b'\0', 1)[0].decode('cp1252', 'replace')


def parse_quest(body):
    edid, name, stages = '', '', []
    for stype, raw in subrecords(body):
        if stype == b'EDID':
            edid = cstr(raw)
        elif stype == b'FULL':
            name = cstr(raw)
        elif stype == b'INDX' and len(raw) >= 2:
            stages.append(struct.unpack_from('<H', raw)[0])
    return edid, name, stages


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else r'C:\GOG Games\Oblivion\Data\Oblivion.esm'
    mod_index = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0
    with open(path, 'rb') as f:
        data = f.read()
    header_size, = struct.unpack_from('<I', data, 4)
    rows = []
    for rtype, form_id, body in iter_records(data, 20 + header_size, len(data)):
        if rtype != b'QUST':
            continue
        edid, name, stages = parse_quest(body)
        game_id = (mod_index << 24) | (form_id & 0x00FFFFFF)
        rows.append((edid.lower(), f'{game_id:08X}  {edid:<28} {name:<40} stages: {" ".join(map(str, stages))}'))
    rows.sort()
    out = 'quests_list.txt'
    with open(out, 'w', encoding='utf-8') as f:
        f.write(f'# {len(rows)} quests from {path}\n# form ID   editor ID                    name                                     stages\n')
        f.writelines(r[1] + '\n' for r in rows)
    print(f'{len(rows)} quests written to {out}')


if __name__ == '__main__':
    main()
