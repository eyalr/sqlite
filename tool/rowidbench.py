# The author disclaims copyright to this source code.  In place of
# a legal notice, here is a blessing:
#
#    May you do good and not evil.
#    May you find forgiveness for yourself and forgive others.
#    May you share freely, never taking more than you give.
#
"""Run separately linked rowidbench drivers, interleaving whole transactions."""
import argparse
import csv
import itertools
import os
from pathlib import Path
import random
import statistics
import subprocess

CASES = """
dense negative seam step17 step257 aliases holes jitter curve skew bands
miss mixed tiny large variable hot edges forward reverse alternate collide
pairs without write write17 write_skew write_jitter in1 in3 in17 in31
""".split()
ENGINES = ("stock", "prior", "off", "current")
COLUMNS = "pass operations ns hits steps changes digest seeks roots varints sketches".split()


def require(ok, detail):
    if not ok:
        raise ValueError(detail)


def collect(args, path):
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})
    engines = [(args.stock, "stock"), (args.prior, "on"),
               (args.current, "off"), (args.current, "on")]
    orders = list(itertools.permutations(range(len(engines))))
    rng = random.Random(25)
    with path.open("x", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["case", "seed", "engine", *COLUMNS])
        for i in range(args.rounds):
            if i % len(orders) == 0:
                rng.shuffle(orders)
            for name in CASES[i % len(CASES):] + CASES[:i % len(CASES)]:
                for k in orders[(i + CASES.index(name)) % len(orders)]:
                    exe, mode = engines[k]
                    cmd = [exe, name, str(i), mode]
                    lines = subprocess.check_output(cmd, text=True).splitlines()
                    require(len(lines) == 2, cmd)
                    for line in lines:
                        writer.writerow([name, i, ENGINES[k], *line.split(",")])
            f.flush()
            print(f"Round {i+1}/{args.rounds}", flush=True)


def report(path, out):
    data = {}
    with path.open() as f:
        for row in csv.DictReader(f):
            key = (row["case"], int(row["pass"]), int(row["seed"]), row["engine"])
            require(key not in data and None not in row, key)
            data[key] = [int(row[c]) for c in COLUMNS]
    rounds, extra = divmod(len(data), 2 * len(CASES) * len(ENGINES))
    require(rounds > 0 and not extra, "incomplete run")
    with out.open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(["case", "pass", "operations",
                         *(e+"_ms" for e in ENGINES),
                         "saved_prior_pct", "saved_stock_pct", "saved_off_pct",
                         "wins_prior", "rounds", "p25_pct", "p75_pct"])
        for name, phase in itertools.product(CASES, (1, 2)):
            times = [[] for _ in ENGINES]
            for i in range(rounds):
                rows = [data[name, phase, i, e] for e in ENGINES]
                # The VM can do different work across builds. The SQL
                # results, number of operations and change count must agree.
                require(len({(r[1], r[5], r[6]) for r in rows}) == 1, (name, i))
                for t, row in zip(times, rows):
                    require(row[2] > 0, row)
                    t.append(row[2])
            med = [statistics.median(t) for t in times]
            pct = [100*(1-med[3]/med[k]) for k in (1, 0, 2)]
            pairs = [100*(1-b/a) for a, b in zip(times[1], times[3])]
            q = statistics.quantiles(pairs, n=4, method="inclusive") if rounds>1 else pairs*3
            writer.writerow([name, phase, rows[0][1], *(x/1e6 for x in med),
                             *(round(x, 3) for x in pct), sum(x>0 for x in pairs),
                             rounds, round(q[0], 2), round(q[2], 2)])
    print(f"{len(data)} transactions checked, {len(CASES)} cases, {rounds} rounds")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for label in ("stock", "prior", "current"):
        parser.add_argument("--"+label, help="path to the "+label+" driver")
    parser.add_argument("--rounds", type=int, default=24)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--report", action="store_true", help="replay existing CSV")
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    raw = args.directory / "rowid-raw.csv"
    if not args.report:
        if not all((args.stock, args.prior, args.current)) or args.rounds < 1:
            parser.error("provide three drivers and a positive round count")
        args.directory.mkdir(parents=True, exist_ok=True)
        collect(args, raw)
    report(raw, args.directory / "rowid.csv")
