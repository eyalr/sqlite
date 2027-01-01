# Adversarial benchmarks for the optional SQLite column scan mode

These benchmarks exercise cases where the optimizations in
[columnscan.md](columnscan.md) can become expensive or stop applying.
They use private in-memory databases and the public SQLite API.
Use a stock library at the same upstream revision and two builds with
`SQLITE_ENABLE_COLUMN_SCAN`. Give each library its own directory with
`sqlite3.c` and `sqlite3.h`. Keep the source checkout separate from
these build directories.

## Reproduce a comparison

The commands below run from a new work directory containing those
three directories. Set SRC to the path of the current source checkout.
They require Linux, GCC and Python 3. Choose a logical CPU allowed by
your host, or omit `--cpu` to let the scheduler decide.

```sh
for d in stock prior current; do
  flags=-DSQLITE_ENABLE_COLUMN_SCAN
  if [ "$d" = stock ]; then flags=""; fi
  gcc -O3 -DNDEBUG $flags -shared -fPIC "$d/sqlite3.c" -o "$d/libsql.so" -lm -ldl -pthread
  gcc -O3 -std=c99 -I"$d" "$SRC/tool/rowidbench.c" "$d/libsql.so" -o "$d/rowidbench"
done
python3 "$SRC/tool/rowidbench.py" --cpu 4 --stock stock/rowidbench \
  --prior prior/rowidbench --current current/rowidbench results
python3 "$SRC/tool/scanlimits.py" --cpu 4 --stock stock/libsql.so \
  --prior prior/libsql.so --current current/libsql.so results
```

The runners create raw CSV files exclusively. Use a fresh output
directory for another run. Pass `--rounds 1` for a smoke test. To check
the recorded results and regenerate the summaries without timing again, run the following commands.

```sh
python3 "$SRC/tool/rowidbench.py" --report results
python3 "$SRC/tool/scanlimits.py" --report results
```

## Rowid seeks

Each case runs a fresh process per engine, with 16,384 rows per table.
It prepares statements before timing, then replays the exact same order
twice on the same connection. Each pass measures a full transaction.
The first pass starts without learned rowid positions. Both passes
have the SQLite database in memory. Repeating a write increments the
same values a second time. The driver checks read values, misses,
all final keys and values, change counts and database integrity.
The runner compares operation counts, changes and read digests against
stock. Pager hits and VM steps are diagnostic data.

The default 24 paired rounds cover every permutation of stock, prior,
current with the mode off, and current with the mode on. Prior also
uses the mode. A new deterministic seed changes probe order each round.
A positive saving means current had a shorter median time. Wins and
quartiles compare matching rounds with prior. Compare each case to
itself across engines. The IN cases do different amounts of work.

| Cases | What to look for |
| --- | --- |
| dense, negative, seam | Consecutive keys starting at 1, near the signed minimum, or crossing 2^32 |
| step17, step257, aliases | Fixed strides of 17, 257 and 2^32. The last gives every key identical low bits |
| holes, jitter, curve | Gaps every five keys, random steps of 1 to 97, or increasing gaps |
| skew, bands | Two extreme groups of 512 keys each or 16 clusters separated by 2^44 |
| miss, mixed | Seek absent even keys on every probe or every second probe |
| tiny, large, variable | 512-byte or 64 KiB pages, or alternating 8-byte and 112-byte blobs every 128 rows on 4 KiB pages |
| hot, edges, forward, reverse | Revisit 32 keys or two endpoints, or walk consecutive keys with a reset after each lookup |
| alternate, collide, pairs | Alternate roots 2 and 3, alternate roots 2 and 6, or alternate pairs of probes on roots 2 and 6 |
| without | WITHOUT ROWID control that uses index keys |
| write, write17, write_skew, write_jitter | One prepared point update per key on four distributions |
| in1, in3, in17, in31 | One UPDATE driven by an ordered integer primary key table. Visit every key, every third, every third with spacing 17, or every 31st |

## Scan limits

Each engine loads the same 32,768-row fixture. The 12 rounds use all
six execution orders twice. The timer covers the public
`sqlite3_get_table` call, including prepare, execution and conversion
of the result to text. Each result must match stock. The raw output
includes every result. Inspect times per call, especially for very
short queries where prepare and result conversion can dominate.

The first read follows `PRAGMA shrink_memory`. Four more reads run in
the same transaction. Each reported repeat time is the median of the
four-call averages across rounds. The two write cases instead prime
the aggregate and time each autocommit UPDATE plus its following
SELECT. Both optional engines use adaptive planning, automatic layout
and cross-transaction reuse. The decision column uses the last measured
call in each phase. A call with no change in scan counters is marked
ordinary. A previous decision can persist across unsupported queries.

Compare ordered and permuted predicates, narrow values and periodic
wide values, nullable inputs, a late type change, and an expression on
the argument. Compare 32 groups with a 33rd group introduced near the
end, eight filtered sums with nine, and changes to unused versus
projected columns. A query that falls back can pay for both a partial
decode and a full ordinary scan. Compare the first and repeat phases
to distinguish that cost from a persistent limitation.

The additional shuffled cases keep nearly all bounds inside each
block's range. They exercise batches of 8, 9, 17 and 32 filters when
the summaries alone cannot answer the query. At 17 filters, compare
wide and nullable addends and a mix of inequalities and equality.
`last_term` has a final expression that should prevent recognition.
`late_text9` places text near the end of a column so a scan that
started successfully must discard its private results.

## Internal batching and manual splitting

```sh
python3 "$SRC/tool/filterbench.py" --cpu 4 --stock stock/libsql.so \
  --prior prior/libsql.so --current current/libsql.so results
python3 "$SRC/tool/filterbench.py" --report results
```

This separate experiment keeps the same ordered list of 8, 9, 16, 17
or 32 independent filtered sums. It compares one SELECT with a sequence
of SELECTs computing up to eight sums each inside a single read
transaction. Each method starts after clearing the retained columns.
A full expression scan warms the input pages before each measurement
without priming the packed columns. Over 24 rounds each strategy runs
first 12 times per engine and filter count. The eight-filter case is a
control with identical SQL. The timer includes
all SQL calls, result conversion and reassembly of each vector in Python.
The runner checks every vector against stock. Compare `single_ms`
across engines for the effect of internal batching. The `speedup` field
is the ratio of single to split time within one engine. V25 uses ordinary
execution above eight steps. V26 can process these statements internally
while keeping the same SQL and one result row. The split method remains
a control for deterministic sums in the same snapshot.

To isolate execution from SQL parsing and formatting, also run the
[prepared filters benchmark](columnscan.md#reproduction) on the same
randomized `create-layout` fixture for all engines. Check the result
hash and the build and hit counters on each call.

## V26 measurements

On an AMD EPYC 9V74 cloud host, V26 processed all the eligible steps
in one SELECT. These are medians in milliseconds on the 32,768-row
fixture using GCC 14.2, `-O3`, automatic layout, adaptive planning,
reuse and the AVX-512F kernel. Stock is SQLite 3.56.0 at
`b4ff217138a34a3b30a97721c01816e02b10a42a`. V25 is
`6fb23099fa8d624db95baa510acb32c0b7bcb18c`.

| Ordered sums | Stock first | V25 first | V26 first | Stock repeat | V25 repeat | V26 repeat |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 8 | 3.710 | 0.275 | 0.277 | 3.692 | 0.0155 | 0.0147 |
| 9 | 4.262 | 4.376 | 0.294 | 4.406 | 4.367 | 0.0165 |
| 16 | 7.599 | 7.749 | 0.310 | 7.703 | 7.695 | 0.0306 |
| 17 | 8.068 | 8.125 | 0.300 | 8.069 | 8.116 | 0.0328 |
| 32 | 14.621 | 14.914 | 0.365 | 14.700 | 14.814 | 0.0724 |

At each width above eight, V26 finished sooner than V25 in all 24
rounds for both phases. All 3,600 ordered result vectors agreed. With
32 filters, four explicit SELECTs on V26 took 0.0503 ms on repeat.
The single wide SELECT can still cost more when prepared on each call.

In the scan suite, shuffling the key reduced the value of the block
summaries. Nine sums took 4.188 ms on stock, 4.091 ms on V25 and
0.0274 ms on V26 on repeat. For 17 shuffled filters, wide addends,
nullable addends and mixed comparisons took 0.0506, 0.0498 and 0.0485
ms on V26. An unsupported last term kept ordinary execution. A late
text value forced replay and cost 4.590 ms on the first nine-filter call
versus 4.187 ms on V25. All 3,960 results matched across 22 cases.

In a separate prepared run with 8,195 randomized rows and 12 rounds,
nine sums averaged 0.00413 ms per repeated execution at the median
on V26, 0.0147 ms with AVX-512 disabled and 0.162 ms in the scalar
build. V25 took 1.306 ms and stock took 1.297 ms. Each eligible width
recorded one build and 127 hits per trial. These results apply to the
tested inputs and hardware.

A separate C check on the ordered 32-filter query timed preparation
and finalization independently from execution. One statement took
48.96 microseconds to prepare and finalize, versus 29.88 for the four
smaller statements combined. Reusing the prepared statements reversed
the result. One execution took 8.12 microseconds versus 9.41 for four.
These are medians of 24 rounds with 64 repetitions per method. Reuse a
prepared statement when running the same query with different bounds.

The rowid suite checked 6,144 transactions. On the second pass the
median time saving across the 32 cases was 1.36% against V25.
A broader 128-workload comparison matched 42,932 stock records.
It found lower median times in 86 cases, with a median saving of
1.13% against V25. Small differences on this host varied by run.
The largest initial loss was an 11.4% slowdown on six primed projections
over a million rows. In 24 additional paired rounds the median loss
was 2.9%. The first call with nine sums and a late type change remains
a specific risk for workloads that often fall back.
