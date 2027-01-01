# Optional column scans

Build with `-DSQLITE_ENABLE_COLUMN_SCAN`. The feature is experimental and
off by default on every connection. There are no changes to the SQLite
file format, SQL grammar, or prepare/step/reset interfaces. The arrays
live in private memory. SQLite still opens a read transaction, chooses
the query plan, and reads ordinary B-tree records.

```sql
SELECT sqlite_compileoption_used('ENABLE_COLUMN_SCAN');
PRAGMA column_scan = ON;
PRAGMA column_scan_shared = ON;        -- optional, defaults to OFF
PRAGMA column_scan_adaptive = ON;      -- optional, defaults to OFF
PRAGMA column_scan;                    -- expect one row containing 1
BEGIN;
SELECT sum(y) FROM t WHERE x < 100;
SELECT sum(y) FROM t WHERE x < 200;
SELECT sum(r) FROM t WHERE x < 200;    -- r has REAL affinity
SELECT sum(r) FROM t WHERE y < 200;    -- can reuse y and r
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
  consecutive integer values. Gaps are allowed. With SIMD available and
  a range of up to eight possible values, the kernel compares a block
  against each candidate key. A wider range or a scalar build uses
  one pass, adding directly to one of 32 slots. Within the validated
  range the low five bits of a key are unique. A bitmap records which
  slots are present even when a sum is zero. If later blocks widen the
  range, the algorithm can switch without restarting or losing previous
  sums. A range of more than 32 possible keys requires a full restart.
  The ordinary sorter handles NULL inputs, wider ranges,
  filters, HAVING, LIMIT, DISTINCT, descending order and complex expressions.
  Each active cursor owns its small result until reset or finalization.
* Numeric scans omit pairs with NULL in either input. Filtered COUNT(*)
  requires only the filter column. Inputs must be signed integers encoded
  in at most four bytes, or numeric records read with REAL affinity.
  REAL columns may use SQLite's compact integer storage. Integer sums
  widen to 64 bits. The INT_MAX input-row limit prevents integer overflow.
  For REAL filters, AVX2 and AVX-512F produce one mask for every 32 rows.
  The scan applies inversion and NULL removal to the mask, counts set
  bits for COUNT or visits them in increasing order for SUM. The final
  incomplete batch uses scalar comparisons. Unfiltered REAL sums also
  use a scalar reduction. Empty sums return NULL.

REAL sums retain SQLite's compensated addition order. With SSE2 scalar
math and fast-math disabled, the column accumulator can keep the sum and
correction in registers. Other builds use the ordinary volatile step.
No horizontal floating-point reduction or reordering of addends is used.
Build without fast-math to preserve SQLite's floating-point semantics.

On a cache miss, the loader borrows the current table leaf from the
B-tree cursor. It walks the cell pointers in key order until it reaches
the end of the leaf or fills the output block. It then advances the
cursor once for that run. SQLite's normal cursor code still invalidates
cached cell information and handles page transitions. The loader neither
allocates nor calls back into the B-tree while using the borrowed bytes.
It retains no page pointers in the decoded cache.

For each cell, the loader checks that the offset lies beyond the pointer
array and before any reserved bytes. It reads the payload length, skips
the rowid varint (up to nine bytes) and verifies that the complete record
is local and fits in the usable part of the page. The decoder locates
both requested fields before reading them. It uses SQLite's integer
macros for compact serial types and its regular decoder for wide integers
and floating-point values. Admission samples use the same decoder without
advancing the cursor.

Only local records with single-byte header length and single-byte serial
types through the last required column qualify. Missing fields, overflow
payloads and unsupported encodings restart the interpreter on the original
records. A failed projection can occupy a cache slot with no blocks to
avoid repeating a late fallback. No partial result is published. Errors
from B-tree operations and interrupts propagate.

## Sharing a column across queries

Use `PRAGMA column_scan_shared=ON` with `column_scan=ON` to retain
individual columns. The setting is independent of adaptive planning
and cross-transaction reuse. Changing the layout discards all entries,
the pending admission and the per-class calibration times. Sharing is
private to one connection and one validated snapshot. It does not enable
SQLite shared-cache mode. No arrays are written to the file.

For example, run these three queries within one read transaction.
Assume the data qualifies and all three columns fit.

```sql
BEGIN;
SELECT sum(y) FROM t WHERE x < 10;
SELECT sum(z) FROM t WHERE x < 20;
SELECT sum(z) FROM t WHERE y > 30;
PRAGMA column_scan_stats;
COMMIT;
```

The first query builds two vectors in one table scan. The second reuses
x and decodes z during one forward pass. It still reads every record and
walks the header through z. The third query reads the cached y and z
vectors directly, even though no earlier query used that pair. Reversing
the roles of a column, changing the comparison or using a column twice
also works. Only the inputs are cached. Each query evaluates the predicate
and aggregate again.

Each vector is keyed by table root, physical column number and numeric
representation. Blocks from different columns cover the same input rows.
The last block allocates value space only for its actual rows. A block
with NULLs begins with a bitmap. A dense block omits it. Values retain
their original row positions even when the other input changes.

Each shared integer block uses two bytes per row if every value fits in
[-32768,32767], otherwise four. A single outlier widens just its own
block. The two operands may have different widths. REAL values always
use eight bytes. Integer SIMD filters sign-extend narrow inputs in
registers before comparing or summing. Portable C and SIMD tail loops
read the same signed values. The fixed-pair layout and derived compact
copies retain their original widths.

A shared scan combines the two NULL masks before reduction. SIMD kernels
mask out inactive lanes and the portable path tests the same bits. Mixed
integer and REAL projections widen one input in reusable scratch space.
Grouped scans compute the range and any remainders from the raw vector
without modifying it. That extra work can make repeated grouping slower
than the pair layout. Any NULL group input still requires the sorter.

Lookups promote resident inputs to the front of the LRU. While loading
a missing input, the engine reserves the resident input's bytes and slot.
New columns stay private until the complete scan has succeeded. Interrupts,
unsupported values, allocation failures and size limits cannot publish a
partial column. An unsupported projection can be remembered separately
without marking its individual inputs unusable for other projections.

## Automatic layout selection

Build with the same compile option and enable these connection settings.

```sql
PRAGMA column_scan = ON;
PRAGMA column_scan_auto_layout = ON;
PRAGMA column_scan_auto_layout;
```

The last statement should return 1. Automatic selection starts with
shared columns and can keep one additional compact pair per connection.
It takes precedence over `column_scan_shared`. It works with or without
`column_scan_adaptive`, which controls admission and SIMD calibration.
All switches default to OFF. Changing either layout switch clears the
retained inputs, any derived pair, the repeat count and calibration.
When automatic selection is disabled, the shared switch determines the
layout again. Automatic selection does not enable autocommit retention.

### One rule for reusing compact data

Count consecutive full hits for the same projection. The key is the
table root, ordered column numbers, numeric representations, grouping
mode and divisor. A new predicate bound can use the same layout. Fills,
including partial fills, do not count. A different projection releases
the compact copy and resets the counter. The underlying shared inputs
stay available under the normal cache policy.

After twelve hits on a grouped projection or one with NULL inputs,
use the next hit to save a compact copy. Starting with empty columns,
this is query 14. A dense scalar pair stays shared. The compact copy
drops masked rows or retains normalized grouping keys and ranges. It
preserves input order and the logical row count. The decision uses only
this streak. There are no past-run forecasts or layout timing trials.

The copy is built from the resident inputs during the query. It cannot
evict a shared column. Each new block is checked against the same byte
limit as the retained columns. Publish the list only after the scan
succeeds. If a block allocation fails or the copy exceeds the limit,
discard the private blocks, complete the shared scan and suppress another
attempt for this streak. Interrupts propagate without publishing a
partial result.

A run ending immediately after the conversion pays for a copy it never
uses. Fixed shared storage avoids this cost. Fixed pairs can still be
useful for a small known set of recurring projections.

For compatibility, `PRAGMA column_scan_cost_aware` accepts and returns
the legacy setting. It has no effect from V7 onward. The separate
adaptive planner can still compare available SIMD widths.

## Adaptive planning

`PRAGMA column_scan_adaptive=ON` is optional and defaults to OFF. It
requires `column_scan=ON`. It neither enables cross-transaction reuse
nor changes index selection. The decision is made in the VDBE after
the normal planner has chosen an eligible full scan. A cache hit skips
the estimate and sampling steps entirely.

1. On a miss, estimate the row count from the leftmost B-tree path using
   `sqlite3BtreeRowCountEst()`. The estimate can be wrong, especially
   for unevenly filled pages. It only affects plan selection. The normal
   path handles estimates above INT_MAX. Below 128 input rows for a
   numeric scan or 16 for grouping, prefer ordinary SQLite on first use.
   If retention is available, a second request for that projection can
   justify packing even a tiny table.
2. Check the first and last records before allocating any blocks. At
   estimates of at least 4,096 rows, seek to three interior points at
   quarters of the signed rowid span. Gaps may make the samples cluster.
   Reject unsupported records and group keys already spanning more than
   32 values. Save a negative entry only when retention is available and
   there is a free slot. These extra seeks can cost more on cold storage.
   Rewind before scanning. A sample cannot establish that every record
   qualifies, so the decoder still checks every row. A late unsampled
   exception can still require the ordinary scan as well.
3. Estimate the number of blocks using the packed width and batch size.
   With shared storage, reserve existing input bytes and estimate only
   the additional columns and slots. Estimate dense two-byte integer
   blocks and eight-byte REAL blocks. Check the actual width, bitmap
   and row count before allocating each retained block. If the estimate
   exceeds the byte budget, stream from the start. If a
   new projection would evict an existing one, stream on the
   first request and permit admission on a repeat. The connection keeps
   a single pending key. Hits do not replace it. A different deferred
   request replaces it, and an ordinary admission or cache invalidation
   clears it. The hard memory and row limits are enforced independently.

These thresholds are conservative heuristics for this prototype. They
are not cost estimates derived from ANALYZE. Turning off adaptive mode
clears its pending request and calibration measurements. Retained
projections remain valid under the ordinary retention rules.

## Measuring SIMD width

On Linux x86-64 builds with both SIMD kernels, a monotonic clock and
runtime AVX2 and AVX-512F support, keep separate measurements for SUM
and COUNT on integer, REAL and small-range grouped inputs. The direct
32-slot grouping loop skips calibration, reports a scalar kernel and
clears the current class. For the first sufficiently large scan in
each SIMD class, compare both implementations on the same seven
full blocks. For compacted pairs require at least half the input rows
to survive compaction. Shared vectors process all lanes with NULL masks.
Require at least eight estimated blocks on a miss or eight retained blocks
on a hit before trying. The order of the timed calls alternates. One
call uses a private copy of the aggregate state. Both results must agree
before continuing.

The AVX2 median must be at least 5% lower to displace AVX-512F. The
selected kernel processes remaining blocks and future scans in that class.
The timings exclude B-tree traversal, decoding, allocations and the
comparison of results. They describe a local block reduction, so they do
not guarantee the fastest whole query. Measurements persist across read
transactions on the connection. Toggle `column_scan_adaptive` off and on
to retrain after moving to different hardware. The counters are cumulative.

When training is unavailable, incomplete or disabled, use the widest
supported kernel. Unfiltered REAL sums, direct grouping and targets
without an explicit SIMD implementation use the scalar path. Forced portable and
AVX2-only builds do not try to run an unavailable kernel.

## Memory and lifetime

In the default mode, autocommit uses one scratch block. An explicit
read transaction can retain up to four projections, keyed by table root
page, physical columns, affinities and grouping transformation. Different
bounds and comparisons can reuse the same arrays. The least recently used
entry is evicted when slots or bytes run out. Shared mode allows eight
single-column entries, the same maximum number of distinct inputs as
four disjoint pairs. Negative entries each take a slot in either layout.
A column used in both roles takes just one slot in shared mode.

The shared limit for these projections on one connection is 64 MiB in
addition to the pager cache. Override it with `SQLITE_COLUMN_SCAN_LIMIT`
in bytes (0 to 2147483647). It counts requested block bytes, excluding
allocator overhead, cursor results and scratch space. An oversized scan
can evict other entries while building. It then finishes in scratch
space without retaining a partial result. A shared scan reuses one
allocation for two decode buffers and a conversion or mask buffer.
Each has space for a header, one bitmap and a batch of doubles. If a
stored block cannot fit or its allocation fails, release the unfinished
lists and finish the scan in these buffers. If scratch allocation fails,
use ordinary SQLite. Autocommit without reuse and adaptive plans to
stream use the pair layout directly. A zero limit always streams.

Size the retention budget per connection. For example, on a 64-bit
build with a 32 KiB L1 data cache, two dense integer columns of
1,000,003 small values use 4,046,908 retained bytes. This includes
977 headers of 24 bytes per column. Sixteen independent readers would
retain about 62 MiB for those columns in addition to their page caches.
Use `PRAGMA column_scan_stats` to check actual retained bytes. For a
pool with little repeated work, end each read transaction promptly
and leave cross-transaction reuse disabled.

By default, COMMIT and ROLLBACK end reuse. The separate, connection-local
`PRAGMA column_scan_reuse=ON` also retains projections between read
transactions and in autocommit. No page references, locks or snapshots
are kept for this purpose. On opening the next main B-tree transaction,
SQLite has acquired its normal locks and checked the file header or WAL
snapshot. A change to the pager data version invalidates the projections.
A reader already in a WAL transaction continues to see its own snapshot.
This relies on SQLite's normal cache coherency checks.

A write transaction on main, replacing or closing the main B-tree,
disabling column_scan or column_scan_reuse, `PRAGMA shrink_memory` or
`sqlite3_db_release_memory()` discards all entries. A local rollback
does not restore them.

## Hardware and counters

On Linux, both input arrays together target half the reported L1 data
cache. Without a usable hint the defaults are 2048 integer pairs or
1024 double pairs. Shared storage uses the double batch size for all
vectors to keep block boundaries identical. Two dense integer inputs
occupy about one eighth to one quarter of L1, depending on width.
An integer paired with a REAL is exact in a double.
GCC and Clang x86-64 builds select AVX-512F, AVX2 or portable C at runtime.
Other targets use portable C. Define `SQLITE_COLUMN_SCAN_SCALAR` to omit
both explicit SIMD kernels or `SQLITE_COLUMN_SCAN_NO_AVX512` to omit just
the 512-bit kernels. Compiler auto-vectorization is independent.

Prepare a fresh `PRAGMA column_scan_stats` to snapshot the connection.

| Column | Meaning |
| --- | --- |
| builds | Scans that admitted one or more new inputs |
| hits | Queries that found all their inputs in retained blocks |
| streams | Scans completed without retaining blocks |
| fallbacks | Speculative attempts abandoned for ordinary execution |
| bytes | Currently retained block bytes |
| batch_rows | Target input rows per block in the latest attempt |
| kernel | Last selected kernel, scalar, avx2 or avx512f |
| entries | Occupied slots, including negative entries |
| evictions | Entries displaced by slot or byte pressure |
| grouped | Successful grouped scans |
| real_scans | Successful scans with a REAL input |
| bypasses | Size-based decisions to run ordinary bytecode |
| probes | Scans that started validation sampling |
| rejections | Samples that ruled out packing |
| budget_streams | Plans to stream because the estimate exceeded the cap |
| deferred | Plans to stream to avoid displacing retained data |
| calibrations | Completed comparisons of the two SIMD widths |
| decision | Decision on the last eligible attempt |
| estimated_rows | Last estimate, capped at INT_MAX, or 0 without an estimate |
| avx2_ns | Median block time for the last class, or 0 if unavailable |
| avx512_ns | Corresponding AVX-512F time in nanoseconds |
| column_builds | Individual shared columns admitted |
| column_reuses | Resident columns used by successful shared scans |
| partial_hits | Shared scans that read one resident and one missing input |
| promotions | Compact copies completed from shared inputs |
| compact_hits | Scans served by a derived pair |
| demotions | Derived copies dropped by the layout policy |
| promotion_skips | Copies abandoned due to the byte cap or allocation failure |
| compact_bytes | Portion of bytes used by the current compact copy |
| shared_ns through prior_hits | Ten legacy fields, always zero |

All 39 fields retain their original order. The final ten are shared_ns,
compact_ns, cost_checks, cost_rejects, sample_blocks, copy_ns, saving_ns,
break_even, forecast and prior_hits.

A shared input used in both roles is counted once per query.
A partial fill increments builds,
column_builds, column_reuses and partial_hits. A deferred scan that uses
the pair path does not count as a partial hit. A promotion counts as a
shared hit. A compact hit increments hits and compact_hits. It does
not increment column_reuses. The derived copy occupies no column slot.
A change of projection increments demotions if it releases a compact
copy. Normal cache invalidations do not count as demotions.

Possible decisions include `size`, `rejected`, `negative`, `budget`,
`deferred`, `stream`, `build`, `partial`, `hit`, `promote`, `compact`,
`skip`, `fallback`, `empty` and `error`. An ineligible query leaves the
previous decision in place. A probe rejection is separate from a fallback
after packing has started.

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
./modified-bench sample.db adaptive 7 > adaptive.csv
./modified-bench sample.db shared 7 > shared.csv
./stock-bench wide.db create-wide 1000003
./stock-bench wide.db stock 7 sharing > wide-stock.csv
./modified-bench wide.db adaptive 7 sharing > wide-pairs.csv
./modified-bench wide.db shared 7 sharing > wide-shared.csv
./modified-bench wide.db auto 7 sharing > wide-auto.csv
./stock-bench layout.db create-layout 1000003
./stock-bench layout.db stock 1 loads > stock-loads.csv
./modified-bench layout.db auto 1 loads > auto-loads.csv
./stock-bench layout.db stock 1 refill > stock-refill.csv
./modified-bench layout.db auto 1 refill > auto-refill.csv
./stock-bench layout.db stock 2 layout > stock-trace.csv
./modified-bench layout.db shared 2 layout > shared-trace.csv
./modified-bench layout.db auto 2 layout > auto-trace.csv
./modified-bench layout.db auto 2 history > auto-history.csv
./stock-bench layout.db stock 1 kernels > stock-kernels.csv
./modified-bench layout.db auto 1 kernels > auto-kernels.csv
```

Use a new disposable database. The harness uses identical prepared SQL,
bindings and input data across builds. Compare checksums including REAL
bits, types and group order. Timings include all calls in each row. The
ten-scan and alternating series include initial fills. Warm cases prime
outside the timer. The reuse series enables cross-transaction reuse before
timing and clears it afterwards. The update workload rolls back.
The benchmark normally uses a warm pager and excludes database creation,
initial SQL preparation and durable commit latency. Pass a final argument of
`short` for the original four scan cases or `extra` for the eleven
cases comparing projection reuse, grouped and REAL workloads. Use
`tiny` with a 31-row database to study short scans, or `budget` with a
1,000,003-row database and a 10 MiB cap to test cache pressure. The
default run also exercises one new projection followed by four existing
ones. Its four initial fills occur outside the timer.

Use the `loads` and `refill` subsets with the `create-layout` fixture to
time first scans with empty decoded storage. Seven queries build columns
within separate read transactions. An eighth streams in autocommit mode.
The `refill` subset calls sqlite3_db_release_memory() after warmup and
before timing each scan. This drops unpinned pager pages and leaves the
operating system file cache alone. Check `pager_misses` for the change in
SQLITE_DBSTATUS_CACHE_MISS and `bytes_before` for retained column data.

Use the `sharing` subset only with the `create-wide` fixture. It has eight
independent integer columns, a nullable integer, a REAL and padding.
The driver defines each workload as pairs of filter and SUM columns.
The bar separates untimed priming queries from timed queries. All queries
in one trial use the same read transaction. Retained bytes are captured
before COMMIT. Each trial clears the retained inputs. The `shared` driver
setting turns on both adaptive planning and shared storage.

The `create-layout` fixture also makes d NULL in 80% of rows. Use the
`layout` subset to trace fixed and changing input sequences or `groups`
for repeated grouped sums. Each row includes a one-based step number
within the transaction. The trace records per-query times, including the
fill and conversion. Counter snapshots occur outside the timer. The
`auto` setting enables automatic layout selection and adaptive planning.
The `cost` setting is for benchmarking the older V6 build. From V7 onward it
has the same effect as `auto`. The `history` subset alternates
sparse and dense runs, including short bursts and changing run lengths.
It also varies predicate selectivity on the nullable column.

The `kernels` subset uses the same fixture. It runs 32 calls per
transaction for each of eight numeric cases and fourteen grouped SUM
and COUNT cases. The latter use a remainder modulo 1, 2, 4, 8, 9, 16 or
32. Every case starts with empty decoded storage. A promotion, if
applicable, occurs on query 14. Use steps 17 through 32 to measure
steady reuse separately from setup.

Run `make OPTS=-DSQLITE_ENABLE_COLUMN_SCAN testfixture` in a fresh
configured build directory and use
`./testfixture "$TOP/test/columnscan.test"` to test the enabled path.
