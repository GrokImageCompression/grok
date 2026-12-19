# Mercury stripe pipeline

Written 2026-12-18. Mercury is the base decoder. Inside a tile, PrimeJPEG's stripe and panel pipeline replaces Mercury's decode graph and weft. Mercury's plan, its I/O and its per-tile async scheduling stay. The target is PrimeJPEG's time at 1 and 8 threads, then its peak memory, on the conformance sets in grok-bench `bench/primejpeg/`, without losing ground on the GIS bench (`bench/primejpeg/gis_compare.py`).

PrimeJPEG is https://github.com/alam00000/PrimeJPEG at commit `81e7dae`, licensed MIT OR Apache-2.0. Mercury takes it under Apache-2.0, which includes a patent grant. `mercury/LICENSE-APACHE` is PrimeJPEG's, and each copied file keeps the line `Copyright (c) 2026 The PrimeJPEG Authors` and a line saying it is changed from upstream.

## Why the graph goes

Hercules, 79 classic files, all on the Mercury path, total time in ms:

| | Mercury t1 | PrimeJPEG t1 | Mercury t8 | PrimeJPEG t8 |
|---|---|---|---|---|
| full, single tile (60) | 7103 | 6078 | 2917 | 1383 |
| full, tiled (19) | 5787 | 4567 | 2041 | 873 |
| region, single tile (29) | 1158 | 1019 | 553 | 295 |

At one thread on the PDF file `0543b88f`, the gap to PrimeJPEG is 23 ms. Kernel time is 11.5 ms of it: zero-fill page faults on the rings, one `pread` per code-block and futex wakes. The wavelet is 6.8 ms, malloc and memset 2.4 ms, and block decoding takes the same time in both. Commits `8306faf3` and `e72d076f` remove the futex wakes and, for whole-image decodes from a path, the per-block `pread` calls. That makes the PDF files 9 to 12% faster at one thread and leaves the other files unchanged. The ring page faults remain until the rings are removed.

A weft trace of `07112d9e` (2862x4478, 3 components, lossy) at 8 threads:

- the merge sink, one node for every component and column, runs 27 ms of the 61 ms decode. PrimeJPEG's whole decode takes 28 ms.
- each synthesis node, one per component, strip and level, runs serially for up to 17 ms. There are 2 strips, because `MIN_STRIP_WIDTH` is 1024.
- 14,000 of 21,000 code-block node runs take under 2 µs and find a full ring. Workers park 1,742 times.
- after the first 10 ms only 4 to 5 of 8 workers run.

Setting changes do not help: strip count 1 to 11, strip width down to 256, band ring depth 2 to 16 block rows and slice size 1 to 16 all leave the time within noise or slower. Narrower strips add a chain of level nodes with edge padding each, so CPU rises from 0.24 s to 0.37 s. Smaller rings were not tried. Their sizes were measured to avoid producer stalls on large images, and the rewrite removes them.

## What PrimeJPEG does

`decode/stream.rs` `Roll`, at commit `81e7dae`:

- a tile row is cut into 16-row stripes (`STRIPE`) and column panels of whole 64-column units, at least 512 wide, about one per thread per component (`panel_step`)
- a unit is one panel of one component. `lift` runs every DWT level of the unit for one stripe in a single call
- the unit that finishes a panel's stripe last applies the colour transform and writes the panel's columns (`pack`). The panel that finishes a stripe last hands it to the sink, in order (`hand`). Up to 4 stripes (`SLOTS`) are in flight
- `plan_one` queues the code-block rows a stripe needs, batched to at least 4096 samples (`SMALL_JOB`), on the lane of the panel that lifts them
- each unit has one atomic state, IDLE, QUEUED, RUNNING or KICKED, so it is never queued twice
- `sched.rs` orders jobs by deadline, the stripe number, and keeps one lane per thread. Idle threads spin 20 µs, then leave. The thread that waits runs jobs itself

## Design

### Scope

Only the decode of one tile changes. Mercury's per-tile async scheduling in `mercury_fastpath.cpp` (`AsyncTile`, `MercuryTileState`) stays, and tiled images on the synchronous path move onto the same per-tile scheduling. The stripe pipeline runs a tile on several threads only when the tiles in flight cannot fill the cores, which in practice means single-tile images and the last tiles of a decode.

Part 2 files stay on the C++ core. Mercury's plan rejects ATK kernels and MCT above 1 (`codec/markers.rs`), so the Part 2 code in PrimeJPEG's `image.rs` (`main_mcc` through `apply_mct`, `tcq_value`, `sso_cells`, `cell_sizes`) and the ATK kernels are not copied.

### Code taken

Copy from PrimeJPEG `81e7dae` into `mercury/src/decode/`:

- `sched.rs`
- `decode/stream.rs`, `xfer.rs`, `out.rs` (the parts `pack` and the sinks use), `dwt.rs`, `fixed.rs`, `geom.rs`, `region.rs`, `block.rs`, `bits.rs`, `simd.rs`
- the HT block decoder, `ht.rs`, `ht/` and `ht_tables.rs`, after the classic gate
- from `image.rs`, the `Coding`, `Prep`, `OutputSpec` and sample route code `stream.rs` calls

Files are copied as written and adapted to Mercury's plan. The rewrite to Grok's style runs after the gate, so a no-go costs no rewrite. Not taken: `codestream/` and `decode/t2.rs` parsing, `io/`, `jp2.rs`, `api.rs`, the MQ decoder `t1.rs` and `mq.rs`, the encoder, `crates/primejpeg-openjp2`.

### Outside the copy list

What the copied files use from the rest of PrimeJPEG, and what happens to each:

- rayon. `sched.rs` calls a thread in through `rayon::in_place_scope`, which also makes `run` wait until every called-in thread has left `serve`. Jobs borrow from the caller's stack, so the executor version keeps a count of submitted tasks and `run` waits for it to reach zero. `stream.rs` (18), `image.rs` (13), `dwt.rs` (11) and `out.rs` (4) call `par_iter`, `par_chunks_mut`, `rayon::join` and `rayon::scope` outside `Roll`. Each becomes a `sched` job, a plain loop, or goes with its path. rayon is not a Mercury dependency, and its first parallel call starts a global pool, which breaks `-t 1`. `sched::run` also calls `rayon::current_num_threads()` on every run, which starts that pool.
- `decode/t2.rs` types: `Tile`, `TileComponent`, `Precinct`, `PrecinctBand` without its tag trees, `CodeBlock`, `Segment`, `Span` and `Few` are copied as types. `decode/carve.rs` comes for `Carved`. The packet parsing in `t2.rs` stays out. `CodeBlock::cut` and `cut_ht` serve only `tolerate` and stay out.
- `codestream` types: `Siz`, `ComponentCoding`, `BlockStyle`, `HeaderParams`, `Quantization` and `QuantStyle` are copied as types, and the adapter fills them from Mercury's `SizParams` and `CodParams`. The engine reads about 15 fields of them, mostly through `quantization`, `roi_shift`, `output_specs`, `depth` and `reduced_shifts` in `image.rs`.
- `tolerate` and `encode::dwt::band_norm`: `tolerance` is 0 unless a caller sets it, and `pj_regions` does not, so every PrimeJPEG number measured decodes every bit-plane. Not taken.
- `io::source` `discard`, `retain` and `release` give page hints for a mapped file. With `segments` filled from `read_at` there is no mapping. Deleted.
- `reserve` and `reserve_later` from the crate root: `Prep::decode` calls `reserve_later` before it allocates a tile's buffers, which turns an allocation a damaged file asks for into an error. Copied without the global `set_memory_limit` cap.
- `crate::parallel`, `Threads` and `with_threads` are used only by the `image.rs` entry points `decode`, `decode_stripes` and `decode_bytes_stripes`, which the adapter replaces. Not taken, nor is `sizes`.
- Errors: `Error::Memory`, `Error::Truncated` (`bits.rs`) and `Error::Unsupported` map onto `DecodeError`.
- Thread-local scratch buffers: `JOINED` and `LINE` in `xfer.rs`, `PLANES` in `ht.rs`, `STATE` in `ht/fast.rs`, `SHORTS`, `FIXES` and `SINGLES` in `image.rs`. On Grok's executor threads they stay allocated between decodes, so peak memory is measured over repeated decodes, not one.
- `simd.rs` reads `PRIMEJPEG_ISA` once per process. It stays for ISA A/B runs and is renamed in the style pass.
- Toolchain: the copied code uses edition 2024 `let` chains and PrimeJPEG declares Rust 1.89. Mercury declares 1.87 and moves to 1.89. CI installs stable.
- Tests: about 40 unit tests live in the copied files and run in Mercury. Tests that use the Part 2 `Atk` type are not copied. PrimeJPEG's `tests/` directory goes through its `Document` API, which is not copied, so file-level coverage comes from the differential gate.

### Codestream and bytes

Mercury's plan stays the parser. It already holds the I/O rules: `read_at`, reading only the bytes needed, the SOT window rule, resuming a partial TLM, PLT use and fetch runs for network sources.

An adapter takes each `TilePlan` by value and turns it into the `Tile`, `TileComponent` and `CodeBlock` values `stream.rs` reads, so the two block tables never exist at once. PrimeJPEG's code-blocks point into a mapped file (`spans`). Here they carry `segments` filled from `read_at`. `plan_one` reads the bytes of the block rows a stripe needs just before it queues them, merged into one read per run of adjacent blocks with `merge_ranges`. Whole-image decodes from a path already read the codestream in one buffer.

PrimeJPEG's `Segment` has a pass count, `BlockRec` has only `num_passes` and `seg_lens`. The packet parse in `codec/packet/mod.rs` already counts each segment's passes in the loop that calls `next_segment_max_passes`. `BlockContribution` and `BlockRec` record the counts beside the lengths, in the boxed table `seg_lens` uses, so `BlockRec` stays 40 bytes.

With PLT under `PltUse::Streamed` or `PltUse::FetchedFeed`, the plan parses packets while the tile decodes and publishes block rows through `PublishedRows`, but `Prep::new` takes a whole `Tile`. Until milestone 6 every tile is planned fully. At milestone 6 `plan_one` waits for a block row to be published before it reads its bytes.

### Threads

`sched::run` takes threads from rayon. Mercury gets its threads from the caller instead:

- `-t 1` and the inline weave: no workers. `sched::run` already runs every job on the calling thread when `workers` is 0
- more threads, synchronous or hosted: each "call one more thread in" is a task submitted to Grok's executor, through `MercuryHostedWeave.submit` for the hosted weave. Threads persist across decodes, and `-t 1` has one place to keep at zero threads
- Mercury's tests use `TestHost` from `encode/task_pool.rs`

`mercury_weave_open` and `mercury_weave_advance` return to the caller between rows, which `-t 1` GDAL reads need. With no workers, `advance` runs queued jobs on the calling thread until the next stripe is handed to the sink, then returns. The `Roll` state between calls lives in the weaving handle.

Panel width and `SLOTS` keep PrimeJPEG's values. They are swept on japan and Hercules only if a set misses the gate, and once more after milestone 6.

### Output and memory

`pack` writes stripes straight into the caller's buffers. No full-size tile image is allocated, which removes the `MercuryTileState::row` images that `GrkImage::allocData` holds for a whole tile row today:

- whole image (`mercury_weave_segments`): each panel writes its columns straight into the plane rows
- band callback (`mercury_weave`) and GDAL swaths: stripes go into the band or swath buffer, a band is handed on when its last stripe lands
- per component (`mercury_weave_comps`): components of different sizes keep their own stripe clocks, the way `stream.rs` already handles them
- hosted tile rows: `row_open`, `row_close` and `rows_done` per stripe

### Arithmetic

PrimeJPEG's routes come along: 16-bit fixed point for the last two levels of lossy images up to 8 bits, f32 or f64 otherwise, i16, i32 and i64 reversible, which covers components above 16 bits. Fixed point is the default for lossy images up to 8 bits, as `kdu_expand` uses 16-bit arithmetic unless given `-precise`. It changes lossy output by up to 1 level against float, so every affected lossy md5 reference is regenerated once. A precise flag selects float. Grok's Highway DWT kernels are A/B tested inside `Chain` afterwards and replace PrimeJPEG's loops only where they are faster.

### Block decoding

Classic code-blocks keep Grok's MQ T1 through `mercury_grok_t1_decode`, which measured the same time as PrimeJPEG's. PrimeJPEG's HT decoder comes after the classic gate. Mercury then decodes HTJ2K, and the `Cmodes 0x40` rejection in the plan goes.

### What is deleted

`decode/graph.rs`, `decode/stripe_decoder.rs`, `ffi_dwt.rs` if Highway loses the A/B, the decode side of `capi.rs` that builds graphs, and `weft/`. The encoder takes only the `HostExecutor` type from weft (`encode/task_pool.rs`, `stripe_queue.rs`, `tile.rs`), which moves next to the scheduler, and keeps its pools. The C++ core stays as the fallback for whatever the plan still rejects.

## Gate

All five must hold:

1. time within 5% of PrimeJPEG on the classic conformance set, at 1 and 8 threads
2. no GIS row more than 3% slower than current Mercury, on Hercules and on japan
3. time within 5% of PrimeJPEG on every japan GIS row at one thread, where PrimeJPEG is 11% faster today
4. time within 5% of PrimeJPEG on the `s2_tci` region rows at all threads, where PrimeJPEG is 1.2 to 2x faster today
5. peak memory no higher than current Mercury on every GIS row, and within 10% of PrimeJPEG on the conformance set

Every milestone also passes the differential test: lossless bit-exact against the C++ core and Kakadu, lossy within a set number of levels, no crash or hang on the damaged files and the fuzz corpus. Decodes the new pipeline does not take yet stay on the graph until milestone 6.

## Milestones

1. Copy the files and the types listed under "Outside the copy list", move every rayon call to `sched`, a plain loop or deletion, raise Mercury's `rust-version` to 1.89, build in the Mercury crate, and run the unit tests that came with the copied files.
2. Single-tile images on the synchronous path: adapter, whole-image, band and swath output, executor threads. Run the gate on single-tile files. If it fails, find the cost before going further.
3. Tiled images: the async per-tile path, tiled synchronous decodes moved onto it, per-component and hosted sinks, the inline weave with no threads, and the Linux ctest that fails if `/proc/self/task` grows at `-t 1`. Run the full gate.
4. Style pass on the copied code.
5. HTJ2K through the plan with PrimeJPEG's HT decoder.
6. Regions, reduce, layer limits, TLM, network sources and fed tiles. japan GDAL scenarios against Kakadu, then Hercules. Delete the graph code. A/B the Highway kernels and keep the faster.
