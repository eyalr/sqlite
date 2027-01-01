# The author disclaims copyright to this source code.  In place of
# a legal notice, here is a blessing:
#
#    May you do good and not evil.
#    May you find forgiveness for yourself and forgive others.
#    May you share freely, never taking more than you give.
#
"""Compare SQL at the boundaries of the optional column scan engine."""
import argparse
import csv
import ctypes as ct
import itertools
import json
import os
from pathlib import Path
import statistics
import time

# Keep the input multiset fixed when changing the order of the predicate.
FIXTURE = """
CREATE TABLE t(x,y,g,shuffled,edge,wide,late,realout,n,other);
WITH RECURSIVE seq(i) AS (VALUES(0) UNION ALL SELECT i+1 FROM seq WHERE i<32767)
INSERT INTO t SELECT i,i%97,i%32,(i*7919)%32768,
  CASE WHEN i=32760 THEN 32 ELSE i%32 END,
  CASE WHEN i%1024=0 THEN 32768 ELSE i%97 END,
  CASE WHEN i=32760 THEN 'text' ELSE i%97 END,
  CASE WHEN i=32760 THEN 0.5 ELSE i%97 END,
  CASE WHEN i%4=0 THEN i%97 END,0 FROM seq;
"""


def filter_terms(n, x="x", y="y"):
    step = 3000 if n <= 9 else 32768//(n+1)
    return [f"sum({y}) FILTER(WHERE {x}<{i*step})" for i in range(1, n+1)]


def filters(n, x="x", y="y", extra=()):
    return "SELECT " + ",".join([*filter_terms(n, x, y), *extra]) + " FROM t"


QUERY = "SELECT sum(y) FROM t WHERE x<16384"
CASES = {
    "sorted": QUERY,
    "permuted": "SELECT sum(y) FROM t WHERE shuffled<16384",
    "one_wide_per_1024": "SELECT sum(wide) FROM t WHERE x<16384",
    "mostly_null": "SELECT sum(n) FROM t WHERE x<16384",
    "last_text": "SELECT sum(late) FROM t",
    "last_real": "SELECT sum(realout) FROM t",
    "expression": "SELECT sum(y+0) FROM t WHERE x<16384",
    "groups32": "SELECT g,sum(y) FROM t GROUP BY g ORDER BY g",
    "late_group33": "SELECT edge,sum(y) FROM t GROUP BY edge ORDER BY edge",
    "filters8": filters(8),
    "filters9": filters(9),
    "shuffled8": filters(8, "shuffled"),
    "shuffled9": filters(9, "shuffled"),
    "shuffled17": filters(17, "shuffled"),
    "shuffled32": filters(32, "shuffled"),
    "wide17": filters(17, "shuffled", "wide"),
    "nullable17": filters(17, "shuffled", "n"),
    "mixed17": filters(15, "shuffled", extra=(
        "count(y) FILTER(WHERE shuffled=1)", "sum(y) FILTER(WHERE shuffled>=5)")),
    "last_term": filters(8, extra=("sum(y+1) FILTER(WHERE x<27000)",)),
    "late_text9": filters(9, "x", "late"),
    "write_unused": "UPDATE t SET other=other+1 WHERE rowid=8;" + QUERY,
    "write_input": "UPDATE t SET y=y+1 WHERE rowid=8;" + QUERY,
}
ENGINES = ("stock", "prior", "current")


class DB:
    def __init__(self, library, enabled):
        self.lib = ct.CDLL(str(library.resolve()))
        self.db = ct.c_void_p()
        if self.lib.sqlite3_open(b":memory:", ct.byref(self.db)):
            raise RuntimeError("cannot open database")
        self.execute(FIXTURE)
        if enabled:
            for pragma in ("column_scan", "column_scan_adaptive",
                           "column_scan_auto_layout", "column_scan_reuse"):
                self.execute(f"PRAGMA {pragma}=ON")
                if self.execute(f"PRAGMA {pragma}")[1] != ["1"]:
                    raise RuntimeError("missing " + pragma)
        elif self.execute("PRAGMA column_scan")[1]:
            raise RuntimeError("expected stock SQLite")

    def execute(self, sql):
        value = ct.POINTER(ct.c_char_p)()
        nr, nc, error = ct.c_int(), ct.c_int(), ct.c_char_p()
        args = (self.db, sql.encode(), ct.byref(value), ct.byref(nr),
                ct.byref(nc), ct.byref(error))
        start = time.perf_counter_ns()
        rc = self.lib.sqlite3_get_table(*args)
        ns = time.perf_counter_ns() - start
        if rc:
            message = error.value
            self.lib.sqlite3_free(error)
            raise RuntimeError(sql, message)
        try:
            return ns, [None if x is None else x.decode() for x in
                        value[nc.value:(nr.value+1)*nc.value]] if nr.value else []
        finally:
            self.lib.sqlite3_free_table(value)

    def close(self):
        if self.lib.sqlite3_close(self.db):
            raise RuntimeError("cannot close database")


def run(args, raw):
    if args.cpu is not None:
        os.sched_setaffinity(0, {args.cpu})
    dbs = {e: DB(getattr(args, e), e != "stock") for e in ENGINES}
    orders = list(itertools.permutations(ENGINES))
    with raw.open("x", newline="") as f:
        writer = csv.writer(f)
        writer.writerow("case round engine call ns decision rows".split())
        for i in range(args.rounds):
            for j, (case, sql) in enumerate(CASES.items()):
                for e in orders[(i+j) % len(orders)]:
                    db = dbs[e]
                    writing = case.startswith("write_")
                    db.execute("PRAGMA shrink_memory")
                    if writing:
                        db.execute(QUERY)
                    else:
                        db.execute("BEGIN")
                    prev = db.execute("PRAGMA column_scan_stats")[1]
                    for k in range(5):
                        ns, rows = db.execute(sql)
                        stats = db.execute("PRAGMA column_scan_stats")[1]
                        # The decision string persists across unsupported SQL.
                        changed = stats and any(stats[j] != prev[j]
                                                for j in (0, 1, 2, 3, 11, 13, 14, 15))
                        tag = stats[17] if changed else "ordinary"
                        writer.writerow([case, i, e, k, ns, tag,
                                         json.dumps(rows, separators=(",", ":"))])
                        prev = stats
                    if writing:
                        db.execute("UPDATE t SET other=0,y=7 WHERE rowid=8")
                    else:
                        db.execute("ROLLBACK")
            f.flush()
    for db in dbs.values():
        if db.execute("PRAGMA integrity_check")[1] != ["ok"]:
            raise ValueError("integrity_check failed")
        db.close()


def report(raw, dest, cases=CASES):
    data = {}
    results = {}
    with raw.open() as f:
        for row in csv.DictReader(f):
            key = row["case"], int(row["round"]), int(row["call"])
            if results.setdefault(key, row["rows"]) != row["rows"]:
                raise ValueError(("result mismatch", key))
            entry = key + (row["engine"],)
            if entry in data or int(row["ns"]) <= 0:
                raise ValueError(entry)
            data[entry] = row
    rounds, extra = divmod(len(data), len(cases)*5*len(ENGINES))
    if not rounds or extra:
        raise ValueError("incomplete run")
    with dest.open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow("case phase stock_ms prior_ms current_ms stock_over_current wins_prior rounds last_decision".split())
        for name in cases:
            for phase, calls in (("first", [0]), ("repeat", range(1, 5))):
                sets = [[sum(int(data[name, i, k, e]["ns"]) for k in calls)
                         / len(calls) for i in range(rounds)] for e in ENGINES]
                med = [statistics.median(s) for s in sets]
                tags = {data[name, i, calls[-1], "current"]["decision"] for i in range(rounds)}
                writer.writerow([name, phase, *(m/1e6 for m in med),
                                 round(med[0]/med[2], 3),
                                 sum(x < y for x, y in zip(sets[2], sets[1])),
                                 rounds, "/".join(sorted(tags))])
    print(f"{len(data)} SQL results checked across {len(cases)} cases")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for e in ENGINES:
        parser.add_argument("--"+e, type=Path, help=e+" shared library")
    parser.add_argument("--rounds", type=int, default=12)
    parser.add_argument("--cpu", type=int)
    parser.add_argument("--report", action="store_true")
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    path = args.directory/"limits-raw.csv"
    if not args.report:
        if not all(getattr(args, e) for e in ENGINES) or args.rounds < 1:
            parser.error("provide three libraries and a positive round count")
        args.directory.mkdir(parents=True, exist_ok=True)
        run(args, path)
    report(path, args.directory/"limits.csv")
