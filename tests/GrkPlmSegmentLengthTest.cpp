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
#include <iterator>
#include <vector>

#include "grok.h"
#include "NoiseSample.h"

namespace
{
const uint32_t IMAGE_SIZE = 64;

std::vector<uint8_t> compress(void)
{
  grk_image_comp compParams = {};
  compParams.dx = 1;
  compParams.dy = 1;
  compParams.w = IMAGE_SIZE;
  compParams.h = IMAGE_SIZE;
  compParams.prec = 8;
  grk_image* image = grk_image_new(1, &compParams, GRK_CLRSPC_GRAY, true);
  if(!image)
    return {};
  const auto& comp = image->comps[0];
  auto data = static_cast<int32_t*>(comp.data);
  for(uint32_t y = 0; y < comp.h; ++y)
    for(uint32_t x = 0; x < comp.w; ++x)
      data[(size_t)y * comp.stride + x] = noiseSample(x, y);

  grk_cparameters parameters = {};
  grk_compress_set_default_params(&parameters);
  parameters.cod_format = GRK_FMT_J2K;

  std::vector<uint8_t> codestream(IMAGE_SIZE * IMAGE_SIZE * 4);
  grk_stream_params streamParams = {};
  streamParams.buf = codestream.data();
  streamParams.buf_len = codestream.size();
  grk_object* codec = grk_compress_init(&streamParams, &parameters, image);
  codestream.resize(codec ? grk_compress(codec, nullptr) : 0);
  if(codec)
    grk_object_unref(codec);
  grk_object_unref(&image->obj);
  return codestream;
}

const uint32_t MAX_RECORD_LENGTHS = 255;
std::vector<uint8_t> insertPLM(std::vector<uint8_t> codestream, uint32_t bodyLength)
{
  const uint32_t segmentLength = bodyLength + 2;
  const uint8_t zplm = 0;
  std::vector<uint8_t> segment = {0xFF, 0x57, (uint8_t)(segmentLength >> 8), (uint8_t)segmentLength,
                                  zplm};
  for(uint32_t bytesLeft = bodyLength - 1; bytesLeft > 0;)
  {
    const uint32_t nplm = std::min(MAX_RECORD_LENGTHS, bytesLeft - 1);
    segment.push_back((uint8_t)nplm);
    segment.insert(segment.end(), nplm, 1);
    bytesLeft -= nplm + 1;
  }
  const uint8_t sot[] = {0xFF, 0x90};
  const auto firstTilePart =
      std::search(codestream.begin(), codestream.end(), std::begin(sot), std::end(sot));
  codestream.insert(firstTilePart, segment.begin(), segment.end());
  return codestream;
}

bool decodeMatchesSource(std::vector<uint8_t> codestream)
{
  grk_stream_params streamParams = {};
  streamParams.buf = codestream.data();
  streamParams.buf_len = codestream.size();
  grk_decompress_parameters params = {};
  grk_object* codec = grk_decompress_init(&streamParams, &params);
  if(!codec)
    return false;
  grk_header_info header = {};
  bool ok = grk_decompress_read_header(codec, &header) && grk_decompress(codec, nullptr);
  grk_image* image = ok ? grk_decompress_get_image(codec) : nullptr;
  ok = image && image->comps[0].data && image->comps[0].w == IMAGE_SIZE &&
       image->comps[0].h == IMAGE_SIZE;
  for(uint32_t y = 0; ok && y < IMAGE_SIZE; ++y)
    for(uint32_t x = 0; ok && x < IMAGE_SIZE; ++x)
    {
      const auto& comp = image->comps[0];
      const size_t index = (size_t)y * comp.stride + x;
      const int32_t sample = comp.data_type == GRK_INT_16 ? static_cast<int16_t*>(comp.data)[index]
                                                          : static_cast<int32_t*>(comp.data)[index];
      ok = sample == noiseSample(x, y);
    }
  grk_object_unref(codec);
  return ok;
}
} // namespace

int main(void)
{
  grk_initialize(nullptr, 0, nullptr);
  const auto codestream = compress();
  bool ok = !codestream.empty();
  // MarkerScratch allocates 4096 bytes, so asan only reports reads past a body of that length
  for(uint32_t bodyLength : {2U, 4096U})
  {
    if(ok && !decodeMatchesSource(insertPLM(codestream, bodyLength)))
    {
      fprintf(stderr, "decode with a %u byte PLM body failed\n", bodyLength);
      ok = false;
    }
  }
  grk_deinitialize();
  return ok ? 0 : 1;
}
