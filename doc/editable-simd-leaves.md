# Experimental editable leaf pages

This is a SQLite 3.55.0 research branch. Build it with
`SQLITE_ENABLE_NATIVE_BRANCH` to enable native rowid pages. Without this
option the normal SQLite format remains in use.

**Use disposable databases.** The enabled build requires the private
16-byte signature `SIMD leaves v03` plus a terminating zero. A stock SQLite
database and the earlier v02 format are incompatible with this build.
Create a fresh database and migrate rows with a logical export and import.
Keep the tools for the version that wrote each file. Replacing the header
alone can make the wrong parser interpret the pages.

## Build and exercise

With a C compiler, make and Tcl development files installed, start in the
repository root on Linux.

```sh
mkdir build-editable
cd build-editable
../configure --disable-shared
make -j2 sqlite3 testfixture OPTS=-DSQLITE_ENABLE_NATIVE_BRANCH
mkdir -p leaf-test
cd leaf-test
../testfixture ../../test/leafgroup.test
```

Use a separate build directory for stock SQLite. The test creates local
files. It checks page selection, growth, savepoint rollback, structural
edits, overflow, a reopen, and a scattered insert with large rowids.
The normal build skips the format-specific assertions.

## Layout

The existing 0x1d leaf retains a fixed cell stride and a dense array of
16-bit key differences. A 0x2d leaf stores 16 to 256 complete local cells,
each 12 to 255 bytes long. Rowids increase strictly and fit within a span
of 255. Overflow, auto-vacuum and page one are excluded.

Each descriptor consists of a width byte followed by a rowid difference
from the first key. As a little-endian unsigned integer it compares with
`difference << 8` independently of the width. Equality checks the high byte.
AVX2 and SSE2 implementations are selected on supported x86-64 compilers.
The scalar reader uses the same bytes. AVX-512 is unnecessary.

A full group has 32 descriptors (64 contiguous bytes). The first starts at
page offset 8. These are cache-line-sized runs with no alignment guarantee.
There are two bytes per group after the first for the payload end offsets.
Cell widths give a bounded prefix sum within one group. Payloads grow down
from their group end into the group's free space.

Once promoted, a resize that fits moves at most 31 adjacent cells. Initial
promotion can redistribute space across the leaf. A split, a new key, or
an edit that cannot fit may restore ordinary slots. A commit-time visitor
can repack eligible unreferenced dirty leaves using the existing writer
scratch page. The pager can still journal or flush a complete page.

For scattered writes, an eligible slotted parent may have a temporary
linear estimate of the child position. The search checks both available
bounds against the current separators before narrowing its interval.
A miss suppresses the estimate until another balance.

## Limitations

The read advantage depends on the rowid distribution, page shape and
workload. General SQL programs and writes can still slow down. This does
not accelerate arbitrary text or composite index keys. Standard-format
test fixtures with embedded database headers need compatible copies for
this experiment. Preserve their original failures separately when testing.
