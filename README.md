# Page Replacement Simulator (`frames.c`)

A single-file C program that simulates demand paging. It reads a trace of memory accesses, models a physical memory with a fixed number of frames, and reports how many page faults, disk writes, and clean drops occur under a chosen page replacement policy.

Supported policies: **OPT**, **FIFO**, **CLOCK**, **LRU**, **RANDOM**.

---

## Build

Requires a C compiler (GCC or Clang) supporting C99 or later.

```bash
gcc -Wall -g -o frames frames.c
```

On Windows, use MinGW-w64/MSYS2 (or WSL) and name the output `frames.exe`:

```powershell
gcc -Wall -g -o frames.exe frames.c
```

## Usage

```
./frames <tracefile> <number of frames> <replacement policy> [-verbose]
```

| Argument | Description |
|---|---|
| `tracefile` | Path to the memory access trace (format below) |
| `number of frames` | Physical frames to simulate, an integer in `[1, 1000]` |
| `replacement policy` | One of `OPT`, `FIFO`, `CLOCK`, `LRU`, `RANDOM` (case-sensitive) |
| `-verbose` | Optional. Must be the **last** argument. Prints each eviction |

Examples:

```bash
./frames trace.txt 3 FIFO
./frames trace.txt 3 LRU -verbose
```

Compare all policies (bash):

```bash
for p in OPT FIFO CLOCK LRU RANDOM; do echo "== $p"; ./frames trace.txt 3 $p; done
```

Compare all policies (PowerShell):

```powershell
foreach ($p in "OPT","FIFO","CLOCK","LRU","RANDOM") { "== $p"; .\frames.exe trace.txt 3 $p }
```

## Trace file format

One access per line: a hexadecimal virtual address followed by `R` (read) or `W` (write).

```
0x00001000 R
0x00002000 W
0x00003000 R
0x00001000 R
0x00004000 R
0x00002000 R
```

- Addresses are 32-bit. The `0x` prefix is optional.
- Pages are 4 KB, so the page number is `address >> 12`.
- Any access letter other than `R` or `W` aborts the program.
- Save the file as plain ASCII or UTF-8 **without a BOM**. In Windows PowerShell, use `Set-Content -Encoding ascii trace.txt`, since the default encoding can break parsing.

## Output

```
Number of memory accesses: 6
Number of misses: 5
Number of writes: 1
Number of drops: 1
```

| Counter | Meaning |
|---|---|
| memory accesses | Total accesses in the trace file |
| misses | Page faults (page not in memory) |
| writes | Evictions of **dirty** pages (written to disk) |
| drops | Evictions of **clean** pages (discarded) |

Dirty pages still in memory when the trace ends are not counted as writes. Only evictions are counted.

With `-verbose`, each eviction (but not cold misses into empty frames) prints a line such as:

```
Page 0x00004 was read from disk, page 0x00002 was written to the disk.
Page 0x00002 was read from disk, page 0x00003 was dropped (it was not dirty).
```

## Replacement policies

| Policy | Victim selection |
|---|---|
| **OPT** | Belady's optimal: evicts the resident page whose next use is farthest in the future (needs the whole trace). Ties go to the lowest frame number. |
| **FIFO** | Evicts the page that has been in memory the longest, using a circular pointer over frames. |
| **CLOCK** | Second chance. A hand sweeps the frames, clearing each set `use` bit and evicting the first page whose bit is clear. |
| **LRU** | Evicts the page with the oldest access timestamp (`used_at`). |
| **RANDOM** | Evicts a random frame. Seeded with `srand(5635)` for reproducible runs. |

> `rand()` differs between C libraries, so RANDOM results on Windows may not match results on Linux.

## How it works

1. **Parse arguments** (`extract_cmdline_args`): validates input and fills a global `cmdline_args`.
2. **Load the trace** (`get_all_accesses`): reads every access into a dynamically grown array. OPT needs the full trace to look ahead.
3. **Condense** (`condense_accesses`): merges consecutive accesses to the same page into one op with `read`/`write` flags. Repeats to a page that was just accessed can never fault, so this does not change the results, and it speeds up simulation.
4. **Simulate** (`perform_op`, `perform_read`, `perform_write`): for each op, look up the page in a flat page table, and on a miss call `get_page_from_disk`.
5. **Evict** (`get_page_from_disk` -> `get_page_evict` -> `evict_page_*`): while free frames remain, they are handed out in order. After that, the chosen policy picks a victim, which is counted as a write (dirty) or a drop (clean).
6. **Report** (`print_stats`).

### Key data structures

| Structure | Purpose |
|---|---|
| `page_table` | Flat array of 2^20 `page_table_entry` structs, indexed by virtual page number (about 20 MB) |
| `page_table_entry` | `page_num`, `frame_num`, `valid`, `dirty`, `use` (CLOCK), `used_at` (LRU) |
| `frame_list` | Reverse map: frame number -> pointer to the page currently in it |
| `stats` | Counters for accesses, misses, writes, drops |

### OPT implementation note

OPT scans forward from the current op, marking which resident frames are used. Once `num_frames - 1` distinct frames have been seen, the remaining frame is the farthest-future one. It is found with an XOR trick: start with `0 ^ 1 ^ ... ^ (n-1)` and XOR out each seen frame number, leaving the missing one. If the trace ends first, the lowest-numbered frame never used again is evicted.

## Worked example

Using the trace above with 3 frames and `LRU -verbose`:

```
Page 0x00004 was read from disk, page 0x00002 was written to the disk.
Page 0x00002 was read from disk, page 0x00003 was dropped (it was not dirty).
Number of memory accesses: 6
Number of misses: 5
Number of writes: 1
Number of drops: 1
```

FIFO, OPT, and CLOCK on the same trace each give 4 misses, 0 writes, and 1 drop. LRU does worse here because it evicts page 2, which is about to be used again.

Sanity check: `writes + drops = misses - num_frames` whenever misses exceed the frame count.

## Known limitations

- An **empty trace file** causes an out-of-bounds read in `condense_accesses`.
- A failed `malloc`/`realloc` in `get_all_accesses` is reported but not handled.
- `fscanf` is only checked against `EOF`, so malformed lines are not detected reliably.
- A 5-argument call whose last argument is not `-verbose` triggers an `assert` rather than the usage message.
- Leftover unused code: `counted_till`, `max()`, and the `access_idx` parameter of `count_access`.
- Page numbers assume 32-bit addresses.

## Files

| File | Description |
|---|---|
| `frames.c` | The complete simulator |
| `trace.txt` | Example trace (create your own, see above) |
| `README.md` | This file |
