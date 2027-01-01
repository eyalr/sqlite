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
  integer literal through 2147483647. Keys may be anywhere in the
  signed 32-bit range. Results are in ascending key order. Matching
  ORDER BY and positional GROUP BY are supported. The ordinary sorter
  handles NULL inputs, filters, HAVING, LIMIT, DISTINCT, descending
  order and complex expressions. Each cursor owns its results until
  reset or finalization.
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
both requested fields before reading them.

At the start of each block, check whether either input needs REAL
affinity. In the integer case the decoder receives constant zero REAL
flags so the compiler can remove the conversions and double stores.
Both cases use the same record parser.

V19 remembers one validated integer layout until the end of the block.
The header length and all serial types through the last requested field
must fit in eight bytes. Compare those bytes exactly after checking that
the current record contains at least eight bytes. Ignore trailing bytes
using a mask in memory order. Both requested integers must occupy one
to four bytes each. A match reuses the field ends and sign bits only
after checking the record covers both fields. If the last field ends
the header, the payload must end at that field as well.

Other records use the normal full header walk through the last requested
field. This includes changes to the length of any preceding field,
NULLs and integer constants encoded without data bytes. The temporary
layout holds no page pointers or values. It does not change the column
cache or the checks that invalidate it on a write.

For an integer stored in one to four bytes, read a big-endian word
ending at the last byte of the field. The first data byte has at
least three preceding bytes in the cell (the rowid, header size and
serial type). Mask off any prefix bytes
and subtract the sign bit to sign-extend the value. This reads no bytes
beyond the field. Use the regular decoder for wide integers and floating
point. For a shared input, provisionally count the whole run as non-NULL
and decrement once per NULL. Admission samples use the same decoder
without advancing the cursor.

Only local records with single-byte header length and single-byte serial
types through the last required column qualify. Missing fields, overflow
payloads and unsupported encodings restart the interpreter on the original
records. A failed projection can occupy a cache slot with no blocks to
avoid repeating a late fallback. No partial result is published. Errors
from B-tree operations and interrupts propagate.

## Sharing a column across queries

Use `PRAGMA column_scan_shared=ON` with `column_scan=ON` to retain
individual columns. The setting is independent of adaptive planning
and cross-transaction reuse. Changing the layout discards all entries
and any pending admission. Sharing is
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
also works. The cache holds input blocks and their summaries. Each
query evaluates its own predicate against the current snapshot.

Each vector is keyed by table root, physical column number and numeric
representation. Blocks from different columns cover the same input rows.
The last block allocates value space only for its actual rows. A block
containing both NULLs and values starts with a bitmap. A dense block
omits the bitmap. A shared block containing only NULLs retains just its
header with the logical row count. Skip that block for a numeric query
if either input has no values, but keep the two block lists in step.
Grouping still falls back to ordinary SQLite on any NULL input.

Each shared integer block uses two bytes per row if every value fits in
[-32768,32767], otherwise four. A single outlier widens just its own
block. The two operands may have different widths. REAL values always
use eight bytes. Integer SIMD filters sign-extend narrow inputs in
registers before comparing or summing. Portable C and SIMD tail loops
read the same signed values. Pairs use full-width vectors.

When a block needs a row scan, combine the two NULL masks first.
SIMD kernels mask out inactive lanes and the portable path tests the
same bits. Mixed integer and REAL queries keep each input in its own
type in both the shared and paired layouts. Compare a signed integer
with a floating-point bound by converting the operand in registers.
The conversion is exact for every supported integer. A REAL predicate
over an integer SUM uses its mask to select integer addends directly.
REAL sums still visit selected values in input order for compensated
addition.

Grouping reads the raw vectors and recomputes the totals on each
shared scan. That extra work can make repeated grouping slower
than the pair layout. Any NULL group input still requires the sorter.

Lookups promote resident inputs to the front of the LRU. While loading
a missing input, the engine reserves the resident input's bytes and slot.
New columns stay private until the complete scan has succeeded. Interrupts,
unsupported values, allocation failures and size limits cannot publish a
partial column. An unsupported projection can be remembered separately
without marking its individual inputs unusable for other projections.

## Filtered SUM and COUNT

Each retained numeric block has a range, a non-NULL count and, for
integer addends, a signed 64-bit total. In a pair the range describes
the predicate input. The count and total cover the rows surviving NULL
removal from both inputs. A shared column stores its own range, count
and total so it can serve in either role. Its integer range also
determines whether the values fit in 16 bits. NULL placeholders contain
zero. They can widen the range but never affect the sum or count.

The original scan validates every row. Summarize and store each new
shared block before evaluating the query. A build, a partial fill and
a cache hit can all use the same compact vectors and summaries. A
retained pair can also use its summary as soon as it is built.

Keep the decode buffers intact until storage for every new input in
the block succeeds. If the budget or an allocation prevents retention,
release the incomplete lists and continue from the current buffers.
Streaming uses the row kernels without depending on summaries. Changing
the bound or operator does not invalidate a summary.

* Check the normalized comparison against both ends of the range.
  For equality a bound inside the range may be absent. Only a constant
  range at the bound proves that every value equals it. Invert a
  decision only when it is conclusive.
* Skip a block if no value can match. If all values match, use the
  count or integer total when it covers exactly the contributing rows.
  A shared filter with NULLs can discard rows from a different addend
  column. In that case use the row kernel to honor both NULL masks.
  COUNT(*) needs only the predicate column.
* Scan the remaining blocks with the ordinary column kernels. This
  includes every potentially contributing block of a REAL sum. Never
  merge floating-point subtotals. An empty selection still produces
  NULL for SUM and zero for COUNT.

A single aggregate with FILTER can compile to the same eligible loop
as a WHERE comparison. For example, these two queries can share the
same blocks.

```sql
SELECT sum(y) FROM t WHERE x < 100;
SELECT sum(y) FILTER (WHERE x >= 200) FROM t;
```

Ordered or clustered values often give a conclusive decision. If nearly
every block spans the bound, checking the range adds work. Summaries share
the lifetime and memory limit of the cached values. Logical scan counts,
row limits and interrupt checks still include blocks skipped by the kernels.

## Multiple filtered aggregates

Compatible steps share one scan, including when a statement contains
more than eight filters. Use a separate FILTER on each aggregate.
For example, prepare this statement once and change the four integer
bounds on each execution.

```sql
SELECT sum(y)   FILTER (WHERE x < ?1),
       sum(y)   FILTER (WHERE x < ?2),
       count(y) FILTER (WHERE x < ?3),
       sum(y)   FILTER (WHERE x < ?4)
FROM t;
```

Each step must read the same filter and argument columns with the same
affinities. COUNT(*) uses the filter column as its argument. It can
share with SUM(x) for a filter on x. Mixing it with SUM(y) would discard
rows where y is NULL and therefore requires ordinary execution. SQLite
can merge duplicate steps before this check.

The VDBE checks the entire loop, including the jump on a failed comparison,
the aggregate function and its matching finalizer. If any term fails,
run the original program. A common WHERE on multiple aggregates, DISTINCT,
a different argument or an extra expression can prevent recognition.
All results remain private until every block has succeeded. The builds,
hits and streams counters count scans, regardless of the number of results.

The VDBE counts the aggregate finalizers to size the array of private
accumulators. Up to eight steps use the existing stack storage. A wider
query uses one temporary allocation proportional to the number of
distinct steps. If that fails, SQLite runs the original program. The
array is released before the first result row. It does not increase the
retained column cache or change SQLite's statement limits.

For each block, test each comparison against the summary when available.
Queue unresolved filters eligible for guarded accumulation in batches
of eight. Flush a full batch immediately and any remainder at the end
of the block. Other comparisons use their normal kernels on the same
data. This lets an equality test appear among range filters without
disabling packing for the other terms. Scalar and AVX2 builds also
share the decoded inputs across all steps. Each REAL sum receives
its selected values in row order.

The query stays in a single statement, with one scan of the B-tree on
a full cache miss. Interrupts are checked between blocks and every 32
terms within a wide block. The statement's existing output bytecode
preserves the order of results, including repeated expressions.

### Guarded integer accumulation

For normalized integer less-than tests, AVX-512F can reuse each load
across groups of eight, four or two filters. Each 32-bit lane holds a
24-bit sum above an 8-bit count. Let D be the number of complete
16-row vectors in this block. Require D < 256 so the count cannot
carry into the sum. Scalar code processes the remaining rows.

* For a signed 16-bit addend, add 256 times the value plus one for
  each match. The signed sum lies between -8,355,840 and 8,355,585.
  Recover it with an arithmetic shift. This path needs no range test
  or baseline adjustment.
* For a retained shared 32-bit addend, use its own summary.
  Let L and H be the block minimum and maximum. Check in 64 bits that
  D times (H - L) is strictly below 2^24. For each match, use the
  nonnegative difference from L in place of the value. Recover the
  unsigned sum with a logical shift. The 16 sums together fit in 28
  bits. Restore L times the filter's vector match count in 64 bits
  before processing the scalar tail.

V18 combines each filter's count and sum in one horizontal reduction.
Extract the sixteen counts and signed or unsigned subtotals. Interleave
them in 64-bit words with the count in the low half. Add the two sets
of eight pairs, then sum those eight words. The total count cannot
exceed 16 times 255, so it cannot carry into the high half. Even the
largest possible sum of sixteen unsigned 24-bit subtotals is below
2^28. Read the high half as a signed value to preserve negative sums.
Apply the minimum correction for wider values after the reduction.

Complete vectors need no scalar work. If rows remain, process them
after reducing every filter in that group. Filters that cannot use
packing go through the same kernel selection as a single comparison.

For example, 1,024 rows give D = 64 and allow a span of 262,143.
The bounds apply even if the filter selects neither endpoint. NULLs
never contribute. Their zero placeholders can widen the stored range
and make the test conservative. A paired block has a range for its
filter, which cannot in general bound the addend. Use the ordinary
kernels for missing summaries, excessive spans, large batches, REALs
and other comparisons. Test each block independently, so one outlier
cannot disable packing on the next block. The cached values, memory
limit and projection keys are unchanged.

## Group by distinct integer key

Both layouts feed the same accumulator after the decoder releases its
borrowed B-tree page. Each slot holds the complete signed key, a row
count and a signed 64-bit sum. Zero count marks a free slot. The limit
of INT_MAX rows bounds the count and the sum of signed 32-bit inputs.
For k % d, group by SQLite's signed remainder but keep the original
addend. COUNT(*) reads k for both inputs, so a retained projection can
also answer SUM(k). A different addend has its own projection key.

The table starts at 64 slots. Use the high bits of a multiplicative
hash for the initial slot and an odd stride for later probes.
Every slot is reachable in a power-of-two table. Compare complete
keys on collisions. Double the table when a new distinct key would
take it above half full. Key spacing and the point in the scan at
which a new key arrives do not affect eligibility.

Compact occupied slots into the front of the table once at the end of
the scan. Four stable counting passes on successive bytes order the
distinct keys. Flipping the sign bit puts negative keys first. The
spare half of the table supplies the other sort buffer. For N rows
and G groups, expected work is O(N + G) with O(G) working storage.
Hash collisions can increase the probe cost. Sorting, copying and
returning G rows can dominate execution when most keys are distinct.

The slot array is bounded by the larger of SQLITE_COLUMN_SCAN_LIMIT
and 64 KiB, even with retention turned off. With 16-byte slots and
the default 64 MiB setting, it holds at most 2,097,152 groups. Growth
temporarily needs both arrays. This workspace is per active cursor
and separate from the connection's retained byte budget. If growth
fails or an unsupported record appears, discard the partial totals
and start ordinary execution before returning any row.

A grouped pair can retain one sorted array containing only occupied
slots plus its headers. Failure to retain it still leaves the cursor
with a complete result. On a hit, copy the compact array into the
cursor so cache eviction during output cannot invalidate it. A shared
scan keeps the input vectors instead and can reuse them with different
divisors or addends.

## Automatic layout selection

Build with the same compile option and enable these connection settings.

```sql
PRAGMA column_scan = ON;
PRAGMA column_scan_auto_layout = ON;
PRAGMA column_scan_auto_layout;
```

The last statement should return 1. Automatic selection takes precedence
over `column_scan_shared`. It works with or without adaptive planning.
All switches default to OFF. Changing either layout switch clears the
cache and pending admission. Autocommit still streams unless
`column_scan_reuse` is enabled.

For scans that can retain inputs, use the following rules.

* Scalar SUM and COUNT share individual columns. Changing the predicate
  or swapping two inputs can reuse them even when some rows contain NULL.
* GROUP BY reuses matching sorted totals when available. For a first
  grouping of an uncached key, accumulate those totals during the scan.
  A hit copies the distinct groups directly into a fresh cursor.
* If the same key is already present as a raw column or a different
  grouping, use shared columns. Decode only the missing inputs. When
  both are present, the query can skip the B-tree entirely. Additional
  divisors can use the same raw values.

All entries use the same eviction and snapshot rules. A pair takes one
slot and is keyed by table root, ordered physical columns, affinities,
grouping mode and divisor. A grouped entry contains sorted totals.
It cannot supply a raw column to a new scalar query. Repetition alone
never triggers a layout conversion.

The order of queries matters. For example, with empty storage,
`SELECT sum(y) FROM t WHERE x<10` followed by
`SELECT x%8,sum(y) FROM t GROUP BY 1` can use a single scan. In the
reverse order, the scalar query must read the table again. The pair and
the two shared inputs can then coexist. A grouped pair uses 16 bytes
per distinct key beyond its headers on typical builds. If many different
grouping expressions use the same raw columns, disabling automatic
selection and enabling `column_scan_shared` can save a scan. For repeated
filters with many NULLs, fixed pairs can save work by dropping masked
rows during loading.

For compatibility, `PRAGMA column_scan_cost_aware` accepts and returns
the legacy setting. It has no effect from V7 onward.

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
   Reject unsupported records. Save a negative entry only when retention
   is available and there is a free slot. These extra seeks can cost
   more on cold storage.
   Rewind before scanning. A sample cannot establish that every record
   qualifies, so the decoder still checks every row. A late unsampled
   exception can still require the ordinary scan as well.
3. Estimate the number of blocks using the packed width and batch size.
   With shared storage, reserve existing input bytes and estimate only
   the additional columns and slots. Estimate dense two-byte integer
   blocks and eight-byte REAL blocks. Check the actual width, bitmap
   and row count before allocating each retained block. If the estimate
   exceeds the byte budget, stream from the start. Grouped pairs check
   their actual byte cost after counting distinct keys. If the estimated
   cost or slot count predicts eviction, stream on the first request
   and permit admission on a repeat. The connection keeps
   a single pending key. Hits do not replace it. A different deferred
   request replaces it, and an ordinary admission or cache invalidation
   clears it. The hard memory and row limits are enforced independently.

These thresholds are conservative heuristics for this prototype. They
are not cost estimates derived from ANALYZE. Turning off adaptive mode
clears its pending request. Retained
projections remain valid under the ordinary retention rules.

## SIMD selection and integer accumulation

Choose the widest compiled kernel supported by the current CPU. The
initial scan decodes integers into 32-bit buffers. A stored block can
use 16-bit inputs and NULL masks from its first evaluation. Since V12,
timings from the first scan no longer determine how subsequent queries
run. The adaptive setting controls admission, sampling and streaming.
Grouping uses portable integer operations on all targets. It reports
scalar, as do unfiltered REAL aggregates.

For a signed 16-bit addend, every partial sum of a block fits in a
signed 32-bit lane. Even 16,384 copies of −32,768 sum to −536,870,912.
Use 32-bit lanes for these blocks and 64-bit lanes for wider inputs.
The running integer aggregate is always 64-bit. The two inputs may
have different widths. Masks are applied before adding or counting.
No extra SIMD instruction set is required for narrow accumulation.

## Memory and lifetime

In the default mode, autocommit uses one scratch block. An explicit
read transaction can retain up to four projections, keyed by table root
page, physical columns, affinities and grouping transformation. Different
bounds and comparisons can reuse the same arrays. The least recently used
entry is evicted when slots or bytes run out. Shared mode allows eight
single-column entries, the same maximum number of distinct inputs as
four disjoint pairs. Automatic mode allows eight entries in total,
including both columns and pairs. Each negative entry takes one slot.
A column used in both roles takes just one slot in shared mode.

The shared limit for these projections on one connection is 64 MiB in
addition to the pager cache. Override it with `SQLITE_COLUMN_SCAN_LIMIT`
in bytes (0 to 2147483647). It counts requested block bytes, excluding
allocator overhead, cursor results and scratch space. An oversized scan
can evict other entries while building. It then finishes in scratch
space without retaining a partial result. A shared scan makes one
allocation for a bitmap and one decode buffer per missing input.
Each decode buffer holds a header, one bitmap and a batch of doubles.
A fully cached shared scan needs only the bitmap for decoding. Grouping
also uses the [cursor workspace](#group-by-distinct-integer-key). If a
stored block cannot fit or its allocation fails, release the unfinished
lists and finish the scan in these buffers. If scratch allocation fails,
use ordinary SQLite. Autocommit without reuse and adaptive plans to
stream use the pair layout directly. A zero limit disables retention.

Size the retention budget per connection. For example, on a 64-bit
build with a 32 KiB L1 data cache, two dense integer columns of
1,000,003 small values use 4,078,172 retained bytes. This includes
977 headers of 40 bytes per column. Sixteen independent readers would
retain about 62 MiB for those columns in addition to their page caches.
Use `PRAGMA column_scan_stats` to check actual retained bytes. For a
pool with little repeated work, end each read transaction promptly
and leave cross-transaction reuse disabled.

By default, COMMIT and ROLLBACK end reuse. The connection-local
`PRAGMA column_scan_reuse=ON` also retains projections across transactions
and in autocommit. No page references, locks or snapshots are kept for
this purpose. On opening the next main B-tree transaction, SQLite has
acquired its normal locks and checked the file header or WAL snapshot.
The cache checks the same version as `PRAGMA main.data_version`. A change
from another connection invalidates all entries, even if that connection
only wrote an unrelated table. A reader already in a WAL transaction
continues to see its own snapshot.

### Local writes with reuse enabled

With `column_scan_reuse` enabled, a local commit can keep columns from
other tables. V21 also keeps unaffected columns of the updated table.
Enable reuse before preparing the UPDATE. For example, the second SELECT
can use both retained inputs even if the update rewrites every record.

```sql
PRAGMA column_scan=ON;
PRAGMA column_scan_reuse=ON;
SELECT sum(y) FROM readings WHERE x < 100;
UPDATE readings SET reviewed=1 WHERE reviewed=0;
SELECT sum(y) FROM readings WHERE x < 200;
PRAGMA column_scan_stats;
```

For an ordinary rowid UPDATE that preserves row positions, the compiler
records the SET columns in a bit mask on the table's OpenWrite instruction.
Opening the cursor discards each cache entry that uses a marked column.
This includes negative results and pending admission. A pair or group
summary depends on both fields. With shared columns, changing only y
can leave x available for a partial fill. Each trigger or cascading
action uses its own write cursors. Even an assignment of a column to
itself or a write that matches no rows can invalidate that column.

Each connection keeps a 32-bit summary of the fields used by cached
entries and pending admission. Field i sets bit (i modulo 32). When no
word in the SET mask overlaps this summary, OpenWrite skips the cache
walk. Otherwise it checks the table root and full field numbers, then
rebuilds the summary from the surviving entries. For example, after
discarding the only entry that uses y, repeated writes to y can skip
the walk. Tables share the summary. Fields 32 positions apart share a
bit, and eviction can leave a bit set. These cases can cause an extra
check without discarding unrelated entries.

Without a mask, opening a main table for writing discards all its
entries. This includes inserts, UPSERT, deletes, rowid changes, possible
replacement of another row, updates of tables with generated columns,
updates requiring a separate delete for foreign keys and writable
incremental BLOBs. A whole-table DELETE also invalidates the table when
SQLite clears its B-tree without opening a cursor. Scans during a main
write transaction use ordinary SQLite. Rolling back to a savepoint
does not restore discarded entries.

Writing the main schema, dropping a B-tree, replacing or closing the
main database, writing raw main pages through `sqlite_dbpage`, a full
main write rollback or a failed second commit phase clears the cache.
Disabling column scans or reuse, `PRAGMA shrink_memory` and
`sqlite3_db_release_memory()` also discard all entries.

### Rowid cursor locality

With `column_scan=ON`, reads and writes can reuse a position learned
by an earlier seek on the same table leaf. This works with or without
`column_scan_reuse`. The existing same-key, adjacent-key and right-biased
searches keep their usual behavior.

The first successful seek to a nonzero slot estimates the spacing
between keys from that rowid and the first rowid on the leaf. If the
spacing exceeds 255, SQLite drops enough low bits to make it fit in
one byte. It records the shift, spacing and low 32 bits of the shifted
first key. The two new bytes fit in existing page-header padding on
the tested 64-bit build. Dense keys need just a subtraction. Larger
steps use the rounded distance divided by the step. For example, a
leaf starting at 101 with a stride of 17 predicts slot 5 for 186.

SQLite bounds-checks the predicted slot and compares the complete
signed rowid. If a live cursor finds an exact match on its current
leaf, it keeps its path. Otherwise it descends from the root as usual.
On the destination leaf, the prediction only changes the first probe
of the binary search. Gaps, page edits, rollback and collisions in
the low bits can make predictions miss.

The hint holds no pointers. It never keeps a page pinned, opens a new
cursor or queues a write. A reset still closes the statement's cursors.
Separate executions can benefit while the page stays in the pager
cache. The hint does not change SQL execution order, trigger order,
journal or WAL processing, or the on-disk page format. It does not
apply to index keys or WITHOUT ROWID tables. Scattered writes that
keep evicting their target pages may see little benefit.

### Finding the child of an interior table page

With `column_scan=ON`, ordinary rowid seeks can use the same hint on
reads and writes. A separator on an interior table page gives an upper
bound on the rowids of the child to its left. The task is to find the
first separator greater than or equal to the requested rowid, or the
rightmost child if all separators are smaller.

On a repeat visit to a page with at least 64 separators, SQLite samples
16 evenly spaced separators including both ends. It chooses a base
and shifts all distances by the same amount to fit in 15 bits. Normally
the base is the first separator. If the inner 14 samples span less
than the full range divided by 32768 (rounded down), the second
separator becomes the base. SQLite scales the inner samples and
clips the outer values that fall outside the representable range.
This preserves useful differences when extreme keys dominate the span.
Four such values fit in a 64-bit word with one guard bit each. The
guarded subtraction compares the query with all four samples without a
borrow between fields. SQLite counts the smaller samples and interpolates
between the two surrounding positions to predict a child.

This borrows the packed rank operation from fusion trees. The samples
use a common shift and can tie. Only the current page can establish
the correct child. SQLite verifies that the preceding separator is
strictly smaller and the following separator is at least the requested
rowid, wherever those neighbors exist. A failed check resumes ordinary
binary search. Eight consecutive misses stop predictions for that entry
until replacement or a change in the separator count. This can happen
when rowids are highly skewed or the page has been rewritten.

A build with `SQLITE_ENABLE_COLUMN_SCAN` reserves four entries per B-tree
handle, 192 bytes total on the tested 64-bit build, even when the mode
is off. The page number selects a preferred slot. If a different page
occupies it, the next slot can serve an existing match or take a new
entry if empty. This avoids some conflicts between hot roots.
These entries contain no pointers or child page numbers. Their
contents can go stale across eviction, rollback or a change of snapshot
without affecting the result. The hint does not apply to right-biased
searches, index keys or WITHOUT ROWID keys. It makes no change to the
SQL interface, disk format, ordering of writes or transaction handling.

See the [adversarial benchmarks](rowidbench.md) for workloads that
test page collisions, spacing, skew and aggregate limits.

## Hardware and counters

On Linux, the two input arrays together target half the reported L1
data cache. Without a usable hint the defaults are 2048 integer pairs or
1024 double pairs. Shared storage uses the double batch size for all
vectors to keep block boundaries identical. Two dense integer inputs
occupy about one eighth to one quarter of L1, depending on width.
GCC and Clang x86-64 builds select AVX-512F, AVX2 or portable C at runtime.
Other targets use portable C. Define `SQLITE_COLUMN_SCAN_SCALAR` to omit
both explicit SIMD kernels or `SQLITE_COLUMN_SCAN_NO_AVX512` to omit just
the 512-bit kernels. Compiler auto-vectorization is independent.

Prepare a fresh `PRAGMA column_scan_stats` to snapshot the connection.
With virtual tables enabled, the following query can also report the
latest decision and cumulative counters.

```sql
SELECT decision, builds, hits, partial_hits, entries, bytes
FROM pragma_column_scan_stats;
```

| Column | Meaning |
| --- | --- |
| builds | Scans that admitted one or more new inputs |
| hits | Queries that found all their inputs in retained blocks |
| streams | Scans completed without retaining blocks |
| fallbacks | Speculative attempts abandoned for ordinary execution |
| bytes | Currently retained block bytes |
| batch_rows | Target input rows per block in the latest attempt |
| kernel | Selected row kernel, even when summaries answer every block |
| entries | Occupied slots, including negative entries |
| evictions | Entries displaced by slot or byte pressure |
| grouped | Successful grouped scans |
| real_scans | Successful scans with a REAL input |
| bypasses | Size-based decisions to run ordinary bytecode |
| probes | Scans that started validation sampling |
| rejections | Samples that ruled out packing |
| budget_streams | Plans to stream because the estimate exceeded the cap |
| deferred | Plans to stream to avoid displacing retained data |
| calibrations | Retired in V12, always zero |
| decision | Decision on the last eligible attempt |
| estimated_rows | Last estimate, capped at INT_MAX, or 0 without an estimate |
| avx2_ns | Retired in V12, always zero |
| avx512_ns | Retired in V12, always zero |
| column_builds | Individual shared columns admitted |
| column_reuses | Resident columns used by successful shared scans |
| partial_hits | Shared scans that read one resident and one missing input |
| promotions through compact_bytes | Five retired conversion counters, always zero |
| shared_ns through prior_hits | Ten retired timing and forecast fields, always zero |

All 39 fields retain their original order. The final fifteen are
promotions, compact_hits, demotions, promotion_skips, compact_bytes,
shared_ns, compact_ns, cost_checks, cost_rejects, sample_blocks, copy_ns,
saving_ns, break_even, forecast and prior_hits.

A shared input used in both roles is counted once per query.
A partial fill increments builds, column_builds, column_reuses and
partial_hits. A deferred scan that uses the pair path does not count
as a partial hit. A pair increments builds or hits without changing
the shared column counters.

Possible decisions include `size`, `rejected`, `negative`, `budget`,
`deferred`, `stream`, `build`, `partial`, `hit`, `fallback`, `empty` and
`error`. An ineligible query leaves the
previous decision in place. A probe rejection is separate from a fallback
after packing has started.

The kernel names are scalar, avx2 and avx512f. FULLSCAN_STEP counts
logical steps. VM_STEP counts executed opcodes.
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
./stock-bench layout.db stock 1 filters > stock-filters.csv
./modified-bench layout.db auto 1 filters > auto-filters.csv
```

The `filters` mode measures 2, 4, 8, 9, 16, 17 and 32 filtered sums over
the same integer inputs. With `create-layout`, both fit in signed 16 bits.
The first threshold changes at each execution. The other thresholds are
spread across the input range. Each trial records 128 executions per
width. Compare step 1 separately from the mean of steps 2 through 128.
Check the result hashes against stock and confirm one build and 127
hits per width in automatic mode.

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
initial fill. Counter snapshots occur outside the timer. The
`auto` setting enables automatic layout selection and adaptive planning.
The `cost` setting is for benchmarking the older V6 build. From V7 onward it
has the same effect as `auto`. The `history` subset alternates
sparse and dense runs, including short bursts and changing run lengths.
It also varies predicate selectivity on the nullable column.

The `kernels` subset uses the same fixture. It runs 32 calls per
transaction for each of eight numeric cases and fourteen grouped SUM
and COUNT cases. The latter use a remainder modulo 1, 2, 4, 8, 9, 16 or
32. Every case starts with empty decoded storage. Use steps 17 through
32 to measure steady reuse separately from setup.

Run `make OPTS=-DSQLITE_ENABLE_COLUMN_SCAN testfixture` in a fresh
configured build directory and use
`./testfixture "$TOP/test/columnscan.test"` to test the enabled path.
