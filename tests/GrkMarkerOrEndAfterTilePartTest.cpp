/*
 *    Copyright (C) 2016-2026 Grok Image Compression Inc.
 *
 *    This source code is free software: you can redistribute it and/or  modify
 *    it under the terms of the GNU Affero General Public License, version 3,
 *    as published by the Free Software Foundation.
 *
 *    This source code is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    GNU Affero General Public License for more details.
 *
 *    You should have received a copy of the GNU Affero General Public License
 *    along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "grok.h"

namespace
{
const uint32_t IMAGE_WIDTH = 512;
const uint32_t IMAGE_HEIGHT = 512;
const uint32_t TILE_WIDTH = 64;
const uint32_t TILE_HEIGHT = 64;
const uint8_t PRECISION = 8;
const uint8_t NUM_RESOLUTIONS = 6;
const uint8_t TILE_PART_DIVIDER = 'R';
const uint32_t TILES_ACROSS = IMAGE_WIDTH / TILE_WIDTH;
const uint16_t NUM_TILES = TILES_ACROSS * (IMAGE_HEIGHT / TILE_HEIGHT);
const uint16_t SPLIT_TILE = 40;
const uint8_t SPLIT_AFTER_TILE_PART = 2;
const uint32_t REGION_Y0 = (SPLIT_TILE / TILES_ACROSS + 1) * TILE_HEIGHT;
const uint32_t NUM_THREADS = 8;
const uint32_t DECODES = 20;

const uint16_t SOT = 0xff90;
const size_t TPSOT_OFFSET = 10;
const size_t GAP_LENGTH = 9001;

const uint8_t COM_SEGMENT[] = {0xff, 0x64, 0x00, 0x04, 0x00, 0x01};
const uint8_t PPM_SEGMENT[] = {0xff, 0x60, 0x00, 0x04, 0x00, 0x00};

void silence(const char*, void*) {}

uint16_t readBigEndian16(const uint8_t* p)
{
  return (uint16_t)((p[0] << 8) | p[1]);
}

uint32_t readBigEndian32(const uint8_t* p)
{
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

int32_t expectedSample(uint32_t x, uint32_t y)
{
  return (int32_t)((x * 7 + y * 13 + ((x ^ y) & 31) * 3) & 0xFF);
}

bool compress(std::vector<uint8_t>& codestream)
{
  grk_image_comp componentParams = {};
  componentParams.dx = 1;
  componentParams.dy = 1;
  componentParams.w = IMAGE_WIDTH;
  componentParams.h = IMAGE_HEIGHT;
  componentParams.prec = PRECISION;
  grk_image* image = grk_image_new(1, &componentParams, GRK_CLRSPC_GRAY, true);
  if(!image || !image->comps[0].data)
  {
    fprintf(stderr, "could not build the source image\n");
    return false;
  }
  auto* data = static_cast<int32_t*>(image->comps[0].data);
  uint32_t stride = image->comps[0].stride;
  for(uint32_t y = 0; y < IMAGE_HEIGHT; ++y)
    for(uint32_t x = 0; x < IMAGE_WIDTH; ++x)
      data[(size_t)y * stride + x] = expectedSample(x, y);

  grk_cparameters parameters = {};
  grk_compress_set_default_params(&parameters);
  parameters.cod_format = GRK_FMT_J2K;
  parameters.irreversible = false;
  parameters.tile_size_on = true;
  parameters.t_width = TILE_WIDTH;
  parameters.t_height = TILE_HEIGHT;
  parameters.numresolution = NUM_RESOLUTIONS;
  parameters.enable_tile_part_generation = true;
  parameters.new_tile_part_progression_divider = TILE_PART_DIVIDER;

  codestream.assign((size_t)IMAGE_WIDTH * IMAGE_HEIGHT * 2 + (1u << 20), 0);
  grk_stream_params streamParams = {};
  streamParams.buf = codestream.data();
  streamParams.buf_len = codestream.size();
  grk_object* codec = grk_compress_init(&streamParams, &parameters, image);
  uint64_t written = 0;
  if(!codec)
    fprintf(stderr, "grk_compress_init failed\n");
  else
  {
    written = grk_compress(codec, nullptr);
    if(!written)
      fprintf(stderr, "grk_compress failed\n");
    grk_object_unref(codec);
  }
  grk_object_unref(&image->obj);
  if(!written)
    return false;
  codestream.resize(written);
  return true;
}

size_t splitOffset(const std::vector<uint8_t>& codestream)
{
  size_t pos = 0;
  while(pos + 1 < codestream.size() && readBigEndian16(&codestream[pos]) != SOT)
    ++pos;
  while(pos + TPSOT_OFFSET < codestream.size() && readBigEndian16(&codestream[pos]) == SOT)
  {
    uint16_t tileIndex = readBigEndian16(&codestream[pos + 4]);
    uint32_t tilePartLength = readBigEndian32(&codestream[pos + 6]);
    uint8_t tilePartIndex = codestream[pos + TPSOT_OFFSET];
    if(tilePartLength == 0)
      break;
    pos += tilePartLength;
    if(tileIndex == SPLIT_TILE && tilePartIndex == SPLIT_AFTER_TILE_PART)
      return pos;
  }
  fprintf(stderr, "tile part %u of tile %u not found\n", SPLIT_AFTER_TILE_PART, SPLIT_TILE);
  return 0;
}

int32_t sampleAt(const grk_image_comp& comp, uint32_t x, uint32_t y)
{
  size_t index = (size_t)y * comp.stride + x;
  return comp.data_type == GRK_INT_16 ? static_cast<const int16_t*>(comp.data)[index]
                                      : static_cast<const int32_t*>(comp.data)[index];
}

bool imageMatchesSource(const grk_image* image, uint16_t damagedTile)
{
  if(!image || !image->comps[0].data)
  {
    fprintf(stderr, "decoded image has no data\n");
    return false;
  }
  const auto& comp = image->comps[0];
  for(uint32_t y = 0; y < comp.h; ++y)
    for(uint32_t x = 0; x < comp.w; ++x)
    {
      const uint32_t tile = (comp.y0 + y) / TILE_HEIGHT * TILES_ACROSS + (comp.x0 + x) / TILE_WIDTH;
      if(tile != damagedTile && sampleAt(comp, x, y) != expectedSample(comp.x0 + x, comp.y0 + y))
      {
        fprintf(stderr, "decoded image differs from the source at (%u,%u)\n", comp.x0 + x,
                comp.y0 + y);
        return false;
      }
    }
  return true;
}

bool decodeMatches(std::vector<uint8_t>& stream, grk_decompress_parameters& params,
                   uint16_t damagedTile = NUM_TILES)
{
  grk_stream_params streamParams = {};
  streamParams.buf = stream.data();
  streamParams.buf_len = stream.size();
  grk_object* codec = grk_decompress_init(&streamParams, &params);
  if(!codec)
  {
    fprintf(stderr, "grk_decompress_init failed\n");
    return false;
  }
  bool matches = false;
  grk_header_info headerInfo = {};
  if(!grk_decompress_read_header(codec, &headerInfo))
    fprintf(stderr, "grk_decompress_read_header failed\n");
  else if(!grk_decompress(codec, nullptr))
    fprintf(stderr, "grk_decompress failed\n");
  else
    matches = imageMatchesSource(grk_decompress_get_image(codec), damagedTile);
  grk_object_unref(codec);
  return matches;
}

bool copyBand(uint32_t yBegin, uint32_t yEnd, grk_image* image, void* userData)
{
  auto* output = static_cast<std::vector<int32_t>*>(userData);
  const auto& comp = image->comps[0];
  for(uint32_t y = yBegin; y < yEnd; ++y)
    for(uint32_t x = 0; x < comp.w; ++x)
      (*output)[(size_t)(comp.y0 + y) * IMAGE_WIDTH + x] = sampleAt(comp, x, y);
  return true;
}

bool truncatedBandsMatch(std::vector<uint8_t>& stream)
{
  grk_decompress_parameters params = {};
  grk_stream_params streamParams = {};
  streamParams.buf = stream.data();
  streamParams.buf_len = stream.size();
  grk_object* codec = grk_decompress_init(&streamParams, &params);
  if(!codec)
  {
    fprintf(stderr, "grk_decompress_init failed\n");
    return false;
  }
  std::vector<int32_t> output((size_t)IMAGE_WIDTH * IMAGE_HEIGHT, -1);
  bool decoded = false;
  grk_header_info headerInfo = {};
  if(!grk_decompress_read_header(codec, &headerInfo))
    fprintf(stderr, "grk_decompress_read_header failed\n");
  else
  {
    grk_decompress_set_band_callback(codec, copyBand, &output);
    decoded = grk_decompress(codec, nullptr);
    if(!decoded)
      fprintf(stderr, "grk_decompress failed\n");
  }
  grk_object_unref(codec);
  if(!decoded)
    return false;

  for(uint16_t tile = 0; tile < NUM_TILES; ++tile)
  {
    if(tile == SPLIT_TILE)
      continue;
    uint32_t x0 = (tile % TILES_ACROSS) * TILE_WIDTH;
    uint32_t y0 = (tile / TILES_ACROSS) * TILE_HEIGHT;
    for(uint32_t y = y0; y < y0 + TILE_HEIGHT; ++y)
      for(uint32_t x = x0; x < x0 + TILE_WIDTH; ++x)
      {
        int32_t expected = tile < SPLIT_TILE ? expectedSample(x, y) : 0;
        if(output[(size_t)y * IMAGE_WIDTH + x] != expected)
        {
          fprintf(stderr, "band output of tile %u is %d at (%u,%u), expected %d\n", tile,
                  output[(size_t)y * IMAGE_WIDTH + x], x, y, expected);
          return false;
        }
      }
  }
  return true;
}
} // namespace

int main(void)
{
#if defined(_WIN32)
  _putenv_s("GRK_MERCURY", "0");
#else
  setenv("GRK_MERCURY", "0", 1);
#endif

  grk_msg_handlers handlers = {};
  handlers.info_callback = silence;
  handlers.warn_callback = silence;
  handlers.error_callback = silence;
  grk_set_msg_handlers(handlers);

  grk_initialize(nullptr, NUM_THREADS, nullptr);

  std::vector<uint8_t> codestream;
  size_t splitAt = 0;
  if(!compress(codestream) || (splitAt = splitOffset(codestream)) == 0)
  {
    grk_deinitialize();
    return 1;
  }

  int result = 0;
  const struct
  {
    const char* name;
    const uint8_t* bytes;
    size_t length;
  } segments[] = {{"COM", COM_SEGMENT, sizeof(COM_SEGMENT)},
                  {"PPM", PPM_SEGMENT, sizeof(PPM_SEGMENT)}};
  for(const auto& segment : segments)
  {
    std::vector<uint8_t> stream(codestream.begin(), codestream.begin() + (long)splitAt);
    stream.insert(stream.end(), segment.bytes, segment.bytes + segment.length);
    stream.insert(stream.end(), codestream.begin() + (long)splitAt, codestream.end());
    for(uint32_t i = 0; i < DECODES; ++i)
    {
      grk_decompress_parameters params = {};
      if(!decodeMatches(stream, params))
      {
        fprintf(stderr, "decode %u with a %s segment after tile part %u of tile %u failed\n", i,
                segment.name, SPLIT_AFTER_TILE_PART, SPLIT_TILE);
        result = 1;
        break;
      }
    }
    grk_decompress_parameters regionParams = {};
    regionParams.dw_x0 = 0;
    regionParams.dw_x1 = IMAGE_WIDTH;
    regionParams.dw_y0 = REGION_Y0;
    regionParams.dw_y1 = IMAGE_HEIGHT;
    if(!decodeMatches(stream, regionParams))
    {
      fprintf(stderr, "region decode below tile %u with a %s segment failed\n", SPLIT_TILE,
              segment.name);
      result = 1;
    }
  }

  std::vector<uint8_t> gap(codestream);
  gap.insert(gap.begin() + (long)splitAt, GAP_LENGTH, 0);
  std::vector<uint8_t> lostTilePart(codestream);
  std::fill_n(lostTilePart.begin() + (long)splitAt, readBigEndian32(&codestream[splitAt + 6]),
              (uint8_t)0);
  for(uint32_t i = 0; i < DECODES; ++i)
  {
    grk_decompress_parameters params = {};
    if(!decodeMatches(gap, params))
    {
      fprintf(stderr, "decode %u with zeros between tile parts failed\n", i);
      result = 1;
      break;
    }
    if(!decodeMatches(lostTilePart, params, SPLIT_TILE))
    {
      fprintf(stderr, "decode %u with a zeroed tile part of tile %u failed\n", i, SPLIT_TILE);
      result = 1;
      break;
    }
  }

  std::vector<uint8_t> truncated(codestream.begin(), codestream.begin() + (long)splitAt);
  if(!truncatedBandsMatch(truncated))
  {
    fprintf(stderr, "band decode of a stream cut after tile part %u of tile %u failed\n",
            SPLIT_AFTER_TILE_PART, SPLIT_TILE);
    result = 1;
  }

  grk_deinitialize();
  return result;
}
