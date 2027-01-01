# Optional column scans

Build the library or the CLI with `-DSQLITE_ENABLE_COLUMN_SCAN`. The
feature is experimental and off by default on every connection. Existing
database files, SQL statements and sqlite3_prepare/step/reset calls work
unchanged. There are no shadow tables or file-format changes.

```sql
SELECT sqlite_compileoption_used('ENABLE_COLUMN_SCAN');
PRAGMA column_scan = ON;
PRAGMA column_scan;                  -- 1 when enabled
BEGIN;
SELECT sum(y) FROM t WHERE x < 100;
SELECT sum(y) FROM t WHERE x < 200;
PRAGMA column_scan_stats;
COMMIT;
PRAGMA column_scan = OFF;
```

Unknown pragmas are silently ignored by SQLite. Verify that the query
form of `PRAGMA column_scan` returns a row containing 1. Compile-option
diagnostics are unavailable in builds that omit them.

## When it runs

The planner selects an ordinary plan. At Rewind, the VDBE checks for a
single forward rowid-table scan on the main database, ending in one
built-in SUM(column), COUNT(column) or filtered COUNT(*). A filter may
compare a column to an integer literal or bound integer using =, !=, <,
<=, > or >=. The implementation checks the generated instructions and
registers. Equivalent SQL can generate different bytecode and take the
ordinary path. EXPLAIN QUERY PLAN continues to show the planner's choice.
Unfiltered COUNT(*) retains its existing optimization.

Index scans, joins, GROUP BY, application aggregates, writes, shared
caches, progress handlers and more complex expressions use the existing
interpreter. Debug builds of SQLite mark file databases as shareable.
Use a private in-memory database when testing this path in debug builds.

Only local records with single-byte header length and single-byte serial
types through the last requested column qualify. Projected values must
be NULL or integers encoded in at most four bytes. Missing fields,
overflow payloads and unsupported encodings cause a rewind and execution
of the original bytecode. Any partial result is discarded. An unsupported
projection is remembered for the current read snapshot until the cache
is cleared or replaced. A first scan that falls back late can be slower
than a regular scan. I/O errors and interrupts propagate.

The packed representation omits rows with a NULL in either input. For
filtered COUNT(*) only the filter column is required. All values are
sign-extended before summation. The row count is limited to INT_MAX so
an exact signed 64-bit sum is guaranteed in any order. Larger inputs use
the normal aggregate. SUM over no matching pairs returns NULL.

## Memory and lifetime

Autocommit execution reuses one scratch block. An explicit read
transaction can retain one projection keyed by table root page and
physical input columns. Values are copied from the B-tree into ordinary
SQLite allocations. No pointer into a page outlives a cursor movement.
Changing the comparison or bound can reuse the projection. Switching
to different eligible columns or a different table replaces it.

The default retention limit is 64 MiB per connection in addition to the
ordinary page cache. Override it in bytes with the compile-time setting
`SQLITE_COLUMN_SCAN_LIMIT` (0 to 2147483647). Once the limit is reached
the scan finishes using one scratch block. A zero limit always streams.
The limit counts requested block bytes, excluding allocator overhead.
An optional allocation failure abandons the fast path.

Commit, rollback, a write upgrade on main, disabling the pragma and
sqlite3_db_release_memory() discard cached data. Cross-transaction reuse
is deliberately excluded. Keeping a WAL read transaction open can delay
checkpoint progress. Use a natural group of reads with a short lifetime.

On Linux, the target size of both arrays together is half the reported
L1 data cache, rounded down to a multiple of 16 rows. With no usable
cache hint, the default is 2048 rows. Supported GCC/Clang x86-64 builds
dispatch at runtime to AVX-512F, AVX2 or portable C. Other targets use
portable C. Build with `SQLITE_COLUMN_SCAN_SCALAR` to omit both explicit
SIMD kernels, or `SQLITE_COLUMN_SCAN_NO_AVX512` to omit the 512-bit one.
Neither option changes normal compiler auto-vectorization.

## Observability

Prepare a fresh `PRAGMA column_scan_stats` to take a snapshot. The
first four columns are cumulative counters on this connection. The
last three describe retained memory and the most recently selected
batch size and kernel.

| Column | Meaning |
| --- | --- |
| builds | Complete projections retained |
| hits | Queries that reused a retained projection |
| streams | Scans completed using scratch space only |
| fallbacks | Speculative scans abandoned for ordinary execution |
| bytes | Currently retained block bytes |
| batch_rows | Target input rows per block |
| kernel | scalar, avx2 or avx512f |

A query that never starts a speculative scan leaves the counters
unchanged. FULLSCAN_STEP still counts logical steps. VM_STEP counts
executed opcodes and therefore falls on successful packed scans.

## Reproduction

From separate out-of-tree build directories for the original and
modified source, run configure and `make sqlite3.c`. The following
example assumes those directories are named stock and modified. Run
it from a fresh directory containing them and point TOP at the
modified source tree.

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

Use a disposable file. The harness creates it once, then runs the same
prepared SQL and bindings in each build. The update workload rolls back.
Compare checksums for each workload and trial. Each timing covers the
number of calls in that row. The ten-scan case includes BEGIN and COMMIT,
the first cache fill and nine reuses. The first case times the first
query in a fresh transaction. Warm cases prime one execution outside
the timer. The benchmark is designed for a warm pager and excludes
database creation, SQL preparation and durable commit latency.

Run `make OPTS=-DSQLITE_ENABLE_COLUMN_SCAN testfixture` in a fresh
configured build directory, then run
`./testfixture "$TOP/test/columnscan.test"` to exercise this feature.
