//! The weft decode graph: SubbandDecode nodes (T1) feeding per-level
//! synthesis nodes (DWT) feeding a tile-row merge sink, connected by bounded
//! SPSC rings and driven by the weft runtime (docs/weft-design.md §2).
//!
//!   [SubbandDecode c0 r0/LL]  ──ring──► [Level 0]
//!   [SubbandDecode c0 r1/HL..HH] ─ring─►    │ LL ring
//!                                        [Level 1] ... [Level top c0] ─┐
//!   [SubbandDecode c1 ...]  ─ ─ ─ ─ ─ ─►  ...  ... [Level top c1] ────┼─► [Merge]
//!
//! Every node is a non-blocking slice; ring capacity is the backpressure.
//! T1 decodes one block-row (up to 64 subband rows) per pass directly into
//! ring slots. Each resolution level is its own node, consuming leaf subband
//! rows (HL/LH/HH, plus LL at level 0) from the T1 rings and LL rows from the
//! level below through a small ring, emitting synthesized rows to the level
//! above (top level emits full-width tile rows). The merge sink joins
//! components (and tile columns), applies the inverse RCT when signalled, and
//! hands rows to a caller callback.
//!
//! Independent level nodes make cross-level scheduling the runtime's job: the
//! tug protocol reschedules a peer whenever a level frees its child's ring
//! space or fills its parent's input — what the old in-node tree sweep did by
//! hand.
//!
//! Multi-tile images decode one tile ROW at a time: all tiles of a row run
//! concurrently (output rows interleave); rows run in sequence, each a fresh
//! graph. Peak memory is one tile row's rings.

#![allow(unsafe_op_in_unsafe_fn)]

use crate::decode::ReadAt;
use std::marker::PhantomData;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

use crate::codec::tile_geom::Dims;
use crate::decode::DecodeError;
use crate::decode::plan::{BandPlan, DecodePlan, TilePlan};
use crate::decode::stripe_decoder::{
    BlockCoder, MercuryStripeBlockInfo, mercury_weave_stripe_f32, mercury_weave_stripe16,
    mercury_weave_stripe16_q13, mercury_weave_stripe32,
};
use crate::decode::window::{
    TileCompWindow, band_window, chart_strip_windows, intersect, resolution_band_dims,
};
use crate::dwt::fixed97;
use crate::dwt::level_builder::{BandDims, LevelSpec, warp_w5x3_prec, warp_w9x7, warp_w9x7_i16};
use crate::dwt::synthesis::SamplePrec;
use crate::dwt::synthesis::{AlignedVec, PullStatus, RowSource, Synthesis};
use crate::weft::Node;
use crate::weft::ring::{BlockRowProducer, Consumer, Producer, spin, spin_block_rows};
use crate::weft::rt::{Builder, Ctx, HostExecutor, NodeId, Runtime, StillnessFn};

/// Ring capacity in rows per subband: two block-row stripes so T1 always has
/// a full stripe of working room ahead of the tree (1.5 stripes saves ~6 MB
/// on ESP but costs ~1 s wall from producer stalls).
fn band_ring_picks(block_h: u32, band_h: u32) -> usize {
    (2 * block_h)
        .min(band_h.next_multiple_of(block_h))
        .max(block_h) as usize
}

// 3 nodes per column gain 1-3% more on HiRISE regions for 13-27% more peak memory
const DECODE_NODES_PER_BLOCK_COLUMN: u32 = 2;

/// Rows buffered between each tree and the merge sink: one full T1 block-row
/// stripe (64 rows). At 32, every stripe needed two tree→sink hand-offs, the
/// extra stall/wake cycles costing ~0.25 s on ESP for ~1.8 MB saved.
const OUT_RING_ROWS: usize = 64;

/// Sample representation of the dataflow, chosen per image.
#[derive(Clone, Copy, PartialEq)]
enum Path {
    /// Reversible, band coefficients fit 15 bits + sign.
    I16,
    /// Reversible, high precision.
    I32,
    /// Irreversible 9/7: f32 in normalized units.
    F32,
    /// Irreversible 9/7: int16 Q13 fixed point (see dwt::fixed97).
    Q13,
}

impl Path {
    fn fibre_bytes(self) -> usize {
        match self {
            Path::I16 | Path::Q13 => 2,
            Path::I32 | Path::F32 => 4,
        }
    }
}

// ============================================================================
// SubbandDecode node
// ============================================================================

/// Decodes a column slice of one subband's code-blocks stripe by stripe
/// (block rows) into its output ring. Block bytes are `pread` on demand.
///
/// Parallelism: a band is split into `[bx0, bx0+nbw)` block-column slices,
/// each an independent node with its own ring of partial rows, gathered by
/// the tree's leaf source. Slices share the `BandPlan` via `Arc` and never
/// write overlapping samples.
///
/// The code-block grid is anchored at the canvas origin: when the band's
/// x0/y0 aren't block-aligned (tiled images), the first block column/row is
/// partial.
pub struct SubbandDecodeNode {
    file: Arc<dyn ReadAt>,
    band: Arc<BandPlan>,
    /// First block column and number of block columns of this slice.
    bx0: u32,
    nbw: u32,
    modes: i32,
    path: Path,
    coder: BlockCoder,
    /// One ring per column strip that reads this slice, each strip's level
    /// node its consumer. Rows decode into the first and are copied to the rest.
    outs: Vec<SliceOutput>,
    next_block_row: u32,
    first_block_row: u32,
    /// One past the last block row to decode (windowed decodes stop early).
    block_row_hi: u32,
    block_row_step: u32,
    /// Band-local sample row range to publish; whole blocks are decoded, rows
    /// outside the range land in spill buffers and are dropped.
    clip_lo: u32,
    clip_hi: u32,
    /// Spill rows for clipped-out stripe rows, sized like ring slots.
    spill: Vec<AlignedVec>,
    slot_bytes: usize,
    scratch: Vec<u8>,
}

struct SliceOutput {
    ring: Arc<BlockRowProducer<AlignedVec>>,
    consumer: NodeId,
}

/// Sample rows covered by block-row `row` of `band` (canvas-anchored).
fn block_weft_span(band: &BandPlan, row: u32) -> (u32, u32) {
    let first_by = band.y0 / band.block_h;
    let r0 = ((first_by + row) * band.block_h).max(band.y0);
    let r1 = ((first_by + row + 1) * band.block_h).min(band.y0 + band.height);
    (r0 - band.y0, r1 - band.y0)
}

fn rows_published_in_block_row(band: &BandPlan, row: u32, clip_lo: u32, clip_hi: u32) -> u32 {
    let (a, b) = block_weft_span(band, row);
    b.min(clip_hi).saturating_sub(a.max(clip_lo))
}

/// Band-local sample columns covered by block columns `[bx0, bx0+nbw)`.
fn block_warp_span(band: &BandPlan, bx0: u32, nbw: u32) -> (usize, usize) {
    let first_bx = band.x0 / band.block_w;
    let c0 = ((first_bx + bx0) * band.block_w).max(band.x0);
    let c1 = ((first_bx + bx0 + nbw) * band.block_w).min(band.x0 + band.width);
    ((c0 - band.x0) as usize, (c1 - band.x0) as usize)
}

impl SubbandDecodeNode {
    /// Decode the `[bx0, bx0+nbw)` block-column slice of block-row `row`
    /// into `dst_lines` (one pointer per stripe row, each with room for the
    /// slice's samples; sample 0 = the slice's first sample column).
    ///
    /// # Safety
    /// `dst_lines` pointers must be valid for the slice width in samples.
    unsafe fn weave_block_row(&mut self, dst_lines: &[*mut u8]) -> Result<(), DecodeError> {
        let file = &*self.file;
        let band = &*self.band;
        let modes = self.modes;
        let row = self.next_block_row;
        let (bx0, nbw) = (self.bx0, self.nbw);
        let (path, coder) = (self.path, self.coder);
        let scratch = &mut self.scratch;
        let stripe_rows = dst_lines.len() as i32;
        let recs = band.block_row(row, bx0, nbw);

        // Gather coded bytes for the whole block row. Multi-layer blocks
        // concatenate their per-layer chunks into one stream.
        let total: usize = recs.iter().map(|r| r.bolt_len()).sum();
        scratch.clear();
        scratch.resize(total, 0);
        let mut off = 0usize;
        let mut offsets = Vec::with_capacity(recs.len());
        let rd = |scratch: &mut [u8], off: usize, foff: u64, len: usize| {
            file.draw_at(&mut scratch[off..off + len], foff)
                .map_err(|e| DecodeError::Logic(format!("block read: {e}")))
        };
        for rec in recs {
            offsets.push(off);
            if rec.len > 0 {
                rd(scratch, off, rec.file_off, rec.len as usize)?;
                off += rec.len as usize;
            }
            if let Some(extra) = &rec.extra {
                for ch in extra.iter() {
                    rd(scratch, off, ch.file_off, ch.len as usize)?;
                    off += ch.len as usize;
                }
            }
        }

        let (row_a, row_b) = block_weft_span(band, row);
        let num_rows = (row_b - row_a) as i32;
        let (slice_c0, _) = block_warp_span(band, bx0, nbw);

        // Segment-length storage must outlive the FFI call; inner Vec heap
        // buffers are stable even as the outer Vec grows.
        let mut seg_storage: Vec<Vec<i32>> = Vec::new();
        let mut infos: Vec<MercuryStripeBlockInfo> = Vec::with_capacity(recs.len());
        for (i, rec) in recs.iter().enumerate() {
            let bx = bx0 + i as u32; // band-global block column
            let (c0, c1) = block_warp_span(band, bx, 1);
            let num_cols = (c1 - c0) as i32;
            let seg_ptr = if rec.num_segments > 1 {
                let lens = rec
                    .seg_lens
                    .as_deref()
                    .expect("multi-segment without table");
                seg_storage.push(lens.iter().map(|&l| l as i32).collect());
                seg_storage.last().unwrap().as_ptr()
            } else {
                std::ptr::null()
            };
            infos.push(MercuryStripeBlockInfo {
                coded_data: unsafe { scratch.as_ptr().add(offsets[i]) },
                coded_length: rec.bolt_len() as i32,
                num_passes: rec.num_passes as i32,
                missing_msbs: rec.missing_msbs as i32,
                k_max_prime: band.k_max_prime,
                orientation: band.band_type as i32,
                modes,
                num_cols,
                num_rows,
                dst_offset: (c0 - slice_c0) as i32, // slice-relative
                segment_lengths: seg_ptr,
                num_segments: rec.num_segments.max(1) as i32,
            });
        }

        let ok = unsafe {
            match path {
                Path::F32 => mercury_weave_stripe_f32(
                    infos.as_ptr(),
                    infos.len() as i32,
                    dst_lines.as_ptr() as *const *mut f32,
                    stripe_rows,
                    band.delta,
                    coder,
                ),
                Path::I32 => mercury_weave_stripe32(
                    infos.as_ptr(),
                    infos.len() as i32,
                    dst_lines.as_ptr() as *const *mut i32,
                    stripe_rows,
                    coder,
                ),
                Path::I16 => mercury_weave_stripe16(
                    infos.as_ptr(),
                    infos.len() as i32,
                    dst_lines.as_ptr() as *const *mut i16,
                    stripe_rows,
                    coder,
                ),
                Path::Q13 => mercury_weave_stripe16_q13(
                    infos.as_ptr(),
                    infos.len() as i32,
                    dst_lines.as_ptr() as *const *mut i16,
                    stripe_rows,
                    band.delta,
                    coder,
                ),
            }
        };
        if !ok {
            return Err(DecodeError::Logic(format!(
                "T1 failed in band type {} block row {row}",
                band.band_type
            )));
        }
        Ok(())
    }
}

impl Node for SubbandDecodeNode {
    fn shuttle(&mut self, ctx: &mut Ctx<'_>) {
        let mut produced = false;
        while self.next_block_row < self.block_row_hi {
            if !self.band.block_row_published(self.next_block_row) {
                break;
            }
            let (row_a, row_b) = block_weft_span(&self.band, self.next_block_row);
            let picks = rows_published_in_block_row(
                &self.band,
                self.next_block_row,
                self.clip_lo,
                self.clip_hi,
            ) as usize;
            let block_row = (self.next_block_row - self.first_block_row) as usize;
            if !self.outs.iter().all(|o| o.ring.block_row_fits(block_row)) {
                break;
            }
            // Whole blocks are decoded; rows outside the publish range go to
            // spill buffers the ring never sees.
            let spilled = (row_b - row_a) as usize - picks;
            while self.spill.len() < spilled {
                self.spill.push(AlignedVec::bare(self.slot_bytes));
            }
            let mut ring_i = 0usize;
            let mut spill_i = 0usize;
            let mut dst_lines: Vec<*mut u8> = Vec::with_capacity((row_b - row_a) as usize);
            for r in row_a..row_b {
                if r >= self.clip_lo && r < self.clip_hi {
                    let slot = self.outs[0].ring.block_row_slot(block_row, ring_i);
                    dst_lines.push(unsafe { (*slot).as_mut_ptr() });
                    ring_i += 1;
                } else {
                    dst_lines.push(self.spill[spill_i].as_mut_ptr());
                    spill_i += 1;
                }
            }
            let decoded = unsafe { self.weave_block_row(&dst_lines) };
            if let Err(e) = decoded {
                // rows in this pass are unusable, so don't hand them on
                ctx.fail(format!("subband decode failed: {e:?}"));
                return;
            }
            let (first, rest) = self
                .outs
                .split_first_mut()
                .expect("a slice node has outputs");
            for i in 0..picks {
                let row = unsafe { &*first.ring.block_row_slot(block_row, i) };
                for other in rest.iter_mut() {
                    let copy = unsafe { &mut *other.ring.block_row_slot(block_row, i) };
                    unsafe {
                        std::ptr::copy_nonoverlapping(row.as_ptr(), copy.as_mut_ptr(), row.len())
                    };
                }
            }
            for out in &self.outs {
                out.ring.finish_block_row(block_row);
            }
            self.next_block_row += self.block_row_step;
            produced = true;
        }
        if produced {
            for out in &self.outs {
                ctx.tug(out.consumer);
            }
        }
        if self.next_block_row >= self.block_row_hi {
            // Done: free the pread scratch and spill rows.
            self.scratch = Vec::new();
            self.spill = Vec::new();
        }
    }
}

// ============================================================================
// Synthesis level node
// ============================================================================

/// Rows buffered between a child level and its parent's LL input. The 9/7
/// engines look several LL rows ahead per output row (four lifting steps),
/// so a shallow ring forces a scheduler round-trip per row; 8 rows lets a
/// child slice run ahead a batch at a time (~4.5% wall on the PHR1B 9/7 gate
/// vs 2 rows, for well under 1 MB per chain — lower-level rows halve in width
/// each step down).
const LL_RING_ROWS: usize = 128;

/// One column slice of a leaf subband: its ring, producing node, and where
/// its samples land within the engine's band row. On windowed decodes a slice
/// holds whole decoded blocks, so `src_off` skips the samples left of the
/// band window and `byte_len` is clipped to it.
struct LeafSlice {
    cons: Consumer<AlignedVec>,
    producers: Vec<NodeId>,
    rows_per_block_row: Vec<u32>,
    block_row: usize,
    rows_left: u32,
    byte_off: usize,
    byte_len: usize,
    src_off: usize,
}

impl LeafSlice {
    fn release_row(&mut self) -> bool {
        self.cons.unwind(1);
        self.rows_left -= 1;
        if self.rows_left > 0 {
            return false;
        }
        if self.block_row + 1 < self.rows_per_block_row.len() {
            self.block_row += 1;
            self.rows_left = self.rows_per_block_row[self.block_row];
        }
        true
    }
}

/// Input source of one level node: leaf subband rows gathered from the T1
/// slice rings, plus (above level 0) LL rows from the child level's ring.
/// A leaf row is available once EVERY slice has published it; `fill` copies
/// each slice segment, releases the slots, and marks the producers dirty so
/// the node can tug them.
struct LevelInputs {
    /// slices[band_type] — level 0 uses index 0 (LL) plus 1..3; higher
    /// levels use 1..3 only (LL comes from the child ring).
    slices: Vec<Vec<LeafSlice>>,
    fibre_bytes: usize,
    dirty: Vec<NodeId>,
    /// LL rows from the level below (None at level 0).
    ll: Option<Consumer<AlignedVec>>,
    /// Child level node to tug when LL slots are released.
    ll_producer: NodeId,
    ll_released: bool,
    /// Windowed decode: child rows start above this level's LL window, so the
    /// first `ll_skip_rows` are drained unread, and each kept row is read from
    /// `ll_src_off` bytes in (the child's window starts left of this one's).
    ll_skip_rows: u32,
    ll_src_off: usize,
    /// Q13 path: LL rows are rescaled by K per non-unit direction of this
    /// level as they are consumed (fp15 fraction of factor − 1; 0 = none).
    /// The f32 path folds these gains into the deltas instead.
    ll_scale_frac: i16,
}

impl RowSource for LevelInputs {
    fn subband_ready(&self, sb: i32) -> bool {
        if sb == 0 {
            if let Some(ll) = &self.ll {
                return self.ll_skip_rows == 0 && ll.picks_ready() > 0;
            }
        }
        let slices = &self.slices[sb as usize];
        !slices.is_empty() && slices.iter().all(|s| s.cons.picks_ready() > 0)
    }
    unsafe fn pack(&mut self, sb: i32, buf: *mut u8, width: i32) {
        if sb == 0 {
            if let Some(ll) = self.ll.as_mut() {
                let row = ll.peek(0);
                let bytes = (width as usize) * self.fibre_bytes;
                debug_assert!(self.ll_src_off + bytes <= row.len());
                unsafe {
                    std::ptr::copy_nonoverlapping(row.as_ptr().add(self.ll_src_off), buf, bytes)
                };
                if self.ll_scale_frac != 0 {
                    let samples = buf as *mut i16;
                    for k in 0..width as usize {
                        unsafe {
                            *samples.add(k) = fixed97::scale_k(*samples.add(k), self.ll_scale_frac)
                        };
                    }
                }
                ll.unwind(1);
                self.ll_released = true;
                return;
            }
        }
        let slices = &mut self.slices[sb as usize];
        debug_assert_eq!(
            slices.iter().map(|s| s.byte_len).sum::<usize>(),
            (width as usize) * self.fibre_bytes
        );
        for s in slices.iter_mut() {
            let row = s.cons.peek(0);
            debug_assert!(s.src_off + s.byte_len <= row.len());
            unsafe {
                std::ptr::copy_nonoverlapping(
                    row.as_ptr().add(s.src_off),
                    buf.add(s.byte_off),
                    s.byte_len,
                )
            };
            let block_row_freed = s.release_row();
            if block_row_freed {
                for producer in &s.producers {
                    if !self.dirty.contains(producer) {
                        self.dirty.push(*producer);
                    }
                }
            }
        }
    }
}

/// One resolution level of one component: pulls synthesized rows from its
/// engine into the output ring (the parent level's LL input, or the merge
/// sink for the top level).
pub struct LevelNode {
    engine: Synthesis,
    inputs: LevelInputs,
    out: Producer<AlignedVec>,
    /// Parent level node, or the sink for the top level.
    consumer: NodeId,
    rows_out: u32,
    rows_total: u32,
}

impl Node for LevelNode {
    fn shuttle(&mut self, ctx: &mut Ctx<'_>) {
        // Windowed decode: the child level's window starts above this one's,
        // so its leading rows drain unread.
        while self.inputs.ll_skip_rows > 0 {
            let Some(ll) = self.inputs.ll.as_mut() else {
                break;
            };
            if ll.picks_ready() == 0 {
                break;
            }
            ll.unwind(1);
            self.inputs.ll_released = true;
            self.inputs.ll_skip_rows -= 1;
        }
        let mut produced = false;
        while self.rows_out < self.rows_total && self.out.slack() > 0 {
            let status = unsafe {
                let slot = self.out.pick(0).as_mut_ptr();
                self.engine.try_draw(slot, &mut self.inputs)
            };
            match status {
                PullStatus::Row => {
                    self.out.beat(1);
                    self.rows_out += 1;
                    produced = true;
                }
                PullStatus::Stalled => break,
            }
        }
        if !produced && self.rows_out == 0 && std::env::var("WEFT_DEBUG").is_ok() {
            let av: Vec<Vec<usize>> = self
                .inputs
                .slices
                .iter()
                .map(|sl| sl.iter().map(|s| s.cons.picks_ready()).collect())
                .collect();
            eprintln!(
                "  level={:p} stalled at 0 rows: {} leaf avail {av:?} ll avail {:?}",
                self as *const _,
                self.engine.debug_warp(),
                self.inputs.ll.as_ref().map(|c| c.picks_ready())
            );
        }
        // Wake producers whose rings we drained, and the consumer if we produced.
        for id in self.inputs.dirty.drain(..) {
            ctx.tug(id);
        }
        if self.inputs.ll_released {
            self.inputs.ll_released = false;
            ctx.tug(self.inputs.ll_producer);
        }
        if produced {
            ctx.tug(self.consumer);
        }
    }
}

// ============================================================================
// Merge-sink node
// ============================================================================

/// One image row, one slice per component (raw signed samples, before DC
/// level shift). I16 for images whose coefficients fit the short path,
/// I32 for high-precision images.
pub enum Rows<'a> {
    I16(&'a [&'a [i16]]),
    I32(&'a [&'a [i32]]),
    /// Irreversible path: normalized floats (sample / 2^precision,
    /// signed around 0). Convert with v = (fval·2^prec + 2^(prec−1)) as int.
    F32(&'a [&'a [f32]]),
    /// Irreversible int16 path: the same normalized value in Q13 fixed point
    /// (fval × 2^13). Convert with a ties-to-even shift by 13 − prec, then
    /// the DC offset.
    Q13(&'a [&'a [i16]]),
}

impl<'a> Rows<'a> {
    /// Component `ci`'s slice of this row.
    pub fn comp(&self, ci: usize) -> CompRow<'a> {
        match self {
            Rows::I16(r) => CompRow::I16(r[ci]),
            Rows::I32(r) => CompRow::I32(r[ci]),
            Rows::F32(r) => CompRow::F32(r[ci]),
            Rows::Q13(r) => CompRow::Q13(r[ci]),
        }
    }
}

/// One component's row, in the same four representations as [`Rows`] and with
/// the same value conventions.
pub enum CompRow<'a> {
    I16(&'a [i16]),
    I32(&'a [i32]),
    F32(&'a [f32]),
    Q13(&'a [i16]),
}

/// Receives each full-image-width row exactly once, in order. When the
/// codestream signals the reversible color transform, components 0-2
/// arrive as R,G,B.
pub type RowSink = Box<dyn FnMut(u32, Rows<'_>) -> bool + Send>;

/// Receives one component's row at a time: `(component, that component's
/// output row, samples)`. Rows of one component arrive in order; components
/// interleave in no fixed order. Never carries a color transform.
pub type CompRowSink = Box<dyn FnMut(usize, u32, CompRow<'_>) -> bool + Send>;

pub type SegmentWrite = Box<dyn Fn(u32, usize, Rows<'_>) + Send + Sync>;

pub struct SegmentSink {
    pub write: SegmentWrite,
    pub rows_done: Box<dyn Fn(u32) + Send + Sync>,
}

struct SinkProgress {
    refused: AtomicBool,
    taken: Box<[AtomicU64]>,
}

impl SinkProgress {
    fn new(comps: usize) -> Self {
        SinkProgress {
            refused: AtomicBool::new(false),
            taken: (0..comps).map(|_| AtomicU64::new(0)).collect(),
        }
    }
}

/// One tile column's tree outputs feeding the merge sink.
struct ColInput {
    /// Per-component consumers (tree output rings).
    inputs: Vec<Consumer<AlignedVec>>,
    /// Per-component tree node ids.
    producers: Vec<NodeId>,
    /// Output-relative sample column of this tile's first emitted sample.
    x0: usize,
    width: usize,
    /// Windowed decode: the tree's rows start left of the emitted window;
    /// samples are read from this offset in.
    src_off: usize,
}

/// Joins the per-component (and per-tile-column) tree rings row by row,
/// applies the inverse reversible color transform (RCT) to components 0-2
/// when signalled, and hands the assembled component rows to the caller.
struct MergeSinkNode<T> {
    cols: Vec<ColInput>,
    /// Full output width in samples (the window's when one is set).
    width: usize,
    ycc: bool,
    /// Output row of this tile row's first emitted row.
    row_base: u32,
    rows_seen: u32,
    /// Windowed decode: leading tree rows above the output window, drained
    /// without emitting.
    discard: u32,
    /// Assembled rows, [component][output width].
    assembled: Vec<Vec<T>>,
    cb: Arc<Mutex<RowSink>>,
    progress: Arc<SinkProgress>,
}

/// Sample type of the weft dataflow: i16/i32 (reversible) or f32 (9/7).
trait Sample: Copy + Send + Default + 'static {
    fn skein<'a>(refs: &'a [&'a [Self]]) -> Rows<'a>;
    fn skein_one(row: &[Self]) -> CompRow<'_>;
    /// In-place inverse color transform on components 0-2; leaves R,G,B in
    /// (c0, c1, c2). RCT for the integer paths, ICT for the float path.
    fn untangle_color(c0: &mut [Self], c1: &mut [Self], c2: &mut [Self]);
}

macro_rules! impl_rct_sample {
    ($t:ty, $wide:ty, $wrap:path, $wrap_one:path) => {
        impl Sample for $t {
            fn skein<'a>(refs: &'a [&'a [$t]]) -> Rows<'a> {
                $wrap(refs)
            }
            fn skein_one(row: &[$t]) -> CompRow<'_> {
                $wrap_one(row)
            }
            fn untangle_color(y: &mut [$t], u: &mut [$t], v: &mut [$t]) {
                for x in 0..y.len() {
                    let g = y[x] as $wide - ((u[x] as $wide + v[x] as $wide) >> 2);
                    let r = (v[x] as $wide + g) as $t;
                    let b = (u[x] as $wide + g) as $t;
                    y[x] = r;
                    u[x] = g as $t;
                    v[x] = b;
                }
            }
        }
    };
}
impl_rct_sample!(i16, i32, Rows::I16, CompRow::I16);
impl_rct_sample!(i32, i64, Rows::I32, CompRow::I32);

// Inverse ICT (irreversible YCbCr→RGB) coefficients.
const CR_FACT_R: f32 = (2.0 * (1.0 - 0.299)) as f32;
const CB_FACT_B: f32 = (2.0 * (1.0 - 0.114)) as f32;
const CR_FACT_G: f32 = (2.0 * 0.299 * (1.0 - 0.299) / (1.0 - (0.299 + 0.114))) as f32;
const CB_FACT_G: f32 = (2.0 * 0.114 * (1.0 - 0.114) / (1.0 - (0.299 + 0.114))) as f32;

impl Sample for f32 {
    fn skein<'a>(refs: &'a [&'a [f32]]) -> Rows<'a> {
        Rows::F32(refs)
    }
    fn skein_one(row: &[f32]) -> CompRow<'_> {
        CompRow::F32(row)
    }
    /// Inverse ICT: f32 FMA, G from Cr then Cb.
    fn untangle_color(y: &mut [f32], cb: &mut [f32], cr: &mut [f32]) {
        #[cfg(target_arch = "x86_64")]
        if std::arch::is_x86_feature_detected!("avx2") && std::arch::is_x86_feature_detected!("fma")
        {
            // SAFETY: the cpu has avx2 and fma
            return unsafe { untangle_f32_avx2(y, cb, cr) };
        }
        untangle_f32(y, cb, cr);
    }
}

#[inline(always)]
fn untangle_f32(y: &mut [f32], cb: &mut [f32], cr: &mut [f32]) {
    for ((y, cb), cr) in y.iter_mut().zip(cb.iter_mut()).zip(cr.iter_mut()) {
        let (yv, cbv, crv) = (*y, *cb, *cr);
        let green = crv.mul_add(-CR_FACT_G, yv);
        *y = crv.mul_add(CR_FACT_R, yv);
        *cb = cbv.mul_add(-CB_FACT_G, green);
        *cr = cbv.mul_add(CB_FACT_B, yv);
    }
}

// x86-64 without fma turns mul_add into a call to fmaf
#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "avx2,fma")]
unsafe fn untangle_f32_avx2(y: &mut [f32], cb: &mut [f32], cr: &mut [f32]) {
    untangle_f32(y, cb, cr);
}

/// Q13 fixed-point sample (int16, see dwt::fixed97).
#[repr(transparent)]
#[derive(Clone, Copy, Default)]
struct Q13Sample(i16);

impl Sample for Q13Sample {
    fn skein<'a>(refs: &'a [&'a [Q13Sample]]) -> Rows<'a> {
        // repr(transparent): a Q13Sample slice is an i16 slice
        Rows::Q13(unsafe { &*(refs as *const [&[Q13Sample]] as *const [&[i16]]) })
    }
    fn skein_one(row: &[Q13Sample]) -> CompRow<'_> {
        CompRow::Q13(unsafe { &*(row as *const [Q13Sample] as *const [i16]) })
    }
    /// Inverse ICT computed in f32 on the Q13 scale (the ICT is
    /// scale-invariant), rounded back per sample — the classic int16 path
    /// does the same, so no fixed-point ICT error accumulates.
    fn untangle_color(y: &mut [Q13Sample], cb: &mut [Q13Sample], cr: &mut [Q13Sample]) {
        #[cfg(target_arch = "x86_64")]
        if std::arch::is_x86_feature_detected!("avx2") && std::arch::is_x86_feature_detected!("fma")
        {
            // SAFETY: the cpu has avx2 and fma
            return unsafe { untangle_q13_avx2(y, cb, cr) };
        }
        untangle_q13(y, cb, cr);
    }
}

#[inline(always)]
fn untangle_q13(y: &mut [Q13Sample], cb: &mut [Q13Sample], cr: &mut [Q13Sample]) {
    let q = |v: f32| {
        let clamped = v.round_ties_even().clamp(-32768.0, 32767.0);
        // SAFETY: i16 samples times finite factors are finite, and clamped is in the i16 range
        Q13Sample(unsafe { clamped.to_int_unchecked::<i32>() } as i16)
    };
    for ((y, cb), cr) in y.iter_mut().zip(cb.iter_mut()).zip(cr.iter_mut()) {
        let (yv, cbv, crv) = (y.0 as f32, cb.0 as f32, cr.0 as f32);
        let green = crv.mul_add(-CR_FACT_G, yv);
        *y = q(crv.mul_add(CR_FACT_R, yv));
        *cb = q(cbv.mul_add(-CB_FACT_G, green));
        *cr = q(cbv.mul_add(CB_FACT_B, yv));
    }
}

// x86-64 without sse4.1 turns round_ties_even into a call to rintf
#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "avx2,fma")]
unsafe fn untangle_q13_avx2(y: &mut [Q13Sample], cb: &mut [Q13Sample], cr: &mut [Q13Sample]) {
    untangle_q13(y, cb, cr);
}

impl<T: Sample> Node for MergeSinkNode<T> {
    fn shuttle(&mut self, ctx: &mut Ctx<'_>) {
        let mut n = self
            .cols
            .iter()
            .flat_map(|col| col.inputs.iter().map(|c| c.picks_ready()))
            .min()
            .unwrap_or(0);
        if n == 0 {
            return;
        }
        // Windowed decode: rows above the output window drain unemitted.
        if self.discard > 0 {
            let d = (self.discard as usize).min(n);
            for col in &mut self.cols {
                for c in &mut col.inputs {
                    c.unwind(d);
                }
            }
            self.discard -= d as u32;
            n -= d;
            if n == 0 {
                for col in &self.cols {
                    for &p in &col.producers {
                        ctx.tug(p);
                    }
                }
                return;
            }
        }
        // Zero-copy fast path: one tile column, no color transform — hand
        // the ring rows straight to the callback (the ESP 10 s gate rides
        // on not copying 3 GB of rows here). A window crop is a subslice,
        // still zero-copy.
        if self.cols.len() == 1 && !self.ycc {
            let col = &self.cols[0];
            debug_assert_eq!(col.width, self.width);
            let mut refs: Vec<&[T]> = Vec::with_capacity(col.inputs.len());
            let mut cb = self.cb.lock().unwrap();
            let mut taken = 0;
            while taken < n {
                refs.clear();
                refs.extend(col.inputs.iter().map(|c| {
                    let row = c.peek(taken);
                    unsafe {
                        std::slice::from_raw_parts(
                            (row.as_ptr() as *const T).add(col.src_off),
                            col.width,
                        )
                    }
                }));
                if !(cb)(
                    self.row_base + self.rows_seen + taken as u32,
                    T::skein(&refs),
                ) {
                    break;
                }
                taken += 1;
            }
            drop(cb);
            self.release(taken, n, ctx);
            return;
        }
        let mut taken = 0;
        while taken < n {
            let i = taken;
            for (ci, dst) in self.assembled.iter_mut().enumerate() {
                for col in &self.cols {
                    let row = col.inputs[ci].peek(i);
                    let src = unsafe {
                        std::slice::from_raw_parts(
                            (row.as_ptr() as *const T).add(col.src_off),
                            col.width,
                        )
                    };
                    dst[col.x0..col.x0 + col.width].copy_from_slice(src);
                }
            }
            if self.ycc {
                let (a, rest) = self.assembled.split_at_mut(1);
                let (b, c) = rest.split_at_mut(1);
                T::untangle_color(&mut a[0], &mut b[0], &mut c[0]);
                // assembled[0..3] now hold R, G, B.
            }
            let refs: Vec<&[T]> = self.assembled.iter().map(|v| v.as_slice()).collect();
            let mut cb = self.cb.lock().unwrap();
            if !(cb)(self.row_base + self.rows_seen + i as u32, T::skein(&refs)) {
                break;
            }
            taken += 1;
        }
        self.release(taken, n, ctx);
    }
}

impl<T> MergeSinkNode<T> {
    fn release(&mut self, taken: usize, ready: usize, ctx: &mut Ctx<'_>) {
        self.rows_seen += taken as u32;
        for rows in &self.progress.taken {
            rows.fetch_add(taken as u64, Ordering::Relaxed);
        }
        if taken < ready {
            self.progress.refused.store(true, Ordering::Relaxed);
        }
        if taken == 0 {
            return;
        }
        for col in &mut self.cols {
            for c in &mut col.inputs {
                c.unwind(taken);
            }
        }
        for col in &self.cols {
            for &p in &col.producers {
                ctx.tug(p);
            }
        }
    }
}

fn strip_row<T>(input: &Consumer<AlignedVec>, i: usize, src_off: usize, width: usize) -> &[T] {
    let row = input.peek(i);
    unsafe { std::slice::from_raw_parts((row.as_ptr() as *const T).add(src_off), width) }
}

fn strip_row_mut<T>(
    input: &mut Consumer<AlignedVec>,
    i: usize,
    src_off: usize,
    width: usize,
) -> &mut [T] {
    let row = input.peek_mut(i);
    unsafe { std::slice::from_raw_parts_mut((row.as_mut_ptr() as *mut T).add(src_off), width) }
}

struct StripProgress {
    rows_written: Box<[AtomicU32]>,
    rows_done: Mutex<u32>,
}

struct StripSink {
    col: ColInput,
    index: usize,
    ycc: bool,
    row_base: u32,
    rows_seen: u32,
    discard: u32,
    progress: Arc<StripProgress>,
    sink: Arc<SegmentSink>,
}

struct StripSinkNode<T> {
    strip: StripSink,
    sample: PhantomData<T>,
}

impl<T: Sample> Node for StripSinkNode<T> {
    fn shuttle(&mut self, ctx: &mut Ctx<'_>) {
        let strip = &mut self.strip;
        let mut ready = strip
            .col
            .inputs
            .iter()
            .map(|input| input.picks_ready())
            .min()
            .unwrap_or(0);
        if ready == 0 {
            return;
        }
        if strip.discard > 0 {
            let dropped = (strip.discard as usize).min(ready);
            for input in &mut strip.col.inputs {
                input.unwind(dropped);
            }
            strip.discard -= dropped as u32;
            ready -= dropped;
        }
        let (src_off, width) = (strip.col.src_off, strip.col.width);
        for i in 0..ready {
            if strip.ycc {
                let (luma, chroma) = strip.col.inputs.split_at_mut(1);
                let (blue, red) = chroma.split_at_mut(1);
                T::untangle_color(
                    strip_row_mut(&mut luma[0], i, src_off, width),
                    strip_row_mut(&mut blue[0], i, src_off, width),
                    strip_row_mut(&mut red[0], i, src_off, width),
                );
            }
            let refs: Vec<&[T]> = strip
                .col
                .inputs
                .iter()
                .map(|input| strip_row(input, i, src_off, width))
                .collect();
            (strip.sink.write)(
                strip.row_base + strip.rows_seen + i as u32,
                strip.col.x0,
                T::skein(&refs),
            );
        }
        strip.rows_seen += ready as u32;
        for input in &mut strip.col.inputs {
            input.unwind(ready);
        }
        if ready > 0 {
            strip.progress.rows_written[strip.index].store(strip.rows_seen, Ordering::Relaxed);
            let mut rows_done = strip.progress.rows_done.lock().unwrap();
            let complete = strip
                .progress
                .rows_written
                .iter()
                .map(|rows| rows.load(Ordering::Relaxed))
                .min()
                .expect("a tile row has at least one strip");
            if complete > *rows_done {
                *rows_done = complete;
                (strip.sink.rows_done)(strip.row_base + complete);
            }
        }
        for &producer in &strip.col.producers {
            ctx.tug(producer);
        }
    }
}

/// One tile column's contribution to one component of the per-component sink.
struct CompColInput {
    input: Consumer<AlignedVec>,
    producer: NodeId,
    /// Output-relative sample column of this tile's first emitted sample.
    x0: usize,
    width: usize,
    /// Windowed decode: the tree's rows start left of the emitted window.
    src_off: usize,
}

/// One component's assembly state in the per-component sink.
struct CompSinkState<T> {
    cols: Vec<CompColInput>,
    /// Output row of this tile row's first emitted row.
    row_base: u32,
    rows_seen: u32,
    /// Windowed decode: leading tree rows above the output window.
    discard: u32,
    /// Assembled row, empty while a single tile column can be handed through
    /// without a copy.
    assembled: Vec<T>,
    cb: Arc<Mutex<CompRowSink>>,
}

/// Joins each component's tile columns on that component's own row clock.
/// Subsampled components emit rows at different rates, so there is no
/// image-wide row to join them on and no color transform to apply.
struct CompMergeSinkNode<T> {
    comps: Vec<CompSinkState<T>>,
    progress: Arc<SinkProgress>,
}

impl<T: Sample> Node for CompMergeSinkNode<T> {
    fn shuttle(&mut self, ctx: &mut Ctx<'_>) {
        for (ci, st) in self.comps.iter_mut().enumerate() {
            let mut n = st
                .cols
                .iter()
                .map(|c| c.input.picks_ready())
                .min()
                .unwrap_or(0);
            if n == 0 {
                continue;
            }
            // Windowed decode: rows above the output window drain unemitted.
            if st.discard > 0 {
                let d = (st.discard as usize).min(n);
                for col in &mut st.cols {
                    col.input.unwind(d);
                }
                st.discard -= d as u32;
                n -= d;
            }
            let mut taken = 0;
            if n > 0 {
                let mut cb = st.cb.lock().unwrap();
                while taken < n {
                    let i = taken;
                    let row_no = st.row_base + st.rows_seen + i as u32;
                    if st.cols.len() == 1 {
                        let col = &st.cols[0];
                        let row = col.input.peek(i);
                        let src = unsafe {
                            std::slice::from_raw_parts(
                                (row.as_ptr() as *const T).add(col.src_off),
                                col.width,
                            )
                        };
                        if !(cb)(ci, row_no, T::skein_one(src)) {
                            break;
                        }
                        taken += 1;
                        continue;
                    }
                    for col in &st.cols {
                        let row = col.input.peek(i);
                        let src = unsafe {
                            std::slice::from_raw_parts(
                                (row.as_ptr() as *const T).add(col.src_off),
                                col.width,
                            )
                        };
                        st.assembled[col.x0..col.x0 + col.width].copy_from_slice(src);
                    }
                    if !(cb)(ci, row_no, T::skein_one(&st.assembled)) {
                        break;
                    }
                    taken += 1;
                }
                drop(cb);
                st.rows_seen += taken as u32;
                self.progress.taken[ci].fetch_add(taken as u64, Ordering::Relaxed);
                for col in &mut st.cols {
                    col.input.unwind(taken);
                }
            }
            if taken < n {
                self.progress.refused.store(true, Ordering::Relaxed);
                if taken > 0 {
                    for col in &st.cols {
                        ctx.tug(col.producer);
                    }
                }
                return;
            }
            for col in &st.cols {
                ctx.tug(col.producer);
            }
        }
    }
}

// ============================================================================
// Graph builder + driver
// ============================================================================

pub struct WeftDecoder {
    loom: Builder,
    kick: Vec<NodeId>,
    sinks: Vec<NodeId>,
    /// Rows this tile row emits, per component.
    pub rows_total: Vec<u32>,
}

impl WeftDecoder {
    /// Run the decode to completion (blocks the calling thread).
    fn weave(self, workers: usize) -> Result<Vec<u32>, DecodeError> {
        let rt = self.loom.dress(workers);
        for &id in &self.kick {
            rt.tug(id);
        }
        rt.await_stillness().map_err(DecodeError::Logic)?;
        Ok(self.rows_total)
    }
}

pub type WovenFn = Box<dyn FnOnce(Result<Vec<u64>, DecodeError>) + Send>;

/// Where a decode hands its rows: one joint callback per image row, or one
/// callback per component row.
enum EmitSink {
    Joint(Arc<Mutex<RowSink>>, Arc<SinkProgress>),
    PerComp(Arc<Mutex<CompRowSink>>, Arc<SinkProgress>),
    Segments(Arc<SegmentSink>),
}

/// Do all components share one subsampling factor? Only then do they land on
/// the same output rectangle, which is what a joint row callback needs.
pub fn uniform_subsampling(siz: &crate::codec::params::SizParams) -> bool {
    let first = &siz.components[0];
    siz.components
        .iter()
        .all(|c| c.xr_siz == first.xr_siz && c.yr_siz == first.yr_siz)
}

/// Decode the whole image, streaming rows to `sink` in order, using the
/// embedding codec's tier-1 block decoder (`coder`, see [`BlockCoder`]).
/// Multi-tile images run one tile row at a time (a fresh graph each; workers
/// rejoin between tile rows). Returns total rows emitted.
pub fn weave_with_coder(
    file: Arc<dyn ReadAt>,
    plan: DecodePlan,
    workers: usize,
    sink: RowSink,
    coder: BlockCoder,
) -> Result<u64, DecodeError> {
    let sink = joint_sink(&plan, sink)?;
    let rows = weave_sink(file, plan, workers, sink, coder)?;
    Ok(rows.first().copied().unwrap_or(0))
}

pub fn weave_segments_with_coder(
    file: Arc<dyn ReadAt>,
    plan: DecodePlan,
    workers: usize,
    sink: SegmentSink,
    coder: BlockCoder,
) -> Result<u64, DecodeError> {
    let sink = segment_sink(&plan, sink)?;
    let rows = weave_sink(file, plan, workers, sink, coder)?;
    Ok(rows.first().copied().unwrap_or(0))
}

fn segment_sink(plan: &DecodePlan, sink: SegmentSink) -> Result<EmitSink, DecodeError> {
    if !uniform_subsampling(&plan.siz) {
        return Err(DecodeError::Logic(
            "weft graph: one segment row cannot carry components of different sizes".into(),
        ));
    }
    Ok(EmitSink::Segments(Arc::new(sink)))
}

fn joint_sink(plan: &DecodePlan, sink: RowSink) -> Result<EmitSink, DecodeError> {
    if !uniform_subsampling(&plan.siz) {
        return Err(DecodeError::Logic(
            "weft graph: one joint row cannot carry components of different sizes".into(),
        ));
    }
    let progress = Arc::new(SinkProgress::new(plan.siz.comp_count()));
    Ok(EmitSink::Joint(Arc::new(Mutex::new(sink)), progress))
}

fn per_comp_sink(plan: &DecodePlan, sink: CompRowSink) -> Result<EmitSink, DecodeError> {
    // grok skips the color transform when components 0-2 differ in size; when
    // they agree it applies one, and only the joint sink can carry it
    let c = &plan.siz.components;
    if plan.cod.use_ycc
        && c.len() >= 3
        && c[1].xr_siz == c[0].xr_siz
        && c[1].yr_siz == c[0].yr_siz
        && c[2].xr_siz == c[0].xr_siz
        && c[2].yr_siz == c[0].yr_siz
    {
        return Err(DecodeError::Logic(
            "weft graph: per-component rows cannot carry the color transform".into(),
        ));
    }
    let progress = Arc::new(SinkProgress::new(plan.siz.comp_count()));
    Ok(EmitSink::PerComp(Arc::new(Mutex::new(sink)), progress))
}

/// [`weave_with_coder`] delivering one component row at a time, which is what
/// subsampled components need. Returns the rows emitted per component.
pub fn weave_comps_with_coder(
    file: Arc<dyn ReadAt>,
    plan: DecodePlan,
    workers: usize,
    sink: CompRowSink,
    coder: BlockCoder,
) -> Result<Vec<u64>, DecodeError> {
    let sink = per_comp_sink(&plan, sink)?;
    weave_sink(file, plan, workers, sink, coder)
}

pub fn launch_segments_with_coder(
    file: Arc<dyn ReadAt>,
    plan: DecodePlan,
    host: HostExecutor,
    sink: SegmentSink,
    coder: BlockCoder,
    woven: WovenFn,
) -> Result<(), DecodeError> {
    let sink = segment_sink(&plan, sink)?;
    launch_sink(file, plan, host, sink, coder, woven)
}

pub fn launch_comps_with_coder(
    file: Arc<dyn ReadAt>,
    plan: DecodePlan,
    host: HostExecutor,
    sink: CompRowSink,
    coder: BlockCoder,
    woven: WovenFn,
) -> Result<(), DecodeError> {
    let sink = per_comp_sink(&plan, sink)?;
    launch_sink(file, plan, host, sink, coder, woven)
}

fn take_one_tile_row(plan: &mut DecodePlan) -> Result<Vec<TilePlan>, DecodeError> {
    let ntx = plan.siz.tiles_across() as usize;
    let nty = plan.siz.tiles_down() as usize;
    let mut tiles = std::collections::VecDeque::from(std::mem::take(&mut plan.tiles));
    let mut tile_rows: Vec<Vec<TilePlan>> = (0..nty)
        .map(|_| {
            tiles
                .drain(..ntx)
                .flatten()
                .map(|tile| *tile)
                .collect::<Vec<TilePlan>>()
        })
        .filter(|row| !row.is_empty())
        .collect();
    if tile_rows.len() != 1 {
        return Err(DecodeError::Logic(format!(
            "weft: hosted and inline weaves decode one tile row, the plan has {}",
            tile_rows.len()
        )));
    }
    Ok(tile_rows.pop().unwrap())
}

fn launch_sink(
    file: Arc<dyn ReadAt>,
    plan: DecodePlan,
    host: HostExecutor,
    sink: EmitSink,
    coder: BlockCoder,
    woven: WovenFn,
) -> Result<(), DecodeError> {
    let mut plan = plan;
    let path = sample_path(&plan);
    let row_tiles = take_one_tile_row(&mut plan)?;
    let Some(dec) = dress_tile_loom(file, &plan, row_tiles, path, coder, &sink)? else {
        woven(Ok(vec![0; plan.siz.comp_count()]));
        return Ok(());
    };
    let rows_total = dec.rows_total;
    let on_still: StillnessFn = Box::new(move |result| {
        woven(
            result
                .map(|()| rows_total.iter().map(|&rows| rows as u64).collect())
                .map_err(DecodeError::Logic),
        )
    });
    let runtime = dec.loom.dress_hosted(host);
    match &plan.feed_link {
        Some(link) => link.launch_graph(runtime, &dec.kick, on_still),
        None => runtime.launch(&dec.kick, on_still),
    }
    Ok(())
}

pub struct InlineWeave {
    runtime: Runtime,
    wake: Vec<NodeId>,
    sinks: Vec<NodeId>,
    progress: Arc<SinkProgress>,
    rows_total: Vec<u32>,
}

pub enum Advance {
    Woven,
    Paused,
}

impl InlineWeave {
    pub fn advance(&mut self) -> Result<Advance, DecodeError> {
        self.progress.refused.store(false, Ordering::Relaxed);
        for &id in &self.wake {
            self.runtime.tug(id);
        }
        self.wake.clone_from(&self.sinks);
        self.runtime.await_stillness().map_err(DecodeError::Logic)?;
        if self.progress.refused.load(Ordering::Relaxed) {
            return Ok(Advance::Paused);
        }
        let complete = self
            .progress
            .taken
            .iter()
            .zip(&self.rows_total)
            .all(|(taken, &total)| taken.load(Ordering::Relaxed) == total as u64);
        if !complete {
            return Err(DecodeError::Logic(
                "weft inline: the graph stopped with rows missing and no row refused".into(),
            ));
        }
        Ok(Advance::Woven)
    }
}

pub fn open_inline_with_coder(
    file: Arc<dyn ReadAt>,
    plan: DecodePlan,
    sink: RowSink,
    coder: BlockCoder,
) -> Result<Option<InlineWeave>, DecodeError> {
    let sink = joint_sink(&plan, sink)?;
    open_inline(file, plan, sink, coder)
}

pub fn open_inline_comps_with_coder(
    file: Arc<dyn ReadAt>,
    plan: DecodePlan,
    sink: CompRowSink,
    coder: BlockCoder,
) -> Result<Option<InlineWeave>, DecodeError> {
    let sink = per_comp_sink(&plan, sink)?;
    open_inline(file, plan, sink, coder)
}

fn open_inline(
    file: Arc<dyn ReadAt>,
    plan: DecodePlan,
    sink: EmitSink,
    coder: BlockCoder,
) -> Result<Option<InlineWeave>, DecodeError> {
    if plan.feed_link.is_some() {
        return Err(DecodeError::Logic(
            "weft inline: a plan with a packet feed needs a feeder thread".into(),
        ));
    }
    let progress = match &sink {
        EmitSink::Joint(_, progress) | EmitSink::PerComp(_, progress) => Arc::clone(progress),
        EmitSink::Segments(_) => unreachable!("inline weaves take joint or per-component rows"),
    };
    let mut plan = plan;
    let path = sample_path(&plan);
    let row_tiles = take_one_tile_row(&mut plan)?;
    let Some(dec) = dress_tile_loom(file, &plan, row_tiles, path, coder, &sink)? else {
        return Ok(None);
    };
    Ok(Some(InlineWeave {
        runtime: dec.loom.dress(1),
        wake: dec.kick,
        sinks: dec.sinks,
        progress,
        rows_total: dec.rows_total,
    }))
}

fn sample_path(plan: &DecodePlan) -> Path {
    // f32 9/7 never overflows and is at least as accurate as grok's int16 fixed point 9/7
    if !plan.cod.comps[0].reversible {
        if plan.q13 { Path::Q13 } else { Path::F32 }
    } else {
        let force_i16 = std::env::var_os("MERCURY_FORCE_I16").is_some();
        let force_i32 = std::env::var_os("MERCURY_FORCE_I32").is_some();
        if force_i16 || (plan.int16_dwt && !force_i32) {
            Path::I16
        } else {
            Path::I32
        }
    }
}

fn weave_sink(
    file: Arc<dyn ReadAt>,
    plan: DecodePlan,
    workers: usize,
    sink: EmitSink,
    coder: BlockCoder,
) -> Result<Vec<u64>, DecodeError> {
    let mut plan = plan;
    let ntx = plan.siz.tiles_across() as usize;
    let nty = plan.siz.tiles_down() as usize;
    let path = sample_path(&plan);
    let mut tiles = std::collections::VecDeque::from(std::mem::take(&mut plan.tiles));
    let mut emitted = vec![0u64; plan.siz.comp_count()];
    for _ty in 0..nty {
        let row_tiles: Vec<TilePlan> = tiles.drain(..ntx).flatten().map(|tile| *tile).collect();
        // A tile row the decode window misses entirely was never parsed and
        // is never decoded.
        if row_tiles.is_empty() {
            continue;
        }
        let dec = dress_tile_loom(Arc::clone(&file), &plan, row_tiles, path, coder, &sink)?;
        let Some(dec) = dec else {
            continue;
        };
        if std::env::var("WEFT_DEBUG").is_ok() {
            eprintln!(
                "weft debug: tile row kick={} rows_total={:?}",
                dec.kick.len(),
                dec.rows_total
            );
        }
        let rows_total = dec.weave(workers)?;
        for (total, rows) in emitted.iter_mut().zip(&rows_total) {
            *total += *rows as u64;
        }
    }
    Ok(emitted)
}

const MIN_STRIP_WIDTH: u32 = 1024;
// 256 px strips made HiRISE reduce 2 regions narrower than 2048 px 10% faster, and wider regions and full resolution slower
const NARROW_MIN_STRIP_WIDTH: u32 = 256;

/// Build the decode graph for one tile row (all components of all tiles in
/// the row). Returns None when the decode window leaves nothing of the row
/// to emit.
fn dress_tile_loom(
    file: Arc<dyn ReadAt>,
    plan: &DecodePlan,
    row_tiles: Vec<TilePlan>,
    path: Path,
    coder: BlockCoder,
    sink: &EmitSink,
) -> Result<Option<WeftDecoder>, DecodeError> {
    let num_comps = plan.siz.comp_count();
    // Output rectangle of each component on its own reduced plane. Tile
    // resolution dims at target_res live on the same plane, so emitted rows
    // and columns are relative to that component's rect.
    let out_rect = &plan.comp_dims;
    let sb: usize = path.fibre_bytes();
    let prec = if path.fibre_bytes() == 2 {
        SamplePrec::I16
    } else {
        SamplePrec::I32
    };

    let bd = |d: &crate::codec::tile_geom::Dims| BandDims {
        x0: d.x0 as i32,
        y0: d.y0 as i32,
        w: d.width() as i32,
        h: d.height() as i32,
    };

    // Column slices per band: enough that the big full-res bands fan out
    // across all workers; small bands stay whole. Work-stealing balances.
    let slice_count =
        |blocks_wide: u32| -> u32 { blocks_wide.div_ceil(plan.slice_blocks).clamp(1, 64) };

    struct ChainSpec {
        /// Per-level engines, bottom first, with each level's output height.
        engines: Vec<Synthesis>,
        level_rows: Vec<u32>,
        /// slices[level][band_type] leaf wiring.
        slices: Vec<Vec<Vec<LeafSlice>>>,
        /// (band_nodes index, output index, level) — for patching consumers
        /// once level node ids are known.
        band_node_levels: Vec<(usize, usize, usize)>,
        /// Per level: (leading child LL rows to drain, byte offset into each
        /// kept child row, Q13 LL rescale fp15 fraction). Offsets are zero on
        /// a whole-tile decode; the fraction is zero off the Q13 path.
        ll_feed: Vec<(u32, usize, i16)>,
    }
    /// One component's chain within one tile column, with that component's
    /// own slice of the output rectangle.
    struct ColChain {
        comp: usize,
        spec: ChainSpec,
        x0: usize,
        width: usize,
        src_off: usize,
    }

    let mut band_nodes: Vec<SubbandDecodeNode> = Vec::new();
    let mut col_specs: Vec<Vec<ColChain>> = Vec::with_capacity(row_tiles.len());
    let mut row_base = vec![0u32; num_comps];
    let mut rows_total = vec![0u32; num_comps];
    let mut sink_discard = vec![0u32; num_comps];
    let mut first_tile = vec![true; num_comps];

    for tile in row_tiles.into_iter() {
        // Per component, since a COC gives a component its own level count,
        // and per tile, since a tile-part COD or COC replaces it.
        let tile_cod = &tile.cod;
        let target_res = |c: usize| tile_cod.comps[c].num_levels as usize - plan.reduce as usize;
        // Effective decode windows: the plan's padded ones, or the whole tile
        // expressed in the same shape so everything below is one code path.
        let eff: Vec<TileCompWindow> = tile.win.clone().unwrap_or_else(|| {
            tile.geom
                .components
                .iter()
                .map(|tc| TileCompWindow {
                    res: tc.resolutions.iter().map(|r| r.dims).collect(),
                    bands: tc
                        .resolutions
                        .iter()
                        .map(|r| r.subbands.iter().map(|s| s.dims).collect())
                        .collect(),
                })
                .collect()
        });
        let max_strips = plan.max_strips;
        // each component's emitted rectangle within this tile
        let emitted: Vec<Dims> = (0..num_comps)
            .map(|c| {
                let full = tile.geom.components[c].resolutions[target_res(c)].dims;
                intersect(out_rect[c], full)
            })
            .collect();
        let narrowest = emitted
            .iter()
            .filter(|rect| !rect.is_empty())
            .map(|rect| rect.width())
            .min()
            .unwrap_or(0);
        let wide_strips = narrowest / MIN_STRIP_WIDTH;
        let strips = if wide_strips >= 2 {
            max_strips.min(wide_strips)
        } else {
            max_strips.min(narrowest / NARROW_MIN_STRIP_WIDTH).max(1)
        };
        let mut strip_chains: Vec<Vec<ColChain>> =
            (0..strips).map(|_| Vec::with_capacity(num_comps)).collect();
        let mut plan_comps = tile.comps;
        for c in 0..num_comps {
            let tc = &tile.geom.components[c];
            let w = &eff[c];
            let rw = emitted[c];
            if rw.is_empty() {
                continue;
            }
            let node_top = w.res[target_res(c)];
            if first_tile[c] {
                first_tile[c] = false;
                row_base[c] = rw.y0 - out_rect[c].y0;
                // rows the top engine emits above the output window
                sink_discard[c] = rw.y0 - node_top.y0;
            }
            // every tile column of this row spans the same output rows
            rows_total[c] = rw.height();
            // one synthesis level per resolution step from 0 up to the target
            let levels = target_res(c);
            let style = &tile_cod.comps[c];
            let modes = style.modes.0 as i32;
            let strip_windows = chart_strip_windows(
                w,
                rw,
                strips,
                plan.reduce,
                &resolution_band_dims(tc),
                style.num_levels,
                style.reversible,
            );
            let mut specs: Vec<ChainSpec> = Vec::with_capacity(strip_windows.len());
            for strip in &strip_windows {
                let w = &strip.window;
                let rw = strip.emitted;
                // Build synthesis engines from the (windowed) geometry, bottom
                // first: each level's spec is its resolution's padded window with
                // that window's band splits — the engine synthesizes only the
                // window, treating its edges as band boundaries; the padding
                // absorbs the fabricated extension values.
                let mut engines = Vec::with_capacity(levels);
                let mut ll_rects = Vec::with_capacity(levels);
                for l in 0..levels {
                    let node = w.res[l + 1];
                    let ll = intersect(band_window(node, 1, 0), tc.resolutions[l].dims);
                    let spec = LevelSpec {
                        node: bd(&node),
                        ll: bd(&ll),
                        hl: bd(&w.bands[l + 1][0]),
                        lh: bd(&w.bands[l + 1][1]),
                    };
                    engines.push(match path {
                        Path::F32 => warp_w9x7(&spec)?,
                        Path::Q13 => warp_w9x7_i16(&spec)?,
                        _ => warp_w5x3_prec(&spec, prec)?,
                    });
                    ll_rects.push(ll);
                }
                // Rows each level must emit: up to the last row its consumer
                // needs (the next level's LL rect, or the sink window at the
                // top) — everything below that is never synthesized.
                let mut level_rows = Vec::with_capacity(levels);
                for l in 0..levels {
                    let node = w.res[l + 1];
                    let need_y1 = if l + 1 < levels {
                        ll_rects[l + 1].y1
                    } else {
                        rw.y1
                    };
                    level_rows.push(need_y1 - node.y0);
                }
                // How each level consumes its child's LL rows: the child emits
                // from its own window origin, which starts above and left of the
                // parent's LL rect.
                let mut ll_feed = Vec::with_capacity(levels);
                ll_feed.push((0u32, 0usize, 0i16)); // level 0 reads leaves, not a ring
                for l in 1..levels {
                    let child_node = w.res[l];
                    let ll = ll_rects[l];
                    debug_assert!(
                        child_node.y0 <= ll.y0 && child_node.x0 <= ll.x0,
                        "LL rect must sit inside the child's padded window"
                    );
                    let scale_frac = if path == Path::Q13 {
                        match engines[l].unit_dims() {
                            (false, false) => fixed97::SCALE_K2_FRAC,
                            (true, true) => 0,
                            _ => fixed97::SCALE_K_FRAC,
                        }
                    } else {
                        0
                    };
                    ll_feed.push((
                        ll.y0 - child_node.y0,
                        (ll.x0 - child_node.x0) as usize * sb,
                        scale_frac,
                    ));
                }
                specs.push(ChainSpec {
                    engines,
                    level_rows,
                    slices: (0..levels)
                        .map(|_| (0..4).map(|_| Vec::new()).collect())
                        .collect(),
                    band_node_levels: Vec::new(),
                    ll_feed,
                });
            }

            let res_plans = std::mem::take(&mut plan_comps[c]);
            for (r, res_plan) in res_plans.into_iter().enumerate() {
                if r > levels {
                    break;
                }
                for band in res_plan.bands {
                    if band.width == 0 || band.height == 0 {
                        continue;
                    }
                    let (level, slot) = if r == 0 {
                        (0usize, 0usize)
                    } else {
                        (r - 1, band.band_type as usize)
                    };
                    // The band's decode window: blocks it misses are never
                    // decoded, rows it excludes never enter the ring.
                    let band_index = if r == 0 {
                        0
                    } else {
                        band.band_type as usize - 1
                    };
                    let band_window_of = |window: &TileCompWindow| window.bands[r][band_index];
                    let bw = band_window_of(w);
                    if bw.is_empty() {
                        continue;
                    }
                    let clip_lo = bw.y0 - band.y0;
                    let clip_hi = bw.y1 - band.y0;
                    let first_bx = band.x0 / band.block_w;
                    let first_by = band.y0 / band.block_h;
                    let bx_lo = bw.x0 / band.block_w - first_bx;
                    let bx_hi = (bw.x1 - 1) / band.block_w - first_bx + 1;
                    let by_lo = bw.y0 / band.block_h - first_by;
                    let by_hi = (bw.y1 - 1) / band.block_h - first_by + 1;
                    let nodes_per_column = DECODE_NODES_PER_BLOCK_COLUMN.min(by_hi - by_lo);
                    let cap_rows = band_ring_picks(band.block_h, bw.y1 - bw.y0);
                    let k = slice_count(bx_hi - bx_lo);
                    let per = (bx_hi - bx_lo).div_ceil(k);
                    let rows_per_block_row: Vec<u32> = (by_lo..by_hi)
                        .map(|row| rows_published_in_block_row(&band, row, clip_lo, clip_hi))
                        .collect();
                    let band = Arc::new(band);
                    let first_node = band_nodes.len();
                    let mut bx0 = bx_lo;
                    while bx0 < bx_hi {
                        let nbw = per.min(bx_hi - bx0);
                        let (col0, col1) = block_warp_span(&band, bx0, nbw);
                        let slice_samples = col1 - col0;
                        let slot_bytes = slice_samples * sb + 64;
                        // Node id assigned later == index in band_nodes.
                        let first_column_node = band_nodes.len();
                        let column_nodes: Vec<NodeId> = (0..nodes_per_column as usize)
                            .map(|n| NodeId::heddle((first_column_node + n) as u32))
                            .collect();
                        let mut node_outs: Vec<Vec<SliceOutput>> =
                            (0..nodes_per_column).map(|_| Vec::new()).collect();
                        for (spec, strip) in specs.iter_mut().zip(&strip_windows) {
                            // whole blocks are decoded into the slot; each
                            // strip's engine reads only its window's span
                            let strip_band = band_window_of(&strip.window);
                            let strip_x0 = (strip_band.x0 - band.x0) as usize;
                            let strip_x1 = (strip_band.x1 - band.x0) as usize;
                            let c0 = col0.max(strip_x0);
                            let c1 = col1.min(strip_x1);
                            if c0 >= c1 {
                                continue;
                            }
                            let (prod, con) = spin_block_rows(
                                cap_rows,
                                &rows_per_block_row,
                                Box::new(move || AlignedVec::ring_slots(cap_rows, slot_bytes)),
                            );
                            spec.slices[level][slot].push(LeafSlice {
                                cons: con,
                                producers: column_nodes.clone(),
                                rows_per_block_row: rows_per_block_row.clone(),
                                block_row: 0,
                                rows_left: rows_per_block_row[0],
                                byte_off: (c0 - strip_x0) * sb,
                                byte_len: (c1 - c0) * sb,
                                src_off: (c0 - col0) * sb,
                            });
                            for (n, outs) in node_outs.iter_mut().enumerate() {
                                spec.band_node_levels.push((
                                    first_column_node + n,
                                    outs.len(),
                                    level,
                                ));
                                outs.push(SliceOutput {
                                    ring: Arc::clone(&prod),
                                    consumer: NodeId::heddle(0), // patched below
                                });
                            }
                        }
                        for (n, outs) in node_outs.into_iter().enumerate() {
                            debug_assert!(!outs.is_empty(), "every slice feeds at least one strip");
                            band_nodes.push(SubbandDecodeNode {
                                file: Arc::clone(&file),
                                band: Arc::clone(&band),
                                bx0,
                                nbw,
                                modes,
                                path,
                                coder,
                                outs,
                                next_block_row: by_lo + n as u32,
                                first_block_row: by_lo,
                                block_row_hi: by_hi,
                                block_row_step: nodes_per_column,
                                clip_lo,
                                clip_hi,
                                spill: Vec::new(),
                                slot_bytes,
                                scratch: Vec::new(),
                            });
                        }
                        bx0 += nbw;
                    }
                    if let Some(published) = band.published_rows() {
                        published.register_nodes(
                            (first_node..band_nodes.len())
                                .map(|index| NodeId::heddle(index as u32))
                                .collect(),
                        );
                    }
                }
            }
            for (s, (spec, strip)) in specs.into_iter().zip(&strip_windows).enumerate() {
                let strip_top = strip.window.res[target_res(c)];
                strip_chains[s].push(ColChain {
                    comp: c,
                    spec,
                    x0: (strip.emitted.x0 - out_rect[c].x0) as usize,
                    width: strip.emitted.width() as usize,
                    src_off: (strip.emitted.x0 - strip_top.x0) as usize,
                });
            }
        }
        for chains in strip_chains {
            if !chains.is_empty() {
                col_specs.push(chains);
            }
        }
    }
    if col_specs.is_empty() {
        return Ok(None);
    }

    // Assign node ids: band nodes, then level nodes (col-major, chain-major,
    // levels bottom-up), then the sink.
    let num_band_nodes = band_nodes.len() as u32;
    let num_level_nodes: u32 = col_specs
        .iter()
        .map(|cs| {
            cs.iter()
                .map(|ch| ch.spec.engines.len() as u32)
                .sum::<u32>()
        })
        .sum();
    let first_sink = num_band_nodes + num_level_nodes;
    let sink_id = NodeId::heddle(first_sink);
    let mut next_level = num_band_nodes;
    let mut level_nodes: Vec<LevelNode> = Vec::with_capacity(num_level_nodes as usize);
    /// One finished chain: which tile column and component it feeds the sink
    /// for, and the ring it feeds through.
    struct SinkFeed {
        col: usize,
        comp: usize,
        input: Consumer<AlignedVec>,
        producer: NodeId,
        x0: usize,
        width: usize,
        src_off: usize,
    }
    let mut feeds: Vec<SinkFeed> = Vec::new();
    for (col_idx, chains) in col_specs.into_iter().enumerate() {
        for chain in chains {
            let ch = chain.spec;
            let n_lv = ch.engines.len() as u32;
            let base = next_level;
            next_level += n_lv;
            for &(bidx, out, level) in &ch.band_node_levels {
                band_nodes[bidx].outs[out].consumer = NodeId::heddle(base + level as u32);
            }
            let top = n_lv as usize - 1;
            // LL consumer handed down the chain as levels are built.
            let mut ll_from_child: Option<Consumer<AlignedVec>> = None;
            for (l, (engine, slices)) in ch.engines.into_iter().zip(ch.slices).enumerate() {
                let is_top = l == top;
                let (out_prod, out_con) = if is_top {
                    // Top level: full-width tile rows to the merge sink. Sized
                    // by the engine so the interleave's tail stores fit.
                    let slots = AlignedVec::ring_slots(OUT_RING_ROWS, engine.hem_row_bytes());
                    spin(slots)
                } else {
                    // Intermediate: LL rows for the level above.
                    let slots = AlignedVec::ring_slots(LL_RING_ROWS, engine.hem_row_bytes());
                    spin(slots)
                };
                level_nodes.push(LevelNode {
                    engine,
                    inputs: LevelInputs {
                        slices,
                        fibre_bytes: sb,
                        dirty: Vec::new(),
                        ll: ll_from_child.take(),
                        ll_producer: NodeId::heddle(base + (l as u32).saturating_sub(1)),
                        ll_released: false,
                        ll_skip_rows: ch.ll_feed[l].0,
                        ll_src_off: ch.ll_feed[l].1,
                        ll_scale_frac: ch.ll_feed[l].2,
                    },
                    out: out_prod,
                    consumer: if is_top {
                        match sink {
                            EmitSink::Segments(_) => NodeId::heddle(first_sink + col_idx as u32),
                            _ => sink_id,
                        }
                    } else {
                        NodeId::heddle(base + l as u32 + 1)
                    },
                    rows_out: 0,
                    rows_total: ch.level_rows[l],
                });
                if is_top {
                    feeds.push(SinkFeed {
                        col: col_idx,
                        comp: chain.comp,
                        input: out_con,
                        producer: NodeId::heddle(base + top as u32),
                        x0: chain.x0,
                        width: chain.width,
                        src_off: chain.src_off,
                    });
                } else {
                    ll_from_child = Some(out_con);
                }
            }
        }
    }

    let mut b = Builder::warp();
    let mut kick = Vec::new();
    for n in band_nodes {
        kick.push(b.mount(Box::new(n)));
    }
    for ln in level_nodes {
        b.mount(Box::new(ln));
    }

    struct HemArgs {
        cols: Vec<ColInput>,
        per_comp: Vec<Vec<CompColInput>>,
        widths: Vec<usize>,
        row_base: Vec<u32>,
        discard: Vec<u32>,
        ycc: bool,
        num_comps: usize,
    }
    fn make_hem<T: Sample>(a: HemArgs, sink: &EmitSink) -> Box<dyn Node> {
        match sink {
            EmitSink::Joint(cb, progress) => Box::new(MergeSinkNode::<T> {
                cols: a.cols,
                width: a.widths[0],
                ycc: a.ycc,
                row_base: a.row_base[0],
                rows_seen: 0,
                discard: a.discard[0],
                assembled: (0..a.num_comps)
                    .map(|_| vec![T::default(); a.widths[0]])
                    .collect(),
                cb: Arc::clone(cb),
                progress: Arc::clone(progress),
            }),
            EmitSink::PerComp(cb, progress) => Box::new(CompMergeSinkNode::<T> {
                comps: a
                    .per_comp
                    .into_iter()
                    .enumerate()
                    .map(|(c, cols)| CompSinkState {
                        assembled: if cols.len() > 1 {
                            vec![T::default(); a.widths[c]]
                        } else {
                            Vec::new()
                        },
                        cols,
                        row_base: a.row_base[c],
                        rows_seen: 0,
                        discard: a.discard[c],
                        cb: Arc::clone(cb),
                    })
                    .collect(),
                progress: Arc::clone(progress),
            }),
            EmitSink::Segments(_) => unreachable!("segment sinks mount one node per strip"),
        }
    }

    let mut cols: Vec<ColInput> = Vec::new();
    let mut per_comp: Vec<Vec<CompColInput>> = (0..num_comps).map(|_| Vec::new()).collect();
    match sink {
        EmitSink::Joint(..) | EmitSink::Segments(_) => {
            let mut cur_col = usize::MAX;
            for f in feeds {
                if f.col != cur_col {
                    cur_col = f.col;
                    cols.push(ColInput {
                        inputs: Vec::with_capacity(num_comps),
                        producers: Vec::with_capacity(num_comps),
                        x0: f.x0,
                        width: f.width,
                        src_off: f.src_off,
                    });
                }
                let col = cols.last_mut().expect("a feed opens its own column");
                debug_assert_eq!(
                    (col.x0, col.width, col.src_off),
                    (f.x0, f.width, f.src_off),
                    "a joint row needs every component on the same rectangle"
                );
                col.inputs.push(f.input);
                col.producers.push(f.producer);
            }
            debug_assert!(
                cols.iter().all(|c| c.inputs.len() == num_comps),
                "a joint row needs every component in every tile column"
            );
        }
        EmitSink::PerComp(..) => {
            for f in feeds {
                per_comp[f.comp].push(CompColInput {
                    input: f.input,
                    producer: f.producer,
                    x0: f.x0,
                    width: f.width,
                    src_off: f.src_off,
                });
            }
        }
    }

    let ycc = !matches!(sink, EmitSink::PerComp(..)) && plan.cod.use_ycc && num_comps >= 3;
    if let EmitSink::Segments(segments) = sink {
        let progress = Arc::new(StripProgress {
            rows_written: cols.iter().map(|_| AtomicU32::new(0)).collect(),
            rows_done: Mutex::new(0),
        });
        let sinks = (0..cols.len())
            .map(|index| NodeId::heddle(first_sink + index as u32))
            .collect();
        for (index, col) in cols.into_iter().enumerate() {
            let strip_sink = StripSink {
                col,
                index,
                ycc,
                row_base: row_base[0],
                rows_seen: 0,
                discard: sink_discard[0],
                progress: Arc::clone(&progress),
                sink: Arc::clone(segments),
            };
            let node: Box<dyn Node> = match path {
                Path::I16 => Box::new(StripSinkNode::<i16> {
                    strip: strip_sink,
                    sample: PhantomData,
                }),
                Path::I32 => Box::new(StripSinkNode::<i32> {
                    strip: strip_sink,
                    sample: PhantomData,
                }),
                Path::F32 => Box::new(StripSinkNode::<f32> {
                    strip: strip_sink,
                    sample: PhantomData,
                }),
                Path::Q13 => Box::new(StripSinkNode::<Q13Sample> {
                    strip: strip_sink,
                    sample: PhantomData,
                }),
            };
            assert_eq!(b.mount(node), NodeId::heddle(first_sink + index as u32));
        }
        return Ok(Some(WeftDecoder {
            loom: b,
            kick,
            sinks,
            rows_total,
        }));
    }
    let hem_args = HemArgs {
        cols,
        per_comp,
        widths: out_rect.iter().map(|d| d.width() as usize).collect(),
        row_base,
        discard: sink_discard,
        ycc,
        num_comps,
    };
    let got_sink = b.mount(match path {
        Path::I16 => make_hem::<i16>(hem_args, sink),
        Path::I32 => make_hem::<i32>(hem_args, sink),
        Path::F32 => make_hem::<f32>(hem_args, sink),
        Path::Q13 => make_hem::<Q13Sample>(hem_args, sink),
    });
    assert_eq!(got_sink, sink_id);

    Ok(Some(WeftDecoder {
        loom: b,
        kick,
        sinks: vec![sink_id],
        rows_total,
    }))
}
