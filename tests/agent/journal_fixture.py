"""Read both physical stores independently of the Agent under test."""
import json
import sqlite3
from contextlib import closing


def xxh64(data):
    mask = (1 << 64) - 1
    p1 = 11400714785074694791
    p2 = 14029467366897019727
    p3 = 1609587929392839161
    p4 = 9650029242287828579
    p5 = 2870177450012600261
    def rol(value, bits):
        return ((value << bits) | (value >> (64 - bits))) & mask
    def round64(acc, value):
        return rol((acc + value * p2) & mask, 31) * p1 & mask
    def merge(acc, value):
        return ((acc ^ round64(0, value)) * p1 + p4) & mask
    count = len(data)
    pos = 0
    if count >= 32:
        lanes = [(p1 + p2) & mask, p2, 0, (-p1) & mask]
        while pos + 32 <= count:
            for lane in range(4):
                lanes[lane] = round64(lanes[lane], int.from_bytes(data[pos + 8*lane:pos + 8*lane + 8], 'little'))
            pos += 32
        value = (rol(lanes[0], 1) + rol(lanes[1], 7) + rol(lanes[2], 12) + rol(lanes[3], 18)) & mask
        for lane in lanes:
            value = merge(value, lane)
    else:
        value = p5
    value = (value + count) & mask
    while pos + 8 <= count:
        value ^= round64(0, int.from_bytes(data[pos:pos + 8], 'little'))
        value = (rol(value, 27) * p1 + p4) & mask
        pos += 8
    if pos + 4 <= count:
        value ^= int.from_bytes(data[pos:pos + 4], 'little') * p1 & mask
        value = (rol(value, 23) * p2 + p3) & mask
        pos += 4
    while pos < count:
        value ^= data[pos] * p5 & mask
        value = rol(value, 11) * p1 & mask
        pos += 1
    value ^= value >> 33
    value = value * p2 & mask
    value ^= value >> 29
    value = value * p3 & mask
    return value ^ (value >> 32)


def write_framed_records(path, records):
    payloads = [r.encode('utf-8') if isinstance(r, str) else r for r in records]
    out = bytearray()
    last_hash = 0
    for payload in payloads:
        assert payload.endswith(b'\n') and payload.count(b'\n') == 1
        last_hash = xxh64(payload)
        out += f'#PGJ3 {len(payload):016x} {last_hash:016x}\n'.encode('ascii')
        out += payload
        out += b'#PGCOMMIT\n'
        out += b'\0' * ((512 - len(out) % 512) % 512)
    path.with_name(path.name + '.journal').write_bytes(out)
    sequence = len(payloads)
    slot = bytearray(128)
    slot[:8] = b'PGJ3SLT1'
    slot[8:16] = sequence.to_bytes(8, 'little')
    slot[16:24] = len(out).to_bytes(8, 'little')
    slot[24:32] = last_hash.to_bytes(8, 'little')
    slot[32:40] = xxh64(bytes(slot[:32])).to_bytes(8, 'little')
    manifest = bytearray(256)
    start = (sequence & 1) * 128
    manifest[start:start + 128] = slot
    path.write_bytes(manifest)


def frame_end(pos, length):
    raw = pos + 50 + length
    return raw + ((512 - raw % 512) % 512)


def framed_records(path):
    data = path.with_name(path.name + '.journal').read_bytes()
    records = []
    pos = 0
    while pos < len(data):
        head = data[pos:pos + 40]
        assert len(head) == 40 and head.startswith(b'#PGJ3 ') and head.endswith(b'\n')
        fields = head[:-1].split(b' ')
        assert len(fields) == 3
        length = int(fields[1], 16)
        payload = data[pos + 40:pos + 40 + length]
        tail = data[pos + 40 + length:pos + 50 + length]
        end = frame_end(pos, length)
        padding = data[pos + 50 + length:end]
        assert len(payload) == length and tail == b'#PGCOMMIT\n'
        assert len(padding) == end - (pos + 50 + length) and not padding.strip(b'\0')
        records.append(payload.decode('utf-8'))
        pos = end
    assert pos == len(data)
    return records


def journal_tree(path, backend):
    if backend == 'sqlite':
        with closing(sqlite3.connect(path)) as db:
            records = [r for (r,) in db.execute('SELECT record FROM pangu_journal ORDER BY id')]
    else:
        records = framed_records(path)
    assert records
    nodes = []
    inherited = {'documents': {}, 'approval_events': []}
    for index, line in enumerate(records):
        assert line.endswith('\n') and line.count('\n') == 1
        row = json.loads(line)
        assert row['format'] == 'pangu.session' and row['version'] == 2
        assert 'messages' not in row and 'checkpoint' not in row
        assert row['seq'] == index and row['base'] == len(nodes)
        tree = row['tree']
        if 'edited' in tree:
            nodes[tree['edited']-1]['label'] = tree['label']
        nodes.extend(tree['nodes'])
        assert 0 <= tree['leaf'] <= len(nodes)
        for key in inherited:
            if row.get(key) is not None:
                inherited[key] = row[key]
    row.update(inherited)
    tree['nodes'] = nodes
    return row


def linear_history(path, backend):
    row = journal_tree(path, backend)
    nodes = row['tree']['nodes']
    assert row['tree']['leaf'] == len(nodes)
    assert all(n['kind'] == 0 and n['parent'] == i for i, n in enumerate(nodes))
    row['messages'] = [n['message'] for n in nodes]
    return row
