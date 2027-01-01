# The author disclaims copyright to this source code.  In place of
# a legal notice, here is a blessing:
#
#    May you do good and not evil.
#    May you find forgiveness for yourself and forgive others.
#    May you share freely, never taking more than you give.
#
"""Time ordered SQL grouping across key populations, spacing and skew."""
import argparse
import csv
import hashlib
import itertools
import os
from pathlib import Path

from scanlimits import DB, ENGINES, report

# Keep payloads and the physical column positions fixed throughout.
COUNTS = (1, 2, 8, 16, 31, 32, 33, 63, 64, 65, 128, 129, 257, 1024, 4096, 32768)
CASES = {f"groups{n}": (f"shuffled%{n}", "k", "sum(v)") for n in COUNTS}
CASES.update({
    "late33": ("edge", "k", "sum(v)"),
    "sparse2": ("CASE x%2 WHEN 0 THEN -2147483648 ELSE 2147483647 END",
                "k", "sum(v)"),
    "stride257": ("(shuffled%257-128)*1048576", "k", "sum(v)"),
    "collisions": ("(SELECT k FROM c WHERE id=t.shuffled%512)", "k", "sum(v)"),
    "skew": ("CASE WHEN x%128=0 THEN x ELSE 0 END", "k", "sum(v)"),
    "signed_mod": ("shuffled-16384", "k%257", "sum(k)"),
    "count": ("shuffled%257", "k", "count(*)"),
    "late_text": ("late", "k", "sum(v)"),
})


def collision_keys():
    # All 512 keys start in slot zero throughout growth in V27.
    result = []
    k = 0
    while len(result) < 512:
        h = (k * 0x9e3779b9) & 0xffffffff
        if h >> 22 == 0:
            result.append(f"({len(result)},{k})")
        k += 1
    return ",".join(result)


def run(args, path):
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})
    dbs = {e: DB(getattr(args, e), e != "stock") for e in ENGINES}
    keys = collision_keys()
    for db in dbs.values():
        db.execute("CREATE TABLE c(id INTEGER PRIMARY KEY,k INT);"
                   "INSERT INTO c VALUES " + keys)
    orders = list(itertools.permutations(ENGINES))
    with path.open("x", newline="") as f:
        writer = csv.writer(f)
        fields = "case round engine call ns decision rows groups bytes"
        writer.writerow(fields.split())
        for j, (case, (expr, key, agg)) in enumerate(CASES.items()):
            sql = f"SELECT {key},{agg} FROM g GROUP BY 1 ORDER BY 1"
            for db in dbs.values():
                db.execute("DROP TABLE IF EXISTS g; CREATE TABLE g(k INT,v INT);"
                           f"INSERT INTO g SELECT {expr},y-48 FROM t")
            expected = dbs["stock"].execute(sql)[1]
            for i in range(args.rounds):
                for e in orders[(i+j) % len(orders)]:
                    db = dbs[e]
                    db.execute("PRAGMA shrink_memory; BEGIN; SELECT sum(k+v) FROM g")
                    prev = db.execute("PRAGMA column_scan_stats")[1]
                    tag = "ordinary"
                    for k in range(5):
                        ns, rows = db.execute(sql)
                        if rows != expected:
                            raise ValueError((case, e, i, k))
                        stats = db.execute("PRAGMA column_scan_stats")[1]
                        if stats != prev:
                            tag = stats[17]
                        # Avoid writing up to 65,536 fields per timing.
                        digest = hashlib.sha256(repr(rows).encode()).hexdigest()
                        writer.writerow([case, i, e, k, ns, tag, digest,
                                         len(rows)//2, stats[4] if stats else 0])
                        prev = stats
                    db.execute("ROLLBACK")
            f.flush()
    for db in dbs.values():
        if db.execute("PRAGMA integrity_check")[1] != ["ok"]:
            raise ValueError("integrity_check failed")
        db.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for e in ENGINES:
        parser.add_argument("--"+e, type=Path, help=e+" shared library")
    parser.add_argument("--rounds", type=int, default=12)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--report", action="store_true")
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    raw = args.directory/"groups-raw.csv"
    if not args.report:
        if not all(getattr(args, e) for e in ENGINES) or args.rounds < 1:
            parser.error("provide three libraries and a positive round count")
        args.directory.mkdir(parents=True, exist_ok=True)
        run(args, raw)
    report(raw, args.directory/"groups.csv", CASES)
