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
#include <cstring>
#include <fstream>
#include <string>
#include <filesystem>
#include <vector>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "grok.h"
#include "spdlog/spdlog.h"
#include "GrkMJ2Test.h"

template<size_t N>
static void safe_strcpy(char (&dest)[N], const char* src)
{
  size_t len = strnlen(src, N - 1);
  memcpy(dest, src, len);
  dest[len] = '\0';
}

static int32_t readPixel(const grk_image_comp& comp, uint32_t index)
{
  if(comp.data_type == GRK_INT_16)
    return static_cast<int16_t*>(comp.data)[index];
  return static_cast<int32_t*>(comp.data)[index];
}

namespace grk
{

static constexpr uint32_t kFrameWidth = 32;
static constexpr uint32_t kFrameHeight = 32;
static constexpr uint32_t kNumFrames = 4;

static grk_image* createTestFrame(uint32_t frameIndex, bool rgb)
{
  uint16_t numcomps = rgb ? 3 : 1;
  std::vector<grk_image_comp> comps(numcomps);
  for(uint16_t c = 0; c < numcomps; ++c)
  {
    comps[c].dx = 1;
    comps[c].dy = 1;
    comps[c].w = kFrameWidth;
    comps[c].h = kFrameHeight;
    comps[c].prec = 8;
    comps[c].sgnd = 0;
  }

  auto* image =
      grk_image_new(numcomps, comps.data(), rgb ? GRK_CLRSPC_SRGB : GRK_CLRSPC_GRAY, true);
  if(!image)
    return nullptr;

  // Fill with a per-frame deterministic pattern
  for(uint16_t c = 0; c < numcomps; ++c)
  {
    auto* data = static_cast<int32_t*>(image->comps[c].data);
    for(uint32_t i = 0; i < kFrameWidth * kFrameHeight; ++i)
      data[i] = static_cast<int32_t>((i + frameIndex * 37 + c * 71) % 256);
  }
  return image;
}

static bool verifyFramePixels(const grk_image* image, uint32_t frameIndex, bool rgb)
{
  uint16_t numcomps = rgb ? 3 : 1;
  if(image->numcomps != numcomps)
  {
    spdlog::error("Frame {}: expected {} components, got {}", frameIndex, numcomps,
                  image->numcomps);
    return false;
  }
  if(image->comps[0].w != kFrameWidth || image->comps[0].h != kFrameHeight)
  {
    spdlog::error("Frame {}: unexpected dimensions {}x{}", frameIndex, image->comps[0].w,
                  image->comps[0].h);
    return false;
  }
  for(uint16_t c = 0; c < numcomps; ++c)
  {
    if(!image->comps[c].data)
    {
      spdlog::error("Frame {} component {}: null data", frameIndex, c);
      return false;
    }
    for(uint32_t i = 0; i < kFrameWidth * kFrameHeight; ++i)
    {
      int32_t expected = static_cast<int32_t>((i + frameIndex * 37 + c * 71) % 256);
      int32_t got = readPixel(image->comps[c], i);
      if(got != expected)
      {
        spdlog::error("Frame {} comp {} pixel {}: expected {}, got {}", frameIndex, c, i, expected,
                      got);
        return false;
      }
    }
  }
  return true;
}

//==============================================================================
// Test 1: MJ2 grayscale round-trip (lossless)
//==============================================================================
static int testMJ2GrayRoundTrip(const std::string& tmpDir)
{
  spdlog::info("=== Test: MJ2 grayscale round-trip ===");

  std::string mj2Path = tmpDir + "/gray_test.mj2";

  // Compress frames
  grk_cparameters cparams{};
  grk_compress_set_default_params(&cparams);
  cparams.cod_format = GRK_FMT_MJ2;
  cparams.irreversible = false;
  cparams.numlayers = 1;
  cparams.layer_rate[0] = 0;

  grk_object* codec = nullptr;
  for(uint32_t f = 0; f < kNumFrames; ++f)
  {
    grk_image* image = createTestFrame(f, false);
    if(!image)
    {
      spdlog::error("Failed to create frame {}", f);
      if(codec)
        grk_object_unref(codec);
      return 1;
    }

    if(f == 0)
    {
      grk_stream_params streamParams{};
      safe_strcpy(streamParams.file, mj2Path.c_str());
      codec = grk_compress_init(&streamParams, &cparams, image);
      if(!codec)
      {
        spdlog::error("Failed to init MJ2 compressor");
        grk_object_unref(&image->obj);
        return 1;
      }
      if(!grk_compress(codec, nullptr))
      {
        spdlog::error("Failed to compress first frame");
        grk_object_unref(&image->obj);
        grk_object_unref(codec);
        return 1;
      }
    }
    else
    {
      if(!grk_compress_frame(codec, image, nullptr))
      {
        spdlog::error("Failed to compress frame {}", f);
        grk_object_unref(&image->obj);
        grk_object_unref(codec);
        return 1;
      }
    }
    grk_object_unref(&image->obj);
  }

  if(!grk_compress_finish(codec))
  {
    spdlog::error("Failed to finalize MJ2");
    grk_object_unref(codec);
    return 1;
  }
  grk_object_unref(codec);
  codec = nullptr;

  // Decompress and verify
  grk_stream_params streamParams{};
  safe_strcpy(streamParams.file, mj2Path.c_str());
  grk_decompress_parameters dparams{};
  codec = grk_decompress_init(&streamParams, &dparams);
  if(!codec)
  {
    spdlog::error("Failed to init MJ2 decompressor");
    return 1;
  }

  grk_header_info headerInfo{};
  if(!grk_decompress_read_header(codec, &headerInfo))
  {
    spdlog::error("Failed to read MJ2 header");
    grk_object_unref(codec);
    return 1;
  }

  if(!grk_decompress(codec, nullptr))
  {
    spdlog::error("Failed to decompress MJ2");
    grk_object_unref(codec);
    return 1;
  }

  uint32_t numSamples = grk_decompress_num_samples(codec);
  if(numSamples != kNumFrames)
  {
    spdlog::error("Expected {} frames, got {}", kNumFrames, numSamples);
    grk_object_unref(codec);
    return 1;
  }

  for(uint32_t s = 0; s < numSamples; ++s)
  {
    auto* img = grk_decompress_get_sample_image(codec, s);
    if(!img)
    {
      spdlog::error("Failed to get sample image {}", s);
      grk_object_unref(codec);
      return 1;
    }
    if(!verifyFramePixels(img, s, false))
    {
      grk_object_unref(codec);
      return 1;
    }
  }

  grk_object_unref(codec);
  spdlog::info("MJ2 grayscale round-trip: PASSED ({} frames)", kNumFrames);
  return 0;
}

//==============================================================================
// Test 2: MJ2 RGB round-trip (lossless)
//==============================================================================
static int testMJ2RGBRoundTrip(const std::string& tmpDir)
{
  spdlog::info("=== Test: MJ2 RGB round-trip ===");

  std::string mj2Path = tmpDir + "/rgb_test.mj2";

  grk_cparameters cparams{};
  grk_compress_set_default_params(&cparams);
  cparams.cod_format = GRK_FMT_MJ2;
  cparams.irreversible = false;
  cparams.numlayers = 1;
  cparams.layer_rate[0] = 0;
  cparams.mct = 1;

  grk_object* codec = nullptr;
  for(uint32_t f = 0; f < kNumFrames; ++f)
  {
    grk_image* image = createTestFrame(f, true);
    if(!image)
    {
      spdlog::error("Failed to create RGB frame {}", f);
      if(codec)
        grk_object_unref(codec);
      return 1;
    }

    if(f == 0)
    {
      grk_stream_params streamParams{};
      safe_strcpy(streamParams.file, mj2Path.c_str());
      codec = grk_compress_init(&streamParams, &cparams, image);
      if(!codec)
      {
        spdlog::error("Failed to init RGB MJ2 compressor");
        grk_object_unref(&image->obj);
        return 1;
      }
      if(!grk_compress(codec, nullptr))
      {
        spdlog::error("Failed to compress first RGB frame");
        grk_object_unref(&image->obj);
        grk_object_unref(codec);
        return 1;
      }
    }
    else
    {
      if(!grk_compress_frame(codec, image, nullptr))
      {
        spdlog::error("Failed to compress RGB frame {}", f);
        grk_object_unref(&image->obj);
        grk_object_unref(codec);
        return 1;
      }
    }
    grk_object_unref(&image->obj);
  }

  if(!grk_compress_finish(codec))
  {
    spdlog::error("Failed to finalize RGB MJ2");
    grk_object_unref(codec);
    return 1;
  }
  grk_object_unref(codec);
  codec = nullptr;

  // Decompress and verify
  grk_stream_params streamParams{};
  safe_strcpy(streamParams.file, mj2Path.c_str());
  grk_decompress_parameters dparams{};
  codec = grk_decompress_init(&streamParams, &dparams);
  if(!codec)
  {
    spdlog::error("Failed to init RGB MJ2 decompressor");
    return 1;
  }

  grk_header_info headerInfo{};
  if(!grk_decompress_read_header(codec, &headerInfo))
  {
    spdlog::error("Failed to read RGB MJ2 header");
    grk_object_unref(codec);
    return 1;
  }

  if(!grk_decompress(codec, nullptr))
  {
    spdlog::error("Failed to decompress RGB MJ2");
    grk_object_unref(codec);
    return 1;
  }

  uint32_t numSamples = grk_decompress_num_samples(codec);
  if(numSamples != kNumFrames)
  {
    spdlog::error("RGB: expected {} frames, got {}", kNumFrames, numSamples);
    grk_object_unref(codec);
    return 1;
  }

  for(uint32_t s = 0; s < numSamples; ++s)
  {
    auto* img = grk_decompress_get_sample_image(codec, s);
    if(!img)
    {
      spdlog::error("RGB: failed to get sample image {}", s);
      grk_object_unref(codec);
      return 1;
    }
    if(!verifyFramePixels(img, s, true))
    {
      grk_object_unref(codec);
      return 1;
    }
  }

  grk_object_unref(codec);
  spdlog::info("MJ2 RGB round-trip: PASSED ({} frames)", kNumFrames);
  return 0;
}

//==============================================================================
// Test 3: MJ2 single-frame edge case
//==============================================================================
static int compressSingleFrame(const std::string& mj2Path)
{
  grk_cparameters cparams{};
  grk_compress_set_default_params(&cparams);
  cparams.cod_format = GRK_FMT_MJ2;
  cparams.irreversible = false;
  cparams.numlayers = 1;
  cparams.layer_rate[0] = 0;

  grk_image* image = createTestFrame(0, false);
  if(!image)
  {
    spdlog::error("Failed to create single frame");
    return 1;
  }

  grk_stream_params streamParams{};
  safe_strcpy(streamParams.file, mj2Path.c_str());
  auto* codec = grk_compress_init(&streamParams, &cparams, image);
  if(!codec)
  {
    spdlog::error("Failed to init single-frame compressor");
    grk_object_unref(&image->obj);
    return 1;
  }

  if(!grk_compress(codec, nullptr))
  {
    spdlog::error("Failed to compress single frame");
    grk_object_unref(&image->obj);
    grk_object_unref(codec);
    return 1;
  }
  grk_object_unref(&image->obj);

  if(!grk_compress_finish(codec))
  {
    spdlog::error("Failed to finalize single-frame MJ2");
    grk_object_unref(codec);
    return 1;
  }
  grk_object_unref(codec);
  return 0;
}

static int verifySingleFrame(const std::string& mj2Path)
{
  grk_stream_params streamParams{};
  safe_strcpy(streamParams.file, mj2Path.c_str());
  grk_decompress_parameters dparams{};
  auto* codec = grk_decompress_init(&streamParams, &dparams);
  if(!codec)
  {
    spdlog::error("Failed to init single-frame decompressor");
    return 1;
  }

  grk_header_info headerInfo{};
  if(!grk_decompress_read_header(codec, &headerInfo))
  {
    spdlog::error("Failed to read single-frame MJ2 header");
    grk_object_unref(codec);
    return 1;
  }

  if(!grk_decompress(codec, nullptr))
  {
    spdlog::error("Failed to decompress single-frame MJ2");
    grk_object_unref(codec);
    return 1;
  }

  uint32_t numSamples = grk_decompress_num_samples(codec);
  if(numSamples != 1)
  {
    spdlog::error("Single-frame: expected 1 sample, got {}", numSamples);
    grk_object_unref(codec);
    return 1;
  }

  auto* img = grk_decompress_get_sample_image(codec, 0);
  if(!img)
  {
    spdlog::error("Single-frame: failed to get sample image");
    grk_object_unref(codec);
    return 1;
  }

  if(!verifyFramePixels(img, 0, false))
  {
    grk_object_unref(codec);
    return 1;
  }

  grk_object_unref(codec);
  return 0;
}

static int testMJ2SingleFrame(const std::string& tmpDir)
{
  spdlog::info("=== Test: MJ2 single-frame ===");

  std::string mj2Path = tmpDir + "/single_frame.mj2";
  if(compressSingleFrame(mj2Path) || verifySingleFrame(mj2Path))
    return 1;

  spdlog::info("MJ2 single-frame: PASSED");
  return 0;
}

// regression for an OSS-Fuzz null write: mdhd before any tkhd dereferenced a null track
static void appendBox(std::vector<uint8_t>& out, const char* type,
                      const std::vector<uint8_t>& payload)
{
  uint32_t length = static_cast<uint32_t>(8 + payload.size());
  for(int shift = 24; shift >= 0; shift -= 8)
    out.push_back(static_cast<uint8_t>(length >> shift));
  out.insert(out.end(), type, type + 4);
  out.insert(out.end(), payload.begin(), payload.end());
}

static int testMJ2TrackBoxBeforeTkhd(const std::string& tmpDir)
{
  spdlog::info("=== Test: MJ2 track box before tkhd ===");

  static constexpr size_t kMdhdPayloadSize = 24;
  std::vector<uint8_t> stream;
  appendBox(stream, "jP  ", {0x0d, 0x0a, 0x87, 0x0a});
  std::vector<uint8_t> ftyp;
  for(const char* brand : {"mj2 ", "\0\0\0\0", "mj2 "})
    ftyp.insert(ftyp.end(), brand, brand + 4);
  appendBox(stream, "ftyp", ftyp);
  appendBox(stream, "mdhd", std::vector<uint8_t>(kMdhdPayloadSize, 0));

  std::string mj2Path = tmpDir + "/mdhd_before_tkhd.mj2";
  {
    FILE* file = fopen(mj2Path.c_str(), "wb");
    if(!file || fwrite(stream.data(), 1, stream.size(), file) != stream.size())
    {
      spdlog::error("Failed to write {}", mj2Path);
      if(file)
        fclose(file);
      return 1;
    }
    fclose(file);
  }

  grk_stream_params streamParams{};
  safe_strcpy(streamParams.file, mj2Path.c_str());
  grk_decompress_parameters dparams{};
  auto* codec = grk_decompress_init(&streamParams, &dparams);
  if(!codec)
  {
    spdlog::error("Failed to init decompressor for mdhd-before-tkhd stream");
    return 1;
  }

  grk_header_info headerInfo{};
  bool headerRead = grk_decompress_read_header(codec, &headerInfo);
  grk_object_unref(codec);
  if(headerRead)
  {
    spdlog::error("mdhd before tkhd: header read should fail");
    return 1;
  }

  spdlog::info("MJ2 track box before tkhd: PASSED");
  return 0;
}

class GuardedBuffer
{
public:
  explicit GuardedBuffer(const std::vector<uint8_t>& bytes) : size_(bytes.size())
  {
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    pageBytes_ = info.dwPageSize;
#else
    pageBytes_ = (size_t)sysconf(_SC_PAGESIZE);
#endif
    const size_t dataBytes = (size_ + pageBytes_ - 1) / pageBytes_ * pageBytes_;
    totalBytes_ = dataBytes + pageBytes_;
#ifdef _WIN32
    base_ = (uint8_t*)VirtualAlloc(nullptr, totalBytes_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    DWORD previous;
    if(!base_ || !VirtualProtect(base_ + dataBytes, pageBytes_, PAGE_NOACCESS, &previous))
      throw std::runtime_error("guard page setup failed");
#else
    void* mapped =
        mmap(nullptr, totalBytes_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if(mapped == MAP_FAILED)
      throw std::runtime_error("guard page setup failed");
    base_ = (uint8_t*)mapped;
    if(mprotect(base_ + dataBytes, pageBytes_, PROT_NONE) != 0)
      throw std::runtime_error("guard page setup failed");
#endif
    // reads past the last byte fault on the inaccessible page
    data_ = base_ + dataBytes - size_;
    memcpy(data_, bytes.data(), size_);
  }
  ~GuardedBuffer()
  {
#ifdef _WIN32
    VirtualFree(base_, 0, MEM_RELEASE);
#else
    munmap(base_, totalBytes_);
#endif
  }
  GuardedBuffer(const GuardedBuffer&) = delete;
  GuardedBuffer& operator=(const GuardedBuffer&) = delete;
  uint8_t* data() const
  {
    return data_;
  }
  size_t size() const
  {
    return size_;
  }

private:
  size_t size_;
  size_t pageBytes_ = 0;
  size_t totalBytes_ = 0;
  uint8_t* base_ = nullptr;
  uint8_t* data_ = nullptr;
};

static void appendUint32(std::vector<uint8_t>& out, uint32_t value)
{
  for(int shift = 24; shift >= 0; shift -= 8)
    out.push_back(static_cast<uint8_t>(value >> shift));
}

static int testMJ2ShortUrlBox()
{
  spdlog::info("=== Test: MJ2 short url box ===");

  static constexpr size_t kTkhdPayloadSize = 84;
  std::vector<uint8_t> tkhd(kTkhdPayloadSize, 0);
  tkhd[3] = 1;
  tkhd[15] = 1;
  tkhd[79] = 16;
  tkhd[83] = 16;

  std::vector<uint8_t> dref;
  appendUint32(dref, 0);
  appendUint32(dref, 1);
  appendUint32(dref, 8);
  dref.insert(dref.end(), {'u', 'r', 'l', ' '});
  appendUint32(dref, 0);

  std::vector<uint8_t> dinf, minf, mdia, trak, moov;
  appendBox(dinf, "dref", dref);
  appendBox(minf, "dinf", dinf);
  appendBox(mdia, "minf", minf);
  appendBox(trak, "tkhd", tkhd);
  appendBox(trak, "mdia", mdia);
  appendBox(moov, "trak", trak);

  std::vector<uint8_t> stream;
  appendBox(stream, "jP  ", {0x0d, 0x0a, 0x87, 0x0a});
  std::vector<uint8_t> ftyp{'m', 'j', 'p', '2', 0, 0, 0, 0};
  appendBox(stream, "ftyp", ftyp);
  appendBox(stream, "moov", moov);

  GuardedBuffer buffer(stream);
  grk_stream_params streamParams{};
  streamParams.buf = buffer.data();
  streamParams.buf_len = buffer.size();
  grk_decompress_parameters dparams{};
  auto* codec = grk_decompress_init(&streamParams, &dparams);
  if(!codec)
  {
    spdlog::error("Failed to init decompressor for short url box stream");
    return 1;
  }

  grk_header_info headerInfo{};
  bool headerRead = grk_decompress_read_header(codec, &headerInfo);
  grk_object_unref(codec);
  if(headerRead)
  {
    spdlog::error("short url box: header read should fail");
    return 1;
  }

  spdlog::info("MJ2 short url box: PASSED");
  return 0;
}

static uint32_t readUint32(const std::vector<uint8_t>& bytes, size_t offset)
{
  uint32_t value = 0;
  for(size_t i = 0; i < 4; ++i)
    value = (value << 8) | bytes.at(offset + i);
  return value;
}

static void appendToSampleEntry(std::vector<uint8_t>& stream, const std::vector<uint8_t>& box)
{
  static constexpr size_t kBoxHeaderSize = 8;
  static constexpr size_t kStsdFieldsSize = 8;
  size_t begin = 0;
  size_t end = stream.size();
  for(const std::string type : {"moov", "trak", "mdia", "minf", "stbl", "stsd", "mjp2"})
  {
    while(begin < end && !std::equal(type.begin(), type.end(), stream.begin() + begin + 4))
      begin += readUint32(stream, begin);
    if(begin >= end)
      throw std::runtime_error("missing box " + type);
    uint32_t length = readUint32(stream, begin);
    end = begin + length;
    std::vector<uint8_t> grownLength;
    appendUint32(grownLength, length + static_cast<uint32_t>(box.size()));
    std::copy(grownLength.begin(), grownLength.end(), stream.begin() + begin);
    begin += kBoxHeaderSize;
    if(type == "stsd")
      begin += kStsdFieldsSize;
  }
  stream.insert(stream.begin() + end, box.begin(), box.end());
}

static int testMJ2Jp2xBox(const std::string& tmpDir)
{
  spdlog::info("=== Test: MJ2 jp2x box ===");

  std::string mj2Path = tmpDir + "/jp2x.mj2";
  if(compressSingleFrame(mj2Path))
    return 1;

  std::vector<uint8_t> stream(std::filesystem::file_size(mj2Path));
  std::fstream file(mj2Path, std::ios::in | std::ios::out | std::ios::binary);
  file.exceptions(std::ios::failbit | std::ios::badbit);
  file.read(reinterpret_cast<char*>(stream.data()), static_cast<std::streamsize>(stream.size()));

  std::vector<uint8_t> jp2x;
  appendBox(jp2x, "jp2x", {0, 0, 0, 0});
  appendToSampleEntry(stream, jp2x);
  file.seekp(0);
  file.write(reinterpret_cast<const char*>(stream.data()),
             static_cast<std::streamsize>(stream.size()));
  file.close();

  if(verifySingleFrame(mj2Path))
    return 1;

  spdlog::info("MJ2 jp2x box: PASSED");
  return 0;
}

//==============================================================================
// Entry point
//==============================================================================
int GrkMJ2Test::main([[maybe_unused]] int argc, [[maybe_unused]] char** argv)
{
  grk_initialize(nullptr, UINT32_MAX, nullptr);

  auto tmpDir = std::filesystem::temp_directory_path() / "grk_mj2_test";
  std::filesystem::create_directories(tmpDir);

  int failures = 0;
  failures += testMJ2GrayRoundTrip(tmpDir.string());
  failures += testMJ2RGBRoundTrip(tmpDir.string());
  failures += testMJ2SingleFrame(tmpDir.string());
  failures += testMJ2TrackBoxBeforeTkhd(tmpDir.string());
  failures += testMJ2ShortUrlBox();
  failures += testMJ2Jp2xBox(tmpDir.string());

  // Clean up temp files
  std::filesystem::remove_all(tmpDir);

  grk_deinitialize();

  if(failures == 0)
    spdlog::info("All MJ2 tests PASSED");
  else
    spdlog::error("{} MJ2 test(s) FAILED", failures);

  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

} // namespace grk
