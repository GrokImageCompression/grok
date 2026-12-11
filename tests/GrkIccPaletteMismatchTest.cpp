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

#include <cstdio>
#include <vector>

#include "grok.h"

static bool decodeSamples(const char* path, GRK_SUPPORTED_FILE_FMT format,
                          std::vector<int32_t>& samples)
{
  grk_decompress_parameters params = {};
  grk_stream_params streamParams = {};
  streamParams.is_read_stream = true;
  snprintf(streamParams.file, sizeof(streamParams.file), "%s", path);

  grk_object* codec = grk_decompress_init(&streamParams, &params);
  if(!codec)
  {
    fprintf(stderr, "grk_decompress_init failed\n");
    return false;
  }
  bool ok = false;
  grk_header_info headerInfo = {};
  headerInfo.decompress_fmt = format;
  if(!grk_decompress_read_header(codec, &headerInfo))
    fprintf(stderr, "grk_decompress_read_header failed\n");
  else if(!grk_decompress(codec, nullptr))
    fprintf(stderr, "grk_decompress failed\n");
  else
  {
    grk_image* image = grk_decompress_get_image(codec);
    if(image->numcomps != 1)
      fprintf(stderr, "expected one component after the palette, got %u\n", image->numcomps);
    else if(image->comps->data_type != GRK_INT_32)
      fprintf(stderr, "expected 32 bit samples\n");
    else
    {
      auto comp = image->comps;
      auto data = (int32_t*)comp->data;
      for(uint32_t y = 0; y < comp->h; ++y)
        for(uint32_t x = 0; x < comp->w; ++x)
          samples.push_back(data[(size_t)y * comp->stride + x]);
      ok = true;
    }
  }
  grk_object_unref(codec);
  return ok;
}

int main(int argc, char** argv)
{
  if(argc < 2)
  {
    fprintf(stderr, "usage: %s <jp2 with RGB ICC profile and one channel palette>\n", argv[0]);
    return 1;
  }
  grk_initialize(nullptr, 0, nullptr);

  // PNG output stores the ICC profile, so the samples are the palette values
  std::vector<int32_t> paletteSamples;
  // RAW output cannot store the ICC profile, so grok applies a profile that matches the image
  std::vector<int32_t> rawSamples;
  bool ok = decodeSamples(argv[1], GRK_FMT_PNG, paletteSamples) &&
            decodeSamples(argv[1], GRK_FMT_RAW, rawSamples);
  if(ok && rawSamples != paletteSamples)
  {
    fprintf(stderr, "RGB ICC profile was applied to the single palette channel\n");
    ok = false;
  }
  grk_deinitialize();
  return ok ? 0 : 1;
}
