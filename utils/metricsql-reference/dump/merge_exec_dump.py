#!/usr/bin/env python3
"""Merges exec_success.jsonl and exec_error.jsonl (written by exec_dump_test.go) into one sorted file."""
import json, os, sys

d, out = sys.argv[1], sys.argv[2]
succ = [json.loads(l) for l in open(os.path.join(d, 'exec_success.jsonl'))]
err = [json.loads(l) for l in open(os.path.join(d, 'exec_error.jsonl'))]
for r in succ:
    r['name'] = r['name'].replace('TestDumpExecSuccess/', 'TestExecSuccess/', 1)
succ.sort(key=lambda r: r['name'])
err.sort(key=lambda r: r['name'])
names = [r['name'] for r in succ + err]
assert len(names) == len(set(names)), 'duplicate case names'
keys = ['name', 'query', 'start', 'end', 'step']
with open(out, 'w') as f:
    for r in succ:
        f.write(json.dumps({**{k: r[k] for k in keys}, 'result': r['result']}, ensure_ascii=False) + '\n')
    for r in err:
        rec = {**{k: r[k] for k in keys}, 'error': r['error']}
        if 'error_first_point_only' in r:
            rec['error_first_point_only'] = r['error_first_point_only']
        f.write(json.dumps(rec, ensure_ascii=False) + '\n')
os.remove(os.path.join(d, 'exec_success.jsonl'))
os.remove(os.path.join(d, 'exec_error.jsonl'))
print(out, len(succ), 'success', len(err), 'error')
