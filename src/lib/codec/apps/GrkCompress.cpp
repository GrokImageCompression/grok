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

#include <cfloat>
#include <cassert>
#include <climits>
#include <cstddef>
#include <cstdlib>
#include <sstream>
#include <cinttypes>
#ifndef _WIN32
#include <cstring>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#endif /* _WIN32 */
#include <chrono>
#include <algorithm>
#include <filesystem>
#include <unordered_map>
#include "CLI/CLI.hpp"

#include "common.h"
using namespace grk;
#include "grk_apps_config.h"
#include "grok.h"
#include "compress_help.h"
#include "spdlogwrapper.h"
#include "RAWFormat.h"
#include "PNMFormat.h"
#include "PGXFormat.h"
#include "BMPFormat.h"
#ifdef GROK_HAVE_LIBJPEG
#include "JPEGFormat.h"
#endif
#ifdef GROK_HAVE_LIBTIFF
#include "TIFFFormat.h"
#endif
#ifdef GROK_HAVE_LIBPNG
#include "PNGFormat.h"
#endif
#include "convert.h"
#include "grk_string.h"
#include "spdlog/sinks/basic_file_sink.h"
#include "GrkCompress.h"
#include "Messenger.h"
#include "XYZTransform.h"

void exit_func()
{
  grk_plugin_stop_batch_compress();
}

#ifdef _WIN32
BOOL sig_handler(DWORD signum)
{
  switch(signum)
  {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
      exit_func();
      return (TRUE);

    default:
      return FALSE;
  }
}
#else
void sig_handler([[maybe_unused]] int signum)
{
  exit_func();
}
#endif

void setUpSignalHandler()
{
#ifdef _WIN32
  SetConsoleCtrlHandler((PHANDLER_ROUTINE)sig_handler, TRUE);
#else
  struct sigaction sa;
  sa.sa_handler = &sig_handler;
  sigfillset(&sa.sa_mask);
  sigaction(SIGHUP, &sa, nullptr);
#endif
}

namespace grk
{

static uint64_t pluginCompressCallback(grk_plugin_compress_user_callback_info* info);
static uint64_t compressFrame(grk_plugin_compress_user_callback_info* info, bool isPluginBatch);

grk_img_fol img_fol_plugin, out_fol_plugin;
// grok compresses strip input without the plugin
bool pluginReady = false;

static void compress_help_display(void)
{
  fprintf(stdout,
          "grk_compress compresses various image formats into the JPEG 2000 format.\n"
          "It has been compiled against libgrokj2k v%s.\n\n",
          grk_version());
  fputs(compress_help_text, stdout);
}

static GRK_PROG_ORDER getProgression(const char progression[4])
{
  if(strncmp(progression, "LRCP", 4) == 0)
    return GRK_LRCP;
  if(strncmp(progression, "RLCP", 4) == 0)
    return GRK_RLCP;
  if(strncmp(progression, "RPCL", 4) == 0)
    return GRK_RPCL;
  if(strncmp(progression, "PCRL", 4) == 0)
    return GRK_PCRL;
  if(strncmp(progression, "CPRL", 4) == 0)
    return GRK_CPRL;

  return GRK_PROG_UNKNOWN;
}
CompressInitParams::CompressInitParams()
{
  pluginPath[0] = 0;
  memset(&inputFolder, 0, sizeof(inputFolder));
  memset(&outFolder, 0, sizeof(outFolder));
}
CompressInitParams::~CompressInitParams()
{
  for(size_t i = 0; i < parameters.num_comments; ++i)
    delete[] parameters.comment[i];
  free(parameters.raw_cp.comps);
  free(inputFolder.imgdirpath);
  free(outFolder.imgdirpath);
}
static std::string withoutExtension(const std::string& fileName)
{
  auto pos = fileName.rfind(".");
  return pos == std::string::npos ? fileName : fileName.substr(0, pos);
}
static char nextFile(const std::string& inputFile, const grk_img_fol* inputFolder,
                     const grk_img_fol* outFolder, grk_cparameters* parameters)
{
  spdlog::info("File \"{}\"", inputFile.c_str());
  std::string infilename = inputFolder->imgdirpath + std::string(grk::pathSeparator()) + inputFile;
  if(parameters->decod_format == GRK_FMT_UNK)
  {
    int fmt = grk_get_file_format((char*)infilename.c_str());
    if(fmt <= GRK_FMT_UNK)
      return 1;
    parameters->decod_format = (GRK_SUPPORTED_FILE_FMT)fmt;
  }
  if(grk::strcpy_s(parameters->infile, sizeof(parameters->infile), infilename.c_str()) != 0)
  {
    return 1;
  }
  auto outputRootFile = withoutExtension(inputFile);
  if(inputFolder->set_out_format)
  {
    std::string outfilename = outFolder->imgdirpath + std::string(grk::pathSeparator()) +
                              outputRootFile + "." + inputFolder->out_format;
    if(grk::strcpy_s(parameters->outfile, sizeof(parameters->outfile), outfilename.c_str()) != 0)
    {
      return 1;
    }
  }
  return 0;
}
static bool isDecodedFormatSupported(GRK_SUPPORTED_FILE_FMT format)
{
  switch(format)
  {
    case GRK_FMT_PGX:
    case GRK_FMT_PXM:
    case GRK_FMT_BMP:
    case GRK_FMT_TIF:
    case GRK_FMT_RAW:
    case GRK_FMT_RAWL:
    case GRK_FMT_PNG:
    case GRK_FMT_JPG:
      break;
    default:
      return false;
  }
  return true;
}

static void parse_cs(const std::string& str, std::vector<std::string>& result)
{
  std::stringstream ss(str);
  while(ss.good())
  {
    std::string substr;
    std::getline(ss, substr, ',');
    result.push_back(substr);
  }
}

static void validateCinema(const std::string& arg, uint16_t profile, grk_cparameters* parameters)
{
  if(arg.empty())
    return;

  std::vector<std::string> args;
  parse_cs(arg, args);
  uint16_t fps = (uint16_t)std::stoi(args[0]);
  int bandwidth = 0;
  if(args.size() > 1)
    bandwidth = std::stoi(args[1]) / ((int)fps * 8);
  parameters->rsiz = profile;
  parameters->framerate = fps;
  if(fps == 24)
  {
    if(bandwidth > 0)
    {
      parameters->max_cs_size = (uint64_t)bandwidth;
      parameters->max_comp_size = uint64_t(double(bandwidth) / 1.25);
    }
    else
    {
      parameters->max_comp_size = GRK_CINEMA_24_COMP;
      parameters->max_cs_size = GRK_CINEMA_24_CS;
    }
  }
  else if(fps == 48)
  {
    if(bandwidth > 0)
    {
      parameters->max_cs_size = (uint64_t)bandwidth;
      parameters->max_comp_size = uint64_t(double(bandwidth) / 1.25);
    }
    else
    {
      parameters->max_comp_size = GRK_CINEMA_48_COMP;
      parameters->max_cs_size = GRK_CINEMA_48_CS;
    }
  }
  else
  {
    bandwidth = GRK_CINEMA_DCI_MAX_BANDWIDTH;
    if(args.size() > 1)
      bandwidth = std::stoi(args[1]);
    bandwidth /= (int)fps * 8;
    parameters->max_cs_size = (uint64_t)bandwidth;
    parameters->max_comp_size = uint64_t(double(bandwidth) / 1.25);
  }
  parameters->numgbits = (profile == GRK_PROFILE_CINEMA_2K) ? 1 : 2;
}

static grk_data_type compressDataType(const ImageFileHeader& header,
                                      const grk_cparameters* parameters)
{
  grk_cparameters resolvedParameters = *parameters;
  if(resolvedParameters.mct == 255)
    resolvedParameters.mct = (header.numcomps >= 3) ? 1 : 0;
  grk_data_type dataType = GRK_INT_16;
  for(uint16_t compno = 0; compno < header.numcomps; ++compno)
  {
    bool isMctComponent = resolvedParameters.mct == 1 && compno < 3;
    if(grk_compress_get_recommended_data_type(&resolvedParameters, header.maxPrecision,
                                              isMctComponent) != GRK_INT_16)
      dataType = GRK_INT_32;
  }
  return dataType;
}

static std::unique_ptr<IImageReader> createImageReader(const char* filename,
                                                       GRK_SUPPORTED_FILE_FMT fmt)
{
  if(fmt == GRK_FMT_UNK)
  {
    int f = grk_get_file_format((char*)filename);
    if(f <= GRK_FMT_UNK)
      return nullptr;
    fmt = (GRK_SUPPORTED_FILE_FMT)f;
  }
  std::unique_ptr<IImageReader> reader;
  switch(fmt)
  {
    case GRK_FMT_PGX:
      reader = std::make_unique<PGXFormat>();
      break;
    case GRK_FMT_PXM:
      reader = std::make_unique<PNMFormat>(false);
      break;
    case GRK_FMT_BMP:
      reader = std::make_unique<BMPFormat>();
      break;
#ifdef GROK_HAVE_LIBTIFF
    case GRK_FMT_TIF:
      reader = std::make_unique<TIFFFormat>();
      break;
#endif
    case GRK_FMT_RAW:
      reader = std::make_unique<RAWFormat>(true);
      break;
    case GRK_FMT_RAWL:
      reader = std::make_unique<RAWFormat>(false);
      break;
#ifdef GROK_HAVE_LIBPNG
    case GRK_FMT_PNG:
      reader = std::make_unique<PNGFormat>();
      break;
#endif
#ifdef GROK_HAVE_LIBJPEG
    case GRK_FMT_JPG:
      reader = std::make_unique<JPEGFormat>();
      break;
#endif
    default:
      return nullptr;
  }
  return reader;
}

static grk_image* loadInputImage(const char* filename, grk_cparameters* parameters)
{
  auto reader = createImageReader(filename, parameters->decod_format);
  if(!reader)
    return nullptr;
  auto header = reader->readHeader(filename, parameters);
  if(!header)
    return nullptr;
  return reader->readPixels(parameters, compressDataType(*header, parameters));
}

struct StripInput
{
  // without sample buffers when stripReader is set
  grk_image* image = nullptr;
  std::unique_ptr<IStripReader> stripReader;
};

static StripInput loadStripInput(const char* filename, grk_cparameters* parameters)
{
  auto reader = createImageReader(filename, parameters->decod_format);
  if(!reader)
    return {};
  auto header = reader->readHeader(filename, parameters);
  if(!header)
    return {};
  auto dataType = compressDataType(*header, parameters);
  auto stripReader = dynamic_cast<IStripReader*>(reader.get());
  grk_image* image = stripReader ? stripReader->readStripHeader(parameters, dataType) : nullptr;
  if(!image)
    return {reader->readPixels(parameters, dataType), nullptr};
  std::unique_ptr<IStripReader> ownedStripReader(stripReader);
  reader.release();
  return {image, std::move(ownedStripReader)};
}

int GrkCompress::main(int argc, const char** argv, grk_image* in_image, grk_stream_params* stream)
{
  CompressInitParams initParams;
  initParams.in_image = in_image;
  initParams.stream_ = stream;
  int success = 0;
  try
  {
    // try to compress with plugin
    GrkRC plugin_rc = pluginMain(argc, argv, &initParams);

    // return immediately if either
    // initParams was not initialized (something was wrong with command line params)
    // or
    // plugin was successful
    if(plugin_rc == GrkRCSuccess || plugin_rc == GrkRCUsage)
    {
      success = EXIT_SUCCESS;
      goto cleanup;
    }
    if(!initParams.initialized)
    {
      success = EXIT_FAILURE;
      goto cleanup;
    }

    // CPU shared memory batch compress
    if(initParams.parameters.shared_memory_interface)
    {
      success = shmBatchCompress(&initParams);
      goto cleanup;
    }

    // MJ2 directory encode: all input images → single .mj2 file
    if(initParams.parameters.cod_format == GRK_FMT_MJ2 && initParams.inputFolder.set_imgdir)
    {
      auto mct = initParams.parameters.mct;
      std::string mj2OutputPath = initParams.parameters.outfile;
      grk_object* codec = nullptr;
      bool first = true;

      // collect and sort input files for deterministic frame order
      std::vector<std::filesystem::path> inputFiles;
      for(const auto& entry :
          std::filesystem::directory_iterator(initParams.inputFolder.imgdirpath))
      {
        if(entry.is_regular_file())
        {
          int fmt = grk_get_file_format((char*)entry.path().string().c_str());
          if(fmt > GRK_FMT_UNK && isDecodedFormatSupported((GRK_SUPPORTED_FILE_FMT)fmt))
            inputFiles.push_back(entry.path());
        }
      }
      std::sort(inputFiles.begin(), inputFiles.end());

      if(inputFiles.empty())
      {
        spdlog::error("No supported input images found in directory");
        success = EXIT_FAILURE;
        goto cleanup;
      }

      uint32_t frameCount = 0;
      for(const auto& filePath : inputFiles)
      {
        spdlog::info("Frame {}: \"{}\"", frameCount, filePath.filename().string());
        initParams.parameters.mct = mct;
        initParams.parameters.decod_format = GRK_FMT_UNK;

        grk_image* image = loadInputImage(filePath.string().c_str(), &initParams.parameters);
        if(!image)
        {
          spdlog::warn("Skipping unreadable file: {}", filePath.filename().string());
          continue;
        }

        // Apply RGB → X'Y'Z' colour transform if requested
        if(initParams.parameters.apply_xyz_transform)
        {
          if(!grk::applyXYZTransform(image, initParams.parameters.xyz_source_gamma,
                                     grk::xyzTargetPrecision(initParams.parameters.rsiz)))
          {
            spdlog::error("Failed to apply XYZ colour transform");
            grk_object_unref(&image->obj);
            success = EXIT_FAILURE;
            goto mj2_main_cleanup;
          }
        }

        if(first)
        {
          // resolve MCT auto-detect before first compress
          if(initParams.parameters.mct == 255)
            initParams.parameters.mct = (image->numcomps >= 3) ? 1 : 0;
          grk_stream_params streamParams{};
          safe_strcpy(streamParams.file, mj2OutputPath.c_str());
          codec = grk_compress_init(&streamParams, &initParams.parameters, image);
          if(!codec)
          {
            grk_object_unref(&image->obj);
            success = EXIT_FAILURE;
            goto mj2_main_cleanup;
          }
          if(!grk_compress(codec, nullptr))
          {
            grk_object_unref(&image->obj);
            success = EXIT_FAILURE;
            goto mj2_main_cleanup;
          }
          first = false;
        }
        else
        {
          if(!grk_compress_frame(codec, image, nullptr))
          {
            grk_object_unref(&image->obj);
            success = EXIT_FAILURE;
            goto mj2_main_cleanup;
          }
        }
        grk_object_unref(&image->obj);
        frameCount++;
      }

      if(!first)
      {
        grk_compress_finish(codec);
        spdlog::info("Compressed {} frames to MJ2: {}", frameCount, mj2OutputPath);
        success = EXIT_SUCCESS;
      }
      else
      {
        success = EXIT_FAILURE;
      }
    mj2_main_cleanup:
      grk_object_unref(codec);
      goto cleanup;
    }

    size_t numCompressedFiles = 0;

    // cache certain settings
    grk_cparameters parametersCache = initParams.parameters;
    uint16_t carriedSlopeHint = parametersCache.rate_control_slope_hint;
    auto start = std::chrono::high_resolution_clock::now();
    for(uint32_t i = 0; i < initParams.parameters.repeats; ++i)
    {
      if(!initParams.inputFolder.set_imgdir)
      {
        initParams.parameters = parametersCache;
        if(compress("", &initParams) == 0)
        {
          success = 1;
          goto cleanup;
        }
        spdlog::info("Compressed file {}", initParams.parameters.outfile);
        numCompressedFiles++;
      }
      else
      {
        for(const auto& entry :
            std::filesystem::directory_iterator(initParams.inputFolder.imgdirpath))
        {
          auto fileName = entry.path().filename().string();
          initParams.parameters = parametersCache;
          initParams.parameters.rate_control_slope_hint = carriedSlopeHint;
          int rc = compress(fileName, &initParams);
          // a shifted frame that kept every pass would have kept the shifted planes too
          bool shiftedFrameKeptEveryPass = rc == 1 && parametersCache.quant_step_shift &&
                                           carriedSlopeHint &&
                                           !initParams.parameters.rate_control_slope_hint;
          if(shiftedFrameKeptEveryPass)
          {
            initParams.parameters = parametersCache;
            initParams.parameters.rate_control_slope_hint = 0;
            rc = compress(fileName, &initParams);
          }
          if(rc == 1)
          {
            spdlog::info("Compressed file {}", initParams.parameters.outfile);
            numCompressedFiles++;
            carriedSlopeHint = initParams.parameters.rate_control_slope_hint;
          }
        }
      }
    }
    auto finish = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> elapsed = finish - start;
    if(numCompressedFiles)
    {
      spdlog::info("compress time: {} {}", (elapsed.count() * 1000) / (double)numCompressedFiles,
                   numCompressedFiles > 1 ? "ms/image" : "ms");
    }
  }
  catch(const std::bad_alloc& ba)
  {
    spdlog::error(" Out of memory. Exiting.");
    success = 1;
    goto cleanup;
  }
cleanup:
  return success;
}

static size_t maxCodestreamBytes(uint32_t width, uint32_t height, uint32_t numComponents,
                                 uint32_t precision)
{
  auto uncompressedBytes = (size_t)width * height * numComponents * ((precision + 7) / 8);

  return std::max<size_t>(uncompressedBytes * 3 / 2, 4096);
}

int GrkCompress::shmBatchCompress(CompressInitParams* initParams)
{
  using namespace grk_plugin;

  setUpSignalHandler();

  // parse "GRK_MSGR_BATCH_IMAGE,width,stride,height,spp,depth" from batch_src
  std::string batchSrc(initParams->inputFolder.imgdirpath);
  Msg batchMsg(batchSrc);
  auto tag = batchMsg.next();
  if(tag != GRK_MSGR_BATCH_IMAGE)
  {
    spdlog::error("shmBatchCompress: expected {} tag, got '{}'", GRK_MSGR_BATCH_IMAGE, tag);
    return 1;
  }
  uint32_t imgWidth = batchMsg.nextUint();
  uint32_t imgStride = batchMsg.nextUint();
  (void)imgStride;
  uint32_t imgHeight = batchMsg.nextUint();
  uint32_t imgSpp = batchMsg.nextUint();
  uint32_t imgDepth = batchMsg.nextUint();

  size_t uncompressedFrameSize = Messenger::uncompressedFrameSize(imgWidth, imgHeight, imgSpp);
  size_t compressedFrameSize = maxCodestreamBytes(imgWidth, imgHeight, imgSpp, imgDepth);
  const size_t numFrames = 8;

  setMessengerLogger(new MessengerLogger("[SHM-CPU] "));

  auto* parameters = &initParams->parameters;

  // shared state for flush synchronization
  std::atomic<uint32_t> framesProcessed{0};
  std::atomic<uint32_t> flushTarget{0};
  std::atomic<bool> flushRequested{false};
  std::mutex flushMutex;
  std::condition_variable flushCv;

  auto finishFrame = [&](uint32_t clientFrameId, const BufferSrc& compressedSlot,
                         uint64_t compressedLen) {
    messenger_->send(GRK_MSGR_BATCH_SUBMIT_COMPRESSED, clientFrameId, compressedSlot.frameId_,
                     compressedLen);

    uint32_t count = ++framesProcessed;
    if(flushRequested.load() && count >= flushTarget.load())
    {
      std::lock_guard<std::mutex> lk(flushMutex);
      flushCv.notify_all();
    }
  };

  auto processor = [&](std::string message) {
    Msg msg(message);
    auto msgTag = msg.next();

    if(msgTag == GRK_MSGR_BATCH_SUBMIT_UNCOMPRESSED)
    {
      auto clientFrameId = msg.nextUint();
      auto uncompressedFrameId = msg.nextUint();
      uint8_t* srcPixels = messenger_->getUncompressedFrame(uncompressedFrameId);
      if(!srcPixels)
      {
        spdlog::error("shmBatchCompress: null uncompressed frame {}", uncompressedFrameId);
        return;
      }

      // create grk_image from raw pixel data
      auto cmptparms = std::make_unique<grk_image_comp[]>(imgSpp);
      for(uint32_t c = 0; c < imgSpp; ++c)
      {
        memset(&cmptparms[c], 0, sizeof(grk_image_comp));
        cmptparms[c].dx = 1;
        cmptparms[c].dy = 1;
        cmptparms[c].w = imgWidth;
        cmptparms[c].h = imgHeight;
        cmptparms[c].prec = (uint8_t)imgDepth;
        cmptparms[c].sgnd = false;
      }
      GRK_COLOR_SPACE clrspc = (imgSpp >= 3) ? GRK_CLRSPC_SRGB : GRK_CLRSPC_GRAY;
      grk_image* image = grk_image_new((uint16_t)imgSpp, cmptparms.get(), clrspc, true);
      if(!image)
      {
        spdlog::error("shmBatchCompress: failed to create image for frame {}", clientFrameId);
        messenger_->send(GRK_MSGR_BATCH_PROCESSED_UNCOMPRESSED, uncompressedFrameId);
        BufferSrc emptySlot;
        if(messenger_->availableBuffers_.waitAndPop(emptySlot))
          finishFrame(clientFrameId, emptySlot, 0);
        return;
      }

      image->x0 = 0;
      image->y0 = 0;
      image->x1 = imgWidth;
      image->y1 = imgHeight;

      // copy pixel data from SHM (interleaved 16-bit) into planar int32_t components
      auto* src16 = reinterpret_cast<const uint16_t*>(srcPixels);
      for(uint32_t y = 0; y < imgHeight; ++y)
      {
        for(uint32_t x = 0; x < imgWidth; ++x)
        {
          for(uint32_t c = 0; c < imgSpp; ++c)
          {
            auto* data = static_cast<int32_t*>(image->comps[c].data);
            data[y * imgWidth + x] = (int32_t)src16[(y * imgWidth + x) * imgSpp + c];
          }
        }
      }

      // done reading uncompressed buffer — release it back to client
      messenger_->send(GRK_MSGR_BATCH_PROCESSED_UNCOMPRESSED, uncompressedFrameId);

      // compress to memory buffer
      grk_cparameters localParams = *parameters;
      if(localParams.mct == 255)
        localParams.mct = (imgSpp >= 3) ? 1 : 0;

      // get a compressed buffer slot from the server queue
      BufferSrc compressedSlot;
      if(!messenger_->availableBuffers_.waitAndPop(compressedSlot))
      {
        spdlog::error("shmBatchCompress: no compressed buffer available");
        grk_object_unref(&image->obj);
        return;
      }

      grk_stream_params streamParams{};
      streamParams.buf = compressedSlot.framePtr_;
      streamParams.buf_len = compressedFrameSize;

      grk_object* codec = grk_compress_init(&streamParams, &localParams, image);
      uint64_t compressedLen = 0;
      if(codec)
      {
        compressedLen = grk_compress(codec, nullptr);
        grk_object_unref(codec);
      }
      grk_object_unref(&image->obj);

      if(!compressedLen)
        spdlog::error("shmBatchCompress: compression failed for frame {}", clientFrameId);
      finishFrame(clientFrameId, compressedSlot, compressedLen);
    }
    else if(msgTag == GRK_MSGR_BATCH_FLUSH)
    {
      auto enqueuedCount = msg.nextUint();
      flushTarget.store(enqueuedCount);
      flushRequested.store(true);
      {
        std::unique_lock<std::mutex> lk(flushMutex);
        flushCv.wait(lk, [&] { return framesProcessed.load() >= enqueuedCount; });
      }
    }
    else if(msgTag == GRK_MSGR_BATCH_SHUTDOWN)
    {
      messenger_->running = false;
    }
  };

  uint32_t num_threads = std::thread::hardware_concurrency();
  if(num_threads == 0)
    num_threads = 4;

  MessengerInit init(false, // server
                     grokToClientMessageBuf, grokSentSynch, clientReceiveReadySynch,
                     clientToGrokMessageBuf, clientSentSynch, grokReceiveReadySynch, processor,
                     num_threads, uncompressedFrameSize, compressedFrameSize, numFrames);

  messenger_ = new Messenger(init);

  // tell client the buffer layout
  spdlog::info("[SHM-CPU] Sending shared memory batch compress init message");
  messenger_->send(GRK_MSGR_BATCH_COMPRESS_INIT, imgWidth, imgStride, imgHeight, imgSpp, imgDepth,
                   compressedFrameSize, numFrames);
  spdlog::info("[SHM-CPU] Waiting for client messages...");

  // wait until shutdown
  while(messenger_->running)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

  delete messenger_;
  messenger_ = nullptr;

  return 0;
}

namespace
{
  struct BatchCodec
  {
    grk_object* codec = nullptr;
    // the codec's stream points into this buffer
    std::unique_ptr<uint8_t[]> codestream;
    std::vector<uint32_t> imageShape;
  };
  std::mutex idleBatchCodecsMutex;
  std::vector<BatchCodec> idleBatchCodecs;

  std::vector<uint32_t> getImageShape(const grk_image* image)
  {
    std::vector<uint32_t> shape{image->x0, image->y0, image->x1, image->y1};
    for(uint16_t c = 0; c < image->numcomps; ++c)
    {
      auto comp = image->comps + c;
      shape.insert(shape.end(), {comp->w, comp->h, comp->dx, comp->dy, comp->prec, comp->sgnd});
    }

    return shape;
  }

  BatchCodec takeIdleBatchCodec(const std::vector<uint32_t>& imageShape)
  {
    std::lock_guard<std::mutex> guard(idleBatchCodecsMutex);
    auto idle = std::find_if(idleBatchCodecs.begin(), idleBatchCodecs.end(),
                             [&](const auto& entry) { return entry.imageShape == imageShape; });
    if(idle == idleBatchCodecs.end())
      return {};
    auto entry = std::move(*idle);
    idleBatchCodecs.erase(idle);

    return entry;
  }

  void freeIdleBatchCodecs()
  {
    std::lock_guard<std::mutex> guard(idleBatchCodecsMutex);
    for(auto& entry : idleBatchCodecs)
      grk_object_unref(entry.codec);
    idleBatchCodecs.clear();
  }

  BatchCodec createBatchCodec(grk_image* image, grk_cparameters* parameters,
                              std::vector<uint32_t> imageShape)
  {
    auto codestreamBytes = maxCodestreamBytes(image->x1 - image->x0, image->y1 - image->y0,
                                              image->numcomps, image->comps[0].prec);
    BatchCodec entry;
    entry.codestream = std::make_unique_for_overwrite<uint8_t[]>(codestreamBytes);
    entry.imageShape = std::move(imageShape);
    grk_stream_params stream = {};
    stream.buf = entry.codestream.get();
    stream.buf_len = codestreamBytes;
    entry.codec = grk_compress_init(&stream, parameters, image);

    return entry;
  }

  bool writeCodestream(const std::string& outputFile, const uint8_t* codestream, size_t numBytes)
  {
    auto file = fopen(outputFile.c_str(), "wb");
    if(!file)
    {
      spdlog::error("Failed to open file {}.", outputFile);
      return false;
    }
    bool written = fwrite(codestream, 1, numBytes, file) == numBytes;
    if(fclose(file) != 0 || !written)
    {
      spdlog::error("Failed to write file {}.", outputFile);
      return false;
    }

    return true;
  }

  uint64_t compressBatchCodestream(grk_image* image, grk_cparameters* parameters,
                                   grk_plugin_tile* tile, const std::string& outputFile)
  {
    auto imageShape = getImageShape(image);
    auto entry = takeIdleBatchCodec(imageShape);
    bool ready =
        entry.codec && grk_compress_rewind(entry.codec, parameters->rate_control_slope_hint);
    if(!entry.codec)
    {
      entry = createBatchCodec(image, parameters, std::move(imageShape));
      ready = entry.codec;
    }
    uint64_t numBytes = ready ? grk_compress(entry.codec, tile) : 0;
    if(!numBytes || !writeCodestream(outputFile, entry.codestream.get(), numBytes))
    {
      grk_object_unref(entry.codec);
      return 0;
    }
    std::lock_guard<std::mutex> guard(idleBatchCodecsMutex);
    idleBatchCodecs.push_back(std::move(entry));

    return numBytes;
  }
} // namespace

// batch frames compress at the same time, so each one writes its slope threshold to its own copy
static uint64_t pluginBatchCompressCallback(grk_plugin_compress_user_callback_info* info)
{
  grk_cparameters frameParameters = *info->compressor_parameters;
  info->compressor_parameters = &frameParameters;
  return compressFrame(info, true);
}

int GrkCompress::pluginBatchCompress(CompressInitParams* initParams)
{
  setUpSignalHandler();
  grk_plugin_compress_batch_info info;
  memset(&info, 0, sizeof(info));
  info.input_dir = initParams->inputFolder.imgdirpath;
  info.output_dir = initParams->outFolder.imgdirpath;
  info.compress_parameters = &initParams->parameters;
  info.callback = pluginBatchCompressCallback;
  int success = grk_plugin_batch_compress(info);
  // if plugin successfully begins batch compress, then wait for batch to complete
  if(success == 0)
  {
    grk_plugin_wait_for_batch_complete();
    grk_plugin_stop_batch_compress();
    freeIdleBatchCodecs();
  }

  return success;
}

GrkRC GrkCompress::pluginMain(int argc, const char* argv[], CompressInitParams* initParams)
{
  if(!initParams)
    return GrkRCFail;
  /* set compressing parameters to default values */
  grk_compress_set_default_params(&initParams->parameters);
  /* parse input and get user compressing parameters */
  initParams->parameters.mct =
      255; /* This will be set later according to the input image or the provided option */
  GrkRC parseRc = parseCommandLine(argc, argv, initParams);
  if(parseRc != GrkRCSuccess)
    return parseRc;

#ifdef GROK_HAVE_LIBTIFF
  tiffSetErrorAndWarningHandlers(true);
#endif
  initParams->initialized = true;
  // skip GPU plugin when -G is not specified or is -2 (CPU only)
  if(!initParams->usePlugin)
  {
    grk_initialize(nullptr, initParams->parameters.num_threads, nullptr);
    return GrkRCFail;
  }
  // load plugin but do not actually create codec
  bool pluginInitialised;
  grk_initialize(initParams->pluginPath, initParams->parameters.num_threads, &pluginInitialised);
  if(!pluginInitialised)
  {
    return GrkRCFail;
  }
  img_fol_plugin = initParams->inputFolder;
  out_fol_plugin = initParams->outFolder;

  // create codec
  grk_plugin_init_info initInfo;
  memset(&initInfo, 0, sizeof(initInfo));
  initInfo.device_id = initParams->parameters.device_id;
  initInfo.license = initParams->license_.c_str();
  initInfo.server = initParams->server_.c_str();
  initInfo.num_threads = initParams->parameters.num_threads;
  {
    const char* debug_env = std::getenv("GRK_DEBUG");
    initInfo.verbose = debug_env && std::atoi(debug_env) >= 3;
  }
  if(!grk_plugin_init(initInfo))
  {
    spdlog::info("Failed to create codec");
    return GrkRCFail;
  }
  pluginReady = true;

  // 1. batch encode
  uint32_t state = grk_plugin_get_debug_state();
  bool isBatch =
      initParams->inputFolder.imgdirpath &&
      (initParams->outFolder.imgdirpath || initParams->parameters.shared_memory_interface);
  if(isBatch && !((state & GRK_PLUGIN_STATE_DEBUG) || (state & GRK_PLUGIN_STATE_PRE_TR1)))
    return pluginBatchCompress(initParams) ? GrkRCFail : GrkRCSuccess;

  // 2. single image encode
  if(!initParams->inputFolder.set_imgdir)
  {
    auto start = std::chrono::high_resolution_clock::now();
    uint32_t repeats = std::max(initParams->parameters.repeats, 1u);
    for(uint32_t i = 0; i < repeats; ++i)
    {
      if(grk_plugin_compress(&initParams->parameters, pluginCompressCallback))
        return GrkRCFail;
    }
    auto finish = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> elapsed = finish - start;
    if(repeats > 1)
      spdlog::info("compress time: {} ms/image ({} FPS)",
                   (elapsed.count() * 1000) / (double)repeats, (double)repeats / elapsed.count());
    return GrkRCSuccess;
  }

  // 3. directory encode (non-MJ2)
  {
    auto mct = initParams->parameters.mct;
    GrkRC rc = GrkRCFail;
    for(const auto& entry : std::filesystem::directory_iterator(initParams->inputFolder.imgdirpath))
    {
      if(nextFile(entry.path().filename().string(), &initParams->inputFolder,
                  initParams->outFolder.imgdirpath ? &initParams->outFolder
                                                   : &initParams->inputFolder,
                  &initParams->parameters))
      {
        continue;
      }
      initParams->parameters.mct = mct;
      if(grk_plugin_compress(&initParams->parameters, pluginCompressCallback))
        break;
    }
    rc = GrkRCSuccess;
    return rc;
  }
}
static void setHT(grk_cparameters* parameters, bool hasCompressionRatios, bool hasQuality)
{
  parameters->cblk_sty = GRK_CBLKSTY_HT_ONLY;
  parameters->numgbits = 1;
  if(hasCompressionRatios || hasQuality)
  {
    spdlog::warn("HTJ2K compression using rate distortion or quality"
                 " is not currently supported.");
  }
}

uint8_t charToUint8(char c)
{
  switch(c)
  {
    case 'R':
      return static_cast<uint8_t>('R');
    case 'L':
      return static_cast<uint8_t>('L');
    case 'C':
      return static_cast<uint8_t>('C');
    default:
      throw CLI::ValidationError("tile_parts",
                                 "Invalid value for tile_parts. Expected 'R', 'L', or 'C'.");
  }
}

GrkRC GrkCompress::parseCommandLine(int argc, const char* argv[], CompressInitParams* initParams)
{
  // Convert legacy single-dash long options (used by dcpomatic) to double-dash
  static const std::unordered_map<std::string, std::string> legacyFlags = {
      {"-batch_src", "--batch-src"},       {"-out_fmt", "--out-fmt"},
      {"-cinema2K", "--cinema-2k"},        {"-cinema4K", "--cinema-4k"},
      {"-kernel_build", "--kernel_build"},
  };
  std::vector<std::string> normalizedArgs;
  normalizedArgs.reserve(static_cast<size_t>(argc));
  for(int i = 0; i < argc; ++i)
  {
    std::string arg = argv[i];
    auto it = legacyFlags.find(arg);
    if(it != legacyFlags.end())
      normalizedArgs.push_back(it->second);
    else
      normalizedArgs.push_back(std::move(arg));
  }
  std::vector<const char*> normalizedArgv;
  normalizedArgv.reserve(normalizedArgs.size());
  for(auto& a : normalizedArgs)
    normalizedArgv.push_back(a.c_str());

  grk_cparameters* parameters = &initParams->parameters;
  grk_img_fol* inputFolder = &initParams->inputFolder;
  grk_img_fol* outFolder = &initParams->outFolder;
  char* pluginPath = initParams->pluginPath;

  CLI::App app{"grk_compress command line"};

  std::string outDir, codeBlockDims, precinctDims, comment, imageOffset, displayRes, rawFormat,
      inputFile, license, server, inputFormat, outputFile, outputFormat, progressionOrder, poc,
      quality, captureRes, compressionRatios, roi, tiles, tileOffset, broadcast, cinema2K, logfile,
      cinema4K, batchSrc, imf, pluginPathStr;

  int32_t deviceId;
  uint8_t resolutions;
  uint32_t qfactor = 0;
  uint32_t repetitions, numThreads, kernelBuildOptions, duration, mode, guardBits, mct;
  std::string tileParts;
  uint16_t rsiz;
  uint16_t slopeHint;
  uint8_t quantStepShift;
  double rateTolerance;

  bool eph, applyICC, irreversible, plt, sop, tlm, progressiveRC, strictCompressionRatios;

  auto outDirOpt = app.add_option("-a,--out-dir", outDir, "Output directory");
  auto codeBlockDimsOpt =
      app.add_option("-b,--code-block-dims", codeBlockDims, "Code block dimensions");
  auto precinctDimsOpt = app.add_option("-c,--precinct-dims", precinctDims, "Precinct dimensions");
  auto commentOpt = app.add_option("-C,--comment", comment, "Add a comment");
  auto imageOffsetOpt = app.add_option("-d,--image-offset", imageOffset,
                                       "Image offset in reference grid coordinates");
  auto displayResOpt = app.add_option("-D,--display-res", displayRes, "Display resolution");
  auto repetitionsOpt =
      app.add_option("-e,--repetitions", repetitions, "Number of compress repetitions")
          ->default_val(0);
  auto ephOpt = app.add_flag("-E,--eph", eph, "Add EPH markers");
  auto applyICCOpt =
      app.add_flag("-f,--apply-icc", applyICC, "Apply ICC profile before compression");
  auto rawFormatOpt = app.add_option("-F,--raw", rawFormat, "Raw image format parameters");
  auto pluginPathOpt = app.add_option("-g,--plugin-path", pluginPathStr, "Plugin path");
  auto deviceIdOpt = app.add_option("-G,--device-id", deviceId, "Device ID")->default_val(0);
  auto numThreadsOpt =
      app.add_option("-H,--num-threads", numThreads, "Number of threads")->default_val(0);
  auto inputFileOpt = app.add_option("-i,--in-file", inputFile, "Input file");
  auto irreversibleOpt = app.add_flag("-I,--irreversible", irreversible, "Irreversible");
  auto licenseOpt = app.add_option("-j,--license", license, "License");
  auto serverOpt = app.add_option("-J,--server", server, "Server");
  auto kernelBuildOptionsOpt =
      app.add_option("-k,--kernel_build", kernelBuildOptions, "Kernel build options")
          ->default_val(0);
  auto inputFormatOpt = app.add_option("-K,--in-fmt", inputFormat, "Input format");
  auto durationOpt =
      app.add_option("-l,--duration", duration, "Duration in seconds")->default_val(0);
  auto pltOpt = app.add_flag("-L,--plt", plt, "PLT marker");
  auto modeOpt = app.add_option("-M,--mode", mode, "Mode")->default_val(0);
  auto resolutionsOpt =
      app.add_option("-n,--resolutions", resolutions, "Number of resolutions")->default_val(0);
  auto guardBitsOpt =
      app.add_option("-N,--guard-bits", guardBits, "Number of guard bits")->default_val(2);
  auto outputFileOpt = app.add_option("-o,--out-file", outputFile, "Output file");
  auto outputFormatOpt = app.add_option("-O,--out-fmt", outputFormat, "Output format");
  auto progressionOrderOpt =
      app.add_option("-p,--progression_order", progressionOrder, "Progression order");
  auto pocOpt = app.add_option("-P,--poc", poc, "Progression order changes");
  auto qualityOpt = app.add_option("-q,--quality", quality, "Layer rates expressed as quality");
  auto qfactorOpt = app.add_option("--qfactor", qfactor, "JPEG style quality factor");
  auto captureResOpt = app.add_option("-Q,--capture-res", captureRes, "Capture resolution");
  auto compressionRatiosOpt = app.add_option("-r,--compression-ratios", compressionRatios,
                                             "Layer rates expressed as compression ratios");
  auto roiOpt = app.add_option("-R,--roi", roi, "Region of interest");
  auto sopOpt = app.add_flag("-S,--sop", sop, "Add SOP markers");
  auto tilesOpt = app.add_option("-t,--tile-dims", tiles, "Tile dimensions");
  auto tileOffsetOpt = app.add_option("-T,--tile-offset", tileOffset, "Tile offset");
  auto tilePartsOpt =
      app.add_option("-u,--tile-parts", tileParts, "Tile part generation")->default_val("0");
  tilePartsOpt->check(CLI::IsMember({"R", "L", "C", "0"}));
  auto broadcastOpt = app.add_option("-U,--broadcast", broadcast, "Broadcast profile");
  auto cinema2KOpt =
      app.add_option("-w,--cinema-2k", cinema2K, "Digital cinema 2K profile")->default_val("24");
  app.add_option("-W,--log-file", logfile, "Log file");
  auto cinema4KOpt =
      app.add_option("-x,--cinema-4k", cinema4K, "Digital cinema 4K profile")->default_val("24");
  auto tlmOpt = app.add_flag("-X,--tlm", tlm, "TLM marker");
  auto batchSrcOpt = app.add_option("-y,--batch-src", batchSrc,
                                    "Source image directory OR comma separated list of compression "
                                    "settings for shared memory interface");
  auto mctOpt = app.add_option("-Y,--mct", mct, "Multi component transform")->default_val(0);
  bool verbose = false;
  app.add_flag("-v,--verbose", verbose, "Verbose output");
  auto imfOpt = app.add_option("-z,--imf", imf, "IMF profile");
  auto rsizOpt = app.add_option("-Z,--rsiz", rsiz, "Rsiz")->default_val(0);
  auto progressiveRCOpt =
      app.add_flag("--progressive-rc", progressiveRC, "Progressive rate control");
  auto slopeHintOpt = app.add_option("--slope-hint", slopeHint,
                                     "Rate control slope threshold from a previous frame");
  auto quantStepShiftOpt = app.add_option(
      "--quant-step-shift", quantStepShift,
      "Quantization step shift, applied only after a frame that hit its byte budget");
  auto rateToleranceOpt =
      app.add_option("--rate-tolerance", rateTolerance, "Rate control tolerance");
  auto strictCompressionRatiosOpt = app.add_flag("--strict-rates", strictCompressionRatios,
                                                 "Fail when a compression ratio cannot be met");
  app.add_option("--write-metadata", parameters->metadata_write_flags,
                 "JP2 metadata: 1=EXIF, 2=IPTC, 4=XMP, 8=none, 0=all")
      ->default_val(0);

  bool xyzTransform;
  auto xyzOpt = app.add_flag("--xyz", xyzTransform,
                             "Apply Rec.709 RGB to DCI X'Y'Z' colour transform before compression");

  app.set_help_flag("-h", "Show abreviated usage");
  app.set_version_flag("-V,--version", grk_version(), "Show version");
  app.add_flag("--help", "Show detailed usage");
  try
  {
    app.parse(static_cast<int>(normalizedArgv.size()), normalizedArgv.data());
  }
  catch(const CLI::ParseError& e)
  {
    int ret = app.exit(e);
    if(ret == 0)
      return GrkRCUsage;
    else if(ret == 1)
      return GrkRCParseArgsFailed;
    else
      return GrkRCFail;
  }
  if(app.count("--help"))
  {
    compress_help_display();
    return GrkRCUsage;
  }

  if(verbose && !std::getenv("GRK_DEBUG"))
  {
#ifdef _WIN32
    _putenv("GRK_DEBUG=3");
#else
    setenv("GRK_DEBUG", "3", 0);
#endif
  }

  configureLogging(logfile);

  bool isHT = false;
  if(resolutionsOpt->count() > 0)
    parameters->numresolution = resolutions;
  else if(cinema4KOpt->count() > 0)
    parameters->numresolution = GRK_CINEMA_4K_DEFAULT_NUM_RESOLUTIONS;

#ifndef GRK_BUILD_DCI
  inputFolder->set_out_format = false;
  parameters->raw_cp.width = 0;
  if(applyICCOpt->count() > 0)
    parameters->apply_icc = true;
  if(pltOpt->count() > 0)
    parameters->write_plt = true;
  if(tlmOpt->count() > 0)
    parameters->write_tlm = true;
  if(progressiveRCOpt->count() > 0)
    parameters->progressive_rate_control = true;
  if(slopeHintOpt->count() > 0)
    parameters->rate_control_slope_hint = slopeHint;
  if(quantStepShiftOpt->count() > 0)
    parameters->quant_step_shift = quantStepShift;
  if(rateToleranceOpt->count() > 0)
    parameters->rate_control_tolerance = rateTolerance;
  if(strictCompressionRatiosOpt->count() > 0)
    parameters->strict_compression_ratios = strictCompressionRatios;
  if(xyzOpt->count() > 0)
    parameters->apply_xyz_transform = true;
  if(repetitionsOpt->count() > 0)
    parameters->repeats = repetitions;
  if(numThreadsOpt->count() > 0)
    parameters->num_threads = numThreads;
  if(deviceIdOpt->count() > 0)
  {
    parameters->device_id = deviceId;
    initParams->usePlugin = (deviceId != -2);
    parameters->cpu_only = deviceId == -2;
  }
  if(durationOpt->count() > 0)
    parameters->duration = duration;
  if(inputFormatOpt->count() > 0)
  {
    auto dummy = "dummy." + inputFormat;
    char* infile = (char*)(dummy).c_str();
    parameters->decod_format = (GRK_SUPPORTED_FILE_FMT)grk_get_file_format((char*)infile);
    if(!isDecodedFormatSupported(parameters->decod_format))
    {
      spdlog::warn(" Ignoring unknown input file format: %s \n"
                   "Known file formats are *.pnm, *.pgm, "
                   "*.ppm, *.pgx, *png, *.bmp, *.tif, *.jpg"
                   " or *.raw",
                   infile);
    }
  }
  if(inputFileOpt->count() > 0)
  {
    char* infile = (char*)inputFile.c_str();
    if(parameters->decod_format == GRK_FMT_UNK)
    {
      parameters->decod_format = (GRK_SUPPORTED_FILE_FMT)grk_get_file_format(infile);
      if(!isDecodedFormatSupported(parameters->decod_format))
      {
        spdlog::error("Unknown input file format: {} \n"
                      "        Known file formats are *.pnm, *.pgm, *.ppm, *.pgx, "
                      "*png, *.bmp, *.tif, *.jpg or *.raw",
                      infile);
        return GrkRCFail;
      }
    }
    if(grk::strcpy_s(parameters->infile, sizeof(parameters->infile), infile) != 0)
      return GrkRCFail;
  }
  else
  {
    // check for possible input from STDIN
    if(batchSrcOpt->count() == 0 && !initParams->in_image)
    {
      bool fail = true;
      bool unsupportedStdout =
          inputFormatOpt->count() > 0 &&
          !grk::supportedStdioFormat((GRK_SUPPORTED_FILE_FMT)parameters->decod_format, false);
      if(unsupportedStdout)
        spdlog::error("Output format does not support decompress to stdout");
      else if(inputFormatOpt->count() == 0)
        spdlog::error("Missing input file");
      else
        fail = false;
      if(fail)
        return GrkRCFail;
    }
  }
  if(outputFileOpt->count() > 0)
  {
    char* outfile = (char*)outputFile.c_str();
    parameters->cod_format = grk_get_file_format(outfile, isHT);
    switch(parameters->cod_format)
    {
      case GRK_FMT_J2K:
      case GRK_FMT_JP2:
      case GRK_FMT_MJ2:
        break;
      default:
        spdlog::error("Unknown output format image {} [only *.j2k, *.j2c, *.jp2, *.jpc, *.jph, "
                      "*.jhc or *.mj2] supported ",
                      outfile);
        return GrkRCFail;
    }
    if(isHT)
      setHT(parameters, compressionRatiosOpt->count() > 0, qualityOpt->count() > 0);
    if(grk::strcpy_s(parameters->outfile, sizeof(parameters->outfile), outfile) != 0)
    {
      return GrkRCFail;
    }
  }
  if(outputFormatOpt->count() > 0)
  {
    std::string outformat = std::string(".") + outputFormat;
    inputFolder->set_out_format = true;
    parameters->cod_format = grk_get_file_format(outformat.c_str(), isHT);
    switch(parameters->cod_format)
    {
      case GRK_FMT_J2K:
        inputFolder->out_format = isHT ? "jhc" : "j2k";
        break;
      case GRK_FMT_JP2:
        inputFolder->out_format = isHT ? "jph" : "jp2";
        break;
      case GRK_FMT_MJ2:
        inputFolder->out_format = "mj2";
        break;
      default:
        spdlog::error("Unknown output format image [only *.j2k, *.j2c, *.jp2, *.jpc, *.jph, "
                      "*.jhc or *.mj2] supported");
        return GrkRCFail;
    }
    if(isHT)
      setHT(parameters, compressionRatiosOpt->count() > 0, qualityOpt->count() > 0);
  }
  if(rawFormatOpt->count() > 0)
  {
    bool wrong = false;
    uint32_t width, height, bitdepth, ncomp;
    uint32_t len;
    bool raw_signed = false;
    char* substr2 = (char*)strchr(rawFormat.c_str(), '@');
    if(substr2 == nullptr)
    {
      len = (uint32_t)rawFormat.length();
    }
    else
    {
      len = (uint32_t)(substr2 - rawFormat.c_str());
      substr2++; /* skip '@' character */
    }
    char* substr1 = (char*)malloc((len + 1) * sizeof(char));
    if(substr1 == nullptr)
      return GrkRCFail;
    memcpy(substr1, rawFormat.c_str(), len);
    substr1[len] = '\0';
    char signo;
    if(sscanf(substr1, "%u,%u,%u,%u,%c", &width, &height, &ncomp, &bitdepth, &signo) == 5)
    {
      if(signo == 's')
        raw_signed = true;
      else if(signo == 'u')
        raw_signed = false;
      else
        wrong = true;
    }
    else
    {
      wrong = true;
    }
    if(!wrong)
    {
      grk_raw_cparameters* raw_cp = &parameters->raw_cp;
      uint16_t compno;
      uint32_t lastdx = 1;
      uint32_t lastdy = 1;
      raw_cp->width = (uint32_t)width;
      raw_cp->height = (uint32_t)height;
      raw_cp->numcomps = (uint16_t)ncomp;
      raw_cp->prec = (uint8_t)bitdepth;
      raw_cp->sgnd = raw_signed;
      raw_cp->comps =
          (grk_raw_comp_cparameters*)malloc(((uint32_t)(ncomp)) * sizeof(grk_raw_comp_cparameters));
      if(raw_cp->comps == nullptr)
      {
        free(substr1);
        return GrkRCFail;
      }

      for(compno = 0; compno < ncomp && !wrong; compno++)
      {
        if(substr2 == nullptr)
        {
          raw_cp->comps[compno].dx = static_cast<uint8_t>(lastdx);
          raw_cp->comps[compno].dy = static_cast<uint8_t>(lastdy);
        }
        else
        {
          uint32_t dx, dy;
          char buffer[256]; // Adjust size as necessary

          // Copy the input string to a buffer to ensure it is null-terminated
          strncpy(buffer, substr2, sizeof(buffer) - 1);
          buffer[sizeof(buffer) - 1] = '\0'; // Ensure null-termination

          const auto* const sep = strchr(buffer, ':');
          if(sep == nullptr)
          {
            // Use field width limits in sscanf to prevent overflow
            if(sscanf(buffer, "%10ux%10u", &dx, &dy) == 2)
            {
              lastdx = dx;
              lastdy = dy;
              raw_cp->comps[compno].dx = static_cast<uint8_t>(dx);
              raw_cp->comps[compno].dy = static_cast<uint8_t>(dy);
              substr2 = nullptr;
            }
            else
            {
              wrong = true;
            }
          }
          else
          {
            // Use field width limits in sscanf to prevent overflow
            if(sscanf(buffer, "%32ux%32u:%255s", &dx, &dy, substr2) == 3)
            { // Adjust width as necessary
              raw_cp->comps[compno].dx = static_cast<uint8_t>(dx);
              raw_cp->comps[compno].dy = static_cast<uint8_t>(dy);
            }
            else
            {
              wrong = true;
            }
          }
        }
      }
    }
    free(substr1);
    if(wrong)
    {
      spdlog::error("\n invalid raw image parameters");
      spdlog::error("Please use the Format option -F:");
      spdlog::error("-F <width>,<height>,<ncomp>,<bitdepth>,{s,u}@<dx1>x<dy1>:...:<dxn>x<dyn>");
      spdlog::error("If subsampling is omitted, 1x1 is assumed for all components");
      spdlog::error("Example: -i image.raw -o image.j2k -F 512,512,3,8,u@1x1:2x2:2x2");
      spdlog::error("         for raw 512x512 image with 4:2:0 subsampling");
      return GrkRCFail;
    }
  }
  if(precinctDimsOpt->count() > 0)
  {
    char sep;
    int res_spec = 0;

    char* s = (char*)precinctDims.c_str();
    do
    {
      sep = 0;
      int ret = sscanf(s, "[%u,%u]%c", &parameters->prcw_init[res_spec],
                       &parameters->prch_init[res_spec], &sep);
      if(!(ret == 2 && sep == 0) && !(ret == 3 && sep == ','))
      {
        spdlog::error("Could not parse precinct dimension: {} {}", s, sep);
        spdlog::error("Example: -i lena.raw -o lena.j2k -c [128,128],[128,128]");
        return GrkRCFail;
      }
      parameters->csty |= 0x01;
      res_spec++;
      s = strpbrk(s, "]") + 2;
    } while(sep == ',');
    parameters->res_spec = (uint32_t)res_spec;
  }
  if(codeBlockDimsOpt->count() > 0)
  {
    int cblockw_init = 0, cblockh_init = 0;
    if(sscanf(codeBlockDims.c_str(), "%d,%d", &cblockw_init, &cblockh_init) == EOF)
    {
      spdlog::error("sscanf failed for code block dimension argument");
      return GrkRCFail;
    }
    if(cblockw_init * cblockh_init > 4096 || cblockw_init > 1024 || cblockw_init < 4 ||
       cblockh_init > 1024 || cblockh_init < 4)
    {
      spdlog::error("Size of code block error (option -b)\n\nRestriction :\n"
                    "    * width*height<=4096\n    * 4<=width,height<= 1024");
      return GrkRCFail;
    }
    parameters->cblockw_init = (uint32_t)cblockw_init;
    parameters->cblockh_init = (uint32_t)cblockh_init;
  }
  if(pocOpt->count() > 0)
  {
    uint32_t numProgressions = 0;
    const char* s = poc.c_str();
    auto progression = parameters->progression;
    uint32_t res_s, comp_s, lay_e, res_e, comp_e;

    while(sscanf(s, "T%u=%u,%u,%u,%u,%u,%4s", &progression[numProgressions].tileno, &res_s, &comp_s,
                 &lay_e, &res_e, &comp_e, progression[numProgressions].progression_str) == 7)
    {
      progression[numProgressions].res_s = (uint8_t)res_s;
      progression[numProgressions].comp_s = (uint16_t)comp_s;
      progression[numProgressions].lay_e = (uint16_t)lay_e;
      progression[numProgressions].res_e = (uint8_t)res_e;
      progression[numProgressions].comp_e = (uint16_t)comp_e;
      progression[numProgressions].specified_compression_poc_prog =
          getProgression(progression[numProgressions].progression_str);
      if(progression[numProgressions].res_e > parameters->numresolution)
      {
        spdlog::warn("POC end resolution {} cannot be greater than"
                     "the number of resolutions {}",
                     progression[numProgressions].res_e, parameters->numresolution);
        progression[numProgressions].res_e = parameters->numresolution;
      }
      if(progression[numProgressions].res_s >= progression[numProgressions].res_e)
      {
        spdlog::error("POC beginning resolution must be strictly less than end resolution");
        return GrkRCFail;
      }
      if(progression[numProgressions].comp_s >= progression[numProgressions].comp_e)
      {
        spdlog::error("POC beginning component must be strictly less than end component");
        return GrkRCFail;
      }
      numProgressions++;
      while(*s && *s != '/')
        s++;
      if(!*s)
        break;
      s++;
    }
    if(numProgressions <= 1)
    {
      spdlog::error("POC argument must have at least two progressions");
      return GrkRCFail;
    }
    parameters->numpocs = numProgressions - 1;
  }
  else if(progressionOrderOpt->count() > 0)
  {
    bool recognized = false;
    if(progressionOrder.length() == 4)
    {
      char progression[5];
      progression[4] = 0;
      strncpy(progression, progressionOrder.c_str(), 4);
      parameters->prog_order = getProgression(progression);
      recognized = parameters->prog_order != -1;
    }
    if(!recognized)
    {
      spdlog::error("Unrecognized progression order {} is not one of "
                    "[LRCP, RLCP, RPCL, PCRL, CPRL]",
                    progressionOrder);
      return GrkRCFail;
    }
  }
  if(sopOpt->count() > 0)
    parameters->csty |= 0x02;
  if(ephOpt->count() > 0)
    parameters->csty |= 0x04;
  if(irreversibleOpt->count() > 0)
    parameters->irreversible = true;
  if(qfactorOpt->count() > 0)
  {
    if(qfactor < 1 || qfactor > 100)
    {
      spdlog::error("Quality factor {} must be between 1 and 100", qfactor);
      return GrkRCFail;
    }
    parameters->qfactor = (uint8_t)qfactor;
  }
  if(guardBitsOpt->count() > 0)
  {
    if(guardBits > 7)
    {
      spdlog::error("Number of guard bits {} is greater than 7", guardBits);
      return GrkRCFail;
    }
    parameters->numgbits = (uint8_t)guardBits;
  }
  if(captureResOpt->count() > 0)
  {
    if(sscanf(captureRes.c_str(), "%lf,%lf", parameters->capture_resolution,
              parameters->capture_resolution + 1) != 2)
    {
      spdlog::error("-Q 'capture resolution' argument error  [-Q X0,Y0]");
      return GrkRCFail;
    }
    parameters->write_capture_resolution = true;
  }
  if(displayResOpt->count() > 0)
  {
    if(sscanf(captureRes.c_str(), "%lf,%lf", parameters->display_resolution,
              parameters->display_resolution + 1) != 2)
    {
      spdlog::error("-D 'display resolution' argument error  [-D X0,Y0]");
      return GrkRCFail;
    }
    parameters->write_display_resolution = true;
  }
  if(mctOpt->count() > 0)
  {
    uint32_t mct_mode = mct;
    if(mct_mode > 1)
    {
      spdlog::error("Incorrect MCT value {}. Must be equal to 0 or 1.", mct_mode);
      return GrkRCFail;
    }
    parameters->mct = (uint8_t)mct_mode;
  }
  if(roiOpt->count() > 0)
  {
    if(sscanf(roi.c_str(), "c=%u,U=%u", &parameters->roi_compno, &parameters->roi_shift) != 2)
    {
      spdlog::error("ROI argument must be of the form: [--roi c='compno',U='shift']");
      return GrkRCFail;
    }
  }
  // Canvas coordinates
  if(tilesOpt->count() > 0)
  {
    uint32_t t_width = 0, t_height = 0;
    if(sscanf(tiles.c_str(), "%u,%u", &t_width, &t_height) == EOF)
    {
      spdlog::error("sscanf failed for tiles argument");
      return GrkRCFail;
    }

    // No need to check for non-positive values, as uint32_t is inherently non-negative
    parameters->t_width = t_width;
    parameters->t_height = t_height;
    parameters->tile_size_on = true;
  }
  if(tileOffsetOpt->count() > 0)
  {
    uint32_t off1, off2;
    if(sscanf(tileOffset.c_str(), "%u,%u", &off1, &off2) != 2)
    {
      spdlog::error("-T 'tile offset' argument must be in the form: -T X0,Y0");
      return GrkRCFail;
    }

    // No need to check for negatives as uint32_t is inherently non-negative
    parameters->tx0 = off1;
    parameters->ty0 = off2;
  }
  if(imageOffsetOpt->count() > 0)
  {
    uint32_t off1, off2;
    if(sscanf(imageOffset.c_str(), "%u,%u", &off1, &off2) != 2)
    {
      spdlog::error("-d 'image offset' argument must be specified as: -d x0,y0");
      return GrkRCFail;
    }

    // No need to check for negative values
    parameters->image_offset_x0 = off1;
    parameters->image_offset_y0 = off2;
  }

  if(imageOffsetOpt->count() == 0 && tileOffsetOpt->count() > 0)
  {
    parameters->image_offset_x0 = parameters->tx0;
    parameters->image_offset_y0 = parameters->ty0;
  }
  else
  {
    if(parameters->tx0 > parameters->image_offset_x0 ||
       parameters->ty0 > parameters->image_offset_y0)
    {
      spdlog::error("Tile offset ({},{}) must be top left of "
                    "image offset ({},{})",
                    parameters->tx0, parameters->ty0, parameters->image_offset_x0,
                    parameters->image_offset_y0);
      return GrkRCFail;
    }
    if(tilesOpt->count() > 0)
    {
      auto tx1 = uint_adds(parameters->tx0, parameters->t_width); /* manage overflow */
      auto ty1 = uint_adds(parameters->ty0, parameters->t_height); /* manage overflow */
      if(tx1 <= parameters->image_offset_x0 || ty1 <= parameters->image_offset_y0)
      {
        spdlog::error("Tile grid: first tile bottom, right hand corner\n"
                      "({},{}) must lie to the right and bottom of"
                      " image offset ({},{})\n so that the tile overlaps with the image area.",
                      tx1, ty1, parameters->image_offset_x0, parameters->image_offset_y0);
        return GrkRCFail;
      }
    }
  }
  if(commentOpt->count() > 0)
  {
    std::istringstream f(comment);
    std::string s;
    while(getline(f, s, '|'))
    {
      if(s.empty())
        continue;
      if(s.length() > GRK_MAX_COMMENT_LENGTH)
      {
        spdlog::warn(" Comment length {} is greater than maximum comment length {}. Ignoring",
                     (uint32_t)s.length(), GRK_MAX_COMMENT_LENGTH);
        continue;
      }
      size_t count = parameters->num_comments;
      if(count == GRK_NUM_COMMENTS_SUPPORTED)
      {
        spdlog::warn(" Grok compressor is limited to {} comments. Ignoring subsequent comments.",
                     GRK_NUM_COMMENTS_SUPPORTED);
        break;
      }
      // ISO Latin comment
      parameters->is_binary_comment[count] = false;
      parameters->comment[count] = (char*)new uint8_t[s.length()];
      memcpy(parameters->comment[count], s.c_str(), s.length());
      parameters->comment_len[count] = (uint16_t)s.length();
      parameters->num_comments++;
    }
  }
  if(tilePartsOpt->count() > 0 && tileParts != "0")
  {
    parameters->new_tile_part_progression_divider = charToUint8(tileParts[0]);
    parameters->enable_tile_part_generation = true;
  }
  if(!isHT && modeOpt->count() > 0)
  {
    parameters->cblk_sty = mode & 0X7F;
    if(parameters->cblk_sty & GRK_CBLKSTY_HT_ONLY)
    {
      spdlog::error("High throughput compression mode cannot be be used for non HTJ2K file");
      return GrkRCFail;
    }
  }
  if(!isHT && compressionRatiosOpt->count() > 0 && qualityOpt->count() > 0)
  {
    spdlog::error("compression by both rate distortion and quality is not allowed");
    return GrkRCFail;
  }
  if(!isHT && compressionRatiosOpt->count() > 0)
  {
    const char* s = compressionRatios.c_str();
    parameters->numlayers = 0;
    while(sscanf(s, "%lf", &parameters->layer_rate[parameters->numlayers]) == 1)
    {
      parameters->numlayers++;
      while(*s && *s != ',')
      {
        s++;
      }
      if(!*s)
        break;
      s++;
    }

    // sanity check on rates
    double lastRate = DBL_MAX;
    for(uint32_t i = 0; i < parameters->numlayers; ++i)
    {
      if(parameters->layer_rate[i] > lastRate)
      {
        spdlog::error("rates must be listed in descending order");
        return GrkRCFail;
      }
      if(parameters->layer_rate[i] < 1.0)
      {
        spdlog::error("rates must be greater than or equal to one");
        return GrkRCFail;
      }
      lastRate = parameters->layer_rate[i];
    }

    parameters->allocation_by_rate_distortion = true;
    // set compression ratio of 1 equal to 0, to signal lossless layer
    for(uint32_t i = 0; i < parameters->numlayers; ++i)
    {
      if(parameters->layer_rate[i] == 1)
        parameters->layer_rate[i] = 0;
    }
  }
  else if(!isHT && qualityOpt->count() > 0)
  {
    const char* s = quality.c_str();
    while(sscanf(s, "%lf", &parameters->layer_distortion[parameters->numlayers]) == 1)
    {
      parameters->numlayers++;
      while(*s && *s != ',')
      {
        s++;
      }
      if(!*s)
        break;
      s++;
    }
    parameters->allocation_by_quality = true;

    // sanity check on quality values
    double lastDistortion = -1;
    for(uint16_t i = 0; i < parameters->numlayers; ++i)
    {
      auto distortion = parameters->layer_distortion[i];
      if(distortion < 0)
      {
        spdlog::error("PSNR values must be greater than or equal to zero");
        return GrkRCFail;
      }
      if(distortion < lastDistortion &&
         !(i == (uint16_t)(parameters->numlayers - 1) && distortion == 0))
      {
        spdlog::error("PSNR values must be listed in ascending order");
        return GrkRCFail;
      }
      lastDistortion = distortion;
    }
  }
#else
  if(!cinema2KOpt->count() > 0 && !cinema4KOpt->count() > 0)
    return GrkRCFail;

#endif
  if(pluginPathOpt->count() > 0)
  {
    if(pluginPath)
      strcpy(pluginPath, pluginPathStr.c_str());
  }
  inputFolder->set_imgdir = false;
  if(batchSrcOpt->count() > 0)
  {
    // first check if this is a comma separated list
    std::stringstream ss(batchSrc);
    uint32_t count = 0;
    while(ss.good())
    {
      std::string substr;
      std::getline(ss, substr, ',');
      count++;
    }
    if(count >= 6)
    {
      parameters->shared_memory_interface = true;
    }
    else
    {
      if(!validateDirectory(batchSrc))
        return GrkRCFail;
    }
    inputFolder->imgdirpath = (char*)malloc(strlen(batchSrc.c_str()) + 1);
    strcpy(inputFolder->imgdirpath, batchSrc.c_str());
    inputFolder->set_imgdir = true;
  }
  if(outFolder)
  {
    outFolder->set_imgdir = false;
    if(outDirOpt->count() > 0)
    {
      if(!validateDirectory(outDir))
        return GrkRCFail;
      outFolder->imgdirpath = (char*)malloc(strlen(outDir.c_str()) + 1);
      strcpy(outFolder->imgdirpath, outDir.c_str());
      outFolder->set_imgdir = true;
    }
  }
  if(kernelBuildOptionsOpt->count() > 0)
    parameters->kernel_build_options = kernelBuildOptions;
  if(!isHT && qualityOpt->count() == 0 && compressionRatiosOpt->count() == 0)
  {
    /* if no rate was entered, then lossless by default */
    parameters->layer_rate[0] = 0;
    parameters->numlayers = 1;
    parameters->allocation_by_rate_distortion = false;
  }
  // the layer count is only known once the rates are parsed
  if(pocOpt->count() > 0)
  {
    for(uint32_t i = 0; i <= parameters->numpocs; i++)
    {
      auto& progression = parameters->progression[i];
      if(progression.lay_e > parameters->numlayers)
      {
        spdlog::warn("End layer {} in POC {} is greater than total number of layers {}. "
                     "Truncating.",
                     progression.lay_e, i, parameters->numlayers);
        progression.lay_e = parameters->numlayers;
      }
    }
  }
  // cinema/broadcast profiles
  if(!isHT)
  {
    if(cinema2KOpt->count() > 0)
    {
      validateCinema(cinema2K, GRK_PROFILE_CINEMA_2K, parameters);
      parameters->write_tlm = true;
      spdlog::warn("Cinema 2K profile activated. Other options specified may be overridden");
    }
    else if(cinema4KOpt->count() > 0)
    {
      validateCinema(cinema4K, GRK_PROFILE_CINEMA_4K, parameters);
      spdlog::warn("Cinema 4K profile activated. Other options specified may be overridden");
      parameters->write_tlm = true;
    }
    else if(broadcastOpt->count() > 0)
    {
      int mainlevel = 0;
      int profile = 0;
      int framerate = 0;
      const char* msg = "Wrong value for --broadcast. Should be "
                        "<PROFILE>[,mainlevel=X][,framerate=FPS] where <PROFILE> is one "
                        "of SINGLE/MULTI/MULTI_R.";
      char* arg = (char*)broadcast.c_str();
      char* comma;

      comma = strstr(arg, ",mainlevel=");
      if(comma && sscanf(comma + 1, "mainvlevel=%d", &mainlevel) != 1)
      {
        spdlog::error("{}", msg);
        return GrkRCFail;
      }
      comma = strstr(arg, ",framerate=");
      if(comma && sscanf(comma + 1, "framerate=%d", &framerate) != 1)
      {
        spdlog::error("{}", msg);
        return GrkRCFail;
      }
      comma = strchr(arg, ',');
      if(comma != nullptr)
      {
        *comma = 0;
      }
      if(strcmp(arg, "SINGLE") == 0)
      {
        profile = GRK_PROFILE_BC_SINGLE;
      }
      else if(strcmp(arg, "MULTI") == 0)
      {
        profile = GRK_PROFILE_BC_MULTI;
      }
      else if(strcmp(arg, "MULTI_R") == 0)
      {
        profile = GRK_PROFILE_BC_MULTI_R;
      }
      else
      {
        spdlog::error("{}", msg);
        return GrkRCFail;
      }

      if(!(mainlevel >= 0 && mainlevel <= 11))
      {
        /* Voluntarily rough validation. More fine grained done in library */
        spdlog::error("Invalid mainlevel value {}.", mainlevel);
        return GrkRCFail;
      }
      parameters->rsiz = (uint16_t)(profile | mainlevel);
      spdlog::warn("Broadcast profile activated. Other options specified may be overridden");
      parameters->framerate = (uint16_t)framerate;
      if(framerate > 0)
      {
        const int limitMBitsSec[] = {0,
                                     GRK_BROADCAST_LEVEL_1_MBITSSEC,
                                     GRK_BROADCAST_LEVEL_2_MBITSSEC,
                                     GRK_BROADCAST_LEVEL_3_MBITSSEC,
                                     GRK_BROADCAST_LEVEL_4_MBITSSEC,
                                     GRK_BROADCAST_LEVEL_5_MBITSSEC,
                                     GRK_BROADCAST_LEVEL_6_MBITSSEC,
                                     GRK_BROADCAST_LEVEL_7_MBITSSEC,
                                     GRK_BROADCAST_LEVEL_8_MBITSSEC,
                                     GRK_BROADCAST_LEVEL_9_MBITSSEC,
                                     GRK_BROADCAST_LEVEL_10_MBITSSEC,
                                     GRK_BROADCAST_LEVEL_11_MBITSSEC};
        parameters->max_cs_size =
            (uint64_t)(limitMBitsSec[mainlevel] * (1000.0 * 1000 / 8) / framerate);
        spdlog::info("Setting max code stream size to {} bytes.", parameters->max_cs_size);
        parameters->write_tlm = true;
      }
    }
    if(imfOpt->count() > 0)
    {
      uint32_t mainlevel = 0;
      uint32_t sublevel = 0;
      uint32_t profile = 0;
      uint32_t framerate = 0;
      const char* msg =
          "Wrong value for --imf. Should be "
          "<PROFILE>[,mainlevel=X][,sublevel=Y][,framerate=FPS] where <PROFILE> is one "
          "of 2K/4K/8K/2K_R/4K_R/8K_R.";
      char* arg = (char*)imf.c_str();
      char* comma;

      comma = strstr(arg, ",mainlevel=");
      if(comma && sscanf(comma + 1, "mainlevel=%u", &mainlevel) != 1)
      {
        spdlog::error("{}", msg);
        return GrkRCFail;
      }

      comma = strstr(arg, ",sublevel=");
      if(comma && sscanf(comma + 1, "sublevel=%u", &sublevel) != 1)
      {
        spdlog::error("{}", msg);
        return GrkRCFail;
      }

      comma = strstr(arg, ",framerate=");
      if(comma && sscanf(comma + 1, "framerate=%u", &framerate) != 1)
      {
        spdlog::error("{}", msg);
        return GrkRCFail;
      }

      comma = strchr(arg, ',');
      if(comma != nullptr)
      {
        *comma = 0;
      }

      if(strcmp(arg, "2K") == 0)
      {
        profile = GRK_PROFILE_IMF_2K;
      }
      else if(strcmp(arg, "4K") == 0)
      {
        profile = GRK_PROFILE_IMF_4K;
      }
      else if(strcmp(arg, "8K") == 0)
      {
        profile = GRK_PROFILE_IMF_8K;
      }
      else if(strcmp(arg, "2K_R") == 0)
      {
        profile = GRK_PROFILE_IMF_2K_R;
      }
      else if(strcmp(arg, "4K_R") == 0)
      {
        profile = GRK_PROFILE_IMF_4K_R;
      }
      else if(strcmp(arg, "8K_R") == 0)
      {
        profile = GRK_PROFILE_IMF_8K_R;
      }
      else
      {
        spdlog::error("{}", msg);
        return GrkRCFail;
      }
      if(mainlevel > 11)
      {
        /* Voluntarily rough validation. More fine grained done in library */
        spdlog::error("Invalid main level {}.", mainlevel);
        return GrkRCFail;
      }
      if(sublevel > 9)
      {
        /* Voluntarily rough validation. More fine grained done in library */
        spdlog::error("Invalid sub-level {}.", sublevel);
        return GrkRCFail;
      }
      parameters->rsiz = (uint16_t)(profile | (sublevel << 4) | mainlevel);
      spdlog::warn("IMF profile activated. Other options specified may be overridden");

      parameters->framerate = (uint16_t)framerate;
      if(framerate > 0 && sublevel != 0)
      {
        const int limitMBitsSec[] = {0,
                                     GRK_IMF_SUBLEVEL_1_MBITSSEC,
                                     GRK_IMF_SUBLEVEL_2_MBITSSEC,
                                     GRK_IMF_SUBLEVEL_3_MBITSSEC,
                                     GRK_IMF_SUBLEVEL_4_MBITSSEC,
                                     GRK_IMF_SUBLEVEL_5_MBITSSEC,
                                     GRK_IMF_SUBLEVEL_6_MBITSSEC,
                                     GRK_IMF_SUBLEVEL_7_MBITSSEC,
                                     GRK_IMF_SUBLEVEL_8_MBITSSEC,
                                     GRK_IMF_SUBLEVEL_9_MBITSSEC};
        parameters->max_cs_size =
            (uint64_t)(limitMBitsSec[sublevel] * (1000.0 * 1000 / 8) / framerate);
        spdlog::info("Setting max code stream size to {} bytes.", parameters->max_cs_size);
      }
      parameters->write_tlm = true;
    }
    if(rsizOpt->count() > 0)
    {
      if(cinema2KOpt->count() > 0 || cinema4KOpt->count() > 0)
        grk::warningCallback("Cinema profile set - rsiz parameter ignored.", nullptr);
      else if(imfOpt->count() > 0)
        grk::warningCallback("IMF profile set - rsiz parameter ignored.", nullptr);
      else
        parameters->rsiz = rsiz;
    }
  }
  else
  {
    parameters->rsiz |= GRK_JPH_RSIZ_FLAG;
  }
  if(serverOpt->count() > 0 && licenseOpt->count() > 0)
  {
    initParams->server_ = server;
    initParams->license_ = license;
  }

  if(inputFolder->set_imgdir)
  {
    if(!(parameters->infile[0] == 0))
    {
      spdlog::error("options --batch-src and --in-file cannot be used together ");
      return GrkRCFail;
    }
    // MJ2 directory encode: allow -y with -o since all frames go into one file
    if(parameters->cod_format == GRK_FMT_MJ2)
    {
      if(parameters->outfile[0] == 0)
      {
        spdlog::error("MJ2 directory encode requires --out-file <file.mj2>");
        return GrkRCFail;
      }
    }
    else
    {
      if(!inputFolder->set_out_format)
      {
        spdlog::error("When --batch-src is used, --out-fmt <FORMAT> must be used ");
        spdlog::error("Only one format allowed! Valid formats are j2k and jp2");
        return GrkRCFail;
      }
      if(!((parameters->outfile[0] == 0)))
      {
        spdlog::error("options --batch-src and --out-file cannot be used together ");
        spdlog::error("Specify OutputFormat using --out-fmt<FORMAT> ");
        return GrkRCFail;
      }
    }
  }
  else
  {
    if(parameters->cod_format == GRK_FMT_UNK && !initParams->in_image)
    {
      if(parameters->infile[0] == 0)
      {
        spdlog::error("Missing input file parameter\n"
                      "Example: {} -i image.pgm -o image.j2k",
                      argv[0]);
        spdlog::error("   Help: {} -h", argv[0]);
        return GrkRCFail;
      }
    }

    if(parameters->outfile[0] == 0 && !initParams->stream_)
    {
      spdlog::error("Missing output file parameter\n"
                    "Example: {} -i image.pgm -o image.j2k",
                    argv[0]);
      spdlog::error("   Help: {} -h", argv[0]);
      return GrkRCFail;
    }
  }
  if((parameters->decod_format == GRK_FMT_RAW && parameters->raw_cp.width == 0) ||
     (parameters->decod_format == GRK_FMT_RAWL && parameters->raw_cp.width == 0))
  {
    spdlog::error("invalid raw image parameters");
    spdlog::error("Please use the Format option -F:");
    spdlog::error("-F rawWidth,rawHeight,rawComp,rawBitDepth,s/u (Signed/Unsigned)");
    spdlog::error("Example: -i lena.raw -o lena.j2k -F 512,512,3,8,u");
    return GrkRCFail;
  }
  if((parameters->tx0 > 0 && parameters->tx0 > parameters->image_offset_x0) ||
     (parameters->ty0 > 0 && parameters->ty0 > parameters->image_offset_y0))
  {
    spdlog::error("Tile offset cannot be greater than image offset : TX0({})<=IMG_X0({}) "
                  "TYO({})<=IMG_Y0({}) ",
                  parameters->tx0, parameters->image_offset_x0, parameters->ty0,
                  parameters->image_offset_y0);
    return GrkRCFail;
  }
  for(uint32_t i = 0; i < parameters->numpocs; i++)
  {
    if(parameters->progression[i].progression == -1)
    {
      spdlog::error("Unrecognized progression order in option -P (POC n {}) [LRCP, RLCP, "
                    "RPCL, PCRL, CPRL] ",
                    i + 1);
    }
  }
  /* If subsampled image is provided, automatically disable MCT */
  if(((parameters->decod_format == GRK_FMT_RAW) || (parameters->decod_format == GRK_FMT_RAWL)) &&
     (((parameters->raw_cp.numcomps > 1) &&
       ((parameters->raw_cp.comps[1].dx > 1) || (parameters->raw_cp.comps[1].dy > 1))) ||
      ((parameters->raw_cp.numcomps > 2) &&
       ((parameters->raw_cp.comps[2].dx > 1) || (parameters->raw_cp.comps[2].dy > 1)))))
  {
    parameters->mct = 0;
  }

  return GrkRCSuccess;
}

static uint64_t pluginCompressCallback(grk_plugin_compress_user_callback_info* info)
{
  return compressFrame(info, false);
}

static uint64_t compressFrame(grk_plugin_compress_user_callback_info* info, bool isPluginBatch)
{
  auto parameters = info->compressor_parameters;
  grk_cparameters frameParameters;
  uint64_t compressedBytes = 0;
  grk_object* codec = nullptr;
  grk_image* image = info->image;
  std::unique_ptr<IStripReader> stripReader;
  bool createdImage = false;
  bool attachedPluginMetadata = false;
  std::string outfile;
  std::string temp_ofname;

  bool hasStreamParams = info->stream_params.file[0] || info->stream_params.buf;
  // get output file
  if(!hasStreamParams)
  {
    if(info->output_file_name && info->output_file_name[0])
    {
      if(info->output_file_name_is_relative)
      {
        temp_ofname = withoutExtension(info->output_file_name);
        if(img_fol_plugin.set_out_format)
        {
          outfile =
              (out_fol_plugin.imgdirpath ? out_fol_plugin.imgdirpath : img_fol_plugin.imgdirpath);
          outfile += grk::pathSeparator() + temp_ofname + "." + img_fol_plugin.out_format;
        }
      }
      else
      {
        outfile = info->output_file_name;
      }
    }
    else
    {
      goto cleanup;
    }
  }

  // read image from disk if in-memory image is not available
  if(!image)
  {
    if(parameters->decod_format == GRK_FMT_UNK)
    {
      int fmt = grk_get_file_format((char*)info->input_file_name);
      if(fmt <= GRK_FMT_UNK)
      {
        spdlog::error("Unknown input format.");
        goto cleanup;
      }
      parameters->decod_format = (GRK_SUPPORTED_FILE_FMT)fmt;
      if(!isDecodedFormatSupported(parameters->decod_format))
      {
        spdlog::error("Unsupported input format {}.", fmt);
        goto cleanup;
      }
    }
    /* decode the source image */
    if(!pluginReady && parameters->cod_format != GRK_FMT_MJ2)
    {
      auto input = loadStripInput(info->input_file_name, parameters);
      image = input.image;
      stripReader = std::move(input.stripReader);
    }
    else
    {
      image = loadInputImage(info->input_file_name, parameters);
    }
    if(!image)
    {
      spdlog::error("Unable to load input file");
      goto cleanup;
    }

    /* Can happen if input file is TIFF or PNG
     * and GROK_HAVE_LIBTIF or GROK_HAVE_LIBPNG is undefined
     */
    if(!image)
    {
      spdlog::error("Unable to load file: no image generated.");
      goto cleanup;
    }
    createdImage = true;
  }
#if 0
	if(hasStreamParams)
	{
		info->stream_params.len = info->stream->len;
		info->stream_params.buf = info->stream->buf;
		/*
		auto fp = fopen(info->input_file_name, "rb");
		if(!fp)
		{
			spdlog::error("grk_compress: unable to open file {} for reading",
						  info->input_file_name);
			bSuccess = false;
			goto cleanup;
		}

		auto rc = GRK_FSEEK(fp, 0U, SEEK_END);
		if(rc == -1)
		{
			spdlog::error("grk_compress: unable to seek on file {}", info->input_file_name);
			fclose(fp);
			bSuccess = false;
			goto cleanup;
		}
		auto fileLength = GRK_FTELL(fp);
		if(fileLength == -1)
		{
			spdlog::error("grk_compress: unable to ftell on file {}", info->input_file_name);
			fclose(fp);
			bSuccess = false;
			goto cleanup;
		}
		fclose(fp);

		if(fileLength)
		{
			//  option to write to buffer, assuming one knows how large compressed stream will be
			uint64_t imageSize =
				(((uint64_t)(image->x1 - image->x0) * (uint64_t)(image->y1 - image->y0) *
				  image->numcomps * ((image->comps[0].prec + 7U) / 8U)) *
				 3U) /
				2U;
			info->stream_params.len =
				(size_t)fileLength > imageSize ? (size_t)fileLength : imageSize;
			info->stream_params.buf = new uint8_t[info->stream_params.len];
		}
		*/
	}
#endif
  // limit to 16 bit precision
  for(uint16_t i = 0; i < image->numcomps; ++i)
  {
    if(image->comps[i].prec > GRK_MAX_SUPPORTED_IMAGE_PRECISION)
    {
      spdlog::error("precision = {} not supported:", image->comps[i].prec);
      goto cleanup;
    }
  }

  // a plugin batch shares parameters across frames of different shapes
  frameParameters = *parameters;
  if(info->tile)
    frameParameters.num_threads = 1;
  /* Decide if MCT should be used */
  if(frameParameters.mct == 255)
  { /* mct mode has not been set in commandline */
    frameParameters.mct = (image->numcomps >= 3) ? 1 : 0;
  }
  else
  { /* mct mode has been set in commandline */
    if((frameParameters.mct == 1) && (image->numcomps < 3))
    {
      spdlog::error("RGB->YCC conversion cannot be used:");
      spdlog::error("Input image has less than 3 components");
      goto cleanup;
    }
  }

  if((GRK_IS_BROADCAST(parameters->rsiz) || GRK_IS_IMF(parameters->rsiz)) &&
     parameters->framerate != 0)
  {
    uint32_t avgcomponents = image->numcomps;
    if(image->numcomps == 3 && image->comps[1].dx == 2 && image->comps[1].dy == 2)
    {
      avgcomponents = 2;
    }
    double msamplespersec =
        (double)image->x1 * image->y1 * avgcomponents * parameters->framerate / 1e6;
    uint32_t limit = 0;
    const uint32_t level = GRK_GET_LEVEL(parameters->rsiz);
    if(level > 0U && level <= GRK_LEVEL_MAX)
    {
      if(GRK_IS_BROADCAST(parameters->rsiz))
      {
        const uint32_t limitMSamplesSec[] = {0,
                                             GRK_BROADCAST_LEVEL_1_MSAMPLESSEC,
                                             GRK_BROADCAST_LEVEL_2_MSAMPLESSEC,
                                             GRK_BROADCAST_LEVEL_3_MSAMPLESSEC,
                                             GRK_BROADCAST_LEVEL_4_MSAMPLESSEC,
                                             GRK_BROADCAST_LEVEL_5_MSAMPLESSEC,
                                             GRK_BROADCAST_LEVEL_6_MSAMPLESSEC,
                                             GRK_BROADCAST_LEVEL_7_MSAMPLESSEC,
                                             GRK_BROADCAST_LEVEL_8_MSAMPLESSEC,
                                             GRK_BROADCAST_LEVEL_9_MSAMPLESSEC,
                                             GRK_BROADCAST_LEVEL_10_MSAMPLESSEC,
                                             GRK_BROADCAST_LEVEL_11_MSAMPLESSEC};
        limit = limitMSamplesSec[level];
      }
      else if(GRK_IS_IMF(parameters->rsiz))
      {
        const uint32_t limitMSamplesSec[] = {0,
                                             GRK_IMF_MAINLEVEL_1_MSAMPLESSEC,
                                             GRK_IMF_MAINLEVEL_2_MSAMPLESSEC,
                                             GRK_IMF_MAINLEVEL_3_MSAMPLESSEC,
                                             GRK_IMF_MAINLEVEL_4_MSAMPLESSEC,
                                             GRK_IMF_MAINLEVEL_5_MSAMPLESSEC,
                                             GRK_IMF_MAINLEVEL_6_MSAMPLESSEC,
                                             GRK_IMF_MAINLEVEL_7_MSAMPLESSEC,
                                             GRK_IMF_MAINLEVEL_8_MSAMPLESSEC,
                                             GRK_IMF_MAINLEVEL_9_MSAMPLESSEC,
                                             GRK_IMF_MAINLEVEL_10_MSAMPLESSEC,
                                             GRK_IMF_MAINLEVEL_11_MSAMPLESSEC};
        limit = limitMSamplesSec[level];
      }
    }
    if(msamplespersec > limit)
      spdlog::warn("MSamples/sec is {}, whereas limit is {}.", msamplespersec, limit);
  }

#ifdef GROK_HAVE_LIBTIFF
  // the plugin reads only the pixels of a TIFF, not its metadata tags
  if(info->tile && !createdImage && info->input_file_name && info->input_file_name[0])
  {
    TIFFFormat tif;
    if(!tif.readMetadata(info->input_file_name, image, &frameParameters))
      goto cleanup;
    attachedPluginMetadata = true;
  }
#endif
  if(isPluginBatch && info->tile && frameParameters.cod_format == GRK_FMT_J2K)
  {
    compressedBytes = compressBatchCodestream(image, &frameParameters, info->tile, outfile);
    goto cleanup;
  }
  if(!info->stream_params.buf)
  {
    safe_strcpy(info->stream_params.file, outfile.c_str());
  }
  if(stripReader)
  {
    codec = grk_compress_init_strips(&info->stream_params, &frameParameters, image);
    if(codec && !stripReader->pushStrips(codec, image->comps[0].data_type))
    {
      spdlog::error("failed to compress image strips");
      goto cleanup;
    }
  }
  else
  {
    codec = grk_compress_init(&info->stream_params, &frameParameters, image);
  }
  if(!codec)
  {
    spdlog::error("failed to compress image: grk_compress_init");
    goto cleanup;
  }
  compressedBytes = grk_compress(codec, info->tile);
  if(!compressedBytes)
  {
    spdlog::error("failed to compress image: grk_compress");
    goto cleanup;
  }
  {
    // carry the threshold to the next frame of a directory encode, zero included
    uint16_t slopeThreshold = grk_compress_get_slope_threshold(codec);
    parameters->rate_control_slope_hint = slopeThreshold;
    spdlog::info("rate control slope threshold {}", slopeThreshold);
  }

cleanup:
  grk_object_unref(codec);
  if(createdImage)
    grk_object_unref(&image->obj);
  if(attachedPluginMetadata && image->meta)
  {
    grk_object_unref(&image->meta->obj);
    image->meta = nullptr;
  }
  if(!compressedBytes)
  {
    spdlog::error("failed to compress image");
    if(parameters->outfile[0])
    {
      bool allocated = false;
      char* p = actual_path(parameters->outfile, &allocated);
      remove(p);
      if(allocated)
        free(p);
    }
  }
  return compressedBytes;
}

// returns 0 if failed, 1 if succeeded,
// and 2 if file is not suitable for compression
int GrkCompress::compress(const std::string& inputFile, CompressInitParams* initParams)
{
  // clear for next file compress
  initParams->parameters.write_capture_resolution_from_file = false;
  // don't reset format if reading from STDIN
  if(initParams->parameters.infile[0])
    initParams->parameters.decod_format = GRK_FMT_UNK;
  if(initParams->inputFolder.set_imgdir)
  {
    if(nextFile(inputFile, &initParams->inputFolder,
                initParams->outFolder.set_imgdir ? &initParams->outFolder
                                                 : &initParams->inputFolder,
                &initParams->parameters))
    {
      return 2;
    }
  }
  grk_plugin_compress_user_callback_info callbackInfo;
  memset(&callbackInfo, 0, sizeof(grk_plugin_compress_user_callback_info));
  callbackInfo.compressor_parameters = &initParams->parameters;
  callbackInfo.image = initParams->in_image;
  if(initParams->stream_)
    callbackInfo.stream_params = *initParams->stream_;
  callbackInfo.output_file_name = initParams->parameters.outfile;
  callbackInfo.input_file_name = initParams->parameters.infile;

  uint64_t compressedBytes = pluginCompressCallback(&callbackInfo);
  if(initParams->stream_)
    initParams->stream_->buf_compressed_len = compressedBytes;

  return compressedBytes ? 1 : 0;
}

} // namespace grk
