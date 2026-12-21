#!/usr/bin/env python3
"""Captures the responses of a VictoriaMetrics cluster to the requests of an HTTP test corpus.

Starts `vmstorage`, `vminsert` and `vmselect` (built from v1.148.0-cluster with the result-changing 1.148.x fixes,
see README.md) in a temporary directory, writes the corpus samples through Prometheus remote write (the only import path
that keeps the exact bits of staleness markers), sends every request to `vmselect` and writes one JSON line per request
with the status, the content type and the body.

Usage: capture_http_references.py <bin_dir> <corpus.json> <out.jsonl> <stored.json> [--run-prefix "arch -x86_64"]

`stored.json` gets the samples as VictoriaMetrics stored them (`/api/v1/export`), with the exact bits of each value: the
tests insert these into ClickHouse, as samples archived from VictoriaMetrics would be. VictoriaMetrics stores values as
decimals, so they can differ from the corpus in the last digit.

The corpus is the output of `http_corpus.py`.
"""

import argparse
import json
import math
import os
import re
import shlex
import struct
import subprocess
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request


def varint(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def field_bytes(num, payload):
    return varint((num << 3) | 2) + varint(len(payload)) + payload


def sample_value(value):
    """A corpus value: a number, or a string with the hex bits of a float (for NaN payloads such as staleness markers)."""
    if isinstance(value, str):
        return struct.unpack("<d", struct.pack("<Q", int(value, 16)))[0], struct.pack("<Q", int(value, 16))
    return float(value), struct.pack("<d", float(value))


def write_request(series_list):
    """A Prometheus remote write `WriteRequest` protobuf."""
    out = bytearray()
    for series in series_list:
        ts = bytearray()
        for name, value in sorted(series["labels"].items()):
            ts += field_bytes(1, field_bytes(1, name.encode()) + field_bytes(2, value.encode()))
        for timestamp, value in series["samples"]:
            _, raw = sample_value(value)
            sample = varint((1 << 3) | 1) + raw + varint(2 << 3) + varint(timestamp & ((1 << 64) - 1))
            ts += field_bytes(2, sample)
        out += field_bytes(1, bytes(ts))
    return bytes(out)


def snappy_block(data):
    """Snappy block format with literals only, which every decoder accepts."""
    out = bytearray(varint(len(data)))
    pos = 0
    while pos < len(data):
        chunk = data[pos : pos + 65536]
        n = len(chunk) - 1
        if n < 60:
            out.append(n << 2)
        elif n < 256:
            out += bytes([60 << 2, n])
        else:
            out += bytes([61 << 2, n & 0xFF, n >> 8])
        out += chunk
        pos += len(chunk)
    return bytes(out)


def dedup_interval_ms(flags):
    """`-dedup.minScrapeInterval` of the given flags, in milliseconds; 0 if unset."""
    for flag in flags:
        m = re.fullmatch(r"-dedup\.minScrapeInterval=(\d+)(ms|s|m|h)", flag)
        if m:
            return int(m.group(1)) * {"ms": 1, "s": 1000, "m": 60000, "h": 3600000}[m.group(2)]
    return 0


def stored_sample_count(series_list, interval):
    """How many samples VictoriaMetrics keeps: no NaN but the staleness marker, and with `-dedup.minScrapeInterval` on
    `vmstorage` one sample per interval `(k * interval, (k + 1) * interval]` of each series (`DeduplicateSamples`)."""
    count = 0
    for series in series_list:
        timestamps = set()
        for timestamp, value in series["samples"]:
            number, raw = sample_value(value)
            if math.isnan(number) and raw != struct.pack("<Q", 0x7FF0000000000002):
                continue
            timestamps.add(-(-timestamp // interval) if interval else timestamp)
        count += len(timestamps)
    return count


def wait_ready(url, timeout=60):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with urllib.request.urlopen(url, timeout=2) as response:
                if response.status == 200:
                    return
        except (urllib.error.URLError, ConnectionError):
            pass
        time.sleep(0.2)
    raise RuntimeError(f"{url} is not ready")


def http(method, url, body=None, headers=None):
    request = urllib.request.Request(url, data=body, method=method, headers=headers or {})
    try:
        with urllib.request.urlopen(request, timeout=120) as response:
            return response.status, response.headers.get("Content-Type", ""), response.read()
    except urllib.error.HTTPError as e:
        return e.code, e.headers.get("Content-Type", ""), e.read()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("bin_dir")
    parser.add_argument("corpus")
    parser.add_argument("out")
    parser.add_argument("stored")
    parser.add_argument("--run-prefix", default="")
    args = parser.parse_args()

    corpus = json.load(open(args.corpus, encoding="utf-8"))
    prefix = shlex.split(args.run_prefix)
    env = dict(os.environ, TZ="UTC")

    with tempfile.TemporaryDirectory() as tmp:
        procs = []
        common = ["-loggerLevel=ERROR"]
        procs.append(subprocess.Popen(
            prefix + [os.path.join(args.bin_dir, "vmstorage"), f"-storageDataPath={tmp}/storage", "-retentionPeriod=100y",
                      "-httpListenAddr=127.0.0.1:18482", "-vminsertAddr=127.0.0.1:18400", "-vmselectAddr=127.0.0.1:18401"]
            + corpus.get("vmstorage_flags", []) + common, env=env))
        procs.append(subprocess.Popen(
            prefix + [os.path.join(args.bin_dir, "vminsert"), "-httpListenAddr=127.0.0.1:18480", "-storageNode=127.0.0.1:18400"]
            + common, env=env))
        procs.append(subprocess.Popen(
            prefix + [os.path.join(args.bin_dir, "vmselect"), "-httpListenAddr=127.0.0.1:18481", "-storageNode=127.0.0.1:18401",
                      f"-cacheDataPath={tmp}/cache"] + corpus.get("vmselect_flags", []) + common, env=env))
        try:
            for port in (18482, 18480, 18481):
                wait_ready(f"http://127.0.0.1:{port}/health")

            if corpus.get("series"):
                body = snappy_block(write_request(corpus["series"]))
                status, _, text = http("POST", "http://127.0.0.1:18480/insert/0/prometheus/api/v1/write", body,
                                       {"Content-Type": "application/x-protobuf", "Content-Encoding": "snappy"})
                if status != 204:
                    raise RuntimeError(f"remote write failed: {status} {text}")
                # Wait until vminsert has passed the rows on, then make them searchable.
                time.sleep(2)
                http("GET", "http://127.0.0.1:18482/internal/force_flush")
                # `reduce_mem_usage=1` exports the samples as stored, as samples archived from VictoriaMetrics are exported.
                expected = stored_sample_count(corpus["series"], dedup_interval_ms(corpus.get("vmstorage_flags", [])))
                for _ in range(100):
                    _, _, text = http("GET", "http://127.0.0.1:18481/select/0/prometheus/api/v1/export?match[]={__name__!=%22%22}&start=0&reduce_mem_usage=1")
                    got = sum(len(json.loads(line)["values"]) for line in text.decode().splitlines() if line)
                    if got == expected:
                        break
                    time.sleep(0.2)
                else:
                    raise RuntimeError(f"vmselect returned {got} of {expected} samples")
                stored = []
                for line in text.decode().splitlines():
                    if not line:
                        continue
                    item = json.loads(line)
                    # `null` is the staleness marker, the only NaN VictoriaMetrics stores.
                    bits = ["7ff0000000000002" if v is None else "%016x" % struct.unpack("<Q", struct.pack("<d", v))[0] for v in item["values"]]
                    stored.append({"labels": item["metric"], "samples": [[t, b] for t, b in zip(item["timestamps"], bits)]})
                stored.sort(key=lambda s: sorted(s["labels"].items()))
                with open(args.stored, "w", encoding="utf-8") as f:
                    json.dump(stored, f)

            with open(args.out, "w", encoding="utf-8") as out:
                for request in corpus["requests"]:
                    url = "http://127.0.0.1:18481/select/0/prometheus/api/v1/" + request["path"] + "?" + urllib.parse.urlencode(request["params"])
                    status, content_type, body = http("GET", url)
                    out.write(json.dumps({
                        "name": request["name"],
                        "path": request["path"],
                        "params": request["params"],
                        "status": status,
                        "content_type": content_type,
                        "body": body.decode("utf-8", errors="surrogateescape"),
                    }, ensure_ascii=False) + "\n")
        finally:
            for proc in procs:
                proc.terminate()
            for proc in procs:
                proc.wait()


if __name__ == "__main__":
    main()
