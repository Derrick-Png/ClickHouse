#!/usr/bin/env python3
"""Turns pure_<base>.jsonl (closure arguments of exact-compare tests) and pure_<base>_actual.jsonl (actual outputs
of tolerance-compare helpers) into <base>_cases.jsonl, sorted by test name with an `index` per test."""
import json, os, sys

d = sys.argv[1]
SKIP = ('TestGetSumInstantValues',)  # the instant-query cache shortcut, which the port does not have
for base in ['transform', 'aggr', 'aggr_incremental', 'eval']:
    recs = []
    for suffix, kind in [('', 'args'), ('_actual', 'actual')]:
        p = os.path.join(d, 'pure_%s%s.jsonl' % (base, suffix))
        if os.path.exists(p):
            for l in open(p):
                r = json.loads(l)
                r['name'] = r['name'].replace('TestDump', 'Test', 1)
                r['kind'] = kind
                recs.append(r)
            os.remove(p)
    recs = [r for r in recs if not r['name'].startswith(SKIP)]
    recs.sort(key=lambda r: (r['kind'], r['name']))
    seen = {}
    out = os.path.join(d, '%s_cases.jsonl' % base)
    with open(out, 'w') as f:
        for r in recs:
            k = (r['kind'], r['name'])
            r['index'] = seen.get(k, 0)
            seen[k] = r['index'] + 1
            f.write(json.dumps(r, ensure_ascii=False) + '\n')
    print(out, len(recs))
