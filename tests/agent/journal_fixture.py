"""Read both physical stores independently of the Agent under test."""
import json
import sqlite3
from contextlib import closing


def journal_tree(path, backend):
    if backend == 'sqlite':
        with closing(sqlite3.connect(path)) as db:
            records = [r for (r,) in db.execute('SELECT record FROM pangu_journal ORDER BY id')]
    else:
        records = path.read_text(encoding='utf-8').splitlines(keepends=True)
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
