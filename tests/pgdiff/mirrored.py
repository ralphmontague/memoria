#!/usr/bin/env python3
"""The inputs of the regression tests on a leader and its follower (docs/replication-ddl-design.md, section 9).

mirrored.py MSQL MODE SHARD/SHARDS

Each file of inputs/ is run by msql on an OLTP store with MEMORIA_SQL_MIRROR=MODE (1 or swap): a
second database follows the first by its commands, and the process ends where the two differ. What
the files print is pgdiff's to check. A build without assertions has no mirror: the files are run,
and nothing is compared.
"""
import os
import pathlib
import subprocess
import sys
import tempfile


def main():
    msql, mode, part = sys.argv[1:4]
    shard, shards = map(int, part.split("/"))
    files = sorted((pathlib.Path(__file__).resolve().parent / "inputs").glob("*.sql"))[shard::shards]
    failures = 0
    for f in files:
        with tempfile.TemporaryDirectory(prefix="mirrored-") as d:
            env = dict(os.environ, MEMORIA_SQL_STORE="oltp", MEMORIA_SQL_MIRROR=mode, TMPDIR=d)
            try:
                r = subprocess.run([os.path.abspath(msql), "-f", str(f)], env=env, cwd=d, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                   stderr=subprocess.PIPE, timeout=300)
                code, err = r.returncode, r.stderr
            except subprocess.TimeoutExpired as x:
                code, err = "no end in %d s" % x.timeout, x.stderr or b""
        # An SQL error is a part of the file and is not the process's end.
        if code != 0:
            failures += 1
            print("FAILED: %s: %s\n%s" % (f.name, code, err[-4000:].decode("utf8", "replace")), flush=True)
    print("%d files, %d failures" % (len(files), failures))
    sys.exit(1 if failures or not files else 0)


main()
