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
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "grok.h"

extern "C" int threadCreationCount(void);

namespace
{
constexpr uint32_t tileSize = 256;
constexpr uint32_t swathRows = 256;

struct CodecDeleter
{
  void operator()(grk_object* codec) const
  {
    if(codec)
      grk_object_unref(codec);
  }
};
using CodecPtr = std::unique_ptr<grk_object, CodecDeleter>;

struct StreamCase
{
  const char* name;
  uint16_t componentCount;
  uint32_t width;
  uint32_t height;
  bool tiled;
};

std::vector<uint8_t> compress(const StreamCase& streamCase)
{
  std::vector<grk_image_comp> componentParameters(streamCase.componentCount);
  for(auto& component : componentParameters)
  {
    component.w = streamCase.width;
    component.h = streamCase.height;
    component.dx = 1;
    component.dy = 1;
    component.prec = 8;
    component.data_type = GRK_INT_32;
  }
  auto image = grk_image_new(streamCase.componentCount, componentParameters.data(),
                             streamCase.componentCount == 3 ? GRK_CLRSPC_SRGB : GRK_CLRSPC_GRAY,
                             true);
  if(!image)
    return {};
  for(uint16_t componentIndex = 0; componentIndex < streamCase.componentCount; ++componentIndex)
  {
    auto component = image->comps + componentIndex;
    for(uint32_t y = 0; y < streamCase.height; ++y)
      for(uint32_t x = 0; x < streamCase.width; ++x)
        static_cast<int32_t*>(component->data)[(size_t)y * component->stride + x] =
            (int32_t)((x * 7 + y * 13 + componentIndex * 29 + ((x * y) >> 5)) & 0xFF);
  }

  grk_cparameters parameters = {};
  grk_compress_set_default_params(&parameters);
  parameters.cod_format = GRK_FMT_J2K;
  parameters.tile_size_on = streamCase.tiled;
  parameters.t_width = tileSize;
  parameters.t_height = tileSize;

  std::vector<uint8_t> compressed((size_t)streamCase.width * streamCase.height *
                                  streamCase.componentCount * 2);
  grk_stream_params stream = {};
  stream.buf = compressed.data();
  stream.buf_len = compressed.size();
  CodecPtr codec(grk_compress_init(&stream, &parameters, image));
  size_t compressedSize = codec ? grk_compress(codec.get(), nullptr) : 0;
  grk_object_unref(&image->obj);
  compressed.resize(compressedSize);
  return compressed;
}

CodecPtr openDecoder(const std::vector<uint8_t>& compressed, grk_decompress_parameters& parameters,
                     grk_header_info& headerInfo)
{
  grk_stream_params stream = {};
  stream.buf = const_cast<uint8_t*>(compressed.data());
  stream.buf_len = compressed.size();
  stream.is_read_stream = true;
  CodecPtr codec(grk_decompress_init(&stream, &parameters));
  if(!codec || !grk_decompress_read_header(codec.get(), &headerInfo))
    return nullptr;
  return codec;
}

// samples are returned one component plane after another
std::vector<uint8_t> decompressWhole(const std::vector<uint8_t>& compressed)
{
  grk_decompress_parameters parameters = {};
  grk_header_info headerInfo = {};
  auto codec = openDecoder(compressed, parameters, headerInfo);
  if(!codec || !grk_decompress(codec.get(), nullptr))
    return {};
  auto image = grk_decompress_get_image(codec.get());
  if(!image)
    return {};
  std::vector<uint8_t> planes;
  for(uint16_t componentIndex = 0; componentIndex < image->numcomps; ++componentIndex)
  {
    auto comp = image->comps + componentIndex;
    for(uint32_t y = 0; y < comp->h; ++y)
      for(uint32_t x = 0; x < comp->w; ++x)
      {
        size_t index = (size_t)y * comp->stride + x;
        int32_t sample = comp->data_type == GRK_INT_16 ? ((const int16_t*)comp->data)[index]
                                                        : ((const int32_t*)comp->data)[index];
        planes.push_back((uint8_t)sample);
      }
  }
  return planes;
}

CodecPtr startSwathDecode(const std::vector<uint8_t>& compressed, uint8_t reduce,
                          grk_header_info& headerInfo)
{
  grk_decompress_parameters parameters = {};
  parameters.asynchronous = true;
  parameters.simulate_synchronous = true;
  parameters.core.tile_cache_strategy = GRK_TILE_CACHE_IMAGE;
  parameters.core.skip_allocate_composite = true;
  parameters.core.reduce = reduce;
  auto codec = openDecoder(compressed, parameters, headerInfo);
  if(!codec || !grk_decompress_update(&parameters, codec.get()) ||
     !grk_decompress(codec.get(), nullptr))
    return nullptr;
  return codec;
}

grk_wait_swath swathAt(const grk_header_info& headerInfo, uint32_t y)
{
  const auto& bounds = headerInfo.header_image;
  grk_wait_swath swath = {};
  swath.x0 = bounds.x0;
  swath.y0 = y;
  swath.x1 = bounds.x1;
  swath.y1 = std::min(y + swathRows, bounds.y1);
  return swath;
}

// gdal jp2grok swath reads use this call sequence, and copy each swath out like this
std::vector<uint8_t> copySwaths(const std::vector<uint8_t>& compressed)
{
  grk_header_info headerInfo = {};
  auto codec = startSwathDecode(compressed, 0, headerInfo);
  if(!codec)
    return {};
  const auto& bounds = headerInfo.header_image;
  const uint32_t width = bounds.x1 - bounds.x0;
  const uint32_t height = bounds.y1 - bounds.y0;
  const uint16_t componentCount = headerInfo.header_image.numcomps;
  std::vector<uint8_t> planes((size_t)width * height * componentCount);
  for(uint32_t y = bounds.y0; y < bounds.y1; y += swathRows)
  {
    grk_wait_swath swath = swathAt(headerInfo, y);
    if(!grk_decompress_wait(codec.get(), &swath))
      return {};
    grk_swath_buffer buffer = {};
    buffer.data = planes.data() + (size_t)(y - bounds.y0) * width;
    buffer.prec = 8;
    buffer.numcomps = componentCount;
    buffer.pixel_space = 1;
    buffer.line_space = width;
    buffer.band_space = (int64_t)width * height;
    buffer.promote_alpha = -1;
    buffer.x0 = swath.x0;
    buffer.y0 = swath.y0;
    buffer.x1 = swath.x1;
    buffer.y1 = swath.y1;
    grk_decompress_schedule_swath_copy(codec.get(), &swath, &buffer);
    grk_decompress_wait_swath_copy(codec.get());
  }
  return planes;
}

bool waitForSwaths(const std::vector<uint8_t>& compressed, uint8_t reduce)
{
  grk_header_info headerInfo = {};
  auto codec = startSwathDecode(compressed, reduce, headerInfo);
  if(!codec)
    return false;
  const auto& bounds = headerInfo.header_image;
  bool waitsSucceeded = true;
  for(uint32_t y = bounds.y0; y < bounds.y1; y += swathRows)
  {
    grk_wait_swath swath = swathAt(headerInfo, y);
    waitsSucceeded = grk_decompress_wait(codec.get(), &swath) && waitsSucceeded;
  }
  return waitsSucceeded;
}

std::vector<uint8_t> withTileFiveIndexOutOfRange(std::vector<uint8_t> compressed)
{
  const size_t tileIndex = 5;
  const uint8_t sotMarker[] = {0xFF, 0x90, 0x00, 0x0A};
  auto position = compressed.begin();
  for(size_t found = 0;; ++found)
  {
    position = std::search(position, compressed.end(), std::begin(sotMarker), std::end(sotMarker));
    if(position == compressed.end())
      return {};
    if(found == tileIndex)
      break;
    ++position;
  }
  const size_t tileIndexOffset = 4;
  position[tileIndexOffset] = 0xFF;
  position[tileIndexOffset + 1] = 0xFF;
  return compressed;
}

bool destroyAfterFirstSwath(const std::vector<uint8_t>& compressed)
{
  grk_header_info headerInfo = {};
  auto codec = startSwathDecode(compressed, 0, headerInfo);
  if(!codec)
    return false;
  grk_wait_swath swath = swathAt(headerInfo, headerInfo.header_image.y0);
  grk_decompress_wait(codec.get(), &swath);
  return true;
}

bool decompressRegion(const std::vector<uint8_t>& compressed, uint8_t reduce)
{
  grk_decompress_parameters parameters = {};
  parameters.asynchronous = true;
  parameters.simulate_synchronous = true;
  parameters.dw_x0 = 100;
  parameters.dw_y0 = 300;
  parameters.dw_x1 = 700;
  parameters.dw_y1 = 900;
  parameters.core.reduce = reduce;
  grk_header_info headerInfo = {};
  auto codec = openDecoder(compressed, parameters, headerInfo);
  return codec && grk_decompress_update(&parameters, codec.get()) &&
         grk_decompress(codec.get(), nullptr) && grk_decompress_get_image(codec.get());
}

bool decompressFirstTile(const std::vector<uint8_t>& compressed)
{
  grk_decompress_parameters parameters = {};
  grk_header_info headerInfo = {};
  auto codec = openDecoder(compressed, parameters, headerInfo);
  return codec && grk_decompress_tile(codec.get(), 0) &&
         grk_decompress_get_tile_image(codec.get(), 0, true);
}
} // namespace

int main()
{
  grk_initialize(nullptr, 1, nullptr);

  int failures = 0;
  auto expectNoThreads = [&](const std::string& name, const std::function<bool()>& run) {
    int before = threadCreationCount();
    bool succeeded = run();
    int created = threadCreationCount() - before;
    if(!succeeded)
    {
      fprintf(stderr, "%s: failed\n", name.c_str());
      failures++;
    }
    if(created)
    {
      fprintf(stderr, "%s: created %d threads at one thread\n", name.c_str(), created);
      failures++;
    }
  };

  // six bands of mercury's lone-tile band height, so swath waits pause the decode partway
  const StreamCase singleTile{"single tile", 1, 1024, 6144, false};
  const StreamCase tiled{"tiled", 3, 1024, 1024, true};
  for(const auto& streamCase : {singleTile, tiled})
  {
    std::string name = streamCase.name;
    std::vector<uint8_t> compressed;
    expectNoThreads(name + " compress", [&] {
      compressed = compress(streamCase);
      return !compressed.empty();
    });
    if(compressed.empty())
      continue;
    std::vector<uint8_t> reference;
    expectNoThreads(name + " whole decompress", [&] {
      reference = decompressWhole(compressed);
      return !reference.empty();
    });
    expectNoThreads(name + " swath copies", [&] { return copySwaths(compressed) == reference; });
    expectNoThreads(name + " swaths reduce 2", [&] { return waitForSwaths(compressed, 2); });
    expectNoThreads(name + " destroy after first swath",
                    [&] { return destroyAfterFirstSwath(compressed); });
    for(uint8_t reduce : {0, 2})
      expectNoThreads(name + " region reduce " + std::to_string(reduce),
                      [&] { return decompressRegion(compressed, reduce); });
    if(!streamCase.tiled)
      continue;
    expectNoThreads(name + " decompress tile", [&] { return decompressFirstTile(compressed); });
    auto corrupted = withTileFiveIndexOutOfRange(compressed);
    expectNoThreads(name + " corrupt tile fails a swath wait",
                    [&] { return !corrupted.empty() && !waitForSwaths(corrupted, 0); });
  }

  grk_deinitialize();
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
