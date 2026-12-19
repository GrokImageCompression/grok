//! C API for embedding the decoder in a host codec (the grok seam).
//!
//! Three FFI surfaces, mirrored in `include/mercury_capi.h`:
//! - **read_at**: host-supplied positioned reads (an fd wrapper is provided)
//!   — never a mapping; see [`crate::decode::read_at`].
//! - **t1**: an optional substitute tier-1 block decoder with the C shape of
//!   the [`BlockCoder`](crate::decode::stripe_decoder::BlockCoder) contract
//!   (grok passes its part-1/HTJ2K coder here).
//! - **row callback**: each full-width row, in order, as per-component `i32`
//!   or `i16` sample rows in the host's convention. Unsigned values are DC-shifted back
//!   to `[0, 2^prec)` and clamped, signed raw, floats converted per the
//!   sample-conversion spec (see `dye_comp_row`).
//!
//! Flow: `mercury_warp_loom{,_fd}` (rejects anything the plan stage can't
//! stream — host falls back to its own pipeline), `mercury_loom_info` /
//! `mercury_loom_comp_info`, then `mercury_weave`, which consumes the plan
//! handle. `mercury_unwarp_loom` only for plans never decoded.
//!
//! The row callback runs on a decode worker thread (exactly one call at a
//! time, rows strictly in order); it must not unwind. One substitute T1 per
//! process (lands in a global; last `mercury_weave` wins). The host must
//! supply the T1; a null pointer is rejected (EBADARG).

use std::ffi::c_void;
use std::io;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, OnceLock};

use crate::codec::params::{
    CodParams, CodingModes, CompCodingStyle, PrecinctSize, ProgressionOrder, ProgressionVolume,
    QcdParams, QuantStyle, SizComponent, SizParams,
};
use crate::codec::tile_geom::Dims;
use crate::decode::DecodeError;
use crate::decode::graph::{
    Advance, CompRow, CompRowSink, InlineWeave, RowSink, Rows, SegmentSink, WovenFn,
    launch_comps_with_coder, launch_segments_with_coder, open_inline_comps_with_coder,
    open_inline_with_coder, uniform_subsampling, weave_comps_with_coder, weave_segments_with_coder,
    weave_with_coder,
};
use crate::decode::plan::{
    DecodePlan, Drafted, FetchedPacketFeed, MainHeaderIn, PacketFeed, PltUse, SotChainCursor,
    SotWalk, TileFeed, TlmEntry, draft,
};
use crate::decode::read_at::{
    ConsumedRuns, FETCH_GAP_BYTES, FetchedRuns, FilledRuns, LateFetchedRuns, ReadAt,
    fetch_missing_runs,
};
use crate::decode::stripe_decoder::{BlockCoder, MercuryStripeBlockInfo};
use crate::decode::window::intersect;
use crate::weft::rt::{HostExecutor, HostSubmitFn};

/// Positioned read: fill `buf[0..len]` from absolute offset `off`.
/// Return nonzero on success, 0 on failure. Must be callable from many
/// threads concurrently.
pub type MercuryReadAtFn = extern "C" fn(ctx: *mut c_void, buf: *mut u8, off: u64, len: u64) -> i32;

/// Substitute tier-1 block decoder; see the `BlockCoder` contract in
/// `stripe_decoder.rs`. Returns the decoder's row-major double-scale i32
/// samples, valid until the next call on the same thread, or null on failure.
pub type MercuryT1Fn = extern "C" fn(
    coded_data: *const u8,
    coded_length: i32,
    num_passes: i32,
    missing_msbs: i32,
    k_max_prime: i32,
    orientation: i32,
    modes: i32,
    num_cols: i32,
    num_rows: i32,
    segment_lengths: *const i32,
    num_segments: i32,
) -> *const i32;

// a tier-1 block encoder with mercury_t1_encode_block's contract
pub type MercuryT1EncodeFn = unsafe extern "C" fn(
    samples: *const i32,
    num_cols: i32,
    num_rows: i32,
    max_magnitude: u32,
    orientation: i32,
    compno: i32,
    level: i32,
    stepsize: f64,
    mct: i32,
    reversible: i32,
    coded_data: *mut *const u8,
    pass_rates: *mut u16,
    pass_distortions: *mut f64,
    pass_terminated: *mut u8,
    numbps: *mut i32,
) -> i32;

/// Row delivery: `comps` points at `num_comps` row pointers, each `width`
/// i32 samples. Pointers are valid only for the duration of the call.
pub type MercuryRowFn =
    extern "C" fn(ctx: *mut c_void, row: u32, comps: *const *const i32, num_comps: u32, width: u64);

/// Row delivery for output that fits signed i16. The pointer contract is the
/// same as [`MercuryRowFn`].
pub type MercuryRowI16Fn =
    extern "C" fn(ctx: *mut c_void, row: u32, comps: *const *const i16, num_comps: u32, width: u64);

pub type MercuryRowU16Fn =
    extern "C" fn(ctx: *mut c_void, row: u32, comps: *const *const u16, num_comps: u32, width: u64);

/// One component's row: `samples` points at `width` samples of component
/// `comp`, valid only for the duration of the call. Rows of one component
/// arrive in order; components interleave in no fixed order.
pub type MercuryCompRowFn =
    extern "C" fn(ctx: *mut c_void, comp: u32, row: u32, samples: *const i32, width: u64);

/// [`MercuryCompRowFn`] for output that fits signed i16.
pub type MercuryCompRowI16Fn =
    extern "C" fn(ctx: *mut c_void, comp: u32, row: u32, samples: *const i16, width: u64);

pub type MercuryCompRowU16Fn =
    extern "C" fn(ctx: *mut c_void, comp: u32, row: u32, samples: *const u16, width: u64);

pub const MERCURY_OK: i32 = 0;
pub const MERCURY_EBADARG: i32 = -1;
pub const MERCURY_EDECODE: i32 = -2;
pub const MERCURY_EPANIC: i32 = -3;
pub const MERCURY_PAUSED: i32 = 1;

// ─── Main header (parsed by the host, handed in) ─────────────────────────────
//
// The host codec fills these `#[repr(C)]` structs (mirrored in
// include/mercury_capi.h) from its own parse and passes them to
// `mercury_warp_loom{,_fd}`. Every pointer is borrowed for that one call —
// mercury copies what it keeps.

/// Per-component SIZ info.
#[repr(C)]
pub struct MercurySizComp {
    /// Bit depth, 1..16.
    pub precision: u8,
    /// 0 = unsigned, nonzero = signed.
    pub is_signed: bool,
    /// Horizontal / vertical sub-sampling factors.
    pub xr_siz: u8,
    pub yr_siz: u8,
}

/// One resolution level's precinct size (powers of two).
#[repr(C)]
pub struct MercuryPrecinct {
    pub width: u32,
    pub height: u32,
}

/// Quantization parameters (QCD or one QCC override).
#[repr(C)]
pub struct MercuryQuant {
    pub guard_bits: u8,
    /// 0 = reversible, 1 = derived, 2 = expounded.
    pub style: u8,
    /// Reversible: one ranging exponent per band (else NULL/0).
    pub ranges: *const u8,
    pub num_ranges: u32,
    /// Irreversible: one step size per band (else NULL/0).
    pub steps: *const f32,
    pub num_steps: u32,
}

/// A per-component quantization override (QCC).
#[repr(C)]
pub struct MercuryQccOverride {
    pub comp: u32,
    pub quant: MercuryQuant,
}

/// A per-component coding style override (COC): everything T.800 A.6.2 lets a
/// component take from the COD default.
#[repr(C)]
pub struct MercuryCocOverride {
    pub comp: u32,
    pub num_levels: u8,
    pub block_width: u32,
    pub block_height: u32,
    pub modes: u32,
    pub reversible: bool,
    /// NULL/0 = default 2^15 x 2^15 precincts.
    pub precincts: *const MercuryPrecinct,
    pub num_precincts: u32,
}

/// One POC progression volume (T.800 A.6.6): layers `[0, lay_e)`, resolutions
/// `[res_s, res_e)`, components `[comp_s, comp_e)`, every precinct, walked in
/// `order`. Volumes are concatenated; a packet an earlier volume already
/// emitted is skipped.
#[repr(C)]
pub struct MercuryProgressionVolume {
    pub res_s: u8,
    pub comp_s: u16,
    pub lay_e: u16,
    pub res_e: u8,
    pub comp_e: u16,
    /// 0=LRCP 1=RLCP 2=RPCL 3=PCRL 4=CPRL.
    pub order: u8,
}

#[repr(C)]
pub struct MercurySotWalk {
    pub next_sot: u64,
    pub trust_tnsot: bool,
    pub reached_end: bool,
}

#[repr(C)]
pub struct MercurySotChainTiles {
    pub needed: *const u8,
    pub num_tiles: u32,
    pub resume: *const MercurySotWalk,
    pub parts_seen: *const u8,
}

/// One tile-part's position, from the host's parsed TLM markers.
#[repr(C)]
pub struct MercuryTlmEntry {
    /// Absolute file offset of the tile-part's SOT marker.
    pub offset: u64,
    /// Tile-part length (Psot).
    pub length: u64,
    pub tile: u16,
}

/// The full main header. Field order matches `MercuryMainHeader` in
/// include/mercury_capi.h exactly.
#[repr(C)]
pub struct MercuryMainHeader {
    // SIZ
    pub x_siz: u32,
    pub y_siz: u32,
    pub x_o_siz: u32,
    pub y_o_siz: u32,
    pub xt_siz: u32,
    pub yt_siz: u32,
    pub xt_o_siz: u32,
    pub yt_o_siz: u32,
    pub comps: *const MercurySizComp,
    pub num_comps: u32,
    // COD
    pub order: u8,
    pub num_layers: u16,
    pub use_ycc: bool,
    pub num_levels: u8,
    pub block_width: u32,
    pub block_height: u32,
    pub modes: u32,
    pub reversible: bool,
    pub use_sop: bool,
    pub use_eph: bool,
    pub precincts: *const MercuryPrecinct,
    pub num_precincts: u32,
    // Quantization
    pub qcd: MercuryQuant,
    pub qcc: *const MercuryQccOverride,
    pub num_qcc: u32,
    /// Per-component coding style overrides (COC); the COD fields above are
    /// the default for every component a COC does not name.
    pub coc: *const MercuryCocOverride,
    pub num_coc: u32,
    /// Main-header POC volume list, in order; NULL/0 means the COD order
    /// covers the whole tile.
    pub poc: *const MercuryProgressionVolume,
    pub num_poc: u32,
    // Codestream layout in the file the read_at/fd addresses.
    /// Absolute file offset of the SOC marker.
    pub codestream_off: u64,
    /// Codestream length from `codestream_off`; 0 means it runs to the end of
    /// the file. A tile-part with Psot=0 ends here, minus a trailing EOC.
    pub codestream_len: u64,
    /// Absolute file offset of the first SOT marker.
    pub first_sot_off: u64,
    /// Tile-part table from the host's parsed TLM markers, per tile in
    /// tile-part order; NULL/0 when the stream has no trusted TLM. Lets the
    /// plan read only the tiles it decodes instead of scanning the SOT chain.
    pub tlm: *const MercuryTlmEntry,
    pub num_tlm: u32,
}

/// Convert a `MercuryQuant` into mercury's owned `QcdParams`.
unsafe fn quant_from_host(q: &MercuryQuant) -> Result<QcdParams, &'static str> {
    let style = match q.style {
        0 => QuantStyle::Reversible,
        1 => QuantStyle::Derived,
        2 => QuantStyle::Expounded,
        _ => return Err("invalid quantization style"),
    };
    let ranges = if q.ranges.is_null() || q.num_ranges == 0 {
        Vec::new()
    } else {
        unsafe { std::slice::from_raw_parts(q.ranges, q.num_ranges as usize) }.to_vec()
    };
    let steps = if q.steps.is_null() || q.num_steps == 0 {
        Vec::new()
    } else {
        unsafe { std::slice::from_raw_parts(q.steps, q.num_steps as usize) }.to_vec()
    };
    Ok(QcdParams {
        guard_bits: q.guard_bits,
        style,
        ranges,
        steps,
    })
}

/// Copy the host-supplied main header into mercury's owned parameter structs.
/// # Safety
/// `hdr` must be a valid `MercuryMainHeader` whose array pointers each address
/// at least their stated count of elements.
unsafe fn draft_header_in(hdr: *const MercuryMainHeader) -> Result<MainHeaderIn, String> {
    if hdr.is_null() {
        return Err("null main header".into());
    }
    let h = unsafe { &*hdr };
    if h.comps.is_null() || h.num_comps == 0 {
        return Err("main header has no components".into());
    }

    let comps_c = unsafe { std::slice::from_raw_parts(h.comps, h.num_comps as usize) };
    if let Some(c) = comps_c.iter().find(|c| !(1..=16).contains(&c.precision)) {
        return Err(format!(
            "SIZ: precision {} outside 1 to 16 bits",
            c.precision
        ));
    }
    let components = comps_c
        .iter()
        .map(|c| SizComponent {
            precision: c.precision,
            is_signed: c.is_signed,
            xr_siz: c.xr_siz,
            yr_siz: c.yr_siz,
        })
        .collect();
    let siz = SizParams {
        x_siz: h.x_siz,
        y_siz: h.y_siz,
        x_o_siz: h.x_o_siz,
        y_o_siz: h.y_o_siz,
        xt_siz: h.xt_siz,
        yt_siz: h.yt_siz,
        xt_o_siz: h.xt_o_siz,
        yt_o_siz: h.yt_o_siz,
        components,
    };

    let order = ProgressionOrder::from_host(h.order).map_err(|_| "invalid progression order")?;
    let host_precincts = |p: *const MercuryPrecinct, n: u32| -> Vec<PrecinctSize> {
        if p.is_null() || n == 0 {
            Vec::new()
        } else {
            unsafe { std::slice::from_raw_parts(p, n as usize) }
                .iter()
                .map(|p| PrecinctSize {
                    width: p.width,
                    height: p.height,
                })
                .collect()
        }
    };
    let default_style = CompCodingStyle {
        num_levels: h.num_levels,
        block_width: h.block_width,
        block_height: h.block_height,
        modes: CodingModes(h.modes),
        reversible: h.reversible,
        precincts: host_precincts(h.precincts, h.num_precincts),
    };
    default_style.check().map_err(|e| format!("COD: {e}"))?;
    let mut comps = vec![default_style; h.num_comps as usize];
    if !h.coc.is_null() && h.num_coc != 0 {
        let coc_c = unsafe { std::slice::from_raw_parts(h.coc, h.num_coc as usize) };
        for o in coc_c {
            let Some(slot) = comps.get_mut(o.comp as usize) else {
                return Err(format!(
                    "COC override for component {} out of range",
                    o.comp
                ));
            };
            let style = CompCodingStyle {
                num_levels: o.num_levels,
                block_width: o.block_width,
                block_height: o.block_height,
                modes: CodingModes(o.modes),
                reversible: o.reversible,
                precincts: host_precincts(o.precincts, o.num_precincts),
            };
            style
                .check()
                .map_err(|e| format!("COC for component {}: {e}", o.comp))?;
            *slot = style;
        }
    }
    let mut pocs = Vec::new();
    if !h.poc.is_null() && h.num_poc != 0 {
        for v in unsafe { std::slice::from_raw_parts(h.poc, h.num_poc as usize) } {
            pocs.push(ProgressionVolume {
                res_s: v.res_s,
                comp_s: v.comp_s,
                lay_e: v.lay_e,
                res_e: v.res_e,
                comp_e: v.comp_e,
                order: ProgressionOrder::from_host(v.order)
                    .map_err(|_| "invalid POC progression order")?,
            });
        }
    }
    let cod = CodParams {
        order,
        pocs,
        num_layers: h.num_layers,
        use_ycc: h.use_ycc,
        use_sop: h.use_sop,
        use_eph: h.use_eph,
        comps,
    };

    let qcd = unsafe { quant_from_host(&h.qcd) }?;
    let qcc = if h.qcc.is_null() || h.num_qcc == 0 {
        Vec::new()
    } else {
        let qcc_c = unsafe { std::slice::from_raw_parts(h.qcc, h.num_qcc as usize) };
        let mut v = Vec::with_capacity(qcc_c.len());
        for o in qcc_c {
            v.push((o.comp as usize, unsafe { quant_from_host(&o.quant) }?));
        }
        v
    };

    let tlm = if h.tlm.is_null() || h.num_tlm == 0 {
        Vec::new()
    } else {
        unsafe { std::slice::from_raw_parts(h.tlm, h.num_tlm as usize) }
            .iter()
            .map(|e| TlmEntry {
                tile: e.tile,
                offset: e.offset,
                length: e.length,
            })
            .collect()
    };

    Ok(MainHeaderIn {
        siz,
        cod,
        qcd,
        qcc,
        codestream_off: h.codestream_off,
        codestream_len: h.codestream_len,
        first_sot_off: h.first_sot_off,
        tlm,
    })
}

/// Opaque plan handle: the parsed T2 plan plus the byte source to stream from.
pub struct MercuryPlan {
    plan: DecodePlan,
    src: Arc<dyn ReadAt>,
    feed: Option<Box<MercuryFeed>>,
}

pub enum MercuryFeed {
    Streamed {
        feed: PacketFeed,
        bytes: Arc<FilledRuns<Arc<dyn ReadAt>>>,
    },
    Fetched {
        feed: FetchedPacketFeed,
        source: Arc<dyn ReadAt>,
        fetched: Arc<OnceLock<FetchedRuns<Arc<dyn ReadAt>>>>,
    },
}

struct CallbackReader {
    read_at: MercuryReadAtFn,
    ctx: *mut c_void,
    len: u64,
    local_file: bool,
}

// The read_at contract requires concurrent callability; ctx travels with it.
unsafe impl Send for CallbackReader {}
unsafe impl Sync for CallbackReader {}

impl ReadAt for CallbackReader {
    fn draw_at(&self, buf: &mut [u8], off: u64) -> io::Result<()> {
        if (self.read_at)(self.ctx, buf.as_mut_ptr(), off, buf.len() as u64) != 0 {
            Ok(())
        } else {
            Err(io::Error::other("read_at callback failed"))
        }
    }

    fn extent(&self) -> io::Result<u64> {
        Ok(self.len)
    }

    fn is_local_file(&self) -> bool {
        self.local_file
    }
}

fn stamp_err(err_buf: *mut u8, err_cap: usize, msg: &str) {
    if err_buf.is_null() || err_cap == 0 {
        return;
    }
    let n = msg.len().min(err_cap - 1);
    unsafe {
        std::ptr::copy_nonoverlapping(msg.as_ptr(), err_buf, n);
        *err_buf.add(n) = 0;
    }
}

fn tile_changes_int16_headroom(tile: &CodParams, main: &CodParams) -> bool {
    // grok's int16 decision depends only on the main header coding style
    tile.use_ycc != main.use_ycc
        || tile
            .comps
            .iter()
            .zip(&main.comps)
            .any(|(tile_comp, main_comp)| {
                tile_comp.num_levels != main_comp.num_levels
                    || tile_comp.reversible != main_comp.reversible
            })
}

fn assemble_plan(
    hdr: *const MercuryMainHeader,
    params: *const MercuryDecodeParams,
    src: Arc<dyn ReadAt>,
    err_buf: *mut u8,
    err_cap: usize,
) -> *mut MercuryPlan {
    let header = match unsafe { draft_header_in(hdr) } {
        Ok(h) => h,
        Err(e) => {
            stamp_err(err_buf, err_cap, &e);
            return std::ptr::null_mut();
        }
    };
    let (reduce, max_layers, plt, window, slice_blocks, int16_dwt, int16_irreversible) =
        if params.is_null() {
            (0, 0, PltUse::InOrder, None, 0, false, false)
        } else {
            let p = unsafe { &*params };
            let window = (p.win_x1 > p.win_x0 && p.win_y1 > p.win_y0).then_some(Dims {
                x0: p.win_x0,
                y0: p.win_y0,
                x1: p.win_x1,
                y1: p.win_y1,
            });
            let plt = match (p.disable_plt, p.plan_threads) {
                (true, _) => PltUse::Ignore,
                (false, 0 | 1) => PltUse::InOrder,
                (false, threads) => PltUse::Parallel(threads as usize),
            };
            (
                p.reduce,
                p.max_layers,
                plt,
                window,
                p.slice_blocks,
                p.int16_dwt,
                p.int16_irreversible,
            )
        };
    let max_strips = if params.is_null() {
        0
    } else {
        unsafe { (*params).max_strips }
    };
    let fetch_window = !params.is_null() && unsafe { (*params).fetch_window };
    let fetch_threads = if params.is_null() {
        0
    } else {
        unsafe { (*params).fetch_threads }
    };
    let host_threads = if params.is_null() {
        0
    } else {
        unsafe { (*params).host_threads }
    };
    let window_cuts_a_tile = fetch_window
        && window.is_some_and(|window| {
            header.siz.tiles_intersecting(window).any(|t| {
                let rect = header.siz.tile_rect(t);
                intersect(window, rect) != rect
            })
        });
    let stream_packets = !params.is_null() && unsafe { (*params).stream_packets };
    let fetch_in_feed = !params.is_null() && unsafe { (*params).fetch_in_feed };
    let single_tile = header.siz.tiles_across() * header.siz.tiles_down() == 1;
    let reduced_tiles = fetch_window && reduce > 0 && !single_tile;
    let fetches_block_bytes = window_cuts_a_tile || reduced_tiles;
    let plt = match plt {
        PltUse::Ignore => PltUse::Ignore,
        _ if stream_packets && single_tile => PltUse::Streamed,
        PltUse::Parallel(threads) if window_cuts_a_tile && fetch_in_feed && single_tile => {
            PltUse::FetchedFeed {
                threads,
                fetch_threads: fetch_threads as usize,
            }
        }
        PltUse::Parallel(threads) if window_cuts_a_tile || reduced_tiles => {
            PltUse::FetchedParallel {
                threads,
                fetch_threads: fetch_threads as usize,
            }
        }
        PltUse::InOrder if !single_tile && (window_cuts_a_tile || reduced_tiles) => {
            PltUse::FetchedParallel {
                threads: if host_threads == 1 { 0 } else { 1 },
                fetch_threads: fetch_threads as usize,
            }
        }
        plt => plt,
    };
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        draft(
            &*src,
            &header,
            reduce,
            max_layers,
            plt,
            window,
            int16_irreversible,
            fetches_block_bytes,
        )
    }));
    match r {
        Ok(Ok(Drafted {
            mut plan,
            fetched,
            feed,
        })) => {
            if slice_blocks != 0 {
                plan.slice_blocks = slice_blocks;
            }
            if max_strips != 0 {
                plan.max_strips = max_strips;
            }
            plan.int16_dwt = int16_dwt;
            if int16_dwt
                && plan
                    .tiles
                    .iter()
                    .flatten()
                    .any(|tile| tile_changes_int16_headroom(&tile.cod, &plan.cod))
            {
                stamp_err(
                    err_buf,
                    err_cap,
                    "int16 plan: a tile-part COD or COC changes the levels, colour transform or wavelet",
                );
                return std::ptr::null_mut();
            }
            match feed {
                Some(TileFeed::Streamed(feed)) => {
                    let bytes = Arc::new(FilledRuns::over(src, feed.runs()));
                    return Box::into_raw(Box::new(MercuryPlan {
                        plan,
                        src: Arc::new(ConsumedRuns(Arc::clone(&bytes))),
                        feed: Some(Box::new(MercuryFeed::Streamed { feed, bytes })),
                    }));
                }
                Some(TileFeed::Fetched(feed)) => {
                    let fetched = Arc::new(OnceLock::new());
                    return Box::into_raw(Box::new(MercuryPlan {
                        plan,
                        src: Arc::new(LateFetchedRuns {
                            fetched: Arc::clone(&fetched),
                            source: Arc::clone(&src),
                        }),
                        feed: Some(Box::new(MercuryFeed::Fetched {
                            feed,
                            source: src,
                            fetched,
                        })),
                    }));
                }
                None => {}
            }
            if !fetches_block_bytes {
                return Box::into_raw(Box::new(MercuryPlan {
                    plan,
                    src,
                    feed: None,
                }));
            }
            let fetched = fetch_missing_runs(
                &*src,
                plan.coded_runs(FETCH_GAP_BYTES),
                fetched,
                fetch_threads as usize,
            );
            match fetched {
                Ok(fetched) => Box::into_raw(Box::new(MercuryPlan {
                    plan,
                    src: Arc::new(FetchedRuns::over(src, fetched)),
                    feed: None,
                })),
                Err(e) => {
                    stamp_err(err_buf, err_cap, &format!("window read: {e}"));
                    std::ptr::null_mut()
                }
            }
        }
        Ok(Err(e)) => {
            stamp_err(err_buf, err_cap, &format!("{e:?}"));
            std::ptr::null_mut()
        }
        Err(_) => {
            stamp_err(err_buf, err_cap, "panic in draft");
            std::ptr::null_mut()
        }
    }
}

/// Per-decode options; a null pointer selects the defaults.
#[repr(C)]
pub struct MercuryDecodeParams {
    /// Resolutions to skip from the top; 0 decodes full resolution. At least
    /// one decomposition level must remain, so `reduce <= num_levels - 1`.
    pub reduce: u8,
    /// Decode only the first `max_layers` quality layers; 0 decodes all of
    /// them, as does any value at or above `num_layers`.
    pub max_layers: u16,
    /// Nonzero ignores PLT markers (host saw a PLM, or the app opted out).
    pub disable_plt: bool,
    /// Decode window in canvas coordinates (unreduced, clipped to the image);
    /// all-zero (or empty) decodes the whole image. Tiles, precincts, and
    /// synthesis rows the window never needs are skipped.
    pub win_x0: u32,
    pub win_y0: u32,
    pub win_x1: u32,
    pub win_y1: u32,
    pub slice_blocks: u32,
    pub int16_dwt: bool,
    pub int16_irreversible: bool,
    pub max_strips: u32,
    pub fetch_window: bool,
    /// Threads that parse packet headers when PLT markers give every packet's
    /// start; 0 and 1 parse on the calling thread.
    pub plan_threads: u32,
    pub fetch_threads: u32,
    pub host_threads: u32,
    pub stream_packets: bool,
    pub fetch_in_feed: bool,
}

/// Build a decode plan for the main header `hdr` (parsed by the host),
/// reading packet data through `read_at` (`len` = total stream bytes).
/// Returns null if the stream is rejected (reason in `err_buf`,
/// NUL-terminated, if provided) — the host should fall back.
#[unsafe(no_mangle)]
pub extern "C" fn mercury_warp_loom(
    hdr: *const MercuryMainHeader,
    params: *const MercuryDecodeParams,
    read_at: Option<MercuryReadAtFn>,
    ctx: *mut c_void,
    len: u64,
    local_file: bool,
    err_buf: *mut u8,
    err_cap: usize,
) -> *mut MercuryPlan {
    let Some(read_at) = read_at else {
        stamp_err(err_buf, err_cap, "null read_at");
        return std::ptr::null_mut();
    };
    assemble_plan(
        hdr,
        params,
        Arc::new(CallbackReader {
            read_at,
            ctx,
            len,
            local_file,
        }),
        err_buf,
        err_cap,
    )
}

/// [`mercury_warp_loom`] over a POSIX file descriptor (duplicated internally;
/// the caller keeps ownership of `fd`). Reads use pread — the fd's file
/// offset is never touched. Unix only; Windows hosts use the callback entry.
#[cfg(unix)]
#[unsafe(no_mangle)]
pub extern "C" fn mercury_warp_loom_fd(
    hdr: *const MercuryMainHeader,
    params: *const MercuryDecodeParams,
    fd: i32,
    err_buf: *mut u8,
    err_cap: usize,
) -> *mut MercuryPlan {
    let owned = unsafe { std::os::fd::BorrowedFd::borrow_raw(fd) }.try_clone_to_owned();
    match owned {
        Ok(o) => assemble_plan(
            hdr,
            params,
            Arc::new(std::fs::File::from(o)),
            err_buf,
            err_cap,
        ),
        Err(e) => {
            stamp_err(err_buf, err_cap, &format!("dup fd: {e}"));
            std::ptr::null_mut()
        }
    }
}

pub struct MercurySotChain {
    cursor: SotChainCursor,
    src: Arc<dyn ReadAt>,
}

#[repr(C)]
pub struct MercuryChartedPart {
    pub part: MercuryTlmEntry,
    pub tile_part: u8,
    pub num_tile_parts: u8,
    pub completes_tile: bool,
}

fn open_sot_chain(
    hdr: *const MercuryMainHeader,
    src: Arc<dyn ReadAt>,
    tiles: *const MercurySotChainTiles,
    err_buf: *mut u8,
    err_cap: usize,
) -> *mut MercurySotChain {
    let Some(tiles) = (unsafe { tiles.as_ref() }) else {
        stamp_err(err_buf, err_cap, "null tiles");
        return std::ptr::null_mut();
    };
    let header = match unsafe { draft_header_in(hdr) } {
        Ok(h) => h,
        Err(e) => {
            stamp_err(err_buf, err_cap, &e);
            return std::ptr::null_mut();
        }
    };
    let num_tiles = (header.siz.tiles_across() * header.siz.tiles_down()) as usize;
    if tiles.needed.is_null() || tiles.num_tiles as usize != num_tiles {
        stamp_err(err_buf, err_cap, "needed tiles do not match the tile grid");
        return std::ptr::null_mut();
    }
    let needed: Vec<bool> = unsafe { std::slice::from_raw_parts(tiles.needed, num_tiles) }
        .iter()
        .map(|&n| n != 0)
        .collect();
    let cursor = match unsafe { tiles.resume.as_ref() } {
        None => SotChainCursor::start(&*src, &header, needed),
        Some(resume) => {
            if tiles.parts_seen.is_null() {
                stamp_err(err_buf, err_cap, "SOT walk resume without part counts");
                return std::ptr::null_mut();
            }
            let parts_seen = unsafe { std::slice::from_raw_parts(tiles.parts_seen, num_tiles) };
            let walk = SotWalk {
                next_sot: resume.next_sot,
                trust_tnsot: resume.trust_tnsot,
                reached_end: resume.reached_end,
            };
            SotChainCursor::resume(&*src, &header, needed, &walk, parts_seen.to_vec())
        }
    };
    match cursor {
        Ok(cursor) => Box::into_raw(Box::new(MercurySotChain { cursor, src })),
        Err(e) => {
            stamp_err(err_buf, err_cap, &format!("{e:?}"));
            std::ptr::null_mut()
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn mercury_sot_chain_open(
    hdr: *const MercuryMainHeader,
    read_at: Option<MercuryReadAtFn>,
    ctx: *mut c_void,
    len: u64,
    local_file: bool,
    tiles: *const MercurySotChainTiles,
    err_buf: *mut u8,
    err_cap: usize,
) -> *mut MercurySotChain {
    let Some(read_at) = read_at else {
        stamp_err(err_buf, err_cap, "null read_at");
        return std::ptr::null_mut();
    };
    open_sot_chain(
        hdr,
        Arc::new(CallbackReader {
            read_at,
            ctx,
            len,
            local_file,
        }),
        tiles,
        err_buf,
        err_cap,
    )
}

#[cfg(unix)]
#[unsafe(no_mangle)]
pub extern "C" fn mercury_sot_chain_open_fd(
    hdr: *const MercuryMainHeader,
    fd: i32,
    tiles: *const MercurySotChainTiles,
    err_buf: *mut u8,
    err_cap: usize,
) -> *mut MercurySotChain {
    match unsafe { std::os::fd::BorrowedFd::borrow_raw(fd) }.try_clone_to_owned() {
        Ok(owned) => open_sot_chain(
            hdr,
            Arc::new(std::fs::File::from(owned)),
            tiles,
            err_buf,
            err_cap,
        ),
        Err(e) => {
            stamp_err(err_buf, err_cap, &format!("dup fd: {e}"));
            std::ptr::null_mut()
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn mercury_sot_chain_walk(
    chain: *const MercurySotChain,
    walk: *mut MercurySotWalk,
) -> i32 {
    let (Some(chain), Some(walk)) = (unsafe { chain.as_ref() }, unsafe { walk.as_mut() }) else {
        return MERCURY_EBADARG;
    };
    let state = chain.cursor.walk();
    *walk = MercurySotWalk {
        next_sot: state.next_sot,
        trust_tnsot: state.trust_tnsot,
        reached_end: state.reached_end,
    };
    MERCURY_OK
}

#[unsafe(no_mangle)]
pub extern "C" fn mercury_sot_chain_reads_slow(chain: *const MercurySotChain) -> bool {
    let chain =
        unsafe { chain.as_ref() }.expect("mercury_sot_chain_reads_slow needs an open chain");
    chain.cursor.reads_slow()
}

/// # Safety
/// `chain` must come from `mercury_sot_chain_open{,_fd}`, `charted` and `ended` must be writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_sot_chain_next(
    chain: *mut MercurySotChain,
    charted: *mut MercuryChartedPart,
    ended: *mut bool,
    err_buf: *mut u8,
    err_cap: usize,
) -> i32 {
    let (Some(chain), Some(charted), Some(ended)) = (
        unsafe { chain.as_mut() },
        unsafe { charted.as_mut() },
        unsafe { ended.as_mut() },
    ) else {
        return MERCURY_EBADARG;
    };
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        chain.cursor.next_part(&*chain.src)
    }));
    match r {
        Ok(Ok(Some(part))) => {
            *charted = MercuryChartedPart {
                part: MercuryTlmEntry {
                    offset: part.part.offset,
                    length: part.part.length,
                    tile: part.part.tile,
                },
                tile_part: part.tile_part,
                num_tile_parts: part.num_tile_parts,
                completes_tile: part.completes_tile,
            };
            *ended = false;
            MERCURY_OK
        }
        Ok(Ok(None)) => {
            *ended = true;
            MERCURY_OK
        }
        Ok(Err(e)) => {
            stamp_err(err_buf, err_cap, &format!("{e:?}"));
            MERCURY_EDECODE
        }
        Err(_) => {
            stamp_err(err_buf, err_cap, "panic in mercury_sot_chain_next");
            MERCURY_EPANIC
        }
    }
}

/// # Safety
/// `chain` must come from `mercury_sot_chain_open{,_fd}` and not be used again.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_sot_chain_close(chain: *mut MercurySotChain) {
    if chain.is_null() {
        return;
    }
    drop(unsafe { Box::from_raw(chain) });
}

#[repr(C)]
pub struct MercuryImageInfo {
    pub width: u32,
    pub height: u32,
    pub num_comps: u32,
    /// 1 = 5/3 reversible, 0 = 9/7 irreversible.
    pub reversible: bool,
}

/// # Safety
/// `plan` must come from `mercury_warp_loom` and `out` must be writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_loom_info(
    plan: *const MercuryPlan,
    out: *mut MercuryImageInfo,
) -> i32 {
    if plan.is_null() || out.is_null() {
        return MERCURY_EBADARG;
    }
    let p = unsafe { &*plan };
    unsafe {
        *out = MercuryImageInfo {
            width: p.plan.width,
            height: p.plan.height,
            num_comps: p.plan.siz.comp_count() as u32,
            reversible: p.plan.cod.comps[0].reversible,
        };
    }
    MERCURY_OK
}

/// Per-component output facts: precision, signedness, and the component's own
/// reduced output dimensions (subsampled components are smaller than the
/// image-level `MercuryImageInfo` dims). Any out pointer may be null.
///
/// # Safety
/// `plan` must come from `mercury_warp_loom`, non-null out pointers must be writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_loom_comp_info(
    plan: *const MercuryPlan,
    comp: u32,
    prec: *mut u32,
    is_signed: *mut i32,
    width: *mut u32,
    height: *mut u32,
) -> i32 {
    if plan.is_null() {
        return MERCURY_EBADARG;
    }
    let p = unsafe { &*plan };
    let Some(c) = p.plan.siz.components.get(comp as usize) else {
        return MERCURY_EBADARG;
    };
    let dims = p.plan.comp_dims[comp as usize];
    if !prec.is_null() {
        unsafe { *prec = c.precision as u32 };
    }
    if !is_signed.is_null() {
        unsafe { *is_signed = c.is_signed as i32 };
    }
    if !width.is_null() {
        unsafe { *width = dims.width() };
    }
    if !height.is_null() {
        unsafe { *height = dims.height() };
    }
    MERCURY_OK
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_loom_take_feed(plan: *mut MercuryPlan) -> *mut MercuryFeed {
    match unsafe { plan.as_mut() }.and_then(|plan| plan.feed.take()) {
        Some(feed) => Box::into_raw(feed),
        None => std::ptr::null_mut(),
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_feed_run(feed: *mut MercuryFeed) {
    if feed.is_null() {
        return;
    }
    let feed = *unsafe { Box::from_raw(feed) };
    // panics must not unwind across the C boundary
    let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| match feed {
        MercuryFeed::Streamed { feed, bytes } => feed.run(&*bytes),
        MercuryFeed::Fetched {
            feed,
            source,
            fetched,
        } => feed.run(source, &fetched),
    }));
}

/// Free a plan that will not be decoded. (`mercury_weave` consumes and
/// frees its plan itself.)
///
/// # Safety
/// `plan` must come from `mercury_warp_loom` and not be used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_unwarp_loom(plan: *mut MercuryPlan) {
    if !plan.is_null() {
        drop(unsafe { Box::from_raw(plan) });
    }
}

/// The substitute T1 for [`extern_t1_weave`] — process-global; set by
/// `mercury_weave` before the graph runs.
static EXTERN_T1: AtomicUsize = AtomicUsize::new(0);

unsafe fn extern_t1_weave(blk: &MercuryStripeBlockInfo) -> Option<*const i32> {
    let f: MercuryT1Fn = unsafe { std::mem::transmute(EXTERN_T1.load(Ordering::Relaxed)) };
    let samples = f(
        blk.coded_data,
        blk.coded_length,
        blk.num_passes,
        blk.missing_msbs,
        blk.k_max_prime,
        blk.orientation,
        blk.modes,
        blk.num_cols,
        blk.num_rows,
        blk.segment_lengths,
        blk.num_segments,
    );
    (!samples.is_null()).then_some(samples)
}

/// DWT-only benchmark: run a full multi-level inverse synthesis pyramid on
/// synthetic subband rows, single-threaded, bypassing T1 and the weft
/// scheduler. `kind`: 0 = f32 9/7, 1 = i16 5/3, 2 = i32 5/3, 3 = i16 Q13
/// 9/7. Returns best
/// seconds per full pyramid over `iters` runs, negative on bad arguments.
/// Counterpart of the grk_bench_dwt_* hooks in grok's wavelet TUs.
#[unsafe(no_mangle)]
pub extern "C" fn mercury_bench_dwt(
    kind: i32,
    width: i32,
    height: i32,
    levels: i32,
    iters: i32,
) -> f64 {
    use crate::dwt::level_builder::{
        BandDims, LevelSpec, warp_w5x3_prec, warp_w9x7, warp_w9x7_i16,
    };
    use crate::dwt::synthesis::{AlignedVec, PullStatus, RowSource, SamplePrec, Synthesis};
    use std::collections::VecDeque;

    if width < 2 || height < 2 || levels < 1 || iters < 1 {
        return -1.0;
    }
    let dim = |full: i32, shift: i32| (full + (1 << shift) - 1) >> shift;
    let fibre = match kind {
        0 | 2 => 4usize,
        1 | 3 => 2usize,
        _ => return -1.0,
    };

    // per-level geometry, bottom (smallest) first
    let mut specs = Vec::with_capacity(levels as usize);
    for l in 0..levels {
        let bd = |w: i32, h: i32| BandDims { x0: 0, y0: 0, w, h };
        let nw = dim(width, levels - 1 - l);
        let nh = dim(height, levels - 1 - l);
        let lw = dim(width, levels - l);
        let lh = dim(height, levels - l);
        specs.push(LevelSpec {
            node: bd(nw, nh),
            ll: bd(lw, lh),
            hl: bd(nw - lw, lh),
            lh: bd(lw, nh - lh),
        });
    }

    // one prefilled synthetic row per level, reused for every leaf subband row
    let max_row_bytes = (width as usize + 64) * fibre + 128;
    let mut leaf_row = AlignedVec::bare(max_row_bytes);
    for (i, b) in unsafe {
        std::slice::from_raw_parts_mut(leaf_row.as_mut_ptr(), max_row_bytes)
            .iter_mut()
            .enumerate()
    } {
        *b = (i.wrapping_mul(2654435761) >> 3) as u8;
    }

    struct BenchSource {
        leaf: *const u8,
        fibre: usize,
        ll: VecDeque<AlignedVec>,
        free: Vec<AlignedVec>,
        is_level0: bool,
    }
    impl RowSource for BenchSource {
        fn subband_ready(&self, subband_idx: i32) -> bool {
            subband_idx != 0 || self.is_level0 || !self.ll.is_empty()
        }
        unsafe fn pack(&mut self, subband_idx: i32, buf: *mut u8, w: i32) {
            let bytes = w as usize * self.fibre;
            if subband_idx == 0 && !self.is_level0 {
                let row = self.ll.pop_front().unwrap();
                unsafe { std::ptr::copy_nonoverlapping(row.as_ptr(), buf, bytes) };
                self.free.push(row);
            } else {
                unsafe { std::ptr::copy_nonoverlapping(self.leaf, buf, bytes) };
            }
        }
    }

    let mut best = f64::MAX;
    for _ in 0..iters {
        // fresh engines per run: they are single-pass state machines
        let engines: Result<Vec<Synthesis>, _> = specs
            .iter()
            .map(|s| match kind {
                0 => warp_w9x7(s),
                1 => warp_w5x3_prec(s, SamplePrec::I16),
                3 => warp_w9x7_i16(s),
                _ => warp_w5x3_prec(s, SamplePrec::I32),
            })
            .collect();
        let Ok(mut engines) = engines else {
            return -1.0;
        };
        let row_bytes: Vec<usize> = engines.iter().map(|e| e.hem_row_bytes()).collect();
        let mut sources: Vec<BenchSource> = (0..levels as usize)
            .map(|l| BenchSource {
                leaf: leaf_row.as_ptr(),
                fibre,
                ll: VecDeque::new(),
                free: Vec::new(),
                is_level0: l == 0,
            })
            .collect();
        let top = levels as usize - 1;
        let mut out = AlignedVec::bare(row_bytes[top]);
        let mut rows_out = 0i32;
        let start = std::time::Instant::now();
        while rows_out < specs[top].node.h {
            let mut l = top;
            loop {
                let status = if l == top {
                    unsafe { engines[l].try_draw(out.as_mut_ptr(), &mut sources[l]) }
                } else {
                    let mut row = sources[l + 1]
                        .free
                        .pop()
                        .unwrap_or_else(|| AlignedVec::bare(row_bytes[l]));
                    let status = unsafe { engines[l].try_draw(row.as_mut_ptr(), &mut sources[l]) };
                    if status == PullStatus::Row {
                        sources[l + 1].ll.push_back(row);
                    } else {
                        sources[l + 1].free.push(row);
                    }
                    status
                };
                match status {
                    PullStatus::Row => {
                        if l == top {
                            rows_out += 1;
                            break;
                        }
                        l += 1;
                    }
                    PullStatus::Stalled => {
                        debug_assert!(l > 0, "level 0 must never stall");
                        l -= 1;
                    }
                }
            }
        }
        best = best.min(start.elapsed().as_secs_f64());
    }
    best
}

const I16_SIGNED_PRECISION_BITS: u32 = 16;
const I16_UNSIGNED_PRECISION_BITS: u32 = 15;
const U16_PRECISION_BITS: u32 = 16;

trait OutputSample: Copy + Default + Send + 'static {
    fn from_i32(value: i32) -> Self;
    fn supports(precision: u32, signed: bool) -> bool;
}

impl OutputSample for i32 {
    fn from_i32(value: i32) -> Self {
        value
    }

    fn supports(_precision: u32, _signed: bool) -> bool {
        true
    }
}

impl OutputSample for u16 {
    fn from_i32(value: i32) -> Self {
        value as u16
    }

    fn supports(precision: u32, signed: bool) -> bool {
        !signed && precision <= U16_PRECISION_BITS
    }
}

impl OutputSample for i16 {
    fn from_i32(value: i32) -> Self {
        value as i16
    }

    fn supports(precision: u32, signed: bool) -> bool {
        precision
            <= if signed {
                I16_SIGNED_PRECISION_BITS
            } else {
                I16_UNSIGNED_PRECISION_BITS
            }
    }
}

/// Convert one component's row to absolute samples (see module doc).
fn dye_row<T: OutputSample>(row: CompRow<'_>, prec: u32, signed: bool, out: &mut [T]) {
    #[cfg(target_arch = "x86_64")]
    if std::arch::is_x86_feature_detected!("avx2") {
        // SAFETY: the cpu has avx2
        return unsafe { dye_row_avx2(row, prec, signed, out) };
    }
    dye_row_any_cpu(row, prec, signed, out);
}

// x86-64 without sse4.1 turns round_ties_even into a call to rintf
#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "avx2")]
unsafe fn dye_row_avx2<T: OutputSample>(row: CompRow<'_>, prec: u32, signed: bool, out: &mut [T]) {
    dye_row_any_cpu(row, prec, signed, out);
}

#[inline(always)]
fn dye_row_any_cpu<T: OutputSample>(row: CompRow<'_>, prec: u32, signed: bool, out: &mut [T]) {
    let dc = 1i32 << (prec - 1);
    let mx = (1i64 << prec) as i32 - 1;
    match row {
        CompRow::I16(r) => {
            if signed {
                for (o, &v) in out.iter_mut().zip(r) {
                    *o = T::from_i32((v as i32).clamp(-dc, mx - dc));
                }
            } else {
                for (o, &v) in out.iter_mut().zip(r) {
                    *o = T::from_i32((v as i32 + dc).clamp(0, mx));
                }
            }
        }
        CompRow::I32(r) => {
            if signed {
                for (o, &v) in out.iter_mut().zip(r) {
                    *o = T::from_i32(v.clamp(-dc, mx - dc));
                }
            } else {
                for (o, &v) in out.iter_mut().zip(r) {
                    *o = T::from_i32((v + dc).clamp(0, mx));
                }
            }
        }
        CompRow::F32(r) => {
            // normalized floats: sample / 2^prec, signed around 0.
            // round_ties_even matches the classic pipeline's NearestInt.
            let sc = (1i64 << prec) as f32;
            let (low, high) = (-dc as f32, (mx - dc) as f32);
            let offset = if signed { 0 } else { dc };
            for (o, &s) in out.iter_mut().zip(r) {
                // rust's saturating `as i32` compiles to one scalar compare per sample
                let clamped = (s * sc).round_ties_even().clamp(low, high);
                // SAFETY: decoded samples are finite and clamped is within the i32 range
                *o = T::from_i32(unsafe { clamped.to_int_unchecked::<i32>() } + offset);
            }
        }
        CompRow::Q13(r) => {
            // Q13 fixed point: shift the fractional bits back out with ties
            // to even, like the classic int16 sink.
            let shift = crate::dwt::fixed97::Q13_FRACTION_BITS.saturating_sub(prec);
            if signed {
                for (o, &v) in out.iter_mut().zip(r) {
                    *o = T::from_i32(
                        (crate::dwt::fixed97::rshift_even(v, shift) as i32).clamp(-dc, mx - dc),
                    );
                }
            } else {
                for (o, &v) in out.iter_mut().zip(r) {
                    *o = T::from_i32(
                        (crate::dwt::fixed97::rshift_even(v, shift) as i32 + dc).clamp(0, mx),
                    );
                }
            }
        }
    }
}

fn dye_comp_row<T: OutputSample>(
    rows: &Rows<'_>,
    ci: usize,
    prec: u32,
    signed: bool,
    out: &mut [T],
) {
    dye_row(rows.comp(ci), prec, signed, out);
}

struct SendPtr(*mut c_void);
unsafe impl Send for SendPtr {}
unsafe impl Sync for SendPtr {}

type JointRowFn<T> =
    extern "C" fn(ctx: *mut c_void, row: u32, comps: *const *const T, num_comps: u32, width: u64);
type CompRowFnOf<T> =
    extern "C" fn(ctx: *mut c_void, comp: u32, row: u32, samples: *const T, width: u64);
type TakeJointRowFn<T> = extern "C" fn(
    ctx: *mut c_void,
    row: u32,
    comps: *const *const T,
    num_comps: u32,
    width: u64,
) -> bool;
type TakeCompRowFn<T> =
    extern "C" fn(ctx: *mut c_void, comp: u32, row: u32, samples: *const T, width: u64) -> bool;

fn take_plan(
    plan: *mut MercuryPlan,
    t1: Option<MercuryT1Fn>,
) -> Result<(MercuryPlan, BlockCoder), i32> {
    if plan.is_null() {
        return Err(MERCURY_EBADARG);
    }
    let handle = unsafe { Box::from_raw(plan) };
    match t1 {
        Some(f) => {
            EXTERN_T1.store(f as usize, Ordering::Relaxed);
            Ok((*handle, extern_t1_weave))
        }
        // mercury ships no tier-1 decoder; the host must supply one.
        None => Err(MERCURY_EBADARG),
    }
}

fn worker_count(threads: u32) -> usize {
    if threads == 0 {
        std::thread::available_parallelism().map_or(1, |n| n.get())
    } else {
        threads as usize
    }
}

fn joint_row_sink<T: OutputSample>(
    plan: &DecodePlan,
    row_fn: impl Fn(*mut c_void, u32, *const *const T, u32, u64) -> bool + Send + 'static,
    row_ctx: *mut c_void,
) -> Result<(RowSink, u64), i32> {
    if !plan
        .siz
        .components
        .iter()
        .all(|component| T::supports(component.precision as u32, component.is_signed))
    {
        return Err(MERCURY_EBADARG);
    }
    // one row carrying every component only describes an image whose
    // components share a rectangle
    if !uniform_subsampling(&plan.siz) {
        return Err(MERCURY_EBADARG);
    }
    let height = plan.comp_dims[0].height() as u64;
    let width = plan.comp_dims[0].width() as usize;
    let comps: Vec<(u32, bool)> = plan
        .siz
        .components
        .iter()
        .map(|c| (c.precision as u32, c.is_signed))
        .collect();

    let mut scratch: Vec<Vec<T>> = comps.iter().map(|_| vec![T::default(); width]).collect();
    // Row pointers stored as usize so the closure stays Send; rebuilt (and
    // only read) inside each serial sink call.
    let mut ptrs: Vec<usize> = vec![0; comps.len()];
    let ctx = SendPtr(row_ctx);
    let mut row_no: u32 = 0;
    let nc = comps.len() as u32;
    let sink = Box::new(move |_row: u32, rows: Rows<'_>| {
        let ctx = &ctx;
        for (ci, &(prec, signed)) in comps.iter().enumerate() {
            dye_comp_row(&rows, ci, prec, signed, &mut scratch[ci]);
            ptrs[ci] = scratch[ci].as_ptr() as usize;
        }
        let took = row_fn(
            ctx.0,
            row_no,
            ptrs.as_ptr().cast::<*const T>(),
            nc,
            width as u64,
        );
        if took {
            row_no += 1;
        }
        took
    });
    Ok((sink, height))
}

fn comp_row_sink<T: OutputSample>(
    plan: &DecodePlan,
    row_fn: impl Fn(*mut c_void, u32, u32, *const T, u64) -> bool + Send + 'static,
    row_ctx: *mut c_void,
) -> Result<(CompRowSink, Vec<u64>), i32> {
    if !plan
        .siz
        .components
        .iter()
        .all(|component| T::supports(component.precision as u32, component.is_signed))
    {
        return Err(MERCURY_EBADARG);
    }
    let heights: Vec<u64> = plan.comp_dims.iter().map(|d| d.height() as u64).collect();
    let comps: Vec<(u32, bool, usize)> = plan
        .siz
        .components
        .iter()
        .zip(&plan.comp_dims)
        .map(|(c, d)| (c.precision as u32, c.is_signed, d.width() as usize))
        .collect();

    let mut scratch: Vec<Vec<T>> = comps
        .iter()
        .map(|&(_, _, width)| vec![T::default(); width])
        .collect();
    let ctx = SendPtr(row_ctx);
    let mut rows_out: Vec<u32> = vec![0; comps.len()];
    let sink = Box::new(move |ci: usize, _row: u32, row: CompRow<'_>| {
        let ctx = &ctx;
        let (prec, signed, width) = comps[ci];
        dye_row(row, prec, signed, &mut scratch[ci]);
        let took = row_fn(
            ctx.0,
            ci as u32,
            rows_out[ci],
            scratch[ci].as_ptr(),
            width as u64,
        );
        if took {
            rows_out[ci] += 1;
        }
        took
    });
    Ok((sink, heights))
}

fn weave_rows<T: OutputSample>(
    plan: *mut MercuryPlan,
    t1: Option<MercuryT1Fn>,
    row_fn: Option<JointRowFn<T>>,
    row_ctx: *mut c_void,
    threads: u32,
) -> i32 {
    let (MercuryPlan { plan, src, .. }, coder) = match take_plan(plan, t1) {
        Ok(taken) => taken,
        Err(rc) => return rc,
    };
    let Some(row_fn) = row_fn else {
        return MERCURY_EBADARG;
    };
    let deliver = move |ctx, row, comps, num_comps, width| {
        row_fn(ctx, row, comps, num_comps, width);
        true
    };
    let (sink, height) = match joint_row_sink(&plan, deliver, row_ctx) {
        Ok(sink) => sink,
        Err(rc) => return rc,
    };
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        weave_with_coder(src, plan, worker_count(threads), sink, coder)
    }));
    match r {
        Ok(Ok(emitted)) if emitted == height => MERCURY_OK,
        Ok(Ok(_)) | Ok(Err(_)) => MERCURY_EDECODE,
        Err(_) => MERCURY_EPANIC,
    }
}

#[repr(C)]
pub struct MercurySegmentSink {
    pub row_open: Option<MercuryRowOpenFn>,
    pub row_close: Option<MercuryRowCloseFn>,
    pub rows_done: Option<MercuryRowsDoneFn>,
    pub row_ctx: *mut c_void,
}

fn weave_segments<T: OutputSample>(
    plan: *mut MercuryPlan,
    t1: Option<MercuryT1Fn>,
    segments: &MercurySegmentSink,
    threads: u32,
) -> i32 {
    let (MercuryPlan { plan, src, .. }, coder) = match take_plan(plan, t1) {
        Ok(taken) => taken,
        Err(rc) => return rc,
    };
    let (Some(open), Some(close), Some(rows_done)) =
        (segments.row_open, segments.row_close, segments.rows_done)
    else {
        return MERCURY_EBADARG;
    };
    let (sink, height) =
        match segment_row_sink::<T>(&plan, open, close, rows_done, segments.row_ctx) {
            Ok(sink) => sink,
            Err(rc) => return rc,
        };
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        weave_segments_with_coder(src, plan, worker_count(threads), sink, coder)
    }));
    match result {
        Ok(Ok(emitted)) if emitted == height => MERCURY_OK,
        Ok(Ok(_)) | Ok(Err(_)) => MERCURY_EDECODE,
        Err(_) => MERCURY_EPANIC,
    }
}

/// # Safety
/// `segments` must point to a filled `MercurySegmentSink`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_weave_segments(
    plan: *mut MercuryPlan,
    t1: Option<MercuryT1Fn>,
    samples: u32,
    segments: *const MercurySegmentSink,
    threads: u32,
) -> i32 {
    let Some(segments) = (unsafe { segments.as_ref() }) else {
        if !plan.is_null() {
            drop(unsafe { Box::from_raw(plan) });
        }
        return MERCURY_EBADARG;
    };
    match samples {
        MERCURY_ROWS_I32 => weave_segments::<i32>(plan, t1, segments, threads),
        MERCURY_ROWS_I16 => weave_segments::<i16>(plan, t1, segments, threads),
        MERCURY_ROWS_U16 => weave_segments::<u16>(plan, t1, segments, threads),
        _ => {
            if !plan.is_null() {
                drop(unsafe { Box::from_raw(plan) });
            }
            MERCURY_EBADARG
        }
    }
}

/// Decode `plan` to completion, streaming one component row at a time.
/// Consumes and frees `plan` even on failure.
fn weave_comp_rows<T: OutputSample>(
    plan: *mut MercuryPlan,
    t1: Option<MercuryT1Fn>,
    row_fn: Option<CompRowFnOf<T>>,
    row_ctx: *mut c_void,
    threads: u32,
) -> i32 {
    let (MercuryPlan { plan, src, .. }, coder) = match take_plan(plan, t1) {
        Ok(taken) => taken,
        Err(rc) => return rc,
    };
    let Some(row_fn) = row_fn else {
        return MERCURY_EBADARG;
    };
    let deliver = move |ctx, comp, row, samples, width| {
        row_fn(ctx, comp, row, samples, width);
        true
    };
    let (sink, heights) = match comp_row_sink(&plan, deliver, row_ctx) {
        Ok(sink) => sink,
        Err(rc) => return rc,
    };
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        weave_comps_with_coder(src, plan, worker_count(threads), sink, coder)
    }));
    match r {
        Ok(Ok(emitted)) if emitted == heights => MERCURY_OK,
        Ok(Ok(_)) | Ok(Err(_)) => MERCURY_EDECODE,
        Err(_) => MERCURY_EPANIC,
    }
}

pub const MERCURY_ROWS_I32: u32 = 0;
pub const MERCURY_ROWS_I16: u32 = 1;
pub const MERCURY_ROWS_U16: u32 = 2;

pub type MercuryWeaveDoneFn = extern "C" fn(ctx: *mut c_void, rc: i32);
pub type MercuryRowOpenFn = extern "C" fn(
    ctx: *mut c_void,
    row: u32,
    width: u64,
    comps: *mut *mut c_void,
    num_comps: u32,
) -> *mut c_void;
pub type MercuryRowCloseFn = extern "C" fn(ctx: *mut c_void, row_handle: *mut c_void);
pub type MercuryRowsDoneFn = extern "C" fn(ctx: *mut c_void, rows: u32);

#[repr(C)]
pub struct MercuryHostedWeave {
    pub t1: Option<MercuryT1Fn>,
    pub samples: u32,
    pub per_component: bool,
    pub row_fn: *const c_void,
    pub row_open: Option<MercuryRowOpenFn>,
    pub row_close: Option<MercuryRowCloseFn>,
    pub rows_done: Option<MercuryRowsDoneFn>,
    pub row_ctx: *mut c_void,
    pub submit: Option<HostSubmitFn>,
    pub submit_ctx: *mut c_void,
    pub done: Option<MercuryWeaveDoneFn>,
    pub done_ctx: *mut c_void,
}

fn hosted_done(weave: &MercuryHostedWeave, expected: Vec<u64>) -> Option<WovenFn> {
    let done = weave.done?;
    let done_ctx = SendPtr(weave.done_ctx);
    Some(Box::new(move |result| {
        let done_ctx = &done_ctx;
        let rc = match result {
            Ok(rows) if rows == expected => MERCURY_OK,
            _ => MERCURY_EDECODE,
        };
        done(done_ctx.0, rc);
    }))
}

fn segment_row_sink<T: OutputSample>(
    plan: &DecodePlan,
    open: MercuryRowOpenFn,
    close: MercuryRowCloseFn,
    rows_done: MercuryRowsDoneFn,
    row_ctx: *mut c_void,
) -> Result<(SegmentSink, u64), i32> {
    if !plan
        .siz
        .components
        .iter()
        .all(|component| T::supports(component.precision as u32, component.is_signed))
    {
        return Err(MERCURY_EBADARG);
    }
    let height = plan.comp_dims[0].height() as u64;
    let width = plan.comp_dims[0].width() as u64;
    let comps: Vec<(u32, bool)> = plan
        .siz
        .components
        .iter()
        .map(|c| (c.precision as u32, c.is_signed))
        .collect();
    let write_ctx = SendPtr(row_ctx);
    let done_ctx = SendPtr(row_ctx);
    let write = Box::new(move |row: u32, x0: usize, rows: Rows<'_>| {
        let ctx = &write_ctx;
        let mut dest = vec![std::ptr::null_mut::<c_void>(); comps.len()];
        let handle = open(ctx.0, row, width, dest.as_mut_ptr(), comps.len() as u32);
        for (component, (&(prec, signed), &out)) in comps.iter().zip(&dest).enumerate() {
            if out.is_null() {
                continue;
            }
            let len = match rows.comp(component) {
                CompRow::I16(samples) | CompRow::Q13(samples) => samples.len(),
                CompRow::I32(samples) => samples.len(),
                CompRow::F32(samples) => samples.len(),
            };
            debug_assert!(x0 + len <= width as usize);
            let out = unsafe { std::slice::from_raw_parts_mut((out as *mut T).add(x0), len) };
            dye_comp_row(&rows, component, prec, signed, out);
        }
        close(ctx.0, handle);
    });
    let rows_done = Box::new(move |rows: u32| {
        let ctx = &done_ctx;
        rows_done(ctx.0, rows);
    });
    Ok((SegmentSink { write, rows_done }, height))
}

fn launch_rows<T: OutputSample>(plan: *mut MercuryPlan, weave: &MercuryHostedWeave) -> i32 {
    let (MercuryPlan { plan, src, .. }, coder) = match take_plan(plan, weave.t1) {
        Ok(taken) => taken,
        Err(rc) => return rc,
    };
    let (Some(submit), Some(open), Some(close), Some(rows_done)) = (
        weave.submit,
        weave.row_open,
        weave.row_close,
        weave.rows_done,
    ) else {
        return MERCURY_EBADARG;
    };
    let (sink, height) = match segment_row_sink::<T>(&plan, open, close, rows_done, weave.row_ctx) {
        Ok(sink) => sink,
        Err(rc) => return rc,
    };
    let Some(woven) = hosted_done(weave, vec![height]) else {
        return MERCURY_EBADARG;
    };
    let woven: WovenFn =
        Box::new(move |result| woven(result.map(|rows| rows.into_iter().take(1).collect())));
    let host = HostExecutor {
        submit,
        ctx: weave.submit_ctx,
    };
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        launch_segments_with_coder(src, plan, host, sink, coder, woven)
    }));
    match r {
        Ok(Ok(())) => MERCURY_OK,
        Ok(Err(_)) => MERCURY_EDECODE,
        Err(_) => MERCURY_EPANIC,
    }
}

fn launch_comp_rows<T: OutputSample>(plan: *mut MercuryPlan, weave: &MercuryHostedWeave) -> i32 {
    let (MercuryPlan { plan, src, .. }, coder) = match take_plan(plan, weave.t1) {
        Ok(taken) => taken,
        Err(rc) => return rc,
    };
    let (Some(submit), false) = (weave.submit, weave.row_fn.is_null()) else {
        return MERCURY_EBADARG;
    };
    let row_fn = unsafe { std::mem::transmute::<*const c_void, CompRowFnOf<T>>(weave.row_fn) };
    let deliver = move |ctx, comp, row, samples, width| {
        row_fn(ctx, comp, row, samples, width);
        true
    };
    let (sink, heights) = match comp_row_sink(&plan, deliver, weave.row_ctx) {
        Ok(sink) => sink,
        Err(rc) => return rc,
    };
    let Some(woven) = hosted_done(weave, heights) else {
        return MERCURY_EBADARG;
    };
    let host = HostExecutor {
        submit,
        ctx: weave.submit_ctx,
    };
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        launch_comps_with_coder(src, plan, host, sink, coder, woven)
    }));
    match r {
        Ok(Ok(())) => MERCURY_OK,
        Ok(Err(_)) => MERCURY_EDECODE,
        Err(_) => MERCURY_EPANIC,
    }
}

/// # Safety
/// `weave` must point to a filled `MercuryHostedWeave` whose `row_fn` matches
/// `samples` and `per_component`. `done` runs once if this returns `MERCURY_OK`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_weave_hosted(
    plan: *mut MercuryPlan,
    weave: *const MercuryHostedWeave,
) -> i32 {
    if weave.is_null() {
        if !plan.is_null() {
            drop(unsafe { Box::from_raw(plan) });
        }
        return MERCURY_EBADARG;
    }
    let weave = unsafe { &*weave };
    match (weave.samples, weave.per_component) {
        (MERCURY_ROWS_I32, false) => launch_rows::<i32>(plan, weave),
        (MERCURY_ROWS_I16, false) => launch_rows::<i16>(plan, weave),
        (MERCURY_ROWS_U16, false) => launch_rows::<u16>(plan, weave),
        (MERCURY_ROWS_I32, true) => launch_comp_rows::<i32>(plan, weave),
        (MERCURY_ROWS_I16, true) => launch_comp_rows::<i16>(plan, weave),
        (MERCURY_ROWS_U16, true) => launch_comp_rows::<u16>(plan, weave),
        _ => {
            if !plan.is_null() {
                drop(unsafe { Box::from_raw(plan) });
            }
            MERCURY_EBADARG
        }
    }
}

#[repr(C)]
pub struct MercuryInlineWeave {
    pub t1: Option<MercuryT1Fn>,
    pub samples: u32,
    pub per_component: bool,
    pub row_fn: *const c_void,
    pub row_ctx: *mut c_void,
}

pub struct MercuryWeaving {
    weave: InlineWeave,
}

fn opened(
    result: std::thread::Result<Result<Option<InlineWeave>, DecodeError>>,
) -> Result<Option<InlineWeave>, i32> {
    match result {
        Ok(Ok(weave)) => Ok(weave),
        Ok(Err(_)) => Err(MERCURY_EDECODE),
        Err(_) => Err(MERCURY_EPANIC),
    }
}

fn open_rows<T: OutputSample>(
    plan: *mut MercuryPlan,
    weave: &MercuryInlineWeave,
) -> Result<Option<InlineWeave>, i32> {
    let (MercuryPlan { plan, src, .. }, coder) = take_plan(plan, weave.t1)?;
    if weave.row_fn.is_null() {
        return Err(MERCURY_EBADARG);
    }
    let row_fn = unsafe { std::mem::transmute::<*const c_void, TakeJointRowFn<T>>(weave.row_fn) };
    let deliver =
        move |ctx, row, comps, num_comps, width| row_fn(ctx, row, comps, num_comps, width);
    let (sink, _) = joint_row_sink(&plan, deliver, weave.row_ctx)?;
    opened(std::panic::catch_unwind(std::panic::AssertUnwindSafe(
        || open_inline_with_coder(src, plan, sink, coder),
    )))
}

fn open_comp_rows<T: OutputSample>(
    plan: *mut MercuryPlan,
    weave: &MercuryInlineWeave,
) -> Result<Option<InlineWeave>, i32> {
    let (MercuryPlan { plan, src, .. }, coder) = take_plan(plan, weave.t1)?;
    if weave.row_fn.is_null() {
        return Err(MERCURY_EBADARG);
    }
    let row_fn = unsafe { std::mem::transmute::<*const c_void, TakeCompRowFn<T>>(weave.row_fn) };
    let deliver = move |ctx, comp, row, samples, width| row_fn(ctx, comp, row, samples, width);
    let (sink, _) = comp_row_sink(&plan, deliver, weave.row_ctx)?;
    opened(std::panic::catch_unwind(std::panic::AssertUnwindSafe(
        || open_inline_comps_with_coder(src, plan, sink, coder),
    )))
}

/// # Safety
/// `weave` must point to a filled `MercuryInlineWeave` whose `row_fn` matches
/// `samples` and `per_component`, and `out` must be writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_weave_open(
    plan: *mut MercuryPlan,
    weave: *const MercuryInlineWeave,
    out: *mut *mut MercuryWeaving,
) -> i32 {
    if weave.is_null() || out.is_null() {
        if !plan.is_null() {
            drop(unsafe { Box::from_raw(plan) });
        }
        return MERCURY_EBADARG;
    }
    unsafe { *out = std::ptr::null_mut() };
    let weave = unsafe { &*weave };
    let opened = match (weave.samples, weave.per_component) {
        (MERCURY_ROWS_I32, false) => open_rows::<i32>(plan, weave),
        (MERCURY_ROWS_I16, false) => open_rows::<i16>(plan, weave),
        (MERCURY_ROWS_U16, false) => open_rows::<u16>(plan, weave),
        (MERCURY_ROWS_I32, true) => open_comp_rows::<i32>(plan, weave),
        (MERCURY_ROWS_I16, true) => open_comp_rows::<i16>(plan, weave),
        (MERCURY_ROWS_U16, true) => open_comp_rows::<u16>(plan, weave),
        _ => {
            if !plan.is_null() {
                drop(unsafe { Box::from_raw(plan) });
            }
            Err(MERCURY_EBADARG)
        }
    };
    match opened {
        Ok(Some(weave)) => {
            unsafe { *out = Box::into_raw(Box::new(MercuryWeaving { weave })) };
            MERCURY_OK
        }
        Ok(None) => MERCURY_OK,
        Err(rc) => rc,
    }
}

/// # Safety
/// `weaving` must come from `mercury_weave_open` and not be closed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_weave_advance(weaving: *mut MercuryWeaving) -> i32 {
    let Some(weaving) = (unsafe { weaving.as_mut() }) else {
        return MERCURY_EBADARG;
    };
    match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| weaving.weave.advance())) {
        Ok(Ok(Advance::Woven)) => MERCURY_OK,
        Ok(Ok(Advance::Paused)) => MERCURY_PAUSED,
        Ok(Err(_)) => MERCURY_EDECODE,
        Err(_) => MERCURY_EPANIC,
    }
}

/// # Safety
/// `weaving` must come from `mercury_weave_open` and not be used again.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_weave_close(weaving: *mut MercuryWeaving) {
    if !weaving.is_null() {
        drop(unsafe { Box::from_raw(weaving) });
    }
}

/// Decode `plan` to completion, streaming i32 rows to `row_fn`. Consumes and
/// frees `plan` even on failure. `threads` 0 uses one worker per core.
#[unsafe(no_mangle)]
pub extern "C" fn mercury_weave(
    plan: *mut MercuryPlan,
    t1: Option<MercuryT1Fn>,
    row_fn: Option<MercuryRowFn>,
    row_ctx: *mut c_void,
    threads: u32,
) -> i32 {
    weave_rows(plan, t1, row_fn, row_ctx, threads)
}

/// Decode `plan` to completion, streaming i16 rows to `row_fn`. Returns
/// `MERCURY_EBADARG` if any component's absolute samples do not fit i16.
#[unsafe(no_mangle)]
pub extern "C" fn mercury_weave_i16(
    plan: *mut MercuryPlan,
    t1: Option<MercuryT1Fn>,
    row_fn: Option<MercuryRowI16Fn>,
    row_ctx: *mut c_void,
    threads: u32,
) -> i32 {
    weave_rows(plan, t1, row_fn, row_ctx, threads)
}

#[unsafe(no_mangle)]
pub extern "C" fn mercury_weave_u16(
    plan: *mut MercuryPlan,
    t1: Option<MercuryT1Fn>,
    row_fn: Option<MercuryRowU16Fn>,
    row_ctx: *mut c_void,
    threads: u32,
) -> i32 {
    weave_rows(plan, t1, row_fn, row_ctx, threads)
}

/// Decode `plan` to completion, streaming i32 rows one component at a time.
/// Subsampled components need this entry; an image whose components share a
/// rectangle may use it too, unless the codestream signals a color transform
/// over components 0-2 (only [`mercury_weave`] can carry that).
#[unsafe(no_mangle)]
pub extern "C" fn mercury_weave_comps(
    plan: *mut MercuryPlan,
    t1: Option<MercuryT1Fn>,
    row_fn: Option<MercuryCompRowFn>,
    row_ctx: *mut c_void,
    threads: u32,
) -> i32 {
    weave_comp_rows(plan, t1, row_fn, row_ctx, threads)
}

/// [`mercury_weave_comps`] with i16 rows. Returns `MERCURY_EBADARG` if any
/// component's absolute samples do not fit i16.
#[unsafe(no_mangle)]
pub extern "C" fn mercury_weave_comps_i16(
    plan: *mut MercuryPlan,
    t1: Option<MercuryT1Fn>,
    row_fn: Option<MercuryCompRowI16Fn>,
    row_ctx: *mut c_void,
    threads: u32,
) -> i32 {
    weave_comp_rows(plan, t1, row_fn, row_ctx, threads)
}

#[unsafe(no_mangle)]
pub extern "C" fn mercury_weave_comps_u16(
    plan: *mut MercuryPlan,
    t1: Option<MercuryT1Fn>,
    row_fn: Option<MercuryCompRowU16Fn>,
    row_ctx: *mut c_void,
    threads: u32,
) -> i32 {
    weave_comp_rows(plan, t1, row_fn, row_ctx, threads)
}

// ─── Forward DWT check ───────────────────────────────────────────────────────

struct MallatPyramid<'a, T: crate::dwt::analysis::AnalysisSample> {
    levels: Vec<crate::dwt::analysis::LevelAnalysis<T>>,
    low_rows_emitted: Vec<usize>,
    high_rows_emitted: Vec<usize>,
    output: &'a mut [T],
    stride: usize,
}

impl<T: crate::dwt::analysis::AnalysisSample> MallatPyramid<'_, T> {
    fn drain(&mut self, level: usize) {
        while let Some(band) = self.levels[level].ready() {
            let columns = self.levels[level].columns();
            let row_index = match band {
                crate::dwt::analysis::VerticalBand::Low => {
                    self.low_rows_emitted[level] += 1;
                    self.low_rows_emitted[level] - 1
                }
                crate::dwt::analysis::VerticalBand::High => {
                    self.high_rows_emitted[level] += 1;
                    self.levels[level].rows_split().low + self.high_rows_emitted[level] - 1
                }
            };
            let start = row_index * self.stride;
            let (low, high) =
                self.output[start..start + columns.low + columns.high].split_at_mut(columns.low);
            let deeper_level = level + 1;
            if band == crate::dwt::analysis::VerticalBand::High || deeper_level == self.levels.len()
            {
                self.levels[level].emit(low, high);
                continue;
            }
            let (current, deeper) = self.levels.split_at_mut(deeper_level);
            deeper[0].feed(|target| current[level].emit(target, high));
            self.drain(deeper_level);
        }
    }
}

fn forward_dwt_mallat<S: Copy, T: crate::dwt::analysis::AnalysisSample>(
    input: &[S],
    output: &mut [T],
    stride: usize,
    bounds: [u32; 4],
    levels: u32,
    level_lifting: &[T::LevelLifting],
    convert: impl Fn(S) -> T,
) {
    let [x0, y0, x1, y1] = bounds;
    let scaled = |coordinate: u32, level: u32| coordinate.div_ceil(1 << level);
    let engines = (0..levels)
        .map(|level| {
            let (rx0, ry0) = (scaled(x0, level), scaled(y0, level));
            let width = (scaled(x1, level) - rx0) as usize;
            let height = (scaled(y1, level) - ry0) as usize;
            crate::dwt::analysis::LevelAnalysis::warp(
                rx0,
                ry0,
                width,
                height,
                level_lifting[level as usize],
            )
        })
        .collect();
    let mut pyramid = MallatPyramid {
        levels: engines,
        low_rows_emitted: vec![0; levels as usize],
        high_rows_emitted: vec![0; levels as usize],
        output,
        stride,
    };
    let width = (x1 - x0) as usize;
    for y in 0..(y1 - y0) as usize {
        let row = &input[y * stride..y * stride + width];
        pyramid.levels[0].feed(|target| {
            for (sample, &source) in target.iter_mut().zip(row) {
                *sample = convert(source);
            }
        });
        pyramid.drain(0);
    }
}

/// # Safety
/// as for `mercury_forward_dwt_tile`, and `level_factors` points to `levels` values
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_forward_dwt_tile_16(
    input: *const i16,
    output: *mut i16,
    stride: u32,
    bounds: *const u32,
    levels: u32,
    dc_shift: i16,
    fraction_bits: u32,
    level_factors: *const i32,
) -> i32 {
    if input.is_null() || output.is_null() || bounds.is_null() || level_factors.is_null() {
        return MERCURY_EBADARG;
    }
    if levels == 0 || fraction_bits >= 16 {
        return MERCURY_EBADARG;
    }
    let bounds: [u32; 4] = unsafe { std::ptr::read(bounds.cast()) };
    let [x0, y0, x1, y1] = bounds;
    if x1 < x0 || y1 < y0 || ((x1 - x0) as usize) > stride as usize {
        return MERCURY_EBADARG;
    }
    let (width, height, stride) = ((x1 - x0) as usize, (y1 - y0) as usize, stride as usize);
    let samples = if height == 0 {
        0
    } else {
        (height - 1) * stride + width
    };
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let input = unsafe { std::slice::from_raw_parts(input, samples) };
        let output = unsafe { std::slice::from_raw_parts_mut(output, samples) };
        let level_factors = unsafe { std::slice::from_raw_parts(level_factors, levels as usize) };
        forward_dwt_mallat(input, output, stride, bounds, levels, level_factors, |s| {
            crate::encode::component::int16_finest_sample(s, dc_shift, fraction_bits)
        });
    }));
    match r {
        Ok(()) => MERCURY_OK,
        Err(_) => MERCURY_EPANIC,
    }
}

const NO_LIFTING: [(); crate::codec::params::MAX_LEVELS as usize] =
    [(); crate::codec::params::MAX_LEVELS as usize];

/// # Safety
/// `input` and `output` hold the tile's rows `stride` samples apart and do not overlap,
/// and `bounds` points to x0, y0, x1, y1.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_forward_dwt_tile(
    reversible: bool,
    input: *const c_void,
    output: *mut c_void,
    stride: u32,
    bounds: *const u32,
    levels: u32,
    dc_shift: i32,
    int_input: bool,
) -> i32 {
    if input.is_null() || output.is_null() || bounds.is_null() || levels == 0 {
        return MERCURY_EBADARG;
    }
    let bounds: [u32; 4] = unsafe { std::ptr::read(bounds.cast()) };
    let [x0, y0, x1, y1] = bounds;
    if x1 < x0 || y1 < y0 || ((x1 - x0) as usize) > stride as usize {
        return MERCURY_EBADARG;
    }
    let (width, height, stride) = ((x1 - x0) as usize, (y1 - y0) as usize, stride as usize);
    let samples = if height == 0 {
        0
    } else {
        (height - 1) * stride + width
    };
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        if reversible || int_input {
            let input = unsafe { std::slice::from_raw_parts(input.cast::<i32>(), samples) };
            if reversible {
                let output = unsafe { std::slice::from_raw_parts_mut(output.cast(), samples) };
                forward_dwt_mallat(input, output, stride, bounds, levels, &NO_LIFTING, |s| {
                    s - dc_shift
                });
            } else {
                let output = unsafe { std::slice::from_raw_parts_mut(output.cast(), samples) };
                forward_dwt_mallat(input, output, stride, bounds, levels, &NO_LIFTING, |s| {
                    s as f32 - dc_shift as f32
                });
            }
        } else {
            let input = unsafe { std::slice::from_raw_parts(input.cast::<f32>(), samples) };
            let output = unsafe { std::slice::from_raw_parts_mut(output.cast(), samples) };
            forward_dwt_mallat(input, output, stride, bounds, levels, &NO_LIFTING, |s| {
                s - dc_shift as f32
            });
        }
    }));
    match r {
        Ok(()) => MERCURY_OK,
        Err(_) => MERCURY_EPANIC,
    }
}

// the XYZ table holds 2^precision floats
const MAX_XYZ_SOURCE_PRECISION: u32 = 16;

#[repr(C)]
pub struct MercuryEncodeParams {
    // summed over the tiles
    pub max_layer_length: u64,
    // 0 for no per-component cap
    pub max_comp_size: u64,
    pub slope_hint: u16,
    pub rate_tolerance: f64,
    pub split_by_component: bool,
    pub write_plt: bool,
    // 0 for no XYZ conversion
    pub xyz_source_precision: u32,
    // exponent that linearises the RGB source, read when xyz_source_precision is set
    pub xyz_source_gamma: f32,
    // 0 for every core
    pub threads: u32,
    pub submit: Option<HostSubmitFn>,
    pub submit_ctx: *mut c_void,
    // int16 planes take grok's int16 9/7, int32 planes the float 9/7
    pub int16_planes: bool,
    pub int16_fraction_bits: u32,
    // one Q15 factor per decomposition level, finest first
    pub int16_level_factors: *const i32,
    // four per decomposition level, finest first, by orientation LL, HL, LH, HH
    pub int16_band_scales: *const f64,
}

pub type MercuryTilePartStartFn = extern "C" fn(ctx: *mut c_void, tile: u16, length: u64);
pub type MercuryWriteFn = extern "C" fn(ctx: *mut c_void, bytes: *const u8, len: u64);

fn tile_encodable(header: &MainHeaderIn) -> bool {
    let (siz, cod) = (&header.siz, &header.cod);
    let first = &siz.components[0];
    let components_match = siz.components.iter().all(|comp| {
        !comp.is_signed && comp.xr_siz == 1 && comp.yr_siz == 1 && comp.precision == first.precision
    });
    let styles_match = cod.comps.iter().all(|style| {
        style.reversible == cod.comps[0].reversible
            && style.modes.0 == 0
            && style.num_levels > 0
            && style.num_levels == cod.comps[0].num_levels
    });
    siz.xt_o_siz == 0
        && siz.yt_o_siz == 0
        && siz.x_o_siz == 0
        && siz.y_o_siz == 0
        && cod.num_layers == 1
        && !cod.use_sop
        && !cod.use_eph
        && (!cod.use_ycc || siz.comp_count() == 3)
        && components_match
        && styles_match
}

pub struct MercuryEncoder(crate::encode::tile::ImageEncoder);

struct CallbackOutput {
    start_tile_part: MercuryTilePartStartFn,
    write: MercuryWriteFn,
    context: *mut c_void,
}

impl crate::encode::tile::TilePartOutput for CallbackOutput {
    fn start_tile_part(&mut self, tile: u16, length: usize) {
        (self.start_tile_part)(self.context, tile, length as u64)
    }

    fn write(&mut self, bytes: &[u8]) {
        (self.write)(self.context, bytes.as_ptr(), bytes.len() as u64)
    }
}

/// # Safety
/// `header` is valid as for `mercury_warp_loom`, `params` points to one value whose int16 tables
/// span the decomposition levels, and `encoder` to one pointer. The callbacks get `write_ctx`
/// from pushes and the finish until the encoder is finished or freed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_encoder_new(
    header: *const MercuryMainHeader,
    params: *const MercuryEncodeParams,
    start_tile_part: MercuryTilePartStartFn,
    write: MercuryWriteFn,
    write_ctx: *mut c_void,
    encoder: *mut *mut MercuryEncoder,
) -> i32 {
    if params.is_null() || encoder.is_null() {
        return MERCURY_EBADARG;
    }
    let Ok(header) = (unsafe { draft_header_in(header) }) else {
        return MERCURY_EBADARG;
    };
    let params = unsafe { &*params };
    let Some(submit) = params.submit else {
        return MERCURY_EBADARG;
    };
    let rect = header.siz.tile_rect(0);
    let tiled = header.siz.tiles_across() * header.siz.tiles_down() > 1;
    let xyz = params.xyz_source_precision != 0;
    let reversible = header.cod.comps[0].reversible;
    let xyz_supported = !xyz
        || (header.cod.use_ycc
            && !reversible
            && !params.int16_planes
            && (1..=MAX_XYZ_SOURCE_PRECISION).contains(&params.xyz_source_precision)
            && params.xyz_source_gamma > 0.0);
    let int16_wavelet = params.int16_planes && !reversible;
    let int16_tables_given = !int16_wavelet
        || (!params.int16_level_factors.is_null() && !params.int16_band_scales.is_null());
    if !tile_encodable(&header)
        || !xyz_supported
        || !int16_tables_given
        // classic's image-wide rate control applies no component cap
        || (tiled && params.max_comp_size != 0)
        || rect.x1 == rect.x0
        || rect.y1 == rect.y0
    {
        return MERCURY_EBADARG;
    }
    let levels = header.cod.comps[0].num_levels as usize;
    let encode_params = crate::encode::tile::TileEncodeParams {
        rate: crate::encode::rate_control::RateTargets {
            max_layer_length: params.max_layer_length,
            component_cap: params.max_comp_size,
            tolerance: params.rate_tolerance,
            slope_hint: params.slope_hint,
        },
        split_by_component: params.split_by_component,
        write_plt: params.write_plt,
        xyz_source: xyz.then_some(crate::encode::component::XyzSource {
            precision: params.xyz_source_precision,
            gamma: params.xyz_source_gamma,
        }),
        threads: match params.threads {
            0 => std::thread::available_parallelism().map_or(1, |count| count.get()),
            count => count as usize,
        },
        host: HostExecutor {
            submit,
            ctx: params.submit_ctx,
        },
        int16_planes: params.int16_planes,
        int16_wavelet: int16_wavelet.then(|| crate::encode::tile::Int16Wavelet {
            fraction_bits: params.int16_fraction_bits,
            level_factors: unsafe {
                std::slice::from_raw_parts(params.int16_level_factors, levels)
            },
            band_scales: unsafe {
                std::slice::from_raw_parts(params.int16_band_scales.cast(), levels)
            },
        }),
    };
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        crate::encode::tile::ImageEncoder::warp(
            header,
            encode_params,
            crate::ffi_dwt::mercury_t1_encode_block,
            Box::new(CallbackOutput {
                start_tile_part,
                write,
                context: write_ctx,
            }),
        )
    }));
    let Ok(tile_encoder) = r else {
        return MERCURY_EPANIC;
    };
    unsafe { *encoder = Box::into_raw(Box::new(MercuryEncoder(tile_encoder))) };
    MERCURY_OK
}

/// # Safety
/// `encoder` comes from `mercury_encoder_new` and has not failed, `planes` points to one plane
/// per component, each holding `rows` rows `stride` samples apart, of int16 samples when the
/// encoder was made with `int16_planes` and int32 otherwise.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_encoder_push_rows(
    encoder: *mut MercuryEncoder,
    planes: *const *const c_void,
    stride: u32,
    rows: u32,
) -> i32 {
    if encoder.is_null() || planes.is_null() {
        return MERCURY_EBADARG;
    }
    let encoder = unsafe { &mut (*encoder).0 };
    let (stride, rows) = (stride as usize, rows as usize);
    let width = encoder.width();
    if rows == 0 || rows > encoder.rows_left() || width > stride {
        return MERCURY_EBADARG;
    }
    let samples = (rows - 1) * stride + width;
    let comps = encoder.components();
    let plane = |c: usize| unsafe { *planes.add(c) };
    let planes = if encoder.takes_int16() {
        crate::encode::tile::TileRows::Int16(
            (0..comps)
                .map(|c| unsafe { std::slice::from_raw_parts(plane(c).cast(), samples) })
                .collect(),
        )
    } else {
        crate::encode::tile::TileRows::Int32(
            (0..comps)
                .map(|c| unsafe { std::slice::from_raw_parts(plane(c).cast(), samples) })
                .collect(),
        )
    };
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        encoder.push_rows(&planes, stride, rows)
    }));
    match r {
        Ok(()) => MERCURY_OK,
        Err(_) => MERCURY_EPANIC,
    }
}

/// # Safety
/// `encoder` comes from `mercury_encoder_new`, has not failed, and every row has been pushed.
/// The encoder is freed, whatever the result. `slope_threshold` points to one value.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_encoder_finish(
    encoder: *mut MercuryEncoder,
    slope_threshold: *mut u16,
) -> i32 {
    if encoder.is_null() {
        return MERCURY_EBADARG;
    }
    let encoder = unsafe { Box::from_raw(encoder) }.0;
    if slope_threshold.is_null() || encoder.rows_left() != 0 {
        return MERCURY_EBADARG;
    }
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| encoder.finish()));
    let Ok(threshold) = r else {
        return MERCURY_EPANIC;
    };
    unsafe { *slope_threshold = threshold };
    MERCURY_OK
}

/// # Safety
/// `encoder` comes from `mercury_encoder_new` and was not passed to `mercury_encoder_finish`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn mercury_encoder_free(encoder: *mut MercuryEncoder) {
    if !encoder.is_null() {
        drop(unsafe { Box::from_raw(encoder) });
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn assert_i16_conversion(rows: &Rows<'_>, precision: u32, signed: bool, expected: &[i32]) {
        let mut output_i32 = vec![0i32; expected.len()];
        let mut output_i16 = vec![0i16; expected.len()];
        dye_comp_row(rows, 0, precision, signed, &mut output_i32);
        dye_comp_row(rows, 0, precision, signed, &mut output_i16);
        assert_eq!(output_i32, expected);
        assert_eq!(
            output_i16,
            expected
                .iter()
                .map(|&value| value as i16)
                .collect::<Vec<_>>()
        );
    }

    #[test]
    fn i16_row_output_matches_i32_conversion() {
        let reversible_i16 = [-128i16, 0, 127];
        let reversible_i16_components: &[&[i16]] = &[&reversible_i16];
        assert_i16_conversion(
            &Rows::I16(reversible_i16_components),
            8,
            false,
            &[0, 128, 255],
        );

        let reversible_i32 = [-32768i32, 0, 32767];
        let reversible_i32_components: &[&[i32]] = &[&reversible_i32];
        assert_i16_conversion(
            &Rows::I32(reversible_i32_components),
            16,
            true,
            &reversible_i32,
        );

        // a reduced 5/3 decode overshoots the sample range next to an edge
        let overshoot_i16 = [-2560i16, 0, 2559];
        let overshoot_i16_components: &[&[i16]] = &[&overshoot_i16];
        assert_i16_conversion(
            &Rows::I16(overshoot_i16_components),
            12,
            true,
            &[-2048, 0, 2047],
        );

        let overshoot_i32 = [-5038i32, 0, 5119];
        let overshoot_i32_components: &[&[i32]] = &[&overshoot_i32];
        assert_i16_conversion(
            &Rows::I32(overshoot_i32_components),
            13,
            true,
            &[-4096, 0, 4095],
        );

        let irreversible_f32 = [-0.5f32, 0.0, 127.0 / 256.0];
        let irreversible_f32_components: &[&[f32]] = &[&irreversible_f32];
        assert_i16_conversion(
            &Rows::F32(irreversible_f32_components),
            8,
            false,
            &[0, 128, 255],
        );

        let irreversible_q13 = [-4096i16, 0, 4064];
        let irreversible_q13_components: &[&[i16]] = &[&irreversible_q13];
        assert_i16_conversion(
            &Rows::Q13(irreversible_q13_components),
            8,
            false,
            &[0, 128, 255],
        );
    }

    #[test]
    fn i16_output_rejects_values_outside_its_range() {
        assert!(i16::supports(I16_UNSIGNED_PRECISION_BITS, false));
        assert!(!i16::supports(I16_UNSIGNED_PRECISION_BITS + 1, false));
        assert!(i16::supports(I16_SIGNED_PRECISION_BITS, true));
        assert!(!i16::supports(I16_SIGNED_PRECISION_BITS + 1, true));
    }

    fn host_header(comps: &[MercurySizComp]) -> MercuryMainHeader {
        let quant = MercuryQuant {
            guard_bits: 2,
            style: 0,
            ranges: std::ptr::null(),
            num_ranges: 0,
            steps: std::ptr::null(),
            num_steps: 0,
        };
        MercuryMainHeader {
            x_siz: 64,
            y_siz: 64,
            x_o_siz: 0,
            y_o_siz: 0,
            xt_siz: 64,
            yt_siz: 64,
            xt_o_siz: 0,
            yt_o_siz: 0,
            comps: comps.as_ptr(),
            num_comps: comps.len() as u32,
            order: 0,
            num_layers: 1,
            use_ycc: false,
            num_levels: 1,
            block_width: 64,
            block_height: 64,
            modes: 0,
            reversible: true,
            use_sop: false,
            use_eph: false,
            precincts: std::ptr::null(),
            num_precincts: 0,
            qcd: quant,
            qcc: std::ptr::null(),
            num_qcc: 0,
            coc: std::ptr::null(),
            num_coc: 0,
            poc: std::ptr::null(),
            num_poc: 0,
            codestream_off: 0,
            codestream_len: 0,
            first_sot_off: 0,
            tlm: std::ptr::null(),
            num_tlm: 0,
        }
    }

    #[test]
    fn host_header_with_oversized_block_is_rejected() {
        let comps = [MercurySizComp {
            precision: 8,
            is_signed: false,
            xr_siz: 1,
            yr_siz: 1,
        }];
        let mut hdr = host_header(&comps);
        assert!(unsafe { draft_header_in(&hdr) }.is_ok());
        hdr.block_width = 1 << 20;
        let result = unsafe { draft_header_in(&hdr) };
        let Err(msg) = result else {
            panic!("2^20 block must be rejected");
        };
        assert!(msg.starts_with("COD: code-block"), "{msg}");
    }

    #[test]
    fn host_header_with_17_bit_precision_is_rejected() {
        let comps = [MercurySizComp {
            precision: 17,
            is_signed: false,
            xr_siz: 1,
            yr_siz: 1,
        }];
        let result = unsafe { draft_header_in(&host_header(&comps)) };
        let Err(msg) = result else {
            panic!("17-bit precision must be rejected");
        };
        assert!(msg.starts_with("SIZ: precision 17"), "{msg}");
    }

    #[test]
    fn host_coc_with_short_precinct_list_is_rejected() {
        let comps = [
            MercurySizComp {
                precision: 8,
                is_signed: false,
                xr_siz: 1,
                yr_siz: 1,
            },
            MercurySizComp {
                precision: 8,
                is_signed: false,
                xr_siz: 1,
                yr_siz: 1,
            },
        ];
        let precincts = [MercuryPrecinct {
            width: 64,
            height: 64,
        }];
        let coc = [MercuryCocOverride {
            comp: 1,
            num_levels: 1,
            block_width: 64,
            block_height: 64,
            modes: 0,
            reversible: true,
            precincts: precincts.as_ptr(),
            num_precincts: 1,
        }];
        let mut hdr = host_header(&comps);
        hdr.coc = coc.as_ptr();
        hdr.num_coc = 1;
        let result = unsafe { draft_header_in(&hdr) };
        let Err(msg) = result else {
            panic!("1 precinct for 2 resolutions must be rejected");
        };
        assert!(msg.starts_with("COC for component 1:"), "{msg}");
    }
}
