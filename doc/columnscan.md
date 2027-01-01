# Optional column scans

Build with `-DSQLITE_ENABLE_COLUMN_SCAN`. The feature is experimental and
off by default on every connection. There are no changes to the SQLite
file format, SQL grammar, or prepare/step/reset interfaces. The arrays
live in private memory. SQLite still opens a read transaction, chooses
the query plan, and reads ordinary B-tree records.

```sql
SELECT sqlite_compileoption_used('ENABLE_COLUMN_SCAN');
PRAGMA column_scan = ON;
PRAGMA column_scan;                    -- expect one row containing 1
BEGIN;
SELECT sum(y) FROM t WHERE x < 100;
SELECT sum(y) FROM t WHERE x < 200;
SELECT sum(r) FROM t WHERE x < 200;    -- r has REAL affinity
SELECT x%16, sum(y) FROM t GROUP BY 1 ORDER BY 1;
PRAGMA column_scan_stats;
COMMIT;
PRAGMA column_scan_reuse = ON;         -- optional across transactions
SELECT count(*) FROM t WHERE x > 20;
SELECT count(*) FROM t WHERE x > 30;
PRAGMA column_scan_reuse = OFF;        -- also drops retained arrays
PRAGMA column_scan = OFF;
```

SQLite silently ignores unknown pragmas. Verify the result of the query
form before relying on this mode. Compile-option diagnostics are absent
in some builds.

## Eligible queries

The planner must choose a forward full scan of one ordinary rowid table
in the main database. Index plans, joins, writes, shared caches, progress
handlers and nested execution stay on the ordinary path. Debug SQLite
marks persistent databases as shareable. Use a private in-memory database
to exercise the optimization in those builds.

* The VDBE recognizes simple built-in SUM(column), COUNT(column) and
  filtered COUNT(*) loops. A filter can compare a column to a literal or
  bound parameter with =, !=, <, <=, > or >=. Pure integer projections
  accept signed 32-bit integer bounds with a few boundary cases left to
  SQLite. Projections with a REAL input also accept REAL bounds and
  integers through magnitude 2^53. Unfiltered COUNT(*) keeps its existing
  optimization. Expressions can compile to different bytecode and miss
  the fast path.
* For grouped queries, the compiler can add an alternative output loop for
  `SELECT k, sum(y) FROM t GROUP BY k` or the corresponding COUNT(*).
  The key can be an integer column or its remainder modulo a positive
  integer literal up to 32. The output is ascending. Matching ORDER BY
  and positional GROUP BY are supported. Keys must span at most 32
  consecutive integer values. Gaps are allowed. The implementation
  compares a cache-sized block against each candidate key and reduces
  matching values. The ordinary sorter handles NULL inputs, wider ranges,
  filters, HAVING, LIMIT, DISTINCT, descending order and complex expressions.
  Each active cursor owns its small result until reset or finalization.
* Numeric scans omit pairs with NULL in either input. Filtered COUNT(*)
  requires only the filter column. Inputs must be signed integers encoded
  in at most four bytes, or numeric records read with REAL affinity.
  REAL columns may use SQLite's compact integer storage. Integer sums
  widen to 64 bits. The INT_MAX input-row limit prevents integer overflow.
  REAL filters use vector comparisons where available. Each selected
  double goes to SQLite's compensated SUM code in original row order.
  An unfiltered REAL sum uses a scalar reduction. Empty sums return NULL.

Only local records with single-byte header length and single-byte serial
types through the last required column qualify. Missing fields, overflow
payloads and unsupported encodings restart the interpreter on the original
records. A failed projection can occupy a cache slot with no blocks to
avoid repeating a late fallback. No partial result is published. Errors
from B-tree operations and interrupts propagate.

## Memory and lifetime

In the default mode, autocommit uses one scratch block. An explicit
read transaction can retain up to four projections, keyed by table root
page, physical columns, affinities and grouping transformation. Different
bounds and comparisons can reuse the same arrays. The least recently used
entry is evicted when slots or bytes run out.

The shared limit for these projections on one connection is 64 MiB in
addition to the pager cache. Override it with `SQLITE_COLUMN_SCAN_LIMIT`
in bytes (0 to 2147483647). It counts requested block bytes, excluding
allocator overhead, cursor results and scratch space. An oversized scan
can evict other entries while building, then finishes in a scratch block
without retaining a partial result. A zero limit always streams. An
optional allocation failure abandons the fast path.

By default, COMMIT and ROLLBACK end reuse. The separate, connection-local
`PRAGMA column_scan_reuse=ON` also retains projections between read
transactions and in autocommit. No page references, locks or snapshots
are kept for this purpose. On opening the next main B-tree transaction,
SQLite has acquired its normal locks and checked the file header or WAL
snapshot. A change to the pager data version invalidates the projections.
A reader already in a WAL transaction continues to see its own snapshot.
This relies on SQLite's normal cache coherency checks.

A write transaction on main, replacing or closing the main B-tree,
disabling either pragma, `PRAGMA shrink_memory` or
`sqlite3_db_release_memory()` discards all entries. A local rollback
does not restore them.

## Hardware and counters

On Linux, both input arrays together target half the reported L1 data
cache. Without a usable hint the defaults are 2048 integer pairs or
1024 double pairs. An integer paired with a REAL is exact in a double.
GCC and Clang x86-64 builds select AVX-512F, AVX2 or portable C at runtime.
Other targets use portable C. Define `SQLITE_COLUMN_SCAN_SCALAR` to omit
both explicit SIMD kernels or `SQLITE_COLUMN_SCAN_NO_AVX512` to omit just
the 512-bit kernels. Compiler auto-vectorization is independent.

Prepare a fresh `PRAGMA column_scan_stats` to snapshot the connection.

| Column | Meaning |
| --- | --- |
| builds | Complete projections retained |
| hits | Queries that reused retained blocks |
| streams | Scans completed without retaining blocks |
| fallbacks | Speculative attempts abandoned for ordinary execution |
| bytes | Currently retained block bytes |
| batch_rows | Target input rows per block in the latest attempt |
| kernel | Last selected kernel, scalar, avx2 or avx512f |
| entries | Occupied slots, including negative entries |
| evictions | Entries displaced by slot or byte pressure |
| grouped | Successful grouped scans |
| real_scans | Successful scans with a REAL input |

FULLSCAN_STEP counts logical steps. VM_STEP counts executed opcodes.
EXPLAIN QUERY PLAN describes the ordinary plan, including a possible
sorter. Use the counters to check which path actually ran.

## Reproduction

Run configure and `make sqlite3.c` in separate out-of-tree build
directories for the original and modified sources. From a fresh parent
directory with those builds named stock and modified, point TOP at the
modified source tree and run the following.

```sh
cc -O3 -DNDEBUG -Istock "$TOP/tool/columnscanbench.c" stock/sqlite3.c \
   -lm -ldl -pthread -o stock-bench
cc -O3 -DNDEBUG -DSQLITE_ENABLE_COLUMN_SCAN -Imodified \
   "$TOP/tool/columnscanbench.c" modified/sqlite3.c \
   -lm -ldl -pthread -o modified-bench
./stock-bench sample.db create 1000003
./stock-bench sample.db stock 7 > stock.csv
./modified-bench sample.db off 7 > off.csv
./modified-bench sample.db on 7 > on.csv
```

Use a new disposable database. The harness uses identical prepared SQL,
bindings and input data across builds. Compare checksums including REAL
bits, types and group order. Timings include all calls in each row. The
ten-scan and alternating series include initial fills. Warm cases prime
outside the timer. The reuse series enables cross-transaction reuse before
timing and clears it afterwards. The update workload rolls back.
The benchmark uses a warm pager and excludes database creation, initial
SQL preparation and durable commit latency. Pass a final argument of
`short` for the original four scan cases or `extra` for the eleven
cases comparing projection reuse, grouped and REAL workloads.

Run `make OPTS=-DSQLITE_ENABLE_COLUMN_SCAN testfixture` in a fresh
configured build directory and use
`./testfixture "$TOP/test/columnscan.test"` to test the enabled path.
