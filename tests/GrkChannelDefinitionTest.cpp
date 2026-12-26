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

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "grok.h"

namespace
{
constexpr uint16_t kNumComps = 3;
constexpr uint32_t kSize = 8;
constexpr int32_t kSamples[kNumComps] = {10, 20, 30};
constexpr uint16_t kMaxDescriptions = 65535;

uint32_t g_warnings = 0;

void countWarning(const char*, void*)
{
  ++g_warnings;
}

void discardLog(const char*, void*) {}

std::vector<uint8_t> compressJp2(uint32_t tileSize)
{
  grk_image_comp components[kNumComps] = {};
  for(auto& component : components)
  {
    component.w = kSize;
    component.h = kSize;
    component.dx = 1;
    component.dy = 1;
    component.prec = 8;
  }
  auto image = grk_image_new(kNumComps, components, GRK_CLRSPC_SRGB, true);
  if(!image)
    return {};
  for(uint16_t compno = 0; compno < kNumComps; ++compno)
  {
    auto comp = image->comps + compno;
    auto data = (int32_t*)comp->data;
    for(uint32_t y = 0; y < comp->h; ++y)
      for(uint32_t x = 0; x < comp->w; ++x)
        data[(size_t)y * comp->stride + x] = kSamples[compno];
  }

  grk_cparameters params;
  grk_compress_set_default_params(&params);
  params.cod_format = GRK_FMT_JP2;
  params.tile_size_on = true;
  params.t_width = tileSize;
  params.t_height = tileSize;
  std::vector<uint8_t> file(1 << 16);
  grk_stream_params stream = {};
  stream.buf = file.data();
  stream.buf_len = file.size();
  auto codec = grk_compress_init(&stream, &params, image);
  uint64_t length = codec ? grk_compress(codec, nullptr) : 0;
  grk_object_unref(codec);
  grk_object_unref(&image->obj);
  file.resize(length);
  return file;
}

void appendBigEndian(std::vector<uint8_t>& bytes, uint32_t value, uint32_t numBytes)
{
  for(uint32_t i = numBytes; i > 0; --i)
    bytes.push_back((uint8_t)(value >> (8 * (i - 1))));
}

uint32_t readLength(const uint8_t* bytes)
{
  return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) |
         bytes[3];
}

std::vector<uint8_t>
    insertChannelDefinition(const std::vector<uint8_t>& file,
                            const std::vector<grk_channel_description>& descriptions)
{
  std::vector<uint8_t> box;
  appendBigEndian(box, (uint32_t)(10 + 6 * descriptions.size()), 4);
  for(char letter : {'c', 'd', 'e', 'f'})
    box.push_back((uint8_t)letter);
  appendBigEndian(box, (uint32_t)descriptions.size(), 2);
  for(const auto& description : descriptions)
  {
    appendBigEndian(box, description.channel, 2);
    appendBigEndian(box, description.typ, 2);
    appendBigEndian(box, description.asoc, 2);
  }

  for(size_t offset = 0; offset + 8 <= file.size();)
  {
    uint32_t length = readLength(&file[offset]);
    if(memcmp(&file[offset + 4], "jp2h", 4) == 0)
    {
      std::vector<uint8_t> result(file.begin(), file.begin() + (ptrdiff_t)offset);
      appendBigEndian(result, length + (uint32_t)box.size(), 4);
      auto headerEnd = file.begin() + (ptrdiff_t)(offset + length);
      result.insert(result.end(), file.begin() + (ptrdiff_t)(offset + 4), headerEnd);
      result.insert(result.end(), box.begin(), box.end());
      result.insert(result.end(), headerEnd, file.end());
      return result;
    }
    if(length < 8)
      break;
    offset += length;
  }
  return {};
}

std::vector<uint8_t>
    fileWithDescriptions(size_t count,
                         const std::function<grk_channel_description(uint16_t)>& descriptionAt)
{
  std::vector<grk_channel_description> descriptions;
  for(size_t i = 0; i < count; ++i)
    descriptions.push_back(descriptionAt((uint16_t)i));
  return insertChannelDefinition(compressJp2(kSize), descriptions);
}

grk_object* readHeader(std::vector<uint8_t>& file)
{
  grk_decompress_parameters params = {};
  grk_stream_params stream = {};
  stream.buf = file.data();
  stream.buf_len = file.size();
  auto codec = grk_decompress_init(&stream, &params);
  grk_header_info header = {};
  if(codec && grk_decompress_read_header(codec, &header))
    return codec;
  grk_object_unref(codec);
  return nullptr;
}

bool headerIsRead(std::vector<uint8_t>& file)
{
  auto codec = readHeader(file);
  bool isRead = codec != nullptr;
  grk_object_unref(codec);
  return isRead;
}

struct ExpectedComponent
{
  int32_t sample;
  GRK_CHANNEL_TYPE type;
};

bool componentsMatch(const grk_image* image, const std::vector<ExpectedComponent>& expected)
{
  if(!image || image->numcomps != expected.size())
  {
    fprintf(stderr, "image is missing or has the wrong number of components\n");
    return false;
  }
  for(uint16_t compno = 0; compno < image->numcomps; ++compno)
  {
    const auto& comp = image->comps[compno];
    if(!comp.data)
    {
      fprintf(stderr, "component %u has no samples\n", compno);
      return false;
    }
    int32_t sample = comp.data_type == GRK_INT_16 ? *(int16_t*)comp.data : *(int32_t*)comp.data;
    if(sample != expected[compno].sample || comp.type != expected[compno].type)
    {
      fprintf(stderr, "component %u is %d with type %d, expected %d with type %d\n", compno, sample,
              (int)comp.type, expected[compno].sample, (int)expected[compno].type);
      return false;
    }
  }
  return true;
}

bool decodesTo(std::vector<uint8_t>& file, const std::vector<ExpectedComponent>& expected)
{
  auto codec = readHeader(file);
  bool matches = codec && grk_decompress(codec, nullptr) &&
                 componentsMatch(grk_decompress_get_image(codec), expected);
  grk_object_unref(codec);
  return matches;
}

bool componentsFollowAssociations()
{
  const std::vector<grk_channel_description> descriptions = {{0, GRK_CHANNEL_TYPE_COLOUR, 2},
                                                             {1, GRK_CHANNEL_TYPE_COLOUR, 3},
                                                             {2, GRK_CHANNEL_TYPE_COLOUR, 1}};
  auto file = insertChannelDefinition(compressJp2(kSize), descriptions);
  return decodesTo(file, {{kSamples[2], GRK_CHANNEL_TYPE_COLOUR},
                          {kSamples[0], GRK_CHANNEL_TYPE_COLOUR},
                          {kSamples[1], GRK_CHANNEL_TYPE_COLOUR}});
}

bool alphaTypeMovesWithAlphaSamples()
{
  const std::vector<grk_channel_description> descriptions = {{0, GRK_CHANNEL_TYPE_OPACITY, 0},
                                                             {1, GRK_CHANNEL_TYPE_COLOUR, 1},
                                                             {2, GRK_CHANNEL_TYPE_COLOUR, 2}};
  auto file = insertChannelDefinition(compressJp2(kSize), descriptions);
  return decodesTo(file, {{kSamples[1], GRK_CHANNEL_TYPE_COLOUR},
                          {kSamples[2], GRK_CHANNEL_TYPE_COLOUR},
                          {kSamples[0], GRK_CHANNEL_TYPE_OPACITY}});
}

bool everyTileFollowsAssociations()
{
  const std::vector<grk_channel_description> descriptions = {{0, GRK_CHANNEL_TYPE_COLOUR, 2},
                                                             {1, GRK_CHANNEL_TYPE_COLOUR, 1},
                                                             {2, GRK_CHANNEL_TYPE_COLOUR, 3}};
  auto file = insertChannelDefinition(compressJp2(kSize / 2), descriptions);
  auto codec = readHeader(file);
  bool matches = codec != nullptr;
  for(uint16_t tileIndex = 0; matches && tileIndex < 4; ++tileIndex)
    matches = grk_decompress_tile(codec, tileIndex) &&
              componentsMatch(grk_decompress_get_tile_image(codec, tileIndex, true),
                              {{kSamples[1], GRK_CHANNEL_TYPE_COLOUR},
                               {kSamples[0], GRK_CHANNEL_TYPE_COLOUR},
                               {kSamples[2], GRK_CHANNEL_TYPE_COLOUR}});
  grk_object_unref(codec);
  return matches;
}

bool conflictingTypesAreRejected()
{
  const std::vector<grk_channel_description> descriptions = {{0, GRK_CHANNEL_TYPE_COLOUR, 1},
                                                             {1, GRK_CHANNEL_TYPE_COLOUR, 2},
                                                             {2, GRK_CHANNEL_TYPE_COLOUR, 3},
                                                             {0, GRK_CHANNEL_TYPE_OPACITY, 0}};
  auto file = insertChannelDefinition(compressJp2(kSize), descriptions);
  return !headerIsRead(file);
}

bool missingChannelIsRejected()
{
  const std::vector<grk_channel_description> descriptions = {{0, GRK_CHANNEL_TYPE_COLOUR, 1},
                                                             {2, GRK_CHANNEL_TYPE_COLOUR, 3}};
  auto file = insertChannelDefinition(compressJp2(kSize), descriptions);
  return !headerIsRead(file);
}

bool sharedPairWarnsOncePerChannel()
{
  constexpr uint16_t count = 1000;
  auto file = fileWithDescriptions(
      count, [](uint16_t i) { return grk_channel_description{i, GRK_CHANNEL_TYPE_COLOUR, 1}; });
  g_warnings = 0;
  if(!headerIsRead(file))
    return false;
  if(g_warnings != count - 1)
    fprintf(stderr, "%u warnings for %u channels\n", g_warnings, count);
  return g_warnings == count - 1;
}

bool distinctChannelsAreReadInTime()
{
  auto file = fileWithDescriptions(kMaxDescriptions, [](uint16_t i) {
    return grk_channel_description{i, GRK_CHANNEL_TYPE_UNSPECIFIED, GRK_CHANNEL_ASSOC_UNASSOCIATED};
  });
  for(uint32_t repeat = 0; repeat < 100; ++repeat)
  {
    if(!headerIsRead(file))
      return false;
  }
  return true;
}

bool repeatedSwapsDecodeInTime()
{
  auto file = fileWithDescriptions(kMaxDescriptions, [](uint16_t i) {
    return grk_channel_description{0, GRK_CHANNEL_TYPE_COLOUR, (uint16_t)(i % 2 == 0 ? 2 : 1)};
  });
  for(uint32_t repeat = 0; repeat < 100; ++repeat)
  {
    if(!decodesTo(file, {{kSamples[1], GRK_CHANNEL_TYPE_COLOUR},
                         {kSamples[0], GRK_CHANNEL_TYPE_COLOUR},
                         {kSamples[2], GRK_CHANNEL_TYPE_COLOUR}}))
      return false;
  }
  return true;
}

struct TestCase
{
  const char* name;
  bool (*run)();
};

constexpr TestCase kTestCases[] = {
    {"components_follow_associations", componentsFollowAssociations},
    {"alpha_type_moves_with_alpha_samples", alphaTypeMovesWithAlphaSamples},
    {"every_tile_follows_associations", everyTileFollowsAssociations},
    {"conflicting_types_are_rejected", conflictingTypesAreRejected},
    {"missing_channel_is_rejected", missingChannelIsRejected},
    {"shared_pair_warns_once_per_channel", sharedPairWarnsOncePerChannel},
    {"distinct_channels_are_read_in_time", distinctChannelsAreReadInTime},
    {"repeated_swaps_decode_in_time", repeatedSwapsDecodeInTime}};
} // namespace

int main(int argc, char** argv)
{
  if(argc != 2)
  {
    fprintf(stderr, "usage: %s <test case>\n", argv[0]);
    return 1;
  }
  grk_msg_handlers handlers = {};
  handlers.info_callback = discardLog;
  handlers.debug_callback = discardLog;
  handlers.trace_callback = discardLog;
  handlers.warn_callback = countWarning;
  handlers.error_callback = discardLog;
  grk_set_msg_handlers(handlers);
  grk_initialize(nullptr, 1, nullptr);

  for(const auto& testCase : kTestCases)
  {
    if(std::string(argv[1]) != testCase.name)
      continue;
    bool passed = testCase.run();
    if(!passed)
      fprintf(stderr, "FAIL %s\n", testCase.name);
    grk_deinitialize();
    return passed ? 0 : 1;
  }
  fprintf(stderr, "unknown test case %s\n", argv[1]);
  grk_deinitialize();
  return 1;
}
