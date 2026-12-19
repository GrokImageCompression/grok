/*
 *    Copyright (C) 2016-2026 Grok Image Compression Inc.
 *
 *    This source code is free software: you can redistribute it and/or modify
 *    it under the terms of the GNU Affero General Public License, version 3,
 *    as published by the Free Software Foundation.
 *
 * Translation helpers between grok's grk_* types and the GPU plugin's
 * gpup_* types.  Called once per encode/decode invocation — no pixel data
 * is copied; images and tiles are always shared via pointer.
 */

#pragma once

#include "grok.h"
#define GPUP_TYPES_ONLY
#include "gpup/gpu_plugin_shared.h"
#undef GPUP_TYPES_ONLY
#include <cstddef>
#include <cstring>

namespace grk
{

/* ── grk_cparameters → gpup_compress_params ─────────────────── */
inline void grk_to_gpup_compress_params(const grk_cparameters* src, gpup_compress_params* dst)
{
  memset(dst, 0, sizeof(*dst));
  dst->tile_size_on = src->tile_size_on;
  dst->tx0 = src->tx0;
  dst->ty0 = src->ty0;
  dst->t_width = src->t_width;
  dst->t_height = src->t_height;
  dst->numlayers = src->numlayers;
  dst->allocationByRateDistoration = src->allocation_by_rate_distortion;
  for(uint16_t i = 0; i < src->numlayers && i < GPUP_MAX_LAYERS; ++i)
  {
    dst->layer_rate[i] = src->layer_rate[i];
    dst->layer_distortion[i] = src->layer_distortion[i];
  }
  dst->allocationByQuality = src->allocation_by_quality;
  dst->csty = src->csty;
  dst->numgbits = src->numgbits;
  dst->prog_order = (gpup_prog_order)src->prog_order;
  dst->numpocs = src->numpocs;
  dst->numresolution = src->numresolution;
  dst->cblockw_init = src->cblockw_init;
  dst->cblockh_init = src->cblockh_init;
  dst->cblk_sty = src->cblk_sty;
  dst->irreversible = src->irreversible;
  dst->roi_compno = src->roi_compno;
  dst->roi_shift = src->roi_shift;
  dst->res_spec = src->res_spec;
  for(uint32_t i = 0; i < GPUP_MAXRLVLS; ++i)
  {
    dst->prcw_init[i] = src->prcw_init[i];
    dst->prch_init[i] = src->prch_init[i];
  }
  memcpy(dst->infile, src->infile, sizeof(src->infile));
  memcpy(dst->outfile, src->outfile, sizeof(src->outfile));
  dst->image_offset_x0 = src->image_offset_x0;
  dst->image_offset_y0 = src->image_offset_y0;
  dst->subsampling_dx = src->subsampling_dx;
  dst->subsampling_dy = src->subsampling_dy;
  dst->decod_format = (gpup_file_fmt)src->decod_format;
  dst->cod_format = (gpup_file_fmt)src->cod_format;
  dst->enableTilePartGeneration = src->enable_tile_part_generation;
  dst->newTilePartProgressionDivider = src->new_tile_part_progression_divider;
  dst->mct = src->mct;
  dst->max_cs_size = src->max_cs_size;
  dst->max_comp_size = src->max_comp_size;
  dst->rsiz = src->rsiz;
  dst->framerate = src->framerate;
  dst->numThreads = src->num_threads;
  dst->deviceId = src->device_id;
  dst->duration = src->duration;
  dst->kernelBuildOptions = src->kernel_build_options;
  dst->repeats = src->repeats;
  dst->verbose = false;
  dst->sharedMemoryInterface = src->shared_memory_interface;
  dst->apply_xyz_transform = src->apply_xyz_transform;
  dst->xyz_source_gamma = src->xyz_source_gamma;
}

/* ── grk_decompress_parameters → gpup_decompress_params ─────── */
inline void grk_to_gpup_decompress_params(const grk_decompress_parameters* src,
                                          gpup_decompress_params* dst)
{
  memset(dst, 0, sizeof(*dst));
  dst->core.reduce = src->core.reduce;
  dst->core.layers_to_decompress_ = src->core.layers_to_decompress;
  memcpy(dst->infile, src->infile, sizeof(src->infile));
  memcpy(dst->outfile, src->outfile, sizeof(src->outfile));
  dst->decod_format = (gpup_codec_fmt)src->decod_format;
  dst->cod_format = (gpup_file_fmt)src->cod_format;
  dst->dw_x0 = src->dw_x0;
  dst->dw_y0 = src->dw_y0;
  dst->dw_x1 = src->dw_x1;
  dst->dw_y1 = src->dw_y1;
  dst->tileIndex = src->tile_index;
  dst->deviceId = src->device_id;
  dst->kernelBuildOptions = src->kernel_build_options;
  dst->repeats = src->repeats;
  dst->numThreads = src->num_threads;
  dst->verbose_ = false;
  dst->user_data = src->user_data;
}

/* ── gpup_header_info → grk_header_info (fields the plugin fills in) ── */
inline void gpup_to_grk_header_info(const gpup_header_info* src, grk_header_info* dst)
{
  dst->cblockw_init = src->cblockw_init;
  dst->cblockh_init = src->cblockh_init;
  dst->irreversible = src->irreversible;
  dst->mct = src->mct;
  dst->rsiz = src->rsiz;
  dst->numresolutions = src->numresolutions;
  dst->csty = src->csty;
  dst->cblk_sty = src->cblk_sty;
  for(uint32_t i = 0; i < GPUP_MAXRLVLS; ++i)
  {
    dst->prcw_init[i] = src->prcw_init[i];
    dst->prch_init[i] = src->prch_init[i];
  }
  dst->tx0 = src->tx0;
  dst->ty0 = src->ty0;
  dst->t_width = src->t_width;
  dst->t_height = src->t_height;
  dst->t_grid_width = src->t_grid_width;
  dst->t_grid_height = src->t_grid_height;
  dst->num_layers = src->max_layers_;
}

/* ── grk_header_info → gpup_header_info ───────────────────────── */
inline void grk_to_gpup_header_info(const grk_header_info* src, gpup_header_info* dst)
{
  memset(dst, 0, sizeof(*dst));
  dst->cblockw_init = src->cblockw_init;
  dst->cblockh_init = src->cblockh_init;
  dst->irreversible = src->irreversible;
  dst->mct = src->mct;
  dst->rsiz = src->rsiz;
  dst->numresolutions = src->numresolutions;
  dst->csty = src->csty;
  dst->cblk_sty = src->cblk_sty;
  for(uint32_t i = 0; i < GPUP_MAXRLVLS; ++i)
  {
    dst->prcw_init[i] = src->prcw_init[i];
    dst->prch_init[i] = src->prch_init[i];
  }
  dst->tx0 = src->tx0;
  dst->ty0 = src->ty0;
  dst->t_width = src->t_width;
  dst->t_height = src->t_height;
  dst->t_grid_width = src->t_grid_width;
  dst->t_grid_height = src->t_grid_height;
  dst->max_layers_ = src->num_layers;
}

/* ── grk_image → gpup_image (shallow: shares component data pointers) ── */
inline gpup_image* grk_to_gpup_image(const grk_image* src)
{
  if(!src)
    return nullptr;
  uint16_t n = src->numcomps > 16 ? 16 : src->numcomps;
  auto* img = new gpup_image();
  memset(img, 0, sizeof(gpup_image));
  img->x0 = src->x0;
  img->y0 = src->y0;
  img->x1 = src->x1;
  img->y1 = src->y1;
  img->numcomps = n;
  img->color_space = (gpup_color_space)src->color_space;
  img->comps = new gpup_image_comp[n]();
  for(uint16_t c = 0; c < n; ++c)
  {
    img->comps[c].x0 = src->comps[c].x0;
    img->comps[c].y0 = src->comps[c].y0;
    img->comps[c].w = src->comps[c].w;
    img->comps[c].stride = src->comps[c].stride;
    img->comps[c].h = src->comps[c].h;
    img->comps[c].dx = src->comps[c].dx;
    img->comps[c].dy = src->comps[c].dy;
    img->comps[c].prec = src->comps[c].prec;
    img->comps[c].sgnd = src->comps[c].sgnd;
    img->comps[c].data = (int32_t*)src->comps[c].data;
    img->comps[c].owns_data = false; // host owns the data
  }
  return img;
}

/* Free a gpup_image created by grk_to_gpup_image (does NOT free component data) */
inline void gpup_image_free_shell(gpup_image* img)
{
  if(!img)
    return;
  delete[] img->comps;
  delete img;
}

/* ── gpup_image → grk_image (shallow: shares component data pointers) ── */
/* NOTE: the returned image has a zeroed grk_object; only data pointers are valid. */
inline void gpup_to_grk_image_shallow(const gpup_image* src, grk_image* dst)
{
  if(!src)
    return;
  memset(dst, 0, sizeof(*dst));
  dst->x0 = src->x0;
  dst->y0 = src->y0;
  dst->x1 = src->x1;
  dst->y1 = src->y1;
  dst->numcomps = src->numcomps;
  dst->color_space = (GRK_COLOR_SPACE)src->color_space;
  // comps must be allocated by caller
}

#define SAME_FIELD(gpup, gpupField, grk, grkField)                      \
  static_assert(offsetof(gpup, gpupField) == offsetof(grk, grkField) && \
                sizeof(gpup::gpupField) == sizeof(grk::grkField))

static_assert(sizeof(gpup_pass) == sizeof(grk_plugin_pass));
SAME_FIELD(gpup_pass, rate, grk_plugin_pass, rate);
SAME_FIELD(gpup_pass, distortionDecrease, grk_plugin_pass, distortion_decrease);
SAME_FIELD(gpup_pass, length, grk_plugin_pass, length);
SAME_FIELD(gpup_pass, term, grk_plugin_pass, term);
SAME_FIELD(gpup_pass, slope, grk_plugin_pass, slope);

static_assert(sizeof(gpup_code_block) == sizeof(grk_plugin_code_block));
SAME_FIELD(gpup_code_block, x0, grk_plugin_code_block, x0);
SAME_FIELD(gpup_code_block, y0, grk_plugin_code_block, y0);
SAME_FIELD(gpup_code_block, x1, grk_plugin_code_block, x1);
SAME_FIELD(gpup_code_block, y1, grk_plugin_code_block, y1);
SAME_FIELD(gpup_code_block, contextStream, grk_plugin_code_block, context_stream);
SAME_FIELD(gpup_code_block, numPix, grk_plugin_code_block, num_pix);
SAME_FIELD(gpup_code_block, compressedData, grk_plugin_code_block, compressed_data);
SAME_FIELD(gpup_code_block, compressedDataLength, grk_plugin_code_block, compressed_data_length);
SAME_FIELD(gpup_code_block, numBitPlanes, grk_plugin_code_block, num_bit_planes);
SAME_FIELD(gpup_code_block, numPasses, grk_plugin_code_block, num_passes);
SAME_FIELD(gpup_code_block, passes, grk_plugin_code_block, passes);
SAME_FIELD(gpup_code_block, sortedIndex, grk_plugin_code_block, sorted_index);
SAME_FIELD(gpup_code_block, cleanupLength, grk_plugin_code_block, cleanup_length);
SAME_FIELD(gpup_code_block, refinementLength, grk_plugin_code_block, refinement_length);
SAME_FIELD(gpup_code_block, missingMsbs, grk_plugin_code_block, missing_msbs);

static_assert(sizeof(gpup_precinct) == sizeof(grk_plugin_precinct));
SAME_FIELD(gpup_precinct, numBlocks, grk_plugin_precinct, num_blocks);
SAME_FIELD(gpup_precinct, blocks, grk_plugin_precinct, blocks);

static_assert(sizeof(gpup_band) == sizeof(grk_plugin_band));
SAME_FIELD(gpup_band, orientation, grk_plugin_band, orientation);
SAME_FIELD(gpup_band, numPrecincts, grk_plugin_band, num_precincts);
SAME_FIELD(gpup_band, precincts, grk_plugin_band, precincts);
SAME_FIELD(gpup_band, stepsize, grk_plugin_band, stepsize);
SAME_FIELD(gpup_band, numBitPlanes, grk_plugin_band, num_bit_planes);

static_assert(sizeof(gpup_resolution) == sizeof(grk_plugin_resolution));
SAME_FIELD(gpup_resolution, level, grk_plugin_resolution, level);
SAME_FIELD(gpup_resolution, numBands, grk_plugin_resolution, num_bands);
SAME_FIELD(gpup_resolution, band, grk_plugin_resolution, band);

static_assert(sizeof(gpup_tile_component) == sizeof(grk_plugin_tile_component));
SAME_FIELD(gpup_tile_component, numResolutions, grk_plugin_tile_component, numresolutions);
SAME_FIELD(gpup_tile_component, resolutions, grk_plugin_tile_component, resolutions);

static_assert(sizeof(gpup_tile) == sizeof(grk_plugin_tile));
SAME_FIELD(gpup_tile, decompress_flags, grk_plugin_tile, decompress_flags);
SAME_FIELD(gpup_tile, numComponents, grk_plugin_tile, num_components);
SAME_FIELD(gpup_tile, tileComponents, grk_plugin_tile, tile_components);

#undef SAME_FIELD
static_assert(GPUP_MAX_PASSES == GRK_MAX_PASSES);

inline grk_plugin_tile* gpup_tile_as_grk(gpup_tile* tile)
{
  return reinterpret_cast<grk_plugin_tile*>(tile);
}

/* ── grk_stream_params → gpup_stream_params ───────────────────── */
inline void grk_to_gpup_stream_params(const grk_stream_params* src, gpup_stream_params* dst)
{
  memset(dst, 0, sizeof(*dst));
  dst->file = src->file;
  dst->buf = src->buf;
  dst->buf_len = src->buf_len;
  dst->buf_compressed_len = src->buf_compressed_len;
}
inline void gpup_to_grk_stream_params(const gpup_stream_params* src, grk_stream_params* dst)
{
  memset(dst, 0, sizeof(*dst));
  if(src->file)
    strncpy(dst->file, src->file, GRK_PATH_LEN - 1);
  dst->buf = src->buf;
  dst->buf_len = src->buf_len;
  dst->buf_compressed_len = src->buf_compressed_len;
}

} // namespace grk
