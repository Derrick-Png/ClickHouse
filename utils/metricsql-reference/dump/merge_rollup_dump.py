#!/usr/bin/env python3
"""Merges rollup_func.jsonl and rollup_do.jsonl (written by rollup_dump_test.go) into rollup_cases.jsonl.
Cases are sorted by test name; several cases of one test keep their call order and get `index`."""
import json, os, sys

d, out = sys.argv[1], sys.argv[2]
recs = []
for fn in ['rollup_func.jsonl', 'rollup_do.jsonl']:
    recs += [json.loads(l) for l in open(os.path.join(d, fn))]
    os.remove(os.path.join(d, fn))
for r in recs:
    r['name'] = r['name'].replace('TestDump', 'Test', 1)
recs.sort(key=lambda r: r['name'])  # stable: keeps call order within a test
seen = {}
with open(out, 'w') as f:
    for r in recs:
        r['index'] = seen.get(r['name'], 0)
        seen[r['name']] = r['index'] + 1
        f.write(json.dumps(r, ensure_ascii=False) + '\n')
kinds = {}
for r in recs:
    kinds[r['kind']] = kinds.get(r['kind'], 0) + 1
print(out, len(recs), kinds)
