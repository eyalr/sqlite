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
representation. Every block covers the same number of input rows, except
for the final block. Integers take four bytes, REALs eight. Keeping a bit
for every NULL preserves row positions even when the other input changes.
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
retained inputs, any derived pair, the reuse history and calibration.
When automatic selection is disabled, the shared switch determines the
layout again. Automatic selection does not enable autocommit retention.

### When SQLite tries a compact pair

Only fully cached inputs count towards a streak. The key includes the
table root, ordered physical columns, numeric representations, grouping
mode and divisor. The predicate, bound and aggregate do not affect the
layout. For example, changing a threshold still counts as another use.
A column used twice without NULLs in an ordinary aggregate already takes
only one vector, so it stays shared. A single shared block also stays
shared.

* After eight consecutive hits, try packing on the next hit for nullable
  inputs, mixed widths and grouped scans. For a dense pair of the same
  width wait for 24 hits. Starting with an empty cache, these are queries
  10 and 26 respectively. The first query builds the shared inputs.
* Copy from the normalized vectors while evaluating that hit. Skip rows
  with a NULL in either input. Maintain forward order, logical row counts,
  widened values and the group key range. The copy combines blocks until
  each compact block is full. The original columns remain available for
  reversed inputs, new combinations and changes to the grouping expression.
* Charge the derived blocks to the same per-connection limit. A compact
  copy cannot evict a shared input. Check the full size in advance for
  dense pairs and groups. Check the remaining budget at every allocation
  for all cases. If allocation fails or a copy would exceed the limit,
  discard the private list, finish the shared scan and suppress another
  attempt for this streak. An interrupted or unsuccessful scan cannot
  publish the copy.

### When SQLite returns to shared columns

On Linux with a usable monotonic clock, compare the median time of the
last seven shared hits with seven compact hits. Exclude the conversion
and first two compact hits. The timing covers in-memory execution inside
the VDBE and excludes SQL preparation, cache lookup and client overhead.
A compact pair must reduce measured time by at least 5% to stay resident.
After an unsuccessful timing trial, continue sharing until the candidate
changes or a miss resets the history. With cost checks off and no clock,
the streak and memory rules still apply.

A different pair using already resident inputs can interrupt the compact
pair twice. The third consecutive interruption releases the copy. A miss
requiring any new column releases the copy before admission planning,
even if the new input later streams. A snapshot change, memory release or
layout switch also clears it. These normal invalidations do not increment
the demotion count.

These are heuristics. The comparison measures recurring cost and cannot
predict whether future queries will recover the conversion cost. A short
burst may pay to build a copy and never use it. A change in selectivity
or aggregate can affect the timing comparison. Measure complete sequences
with representative bind values and compare the two fixed layouts.

### Estimating whether the copy will pay off

Use the following settings for a cost check before automatic conversion.

```sql
PRAGMA column_scan = ON;
PRAGMA column_scan_auto_layout = ON;
PRAGMA column_scan_cost_aware = ON;
PRAGMA column_scan_cost_aware;       -- expect 1
```

The cost check is optional. It has no effect on a fixed layout. It works
with or without SIMD calibration. Turning it on or off clears retained
inputs, the history and calibration. As before, use an explicit read
transaction or enable `column_scan_reuse` to retain inputs.

The connection tracks the last completed run for four recently used
projection keys. A run consists of consecutive full hits, whether shared
or compact. A miss that needs new inputs ends a run. The next successful
hit for another key also ends it. The initial fill does not count. Keys
use the same identity as the compact pair. The history stores no input
values or borrowed blocks. Releasing the cached snapshot clears it.

The existing promotion threshold still applies. At the candidate hit,
subtract hits so far, including this one, from the last completed run
length. Clamp the result at zero. Without history, assume four additional
hits for dense homogeneous scalar pairs or pairs with a REAL operand,
and 48 for the other candidates. These are conservative starting
assumptions for dense and REAL scans. Recorded lengths saturate at 65,535.

With no predicted hits or no usable clock, stay shared. Otherwise sample
up to seven shared blocks spaced over the input, skipping the final
possibly short block. For each sample, pack one private block and time
both layouts on the same rows in alternating order. Use private
accumulators and the selected kernel. Free the block before sampling
another. The existing retained-byte limit applies to sample blocks.
The estimator does not read table pages or change logical scan counts.

Take the median copy time and the median paired reduction saving in
nanoseconds per input block. Cap the saving at the median whole shared
scan time per block. Require at least 10% of that time in savings. Divide
1.5 times the estimated cost by the positive saving and round up. The
50% margin allows for colder destination pages and larger allocations.
Proceed only if the predicted remaining hits cover that many scans.
The ordinary post-conversion trial can still retire the compact copy.

A cost rejection leaves the current scan on shared columns. It does not
retry until a new streak begins. A sudden change from short to long runs
can delay an otherwise profitable conversion. The clock measures warm
blocks and includes timing noise. The estimate cannot guarantee savings.
A preflight failure also leaves the query on the shared path. The memory
limit and ordinary error and interrupt handling remain in force.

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
   the additional columns and slots. If the complete set of inputs for
   one query exceeds the byte budget, stream it from the start. If a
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
and COUNT on integer, REAL and grouped inputs. For the first sufficiently
large scan in each class, compare both implementations on the same seven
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
supported kernel, with the existing scalar path for unfiltered REAL sums
and targets without an explicit SIMD implementation. Forced portable and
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
space without retaining a partial result. A shared fill can reuse one
block per missing input and an optional conversion or mask buffer.
Autocommit without reuse and adaptive plans to stream use the pair
layout directly. A zero limit always streams. An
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
disabling column_scan or column_scan_reuse, `PRAGMA shrink_memory` or
`sqlite3_db_release_memory()` discards all entries. A local rollback
does not restore them.

## Hardware and counters

On Linux, both input arrays together target half the reported L1 data
cache. Without a usable hint the defaults are 2048 integer pairs or
1024 double pairs. Shared storage uses the double batch size for all
vectors to keep block boundaries identical, so two integer inputs use
about a quarter of L1. An integer paired with a REAL is exact in a double.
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
| compact_hits | Scans served by a derived pair, including timing trials |
| demotions | Derived copies dropped by the layout policy |
| promotion_skips | Copies abandoned due to the byte cap or allocation failure |
| compact_bytes | Portion of bytes used by the current compact copy |
| shared_ns | Median shared scan time at the last promotion, or zero |
| compact_ns | Median at the end of its compact trial, or zero |
| cost_checks | Candidate conversions submitted to the estimator |
| cost_rejects | Completed shared scans where the estimator vetoed conversion |
| sample_blocks | Blocks timed in the latest cost check |
| copy_ns | Median sample copy cost per block in nanoseconds |
| saving_ns | Estimated saving per input block, possibly negative |
| break_even | Additional hits to cover the adjusted cost, or 0 if unknown |
| forecast | Predicted remaining full hits at the latest check |
| prior_hits | Previous completed hit count for that key, or 0 if unknown |

The first 31 fields retain their original order. A shared input used in
both roles is counted once per query. A partial fill increments builds,
column_builds, column_reuses and partial_hits. A deferred scan that uses
the pair path does not count as a partial hit. A promotion counts as a
shared hit. A compact hit increments hits and compact_hits. It does
not increment column_reuses. The derived copy occupies no column slot.
Snapshot invalidation resets both layout medians. A demotion retains
the most recent timings until invalidation or the next promotion.

The last six fields describe the latest cost check until cache release.
A zero sample count can indicate a zero forecast, an unavailable clock
or a failed first sample. The check count includes attempts interrupted
before a decision. A cost rejection is separate from a failed full copy.

The decision is
`size`, `rejected`, `negative`, `budget`, `deferred`, `stream`, `build`,
`partial`, `hit`, `promote`, `compact`, `retire`, `cost`, `skip`, `fallback`, `empty`
or `error`. The retire decision records the compact hit that failed the
timing comparison. A query that never matches a scan leaves the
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
./stock-bench layout.db stock 2 layout > stock-trace.csv
./modified-bench layout.db shared 2 layout > shared-trace.csv
./modified-bench layout.db auto 2 layout > auto-trace.csv
./modified-bench layout.db cost 2 layout > cost-trace.csv
./modified-bench layout.db cost 2 history > cost-history.csv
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
cases comparing projection reuse, grouped and REAL workloads. Use
`tiny` with a 31-row database to study short scans, or `budget` with a
1,000,003-row database and a 10 MiB cap to test cache pressure. The
default run also exercises one new projection followed by four existing
ones. Its four initial fills occur outside the timer.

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
The `cost` setting adds the cost check. The `history` subset alternates
sparse and dense runs, including short bursts and changing run lengths.
It also varies predicate selectivity on the nullable column.

Run `make OPTS=-DSQLITE_ENABLE_COLUMN_SCAN testfixture` in a fresh
configured build directory and use
`./testfixture "$TOP/test/columnscan.test"` to test the enabled path.
