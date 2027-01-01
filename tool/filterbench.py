# The author disclaims copyright to this source code.  In place of
# a legal notice, here is a blessing:
#
#    May you do good and not evil.
#    May you find forgiveness for yourself and forgive others.
#    May you share freely, never taking more than you give.
#
"""Measure a single filtered aggregate against groups of up to eight."""
import argparse
import csv
import itertools
import json
import os
from pathlib import Path
import statistics
import time

from scanlimits import DB, ENGINES

SIZES = (8, 9, 16, 17, 32)
MODES = ("single", "split")


def queries(n, mode):
    step = 3000 if n <= 9 else 32768//(n+1)
    fields = [f"sum(y) FILTER(WHERE x<{i*step})" for i in range(1, n+1)]
    width = n if mode == "single" else 8
    return ["SELECT " + ",".join(fields[i:i+width]) + " FROM t"
            for i in range(0, n, width)]


def run(args, raw):
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})
    dbs = {e: DB(getattr(args, e), e != "stock") for e in ENGINES}
    orders = list(itertools.permutations(ENGINES))
    with raw.open("x", newline="") as f:
        w = csv.writer(f)
        w.writerow("filters round engine mode order call ns results".split())
        for i in range(args.rounds):
            for j, n in enumerate(SIZES):
                for k, e in enumerate(orders[(i+j) % 6]):
                    db = dbs[e]
                    # Reverse each engine's order on the next cycle of
                    # permutations, including the identical SQL control.
                    order = 1 if (i//6 + i + j + k) % 2 == 0 else -1
                    for pos, mode in enumerate(MODES[::order]):
                        batch = queries(n, mode)
                        db.execute("PRAGMA shrink_memory; BEGIN")
                        db.execute("SELECT sum(x+y) FROM t")
                        for call in range(5):
                            start = time.perf_counter_ns()
                            values = []
                            for sql in batch:
                                values.extend(db.execute(sql)[1])
                            ns = time.perf_counter_ns() - start
                            w.writerow([n, i, e, mode, pos, call, ns, json.dumps(values)])
                        db.execute("ROLLBACK")
            f.flush()
    for db in dbs.values():
        db.close()


def report(raw, dest):
    data = {}
    answers = {}
    position = {}
    with raw.open() as f:
        for row in csv.DictReader(f):
            n, i, k = (int(row[c]) for c in ("filters", "round", "call"))
            key = n, i, k, row["engine"], row["mode"]
            values = json.loads(row["results"])
            if key in data or len(values) != n or int(row["ns"]) <= 0:
                raise ValueError(key)
            if answers.setdefault(n, values) != values:
                raise ValueError(("different aggregate results", key))
            data[key] = int(row["ns"])
            if k == 0:
                position[n, i, row["engine"], row["mode"]] = int(row["order"])
    rounds, extra = divmod(len(data), len(SIZES)*5*len(ENGINES)*len(MODES))
    if not rounds or extra:
        raise ValueError("incomplete run")
    with dest.open("w", newline="") as f:
        w = csv.writer(f)
        w.writerow("filters engine phase single_ms split_ms speedup split_wins rounds".split())
        for n, e in itertools.product(SIZES, ENGINES):
            if rounds % 12 == 0:
                for m in MODES:
                    first = sum(position[n, i, e, m] == 0 for i in range(rounds))
                    if first * 2 != rounds:
                        raise ValueError("unbalanced strategy order")
            for phase, calls in (("first", [0]), ("repeat", range(1, 5))):
                a, b = [[sum(data[n, i, k, e, m] for k in calls)/len(calls)
                         for i in range(rounds)] for m in MODES]
                x, y = statistics.median(a), statistics.median(b)
                w.writerow([n, e, phase, x/1e6, y/1e6, round(x/y, 3),
                            sum(v < u for u, v in zip(a, b)), rounds])
    print(f"{len(data)} ordered result vectors matched across both strategies")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for e in ENGINES:
        parser.add_argument("--"+e, type=Path, help=e+" shared library")
    parser.add_argument("--rounds", type=int, default=24)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--report", action="store_true")
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    raw = args.directory/"filter-raw.csv"
    if not args.report:
        if not all(getattr(args, e) for e in ENGINES) or args.rounds < 1:
            parser.error("provide three libraries and a positive round count")
        args.directory.mkdir(parents=True, exist_ok=True)
        run(args, raw)
    report(raw, args.directory/"filter.csv")
