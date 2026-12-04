# Heap Memory Manager (HMM)

A custom heap allocator in C for Linux that replaces `malloc`, `free`, `calloc` and `realloc`. It gets memory from the OS with `sbrk`, tracks free blocks with an intrusive doubly linked free list, and uses best-fit allocation with block splitting, coalescing and heap shrinking.

Flowcharts for `HmmAlloc` and `HmmFree` are in [`HMM_Flowcharts.pdf`](HMM_Flowcharts.pdf).

## Contents

1. [Features](#features)
2. [Project layout](#project-layout)
3. [Data structures](#data-structures)
4. [Allocation algorithm in detail](#allocation-algorithm-in-detail)
5. [Free algorithm in detail](#free-algorithm-in-detail)
6. [Worked example](#worked-example)
7. [Design choices](#design-choices)
8. [Build](#build)
9. [Tests](#tests)
10. [Use the allocator](#use-the-allocator)
11. [Limitations](#limitations)

## Features

- Best-fit search over the free list
- Block splitting, with a minimum useful leftover
- Coalescing with both the next and the previous block on `free`
- 16-byte header and 16-byte aligned user pointers
- Free-list pointers share memory with user data (union), so allocated blocks pay no pointer overhead
- Heap grown in 128 KB chunks and shrunk only when a large free tail exists, to minimize `sbrk` calls
- Return values of `sbrk` are checked, and requests that would overflow are rejected
- Drop-in replacement through static linking or `LD_PRELOAD`

## Project layout

```
inc/Hmm.h              public interface (HmmAlloc, HmmFree, hmmCalloc, hmmReAlloc, hmmSize)
inc/hmmneeds.h         internal block header, helpers and declarations
src/HmmAlloc.c         allocation, free list, split, merge, heap growth and shrinking, calloc, realloc, size
src/HmmFree.c          HmmFree
src/heapWrappers.c     malloc/free/calloc/realloc wrappers (provided, unchanged)
test/main.c            provided test program (hmm_test)
tlpi_test/free_and_sbrk.c  program-break test from the TLPI book
tlpi_test/tlpi_hdr.h       minimal replacement for the book's tlpi_hdr.h
Makefile
HMM_Flowcharts.pdf     flowcharts for HmmAlloc and HmmFree
```

## Data structures

### Block layout

The heap is one contiguous region made of blocks that sit back to back. Every block starts with a 16-byte header, followed by its data area:

```
 offset 0            offset 8             offset 16
 +-------------------+--------------------+------------------------------+
 | size              | prevsize           | data area                    |
 | (bit 0 = free)    | (previous block's  | user data while allocated,   |
 |                   |  data size)        | next/prev pointers if free   |
 +-------------------+--------------------+------------------------------+
 |<------ header: 16 bytes ------------->|<-- size bytes -------------->|
```

| Field | Meaning |
|---|---|
| `size` | Data size of this block in bytes. Always a multiple of 16, so the low 4 bits are free. **Bit 0 is the free flag** (1 = free, 0 = allocated). The real size is `size & ~15`. |
| `prevsize` | Data size of the block physically before this one in memory. `0` for the first block of the heap. |
| data area | The memory handed to the user. The user pointer is `block + 16`. |

The total length of a block is `16 + data size`, so the next block in memory starts at `block + 16 + data size`, and the previous block starts at `block - 16 - prevsize`.

### The union (why allocated blocks cost only 16 bytes)

A free block must be linked into the free list, so its data area holds two pointers, `next` and `prev` (16 bytes). An allocated block is not in the list, so nothing reads those pointers, and the same 16 bytes become the start of the user's data.

```
free block:       [ size | prevsize | next | prev | ...unused...      ]
allocated block:  [ size | prevsize | user data ...................... ]
                                      ^ same bytes, different meaning
```

The rule that keeps this safe: **the allocator only reads `next`/`prev` of a block whose free flag is set.** `size` and `prevsize` are outside the union and are always valid. Because a free block must always have room for the two pointers, **every block has at least 16 data bytes**.

### Global state

| Variable | Meaning |
|---|---|
| `freelisthead` | First block of the doubly linked free list (`NULL` when empty) |
| `lastheapblk` | The last block in memory (highest address), free or allocated |
| `heapend` | Address just past the last block, i.e. the end of the heap |

The free list is *intrusive*: the nodes are the free blocks themselves, so the allocator never calls `malloc` for its own bookkeeping. It is ordered by insertion (new blocks go to the front), not by address. Address order is tracked separately through `prevsize` and `size`.

### Invariants

The algorithms below keep these true at all times:

1. Every block size is a multiple of 16 and at least 16.
2. Blocks are contiguous, with no gaps, from the heap start to `heapend`.
3. Every block's `prevsize` equals the data size of the block before it (0 for the first).
4. A block is in the free list if and only if its free flag is set.
5. **No two free blocks are adjacent in memory** (they are always merged).
6. `lastheapblk` is the block that ends exactly at `heapend`.

## Allocation algorithm in detail

`HmmAlloc(size)` runs these steps:

### Step 1: reject invalid requests

- `size == 0` returns `NULL`.
- If `size` is so large that rounding up or adding the header would overflow `size_t`, return `NULL`. (Without this check `roundto16` could wrap around to a tiny number and hand out a block far smaller than requested.)

### Step 2: round the size

```
needsize = (size + 15) & ~15        // round up to a multiple of 16
```

Examples: 1 becomes 16, 16 stays 16, 17 becomes 32, 40 becomes 48. Rounding happens **once**, here, and the rounded value is passed to every later step so they all agree. It also guarantees the 16-byte minimum and keeps every block start 16-byte aligned.

### Step 3: best-fit search (`searchbestfit`)

Walk the whole free list and remember the **smallest block whose real size is >= `needsize`**. A block replaces the current best only if it is strictly smaller than it. The function only finds a block; it does not remove it.

- A list with no fitting block returns `NULL`.
- Best fit wastes less space than first fit, at the cost of scanning every free block.
- All comparisons use the real size (`size & ~15`), never the raw field, so the free flag cannot corrupt the comparison.

### Step 4: grow the heap if nothing fits (`heapgrow`)

If the search returned `NULL`:

1. `growsize = max(needsize + 16, 128 KB)`. Asking for large chunks keeps the number of `sbrk` system calls low.
2. On the very first call only, read the current break with `sbrk(0)` and compute `padding` so the heap starts 16-byte aligned: `padding = roundto16(break) - break`.
3. Call `sbrk(growsize + padding)`. If it fails (returns `(void *)-1`) nothing has been modified and `HmmAlloc` returns `NULL`.
4. Build one new free block at `old break + padding`:
   - data size = `growsize - 16`
   - `prevsize` = real size of the old `lastheapblk` (or 0 if this is the first block)
5. Update `heapend` and `lastheapblk`, and insert the new block into the free list.
6. If the old last block is free and ends exactly where the new block starts, **merge them** so the invariant "no two free blocks are adjacent" holds. `heapgrow` then returns the merged block, which is guaranteed to hold at least `needsize` bytes.

### Step 5: take the block out of the free list (`removefreeblk`)

Unlink the chosen block from the doubly linked list and clear its free flag. Three cases are handled: it is the head (update `freelisthead`), it is the tail (clear the previous block's `next`), or it is in the middle (link its neighbours to each other). The block is removed **before** it is split or handed out, because afterwards its data area belongs to the user.

### Step 6: split off the unused tail (`splitblk`)

If the chosen block is bigger than needed, give the user only what they asked for and keep the rest as a new free block.

```
split only if:   blocksize >= needsize + 16 (new header) + 16 (minimum data)
```

When the condition holds:

```
before:  [hdr][............... blocksize data ...............]

after:   [hdr][ needsize data ][hdr][ leftover data ]
          ^ returned to user    ^ new free block
                                leftover = blocksize - needsize - 16
```

1. The leftover header starts at `block + 16 + needsize`.
2. Its size is `blocksize - needsize - 16` (it pays for its own header), and its `prevsize` is `needsize`.
3. The block after the leftover (if any) now has a stale `prevsize`, so it is set to the leftover's size. If there is no block after it, the leftover becomes `lastheapblk`.
4. The user's block is shrunk to `needsize`, and the leftover is inserted into the free list.

If the condition does not hold, the leftover would be too small to be a valid block, so **the user keeps the whole block** and its size is left unchanged. That avoids creating useless slivers.

### Step 7: return the pointer

Return `block + 16`. Since every block starts 16-byte aligned and the header is 16 bytes, the user pointer is 16-byte aligned, which is what `malloc` promises on x86-64.

### Other allocation functions

- `hmmCalloc(n, size)`: rejects `n * size` overflow (checked with a division, not a multiplication), calls `HmmAlloc`, then zeroes the block with `memset`.
- `hmmReAlloc(ptr, size)`: `ptr == NULL` acts like `HmmAlloc`; `size == 0` frees and returns `NULL`; if the block is already large enough it returns the same pointer; otherwise it allocates a new block, copies the old data, frees the old block, and returns the new one. If the new allocation fails the old block is untouched.
- `hmmSize(ptr)`: returns the real data size of the block, which can be larger than requested because of rounding.

## Free algorithm in detail

`HmmFree(ptr)` runs these steps:

1. **Validate.** `NULL` is ignored. The header is found with `ptr - 16`. If the block is already marked free (a double free), return.
2. **Insert.** Put the block at the front of the free list and set its free flag.
3. **Merge with the next block** (`mergeblk(blk)`):
   - The next block starts at `blk + 16 + size`. It exists only if that address is below `heapend`.
   - If it is free: remove it from the free list **first** (while its header is still intact), then grow `blk` by `16 + nextsize`. Its header simply becomes part of `blk`'s data area.
   - Fix whatever follows the merged block: its `prevsize` becomes the new size, or `lastheapblk` becomes `blk` if nothing follows.
4. **Merge with the previous block.** If `prevsize != 0`, the previous block's header is at `blk - 16 - prevsize`. If it is free, call `mergeblk(prev)`. That routine sees `blk` as its free next neighbour and absorbs it, so no separate "merge backwards" code is needed. The order matters: merging with the next block first keeps `blk` a valid header for as long as it is used.
5. **Shrink** (`heapshrink`). If the last block in memory is free and at least 256 KB, keep one 128 KB chunk and return the rest to the OS with a negative `sbrk`. The break is lowered only if `sbrk(0)` still equals `heapend`, and the return value is checked before any bookkeeping changes. Keeping a chunk and using a threshold avoids moving the break up and down on every malloc/free pair. The tail block stays in the free list with a smaller size, so no list surgery is needed.

## Worked example

Fresh heap, no memory yet. A request for 40 bytes, then one for 100:

**`HmmAlloc(40)`**: `needsize` = 48. The free list is empty, so `heapgrow` asks for 128 KB and creates one free block of 131056 data bytes. It is removed from the list and split: the user gets 48 bytes, and the leftover has 131056 - 48 - 16 = 130992 bytes.

```
[hdr|A: 48 data (user)][hdr|T: 130992 data (free)]
```

**`HmmAlloc(100)`**: `needsize` = 112. Best fit finds `T` (the only free block). It is split again: the user gets 112 bytes, and the new leftover has 130992 - 112 - 16 = 130864 bytes.

```
[hdr|A: 48 (user)][hdr|B: 112 (user)][hdr|T: 130864 (free)]
```

**`HmmFree(A)`**: `A` goes into the free list. Its next block `B` is allocated, so no merge. `prevsize` is 0, so there is no previous block.

```
[hdr|A: 48 (free)][hdr|B: 112 (user)][hdr|T: 130864 (free)]
```

**`HmmFree(B)`**: `B` goes into the free list. Its next block `T` is free, so `T` is removed from the list and absorbed: `B` becomes 112 + 16 + 130864 = 130992 bytes. Then `B`'s previous block `A` is free (found via `prevsize`), so `A` absorbs `B`: 48 + 16 + 130992 = 131056 bytes. The heap is one free block again, as at the start.

```
[hdr|A: 131056 (free)]
```

(`heapshrink` then checks the tail: 131056 bytes is below the 256 KB threshold, so nothing is returned.)

## Design choices

| Choice | Reason |
|---|---|
| 16-byte header with the free flag in bit 0 of `size` | Keeps user pointers 16-byte aligned without spending a third header field |
| Union over the free-list pointers | Allocated blocks pay 16 bytes of overhead instead of 32 |
| `prevsize` field | Finds the previous block in O(1), so merging backwards needs no heap scan |
| Intrusive doubly linked list | O(1) insert and remove, and no extra memory for list nodes |
| Best fit | Wastes less memory than first fit |
| Split with a minimum leftover | Avoids handing out huge blocks for small requests, without creating unusable slivers |
| Merge on every free | Keeps free blocks as large as possible and limits fragmentation |
| 128 KB growth chunks, shrink with a threshold | Few system calls, no break thrashing |
| Round the size once in `HmmAlloc` | Every later step works with the same value |

## Build

Requires `gcc` and `make` (`sudo apt install build-essential`). Run all commands from the project folder (the one containing the `Makefile`).

```sh
make              # static library, shared library and test executable
make static_lib   # build/lib/libhmm.a
make shared_lib   # build/lib/libhmm.so
make test         # build/hmm_test
make clean
```

## Tests

### Provided test

```sh
make test
./build/hmm_test
```

It allocates and frees small, large and huge blocks, checks that the program break is unchanged afterwards, validates data in 100-byte blocks, and then runs the realloc and calloc tests. Each stage prints `succeeded` when it passes.

### Program-break test (TLPI `free_and_sbrk`)

`tlpi_test/free_and_sbrk.c` comes from the source code of *The Linux Programming Interface* (Michael Kerrisk). It checks whether `free` lowers the program break. `tlpi_test/tlpi_hdr.h` is a minimal replacement for the book's header, so the book's source package is not needed.

```sh
make static_lib
gcc -Iinc -Itlpi_test tlpi_test/free_and_sbrk.c build/lib/libhmm.a -o fas
./fas 1000 10240 1 500 1000
./fas 1000 10240 2 1 1000
./fas 1000 10240 1 1 999
```

Arguments are: number of allocations, block size, step, first block to free, last block to free.

| Command | Frees | Expected break after `free()` | Observed |
|---|---|---|---|
| `./fas 1000 10240 1 500 1000` | blocks 500 to 1000 (a large free tail) | lowered | lowered |
| `./fas 1000 10240 2 1 1000` | every other block | unchanged | unchanged |
| `./fas 1000 10240 1 1 999` | all but the last block | unchanged | unchanged |

In the last two cases the end of the heap is still in use, so there is no free tail to return.

## Use the allocator

Static linking:

```sh
make static_lib
gcc -Iinc example.c build/lib/libhmm.a -o example
```

With `LD_PRELOAD` (dynamically linked programs only):

```sh
make shared_lib
export HMM_LIB="$(pwd)/build/lib/libhmm.so"
LD_PRELOAD="$HMM_LIB" ls -la
LD_PRELOAD="$HMM_LIB" bash --noprofile --norc
```

Do not add the library to `/etc/ld.so.preload` or a login profile. If a preloaded program fails, run `unset LD_PRELOAD`.

## Limitations

- Not thread safe (no locking).
- Assumes nothing else moves the program break between the allocator's `sbrk` calls. Growth merges and shrinking are skipped if the break is not where the allocator expects it.
- The double-free guard is best effort: it only works while the freed block's header is untouched.
- Best fit scans the whole free list, so allocation is O(n) in the number of free blocks.
- Only the free tail at the end of the heap can be returned to the OS; free blocks in the middle stay in the heap.
- Do not build with `-fsanitize`, since it conflicts with a replaced `malloc`.
