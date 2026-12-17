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

#include <filesystem>
#include <cinttypes>
#ifndef _WIN32
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/stat.h>
#endif /* _WIN32 */
#include <climits>
#include <string>
#include <sstream>
#include <chrono>
#include <thread>
#include <algorithm>

#include "grk_apps_config.h"
#include "common.h"
#include "grok.h"
#include "decompress_help.h"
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
#include "grk_string.h"
#include "GrkDecompress.h"
#include "codestream/CodeStreamLimits.h"
#include "Messenger.h"

namespace grk
{
void exit_func()
{
  grk_plugin_stop_batch_decompress();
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

static void decompress_help_display(void)
{
  fprintf(stdout,
          "grk_decompress - decompress JPEG 2000 codestream to various image formats.\n"
          "This utility has been compiled against libgrokj2k v%s.\n\n",
          grk_version());
  fputs(decompress_help_text, stdout);
}
GrkDecompress::GrkDecompress()
    : storeToDisk(true), incrementalWriteActive_(false), incrementalBandFormat_(nullptr),
      incrementalBandRowsWritten_(0), incrementalBandRowsExpected_(0), imageFormat(nullptr),
      messenger_(nullptr)
{}
GrkDecompress::~GrkDecompress(void)
{
  delete imageFormat;
  imageFormat = nullptr;
}
void GrkDecompress::printTiming(uint32_t num_images, std::chrono::duration<double> elapsed)
{
  if(!num_images)
    return;
  std::string temp = (num_images > 1) ? "ms/image" : "ms";
  spdlog::info("decompress time: {} {}", (elapsed.count() * 1000) / (double)num_images, temp);
}

bool GrkDecompress::parsePrecision(const char* option, grk_decompress_parameters* parameters)
{
  const char* remaining = option;
  bool result = true;

  /* reset */
  if(parameters->precision)
  {
    free(parameters->precision);
    parameters->precision = nullptr;
  }
  parameters->num_precision = 0U;

  while(true)
  {
    uint32_t prec;
    char mode;
    char comma;
    int count;

    count = sscanf(remaining, "%u%c%c", &prec, &mode, &comma);
    if(count == 1)
    {
      mode = 'C';
      count++;
    }
    if((count == 2) || (mode == ','))
    {
      if(mode == ',')
        mode = 'C';
      comma = ',';
      count = 3;
    }
    if(count == 3)
    {
      if((prec < 1) || (prec > 32))
      {
        spdlog::error("Invalid precision {} in precision option {}", prec, option);
        result = false;
        break;
      }
      if((mode != 'C') && (mode != 'S'))
      {
        spdlog::error("Invalid precision mode %c in precision option {}", mode, option);
        result = false;
        break;
      }
      if(comma != ',')
      {
        spdlog::error("Invalid character %c in precision option {}", comma, option);
        result = false;
        break;
      }

      if(parameters->precision == nullptr)
      {
        /* first one */
        parameters->precision = (grk_precision*)malloc(sizeof(grk_precision));
        if(parameters->precision == nullptr)
        {
          spdlog::error("Could not allocate memory for precision option");
          result = false;
          break;
        }
      }
      else
      {
        uint32_t new_size = parameters->num_precision + 1U;
        grk_precision* new_prec;

        if(new_size == 0U)
        {
          spdlog::error("Could not allocate memory for precision option");
          result = false;
          break;
        }

        new_prec = (grk_precision*)realloc(parameters->precision, new_size * sizeof(grk_precision));
        if(new_prec == nullptr)
        {
          spdlog::error("Could not allocate memory for precision option");
          result = false;
          break;
        }
        parameters->precision = new_prec;
      }

      parameters->precision[parameters->num_precision].prec = (uint8_t)prec;
      switch(mode)
      {
        case 'C':
          parameters->precision[parameters->num_precision].mode = GRK_PREC_MODE_CLIP;
          break;
        case 'S':
          parameters->precision[parameters->num_precision].mode = GRK_PREC_MODE_SCALE;
          break;
        default:
          break;
      }
      parameters->num_precision++;

      remaining = strchr(remaining, ',');
      if(remaining == nullptr)
      {
        break;
      }
      remaining += 1;
    }
    else
    {
      spdlog::error("Could not parse precision option {}", option);
      result = false;
      break;
    }
  }

  return result;
}

bool GrkDecompress::parseRescale(const char* option, grk_decompress_parameters* parameters)
{
  if(parameters->rescale)
  {
    free(parameters->rescale);
    parameters->rescale = nullptr;
  }
  parameters->num_rescale = 0U;

  const char* remaining = option;
  while(true)
  {
    double sm, sM, dm, dM;
    int consumed = 0;
    int n = sscanf(remaining, "%lf,%lf,%lf,%lf%n", &sm, &sM, &dm, &dM, &consumed);
    if(n != 4)
    {
      spdlog::error("Could not parse rescale option {}", option);
      return false;
    }
    if(sm == sM)
    {
      spdlog::error("Rescale src_min == src_max in option {}", option);
      return false;
    }
    uint32_t new_size = parameters->num_rescale + 1U;
    auto new_arr = (grk_rescale*)realloc(parameters->rescale, new_size * sizeof(grk_rescale));
    if(!new_arr)
    {
      spdlog::error("Could not allocate memory for rescale option");
      return false;
    }
    parameters->rescale = new_arr;
    parameters->rescale[parameters->num_rescale] = {sm, sM, dm, dM};
    parameters->num_rescale = new_size;

    const char* sep = remaining + consumed;
    if(*sep == '\0')
      break;
    if(*sep != ';')
    {
      spdlog::error("Invalid separator '{}' in rescale option {}", *sep, option);
      return false;
    }
    remaining = sep + 1;
  }
  return true;
}

char GrkDecompress::nextFile(const std::string& inputFile, const grk_img_fol* inputFolder,
                             const grk_img_fol* outFolder, grk_decompress_parameters* parameters)
{
  spdlog::info("File: \"{}\"", inputFile.c_str());
  std::string infilename = inputFolder->imgdirpath + std::string(pathSeparator()) + inputFile;
  if(grk::strcpy_s(parameters->infile, sizeof(parameters->infile), infilename.c_str()) != 0)
    return 1;

  auto temp_ofname = inputFile;
  auto pos = inputFile.rfind(".");
  if(pos != std::string::npos)
    temp_ofname = inputFile.substr(0, pos);
  if(inputFolder->set_out_format)
  {
    std::string outfilename = outFolder->imgdirpath + std::string(pathSeparator()) + temp_ofname +
                              "." + inputFolder->out_format;
    if(grk::strcpy_s(parameters->outfile, sizeof(parameters->outfile), outfilename.c_str()) != 0)
      return 1;
  }

  return 0;
}

/**
 * Convert compression string to compression code. (use TIFF codes)
 */
uint32_t GrkDecompress::getCompressionCode(const std::string& compressionString)
{
  if(compressionString == "NONE")
    return 0;
  else if(compressionString == "LZW")
    return 5;
  else if(compressionString == "JPEG")
    return 7;
  else if(compressionString == "PACKBITS")
    return 32773;
  else if(compressionString == "ZIP")
    return 8;
  else if(compressionString == "LZMA")
    return 34925;
  else if(compressionString == "ZSTD")
    return 50000;
  else if(compressionString == "WEBP")
    return 50001;
  else
    return UINT_MAX;
}

void GrkDecompress::generateCompletion(const CLI::App& app)
{
  std::cout << "# Bash completion script for " << app.get_name() << "\n";
  std::cout << "_grk_decompress_completion() {\n";
  std::cout << "    local cur prev words cword\n";
  std::cout << "    _init_completion || return\n\n";

  // List all options and flags
  std::cout << "    COMPREPLY=( $(compgen -W \"";
  for(const auto* opt : app.get_options())
  {
    for(const auto& sname : opt->get_snames())
      std::cout << "-" << sname << " ";
    for(const auto& lname : opt->get_lnames())
      std::cout << "--" << lname << " ";
  }
  std::cout << "\" -- \"$cur\") )\n";

  // Dynamic suggestions based on previous word
  std::cout << "    case $prev in\n";
  // File/directory options
  for(const auto* opt : {"-a", "--out-dir", "-g", "--plugin-path", "-i", "--in-file", "-o",
                         "--out-file", "-W", "--log-file", "-y", "--batch-src"})
  {
    std::cout << "        " << opt << ")\n";
    std::cout << "            COMPREPLY=( $(compgen -f -- \"$cur\") )\n";
    if(std::string(opt).find("dir") != std::string::npos ||
       std::string(opt).find("src") != std::string::npos)
    {
      std::cout << "            if [[ -z \"$cur\" || -d \"$cur\" ]]; then\n";
      std::cout << "                COMPREPLY=( $(compgen -d -- \"$cur\") )\n";
      std::cout << "            fi\n";
    }
    std::cout << "            return\n";
    std::cout << "            ;;\n";
  }
  std::cout << "    esac\n";
  std::cout << "}\n\n";
  std::cout << "complete -F _grk_decompress_completion grk_decompress\n";
}

GrkRC GrkDecompress::parseCommandLine(int argc, const char* argv[],
                                      DecompressInitParams* initParams)
{
  auto parameters = &initParams->parameters;
  auto inputFolder = &initParams->inputFolder;
  auto outFolder = &initParams->outFolder;
  auto pluginPath = initParams->pluginPath;

  CLI::App cmd("grk_decompress command line", grk_version());

  std::string outDir, compression, decodeRegion, pluginPathStr, inputFile, outputFile, outFor,
      precision, rescale, logfile, inDir, components;
  auto& compIndices = initParams->compIndices;
  uint32_t repetitions = 0, numThreads = 0, kernelBuildOptions = 0,
           compressionLevel = std::numeric_limits<uint32_t>::max(), disableRandomAccess = 0,
           tile = 0, duration = 0;
  uint8_t reduce = 0;
  uint16_t layer = 0;
  int32_t deviceId = 0;
  bool forceRgb = false, splitPnm = false, upsample = false, xml = false, applyPalette = false,
       irreversibleInt16 = false;

  auto outDirOpt = cmd.add_option("-a,--out-dir", outDir, "Output directory");
  auto compressionOpt = cmd.add_option("-c,--compression", compression, "Output compression type");
  auto decodeRegionOpt = cmd.add_option("-d,--region", decodeRegion, "Decompress region");
  auto repetitionsOpt =
      cmd.add_option("-e,--repetitions", repetitions,
                     "Number of decompress repetitions, for either a folder or a single file");
  auto forceRgbOpt =
      cmd.add_flag("-f,--force-rgb", forceRgb, "Force sRGB colour format for output");
  auto applyPaletteOpt =
      cmd.add_flag("--apply-palette", applyPalette,
                   "Apply palette LUT and expand index channel to colour channels (default: "
                   "preserve palette + index for TIFF/BMP output where supported)");
  auto pluginPathOpt = cmd.add_option("-g,--plugin-path", pluginPathStr, "Plugin path");
  auto deviceIdOpt = cmd.add_option("-G,--device-id", deviceId, "Device ID");
  auto numThreadsOpt = cmd.add_option("-H,--num-threads", numThreads, "Number of threads");
  auto inputFileOpt = cmd.add_option("-i,--in-file", inputFile, "Input file");
  cmd.add_flag("--irreversible-int16", irreversibleInt16,
               "Decode irreversible 9/7 on int16 fixed point up to 13 bit precision instead of 10. "
               "Faster, but above 10 bits the rounding exceeds the T.803 conformance tolerances");
  auto kernelBuildOptionsOpt =
      cmd.add_option("-k,--kernel-build", kernelBuildOptions, "Kernel build options");
  auto layerOpt = cmd.add_option("-l,--layers", layer, "Number of layers to decompress")
                      ->check(CLI::Range((uint16_t)1, maxNumLayersJ2K));
  auto compressionLevelOpt =
      cmd.add_option("-L,--compression-level", compressionLevel, "Output compression Level");
  auto randomAccessOpt = cmd.add_option("-m,--random-access", disableRandomAccess,
                                        "Toggle support for random access into code stream");
  auto componentsOpt = cmd.add_option(
      "-n,--components", components,
      "Comma-separated list of 0-based component indices to decode (e.g. '0' or '0,2')");
  auto outputFileOpt = cmd.add_option("-o,--out-file", outputFile, "Output file");
  auto outForOpt = cmd.add_option("-O,--out-fmt", outFor, "Output Format");
  auto precisionOpt = cmd.add_option("-p,--precision", precision, "Force precision");
  auto rescaleOpt =
      cmd.add_option("-S,--rescale", rescale,
                     "Linear value rescale per component: "
                     "src_min,src_max,dst_min,dst_max[;src_min,src_max,dst_min,dst_max...]. "
                     "Last entry applies to remaining components. Runs before -p.");
  auto reduceOpt = cmd.add_option("-r,--reduce", reduce, "Number of final resolutions to skip")
                       ->check(CLI::Range(0, GRK_MAXRLVLS - 1));
  auto splitPnmOpt = cmd.add_flag("-s,--split-pnm", splitPnm, "Split PNM");
  auto tileOpt = cmd.add_option("-t,--tile-index", tile, "Index of tile to decompress");
  auto upsampleOpt = cmd.add_flag("-u,--upsample", upsample, "Upsample");
  cmd.add_option("-W,--log-file", logfile, "Log file path");
  auto xmlOpt = cmd.add_flag("-X,--xml", xml, "XML metadata");
  auto inDirOpt = cmd.add_option("-y,--batch-src", inDir, "Input source");
  auto durationOpt = cmd.add_option("-z,--duration", duration, "Duration in seconds");

  cmd.set_help_flag("-h", "Show abreviated usage");
  cmd.set_version_flag("-v,--version", grk_version(), "Show version");
  cmd.add_flag("--help", "Show detailed usage");
  // Hidden completion generator
  cmd.add_flag("--generate-completion", "Generate Bash completion script")->group("");

  try
  {
    cmd.parse(argc, argv);
  }
  catch(const CLI::ParseError& e)
  {
    int ret = cmd.exit(e);
    if(ret == 0)
      return GrkRCUsage;
    else if(ret == 1)
      return GrkRCParseArgsFailed;
    else
      return GrkRCFail;
  }
  if(cmd.count("--help"))
  {
    decompress_help_display();
    return GrkRCUsage;
  }
  // Generate completion script if requested
  if(cmd["--generate-completion"]->as<bool>())
  {
    generateCompletion(cmd);
    return GrkRCUsage; // Assuming GrkRCSuccess exists; adjust as needed
  }
  bool useStdio =
      inputFileOpt->count() > 0 && outForOpt->count() > 0 && outputFileOpt->count() == 0;
  if(useStdio)
  {
#ifdef _WIN32
    _putenv("GROK_DEBUG=0"); // Windows
#else
    setenv("GROK_DEBUG", "0", 1); // POSIX (Linux, macOS)
#endif
  }
  configureLogging(logfile);

  parameters->io_xml = xmlOpt->count() > 0;
  parameters->force_rgb = forceRgbOpt->count() > 0;
  parameters->apply_palette = applyPaletteOpt->count() > 0;
  if(upsampleOpt->count() > 0)
  {
    if(reduceOpt->count() > 0)
      spdlog::warn("Cannot upsample when reduce argument set. Ignoring");
    else
      parameters->upsample = true;
  }
  parameters->split_by_component = splitPnmOpt->count() > 0;
  if(compressionOpt->count() > 0)
  {
    uint32_t comp = getCompressionCode(compression);
    if(comp == UINT_MAX)
      spdlog::warn("Unrecognized compression {}. Ignoring", compression);
    else
      parameters->compression = comp;
  }
  if(compressionLevelOpt->count() > 0)
    parameters->compression_level = compressionLevel;
  // process
  if(inputFileOpt->count() > 0)
  {
    const char* infile = inputFile.c_str();
    if(grk::strcpy_s(parameters->infile, sizeof(parameters->infile), infile) != 0)
    {
      spdlog::error("Path is too long");
      return GrkRCParseArgsFailed;
    }
  }
  if(outForOpt->count() > 0)
  {
    std::string outformat = std::string(".") + outFor;
    inputFolder->set_out_format = true;
    parameters->cod_format = (GRK_SUPPORTED_FILE_FMT)grk_get_file_format(outformat.c_str());
    switch(parameters->cod_format)
    {
      case GRK_FMT_PGX:
        inputFolder->out_format = "pgx";
        break;
      case GRK_FMT_PXM:
        inputFolder->out_format = "ppm";
        break;
      case GRK_FMT_BMP:
        inputFolder->out_format = "bmp";
        break;
      case GRK_FMT_JPG:
        inputFolder->out_format = "jpg";
        break;
      case GRK_FMT_TIF:
        inputFolder->out_format = "tif";
        break;
      case GRK_FMT_RAW:
        inputFolder->out_format = "raw";
        break;
      case GRK_FMT_RAWL:
        inputFolder->out_format = "rawl";
        break;
      case GRK_FMT_PNG:
        inputFolder->out_format = "png";
        break;
      default:
        spdlog::error("Unknown output format image {} [only *.png, *.pnm, *.pgm, "
                      "*.ppm, *.pgx, *.bmp, *.tif, *.jpg, *.jpeg, *.raw or *.rawl]",
                      outformat);
        return GrkRCParseArgsFailed;
    }
  }
  if(outputFileOpt->count() > 0)
  {
    const char* outfile = outputFile.c_str();
    parameters->cod_format = (GRK_SUPPORTED_FILE_FMT)grk_get_file_format(outfile);
    switch(parameters->cod_format)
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
        spdlog::error("Unknown output format image {} [only *.png, *.pnm, *.pgm, *.ppm, *.pgx, "
                      "*.bmp, *.tif, *.tiff, *jpg, *jpeg, *.raw or *rawl]",
                      outfile);
        return GrkRCParseArgsFailed;
    }
    if(grk::strcpy_s(parameters->outfile, sizeof(parameters->outfile), outfile) != 0)
    {
      spdlog::error("Path is too long");
      return GrkRCParseArgsFailed;
    }
  }
  else
  {
    if(inDirOpt->count() == 0)
    {
      bool fail = true;
      bool unsupportedStdout =
          outForOpt->count() > 0 &&
          !grk::supportedStdioFormat((GRK_SUPPORTED_FILE_FMT)parameters->cod_format, false);
      if(unsupportedStdout)
        spdlog::error("Output format does not support decompress to stdout");
      else if(outForOpt->count() == 0)
        spdlog::error("Missing output file");
      else
        fail = false;
      if(fail)
        return GrkRCParseArgsFailed;
    }
  }
  if(outDirOpt->count() > 0)
  {
    if(!validateDirectory(outDir))
      return GrkRCFail;
    outFolder->imgdirpath = (char*)malloc(strlen(outDir.c_str()) + 1);
    strcpy(outFolder->imgdirpath, outDir.c_str());
    outFolder->set_imgdir = true;
  }

  if(inDirOpt->count() > 0)
  {
    // detect SHM batch mode: batch-src has 6+ comma-separated values
    std::stringstream ss(inDir);
    uint32_t count = 0;
    while(ss.good())
    {
      std::string substr;
      std::getline(ss, substr, ',');
      count++;
    }
    bool isShmBatch = (count >= 6);
    if(!isShmBatch)
    {
      if(!validateDirectory(inDir))
        return GrkRCFail;
    }
    inputFolder->imgdirpath = (char*)malloc(strlen(inDir.c_str()) + 1);
    strcpy(inputFolder->imgdirpath, inDir.c_str());
    inputFolder->set_imgdir = true;
  }

  if(reduceOpt->count() > 0)
    parameters->core.reduce = reduce;
  if(layerOpt->count() > 0)
    parameters->core.layers_to_decompress = layer;
  if(componentsOpt->count() > 0)
  {
    std::istringstream iss(components);
    std::string token;
    while(std::getline(iss, token, ','))
    {
      try
      {
        int val = std::stoi(token);
        if(val < 0 || val > 16383)
        {
          spdlog::error("Component index {} out of range [0, 16383]", val);
          return GrkRCParseArgsFailed;
        }
        compIndices.push_back((uint16_t)val);
      }
      catch(...)
      {
        spdlog::error("Invalid component index: {}", token);
        return GrkRCParseArgsFailed;
      }
    }
    if(!compIndices.empty())
    {
      parameters->core.comps_to_decode = compIndices.data();
      parameters->core.num_comps_to_decode = (uint16_t)compIndices.size();
    }
  }
  if(randomAccessOpt->count() > 0)
    parameters->core.disable_random_access_flags = disableRandomAccess;
  parameters->core.irreversible_int16 = irreversibleInt16;
  parameters->single_tile_decompress = tileOpt->count() > 0;
  if(tileOpt->count() > 0)
    parameters->tile_index = (uint16_t)tile;
  if(precisionOpt->count() > 0 && !parsePrecision(precision.c_str(), parameters))
    return GrkRCParseArgsFailed;
  if(rescaleOpt->count() > 0 && !parseRescale(rescale.c_str(), parameters))
    return GrkRCParseArgsFailed;
  if(numThreadsOpt->count() > 0)
    parameters->num_threads = numThreads;
  if(decodeRegionOpt->count() > 0)
  {
    size_t size_optarg = (size_t)strlen(decodeRegion.c_str()) + 1U;
    char* ROI_values = new char[size_optarg];
    ROI_values[0] = '\0';
    memcpy(ROI_values, decodeRegion.c_str(), size_optarg);
    /*printf("ROI_values = %s [%u / %u]\n", ROI_values, strlen(ROI_values), size_optarg );
     */
    bool rc = parseWindowBounds(ROI_values, &parameters->dw_x0, &parameters->dw_y0,
                                &parameters->dw_x1, &parameters->dw_y1);
    delete[] ROI_values;
    if(!rc)
      return GrkRCParseArgsFailed;
  }

  if(pluginPathOpt->count() > 0 && pluginPath)
    strcpy(pluginPath, pluginPathStr.c_str());
  if(repetitionsOpt->count() > 0)
    parameters->repeats = repetitions;
  if(kernelBuildOptionsOpt->count() > 0)
    parameters->kernel_build_options = kernelBuildOptions;
  if(deviceIdOpt->count() > 0)
  {
    parameters->device_id = deviceId;
    initParams->usePlugin = (deviceId != -2);
    parameters->cpu_only = deviceId == -2;
  }
  if(durationOpt->count() > 0)
    parameters->duration = duration;

  /* check for possible errors */
  // detect SHM mode for validation bypass
  bool isShmMode = inputFolder->imgdirpath &&
                   std::string(inputFolder->imgdirpath).find(grk_plugin::GRK_MSGR_BATCH_IMAGE) == 0;

  if(inputFolder->set_imgdir)
  {
    if(!(parameters->infile[0] == 0))
    {
      spdlog::error("options --batch-src and -i cannot be used together.");
      return GrkRCParseArgsFailed;
    }
    if(!isShmMode && !inputFolder->set_out_format)
    {
      spdlog::error("When --batch-src is used, --out-fmt <FORMAT> must be used.");
      spdlog::error("Only one format allowed.\n"
                    "Valid format are PGM, PPM, PNM, PGX, BMP, TIF and RAW.");
      return GrkRCParseArgsFailed;
    }
    if(!((parameters->outfile[0] == 0)))
    {
      spdlog::error("options --batch-src and -o cannot be used together.");
      return GrkRCParseArgsFailed;
    }
  }
  else
  {
    if(parameters->cod_format == GRK_FMT_UNK)
    {
      if((parameters->infile[0] == 0) || (parameters->outfile[0] == 0))
      {
        spdlog::error("Required parameters are missing\n"
                      "Example: {} -i image.j2k -o image.pgm",
                      argv[0]);
        spdlog::error("   Help: {} -h", argv[0]);
        return GrkRCParseArgsFailed;
      }
    }
  }
  return GrkRCSuccess;
}
void GrkDecompress::setDefaultParams(grk_decompress_parameters* parameters)
{
  if(parameters)
  {
    parameters->device_id = 0;
    parameters->repeats = 1;
    parameters->compression_level = GRK_DECOMPRESS_COMPRESSION_LEVEL_DEFAULT;
  }
}

void GrkDecompress::destoryParams(grk_decompress_parameters* parameters)
{
  if(parameters)
  {
    free(parameters->precision);
    parameters->precision = nullptr;
  }
}

static int decompress_callback(grk_plugin_decompress_callback_info* info);

// returns 0 for failure, 1 for success, and 2 if file is not suitable for decoding
int GrkDecompress::decompress(const std::string& fileName, DecompressInitParams* initParams)
{
  if(initParams->inputFolder.set_imgdir)
  {
    if(nextFile(fileName, &initParams->inputFolder,
                initParams->outFolder.set_imgdir ? &initParams->outFolder
                                                 : &initParams->inputFolder,
                &initParams->parameters))
    {
      return 2;
    }
  }
  grk_plugin_decompress_callback_info info;
  memset(&info, 0, sizeof(grk_plugin_decompress_callback_info));
  info.decod_format = GRK_CODEC_UNK;
  info.decompress_flags = GRK_DECODE_ALL;
  info.decompressor_parameters = &initParams->parameters;
  info.user_data = this;
  info.cod_format =
      info.cod_format != GRK_FMT_UNK ? info.cod_format : info.decompressor_parameters->cod_format;

  if(preProcess(&info))
  {
    grk_object_unref(info.codec);
    return 0;
  }
  if(postProcess(&info))
  {
    grk_object_unref(info.codec);
    return 0;
  }
  grk_object_unref(info.codec);
  info.codec = nullptr;
  return 1;
}

GrkRC GrkDecompress::pluginMain(int argc, const char* argv[], DecompressInitParams* initParams)
{
  GrkRC rc = GrkRCFail;
  uint32_t numDecompressed = 0;
  bool isBatch = false;
  std::chrono::time_point<std::chrono::high_resolution_clock> start;
  setDefaultParams(&initParams->parameters);
  GrkRC parseReturn = parseCommandLine(argc, argv, initParams);
  if(parseReturn != GrkRCSuccess)
    return parseReturn;
#ifdef GROK_HAVE_LIBTIFF
  tiffSetErrorAndWarningHandlers(true);
#endif
#ifdef GROK_HAVE_LIBPNG
  pngSetVerboseFlag(true);
#endif
  initParams->initialized = true;

  // SHM batch mode: skip plugin, initialize for CPU, and let main() handle
  if(initParams->inputFolder.imgdirpath &&
     std::string(initParams->inputFolder.imgdirpath).find(grk_plugin::GRK_MSGR_BATCH_IMAGE) == 0)
  {
    grk_initialize(nullptr, initParams->parameters.num_threads, nullptr);
    return GrkRCFail;
  }

  // skip GPU plugin when -G is -2 (CPU only)
  if(!initParams->usePlugin)
  {
    grk_initialize(nullptr, initParams->parameters.num_threads, nullptr);
    return GrkRCFail;
  }
  // loads plugin but does not actually create codec
  bool pluginInitialised = false;
  grk_initialize(initParams->pluginPath, initParams->parameters.num_threads, &pluginInitialised);
  if(!pluginInitialised)
  {
    return GrkRCFail;
  }

  // create codec
  grk_plugin_init_info initInfo;
  memset(&initInfo, 0, sizeof(initInfo));
  initInfo.device_id = initParams->parameters.device_id;
  {
    const char* debug_env = std::getenv("GRK_DEBUG");
    initInfo.verbose = debug_env && std::atoi(debug_env) >= 3;
  }
  if(!grk_plugin_init(initInfo))
    goto cleanup;
  initParams->parameters.user_data = this;
  isBatch = initParams->inputFolder.imgdirpath && initParams->outFolder.imgdirpath;
  if((grk_plugin_get_debug_state() & GRK_PLUGIN_STATE_DEBUG))
    isBatch = false;
  if(isBatch)
  {
    // initialize batch
    setUpSignalHandler();
    int ret = grk_plugin_init_batch_decompress(initParams->inputFolder.imgdirpath,
                                               initParams->outFolder.imgdirpath,
                                               &initParams->parameters, decompress_callback);
    // start batch
    if(ret)
      ret = grk_plugin_batch_decompress();
    // if plugin successfully begins batch compress, then wait for batch to complete
    if(ret == 0)
    {
      grk_plugin_wait_for_batch_complete();
      grk_plugin_stop_batch_decompress();
    }
    else
    {
      goto cleanup;
    }
  }
  else
  {
    start = std::chrono::high_resolution_clock::now();
    if(!initParams->inputFolder.set_imgdir)
    {
      uint32_t repeats = std::max(initParams->parameters.repeats, 1u);
      for(uint32_t i = 0; i < repeats; ++i)
      {
        if(grk_plugin_decompress(&initParams->parameters, decompress_callback))
          goto cleanup;
      }
      if(repeats > 1)
      {
        auto elapsed = std::chrono::high_resolution_clock::now() - start;
        std::chrono::duration<double> secs = elapsed;
        spdlog::info("decompress time: {} ms/image ({} FPS)",
                     (secs.count() * 1000) / (double)repeats, (double)repeats / secs.count());
      }
    }
    else
    {
      for(const auto& entry :
          std::filesystem::directory_iterator(initParams->inputFolder.imgdirpath))
      {
        if(nextFile(entry.path().filename().string(), &initParams->inputFolder,
                    initParams->outFolder.imgdirpath ? &initParams->outFolder
                                                     : &initParams->inputFolder,
                    &initParams->parameters))
        {
          continue;
        }
        if(grk_plugin_decompress(&initParams->parameters, decompress_callback))
          goto cleanup;
        numDecompressed++;
      }
    }
    printTiming(numDecompressed, std::chrono::high_resolution_clock::now() - start);
  }
  rc = GrkRCSuccess;
cleanup:
  return rc;
}

int decompress_callback(grk_plugin_decompress_callback_info* info)
{
  int rc = -1;
  // GRK_DECODE_T1 flag specifies full decompress on CPU, so
  // we don't need to initialize the decompressor in this case
  if(info->decompress_flags & GRK_DECODE_T1)
  {
    info->init_decompressors_func = nullptr;
  }
  if(info->decompress_flags & GRK_PLUGIN_DECODE_CLEAN)
  {
    grk_object_unref(info->codec);
    info->codec = nullptr;
    if(info->image && !info->plugin_owns_image)
      info->image = nullptr;
    rc = 0;
  }
  auto decompressor = (GrkDecompress*)info->user_data;
  if(info->decompress_flags & (GRK_DECODE_HEADER | GRK_DECODE_T1 | GRK_DECODE_T2))
  {
    rc = decompressor->preProcess(info);
    if(rc)
      return rc;
  }
  if(info->decompress_flags & GRK_DECODE_POST_T1)
    rc = decompressor->postProcess(info);
  return rc;
}

static void cleanUpFile(const char* outfile)
{
  if(!outfile)
    return;

  bool allocated = false;
  char* p = actual_path(outfile, &allocated);
  if(!p)
    return;
  int ret = (remove)(p);
  std::ignore = ret;
  if(allocated)
    free(p);
}

static void grkRegisterReclaimCallback(grk_io_init io_init, grk_io_callback reclaim_callback,
                                       void* io_user_data, void* reclaim_user_data)
{
  if(!io_user_data || !reclaim_user_data)
    return;
  auto imageFormat = (IImageFormat*)io_user_data;

  imageFormat->registerReclaimCallback(io_init, reclaim_callback, reclaim_user_data);
}

static bool grkWriteStripCallback(uint32_t workerId, grk_io_buf buffer, void* user_data)
{
  if(!user_data)
    return false;
  auto imageFormat = (IImageFormat*)user_data;

  return imageFormat->writeStrip(workerId, buffer);
}

bool GrkDecompress::writeBandCallback(uint32_t yBegin, uint32_t yEnd, grk_image* image,
                                      void* userData)
{
  if(!userData || !image)
    return false;
  auto self = (GrkDecompress*)userData;
  auto fmt = self->incrementalBandFormat_;
  if(!fmt)
    return false;
  fmt->setImage(image);
  if(!fmt->writeImageBand(yBegin, yEnd))
    return false;
  self->incrementalBandRowsWritten_ += yEnd - yBegin;

  return true;
}

bool GrkDecompress::writeHeader(grk_plugin_decompress_callback_info* info)
{
  if(!storeToDisk)
    return true;
  if(!writeInit(info))
    return false;
  auto fmt = info->format_private ? (IImageFormat*)info->format_private : imageFormat;
  if(!fmt->writeHeader())
  {
    spdlog::error("Encode header failed.");
    return false;
  }

  return true;
}

bool GrkDecompress::writeInit(grk_plugin_decompress_callback_info* info)
{
  if(!storeToDisk)
    return true;
  auto parameters = info->decompressor_parameters;
  const char* outfile = info->decompressor_parameters->outfile[0]
                            ? info->decompressor_parameters->outfile
                            : info->output_file_name;
  auto cod_format = info->cod_format != GRK_FMT_UNK ? info->cod_format : parameters->cod_format;
  auto outfileStr = outfile ? std::string(outfile) : "";
  uint32_t compression_level = 0;
  if(cod_format == GRK_FMT_TIF)
    compression_level = parameters->compression;
  else if(cod_format == GRK_FMT_JPG || cod_format == GRK_FMT_PNG)
    compression_level = parameters->compression_level;
  auto fmt = info->format_private ? (IImageFormat*)info->format_private : imageFormat;
  if(!fmt->writeInit(info->image, outfileStr, compression_level,
                     info->decompressor_parameters->num_threads
                         ? info->decompressor_parameters->num_threads
                         : std::thread::hardware_concurrency()))
  {
    spdlog::error("Outfile {} not generated", outfileStr);
    return false;
  }

  return true;
}

// return: 0 for success, non-zero for failure
static IImageFormat* newImageFormat(GRK_SUPPORTED_FILE_FMT format,
                                    const grk_decompress_parameters* parameters)
{
  switch(format)
  {
    case GRK_FMT_PXM:
      return new PNMFormat(parameters->split_by_component);
    case GRK_FMT_PGX:
      return new PGXFormat();
    case GRK_FMT_BMP:
      return new BMPFormat();
    case GRK_FMT_TIF:
#ifdef GROK_HAVE_LIBTIFF
      return new TIFFFormat();
#else
      spdlog::error("libtiff is missing");
      return nullptr;
#endif
    case GRK_FMT_RAW:
      return new RAWFormat(true);
    case GRK_FMT_RAWL:
      return new RAWFormat(false);
    case GRK_FMT_JPG:
#ifdef GROK_HAVE_LIBJPEG
      return new JPEGFormat();
#else
      spdlog::error("libjpeg is missing");
      return nullptr;
#endif
    case GRK_FMT_PNG:
#ifdef GROK_HAVE_LIBPNG
      return new PNGFormat();
#else
      spdlog::error("libpng is missing");
      return nullptr;
#endif
    default:
      spdlog::error("Unsupported output format {}", convertFileFmtToString(format));
      return nullptr;
  }
}

int GrkDecompress::preProcess(grk_plugin_decompress_callback_info* info)
{
  if(!info)
    return -1;
  bool failed = true;
  bool pluginTileUnsupported = false;
  // bool useMemoryBuffer = false;
  auto parameters = info->decompressor_parameters;
  if(!parameters)
    return -1;
  auto infile = info->input_file_name ? info->input_file_name : parameters->infile;
  const char* outfile = info->decompressor_parameters->outfile[0]
                            ? info->decompressor_parameters->outfile
                            : info->output_file_name;
  auto cod_format = info->cod_format != GRK_FMT_UNK ? info->cod_format : parameters->cod_format;
  // the gpu batch runs several frames through here at once, so the format is per call
  auto fmt = (IImageFormat*)info->format_private;
  if(!fmt)
  {
    fmt = newImageFormat(cod_format, parameters);
    if(!fmt)
      goto cleanup;
    info->format_private = fmt;
    if(!info->init_decompressors_func)
      imageFormat = fmt;
  }

  // 1. initialize
  if(!info->codec)
  {
    grk_stream_params stream_params{};
    safe_strcpy(stream_params.file, infile);
    // the shared parameters are read by every frame, so the callbacks go on a copy
    auto frameParameters = *parameters;
    frameParameters.core.io_buffer_callback = grkWriteStripCallback;
    frameParameters.core.io_user_data = fmt;
    frameParameters.core.io_register_client_callback = grkRegisterReclaimCallback;
    info->codec = grk_decompress_init(&stream_params, &frameParameters);
    if(!info->codec)
    {
      spdlog::error("grk_decompress: failed to set up the decompressor");
      goto cleanup;
    }
  }
  // 2. read header
  if(info->decompress_flags & GRK_DECODE_HEADER)
  {
    // the plugin's header info has no output options
    info->header_info.decompress_fmt = cod_format;
    info->header_info.color_space = parameters->color_space;
    info->header_info.force_rgb = parameters->force_rgb;
    info->header_info.apply_palette = parameters->apply_palette;
    info->header_info.upsample = parameters->upsample;
    info->header_info.precision = parameters->precision;
    info->header_info.num_precision = parameters->num_precision;
    info->header_info.split_by_component = parameters->split_by_component;
    info->header_info.single_tile_decompress = parameters->single_tile_decompress;
    // Read the main header of the code stream (j2k) and also JP2 boxes (jp2)
    if(!grk_decompress_read_header(info->codec, &info->header_info))
    {
      spdlog::error("grk_decompress: failed to read the header");
      goto cleanup;
    }
    info->image = grk_decompress_get_image(info->codec);

    if(info->init_decompressors_func)
    {
      return info->init_decompressors_func(&info->header_info, info->image);
    }
  }
  // header-only decompress
  if(info->decompress_flags == GRK_DECODE_HEADER)
  {
    failed = false;
    goto cleanup;
  }

  if(info->image)
  {
    info->full_image_x0 = info->image->x0;
    info->full_image_y0 = info->image->y0;
  }
  else
  {
    spdlog::error("grk_decompress: null image");
    goto cleanup;
  }
  // 3. decompress
  if(info->tile)
    info->tile->decompress_flags = info->decompress_flags;
  // limit to 16 bit precision
  for(uint32_t i = 0; i < info->image->numcomps; ++i)
  {
    if(info->image->comps[i].prec > GRK_MAX_SUPPORTED_IMAGE_PRECISION)
    {
      spdlog::error("grk_decompress: precision = {} not supported:", info->image->comps[i].prec);
      goto cleanup;
    }
  }

  // do not allow odd top left region coordinates for SYCC
  if(info->image->color_space == GRK_CLRSPC_SYCC)
  {
    bool adjustX =
        (info->image->x0 != (double)info->full_image_x0) && ((uint32_t)info->image->x0 & 1);
    bool adjustY =
        (info->image->y0 != (double)info->full_image_y0) && ((uint32_t)info->image->y0 & 1);
    if(adjustX || adjustY)
    {
      spdlog::error("grk_decompress: Top left-hand region coordinates that do not coincide\n"
                    "with respective top left-hand image coordinates must be even");
      goto cleanup;
    }
  }
  // 3a. initialize writer before decompress so it's ready for incremental output.
  // Only call writeInit early when postProcess is a no-op, so we can write header
  // and enable incremental band writes.  When post-processing is needed, defer
  // writeInit until after decompress (postProcess) so that the library's
  // io_buffer_callback (strip write) doesn't write raw/unprocessed strips
  // during decompress.
  incrementalWriteActive_ = false;
  incrementalBandFormat_ = nullptr;
  incrementalBandRowsWritten_ = 0;
  incrementalBandRowsExpected_ = 0;
  if(storeToDisk && !parameters->single_tile_decompress && !info->init_decompressors_func &&
     grk_image_is_post_process_no_op(info->image) && parameters->dw_y1 == 0)
  {
    if(!writeInit(info))
      goto cleanup;
    // write header early — metadata is already final since postProcess is a no-op
    if(!writeHeader(info))
      goto cleanup;
    if(fmt->supportsIncrementalBandWrite())
    {
      incrementalBandFormat_ = fmt;
      // the header already committed this height, so anything short of it is a truncated file
      incrementalBandRowsExpected_ = info->image->decompress_height;
      grk_decompress_set_band_callback(info->codec, writeBandCallback, this);
      incrementalWriteActive_ = true;
    }
  }
  // 3b. decompress one particular tile
  if(parameters->single_tile_decompress)
  {
    if(!grk_decompress_tile(info->codec, parameters->tile_index))
    {
      spdlog::error("grk_decompress: failed to decompress tile");
      goto cleanup;
    }
    info->image = grk_decompress_get_tile_image(info->codec, parameters->tile_index, true);
  }
  // or, decompress all tiles
  else if(info->tile)
  {
    auto pluginRc = grk_plugin_decompress_tile(info->codec, info->tile);
    pluginTileUnsupported = pluginRc == 1;
    if(pluginRc)
      goto cleanup;
  }
  else if(!grk_decompress(info->codec, nullptr))
  {
    goto cleanup;
  }
  // GPU path: during T2, grk_plugin_decompress_tile does packet parsing and feeds codeblock
  // data to the GPU plugin. The image is not populated yet (POST_T1 handles that).
  if(info->init_decompressors_func)
  {
    failed = false;
    goto cleanup;
  }
  failed = false;
cleanup:
  if(failed)
  {
    info->image = nullptr;
    if(info->format_private)
    {
      delete(IImageFormat*)info->format_private;
      info->format_private = nullptr;
      imageFormat = nullptr;
    }
    else
    {
      delete imageFormat;
      imageFormat = nullptr;
    }
    // windows can't remove a file that is still open
    cleanUpFile(outfile);
  }

  if(!failed)
    return 0;
  return pluginTileUnsupported ? 1 : -1;
}

/*
 Post-process decompressed image and store in selected image format
 */
int GrkDecompress::postProcess(grk_plugin_decompress_callback_info* info)
{
  if(!info)
    return -1;
  auto fmt = info->format_private ? (IImageFormat*)info->format_private : imageFormat;
  // GPU mono POST_T1: format was deleted after previous file — create fresh one
  if(!fmt && (info->decompress_flags & GRK_DECODE_POST_T1))
  {
    auto parameters = info->decompressor_parameters;
    auto cod_format = info->cod_format != GRK_FMT_UNK ? info->cod_format : parameters->cod_format;
    fmt = newImageFormat(cod_format, parameters);
    info->format_private = fmt;
  }
  bool failed = true;
  bool imageNeedsDestroy = false;
  const char* infile = nullptr;
  const char* outfile = nullptr;
  auto image = info->image;
  if(!image)
  {
    spdlog::error("postProcess: null image");
    goto cleanup;
  }
  infile = info->decompressor_parameters->infile[0] ? info->decompressor_parameters->infile
                                                    : info->input_file_name;
  outfile = info->decompressor_parameters->outfile[0] ? info->decompressor_parameters->outfile
                                                      : info->output_file_name;
  if(image->meta)
  {
    if(image->meta->xmp_buf)
    {
      bool canStoreXMP = (info->decompressor_parameters->cod_format == GRK_FMT_TIF ||
                          info->decompressor_parameters->cod_format == GRK_FMT_PNG);
      if(!canStoreXMP)
      {
        spdlog::warn(" Input file `{}` contains XMP meta-data,\nbut the file format for "
                     "output file `{}` does not support storage of this data.",
                     infile, outfile);
      }
    }
    if(image->meta->iptc_buf)
    {
      bool canStoreIPTC_IIM = (info->decompressor_parameters->cod_format == GRK_FMT_TIF);
      if(!canStoreIPTC_IIM)
      {
        spdlog::warn(" Input file `{}` contains legacy IPTC-IIM meta-data,\nbut the file format "
                     "for output file `{}` does not support storage of this data.",
                     infile, outfile);
      }
    }
  }
  if(storeToDisk)
  {
    // Update the format's image pointer in case it changed (e.g. single tile decompress
    // replaces info->image after writeInit was called in preProcess)
    fmt->setImage(image);
    // Initialize the format if not already done.  writeInit is deferred to postProcess
    // when post-processing is needed, so the library's io_buffer_callback (strip write)
    // doesn't write raw/unprocessed strips during decompress.
    if(fmt->getWriteState() == IMAGE_FORMAT_UNWRITTEN)
    {
      if(info->decompress_flags & GRK_DECODE_POST_T1)
      {
        // GPU decode path: set decompress output fields on the bridge image
        if(image->numcomps > 0)
        {
          if(image->decompress_prec == 0)
          {
            image->decompress_prec = image->comps[0].prec;
            image->decompress_width = image->comps[0].w;
            image->decompress_height = image->comps[0].h;
            image->decompress_num_comps = image->numcomps;
            image->decompress_colour_space = image->color_space;
          }
          if(image->packed_row_bytes == 0)
            image->packed_row_bytes =
                grk::packedRowBytes(info->decompressor_parameters->cod_format, image->numcomps,
                                    image->comps[0].w, image->comps[0].prec);
          if(image->rows_per_strip == 0)
            image->rows_per_strip = std::min((uint32_t)32, image->comps[0].h);
        }
      }
      if(!writeInit(info))
      {
        spdlog::error("Outfile {} not generated", outfile ? std::string(outfile) : "");
        goto cleanup;
      }
    }
    auto outfileStr = outfile ? std::string(outfile) : "";
    if(incrementalWriteActive_)
    {
      // bands already written during decompress; just finalize
      if(incrementalBandRowsWritten_ < incrementalBandRowsExpected_)
      {
        spdlog::error("Outfile {} not generated: only {} of {} image rows were decompressed",
                      outfileStr, incrementalBandRowsWritten_, incrementalBandRowsExpected_);
        goto cleanup;
      }
    }
    else
    {
      if(!(fmt->getWriteState() & IMAGE_FORMAT_HEADER_WRITTEN) && !fmt->writeHeader())
      {
        spdlog::error("Encode header failed for {}", outfileStr);
        goto cleanup;
      }
      if(!fmt->writeImage())
      {
        spdlog::error("Outfile {} not generated", outfileStr);
        goto cleanup;
      }
    }
    if(!fmt->writeFinish())
    {
      spdlog::error("Outfile {} not generated", outfileStr);
      goto cleanup;
    }
  }
  failed = false;
cleanup:
  // GPU decode path: component data pointers were replaced with pool buffer pointers
  // in deviceToHostMapped. Null them to prevent TileCache from freeing pool memory.
  // GRK_DECODE_POST_T1 is also set for normal CPU decodes (GRK_DECODE_ALL), so only
  // null buffers the image does NOT own: GPU pool buffers are owns_data==false, while
  // image-owned heap buffers (e.g. palette expansion) must be freed by the destructor.
  if(info->decompress_flags & GRK_DECODE_POST_T1 && info->image)
  {
    for(uint32_t i = 0; i < info->image->numcomps; ++i)
      if(!info->image->comps[i].owns_data)
        info->image->comps[i].data = nullptr;
  }
  grk_object_unref(info->codec);
  info->codec = nullptr;
  if(image && imageNeedsDestroy)
  {
    grk_object_unref(&image->obj);
    info->image = nullptr;
  }
  if(info->format_private)
  {
    delete(IImageFormat*)info->format_private;
    info->format_private = nullptr;
    imageFormat = nullptr;
  }
  else
  {
    delete imageFormat;
    imageFormat = nullptr;
  }
  if(failed)
    cleanUpFile(outfile);

  return failed ? 1 : 0;
}
int GrkDecompress::main(int argc, const char* argv[])
{
  int rc = EXIT_SUCCESS;
  uint32_t numDecompressed = 0;
  DecompressInitParams initParams;
  try
  {
    // try to decompress with plugin
    GrkRC plugin_rc = pluginMain(argc, argv, &initParams);

    // return immediately if either
    // initParams was not initialized (something was wrong with command line params)
    // or
    // plugin was successful
    if(plugin_rc == GrkRCSuccess || plugin_rc == GrkRCUsage)
    {
      rc = EXIT_SUCCESS;
      goto cleanup;
    }
    if(!initParams.initialized)
    {
      rc = EXIT_FAILURE;
      goto cleanup;
    }

    // CPU shared memory batch decompress
    if(initParams.inputFolder.imgdirpath &&
       std::string(initParams.inputFolder.imgdirpath).find(grk_plugin::GRK_MSGR_BATCH_IMAGE) == 0)
    {
      rc = shmBatchDecompress(&initParams);
      goto cleanup;
    }

    // MJ2 multi-frame decompress: single .mj2 → numbered output images
    if(!initParams.inputFolder.set_imgdir && initParams.parameters.infile[0])
    {
      auto inPath = std::filesystem::path(initParams.parameters.infile);
      auto ext = inPath.extension().string();
      std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
      if(ext == ".mj2" || ext == ".mjp2")
      {
        grk_object* codec = nullptr;
        grk_stream_params streamParams{};
        safe_strcpy(streamParams.file, initParams.parameters.infile);
        codec = grk_decompress_init(&streamParams, &initParams.parameters);
        if(!codec)
        {
          spdlog::error("MJ2 decompress: failed to initialize decompressor");
          rc = EXIT_FAILURE;
          goto cleanup;
        }

        grk_header_info headerInfo{};
        headerInfo.force_rgb = initParams.parameters.force_rgb;
        headerInfo.apply_palette = initParams.parameters.apply_palette;
        headerInfo.upsample = initParams.parameters.upsample;
        if(!grk_decompress_read_header(codec, &headerInfo))
        {
          spdlog::error("MJ2 decompress: failed to read header");
          grk_object_unref(codec);
          rc = EXIT_FAILURE;
          goto cleanup;
        }

        if(!grk_decompress(codec, nullptr))
        {
          spdlog::error("MJ2 decompress: failed to decompress");
          grk_object_unref(codec);
          rc = EXIT_FAILURE;
          goto cleanup;
        }

        uint32_t numSamples = grk_decompress_num_samples(codec);
        if(numSamples == 0)
        {
          spdlog::error("MJ2 decompress: no samples found");
          grk_object_unref(codec);
          rc = EXIT_FAILURE;
          goto cleanup;
        }

        // determine output file naming from -o path
        auto outPath = std::filesystem::path(initParams.parameters.outfile);
        auto outStem = outPath.stem().string();
        auto outExt = outPath.extension().string();
        auto outDir = outPath.parent_path();
        if(outDir.empty())
          outDir = ".";

        auto cod_format = initParams.parameters.cod_format;

        for(uint32_t s = 0; s < numSamples; ++s)
        {
          auto img = grk_decompress_get_sample_image(codec, s);
          if(!img)
          {
            spdlog::warn("MJ2 decompress: failed to get image for sample {}", s);
            continue;
          }

          // generate numbered output filename
          char numberedName[GRK_PATH_LEN];
          snprintf(numberedName, sizeof(numberedName), "%s_%03u%s", outStem.c_str(), s,
                   outExt.c_str());
          auto outFilePath = (outDir / numberedName).string();

          // create format-specific encoder
          IImageFormat* fmt = nullptr;
          switch(cod_format)
          {
            case GRK_FMT_PXM:
              fmt = new PNMFormat(initParams.parameters.split_by_component);
              break;
            case GRK_FMT_PGX:
              fmt = new PGXFormat();
              break;
            case GRK_FMT_BMP:
              fmt = new BMPFormat();
              break;
#ifdef GROK_HAVE_LIBTIFF
            case GRK_FMT_TIF:
              fmt = new TIFFFormat();
              break;
#endif
            case GRK_FMT_RAW:
              fmt = new RAWFormat(true);
              break;
            case GRK_FMT_RAWL:
              fmt = new RAWFormat(false);
              break;
#ifdef GROK_HAVE_LIBJPEG
            case GRK_FMT_JPG:
              fmt = new JPEGFormat();
              break;
#endif
#ifdef GROK_HAVE_LIBPNG
            case GRK_FMT_PNG:
              fmt = new PNGFormat();
              break;
#endif
            default:
              spdlog::error("Unsupported output format");
              grk_object_unref(codec);
              rc = EXIT_FAILURE;
              goto cleanup;
          }

          if(!fmt->writeInit(img, outFilePath, initParams.parameters.compression_level, 1) ||
             !fmt->writeHeader() || !fmt->writeImage() || !fmt->writeFinish())
          {
            spdlog::error("MJ2 decompress: failed to save sample {} to {}", s, outFilePath);
            delete fmt;
            grk_object_unref(codec);
            rc = EXIT_FAILURE;
            goto cleanup;
          }
          delete fmt;
          spdlog::info("Sample {}: {}", s, outFilePath);
          numDecompressed++;
        }

        grk_object_unref(codec);
        goto cleanup;
      }
    }

    auto start = std::chrono::high_resolution_clock::now();
    for(uint32_t i = 0; i < initParams.parameters.repeats; ++i)
    {
      std::string filename;
      if(!initParams.inputFolder.set_imgdir)
      {
        if(decompress(filename, &initParams) == 1)
        {
          numDecompressed++;
        }
        else
        {
          rc = EXIT_FAILURE;
          goto cleanup;
        }
      }
      else
      {
        auto path = initParams.inputFolder.imgdirpath;
        auto count = std::count_if(
            std::filesystem::directory_iterator(path), std::filesystem::directory_iterator{},
            [&initParams, this](const auto& entry) {
              return entry.is_regular_file() &&
                     decompress(entry.path().filename().string(),
                                const_cast<grk::DecompressInitParams*>(&initParams)) == 1;
            });

        if(count > std::numeric_limits<uint32_t>::max())
        {
          throw std::overflow_error("Count exceeds uint32_t range");
        }

        numDecompressed = static_cast<uint32_t>(count);
      }
    }
    printTiming(numDecompressed, std::chrono::high_resolution_clock::now() - start);
  }
  catch([[maybe_unused]] const std::bad_alloc& ba)
  {
    spdlog::error("Out of memory. Exiting.");
    rc = 1;
    goto cleanup;
  }
cleanup:
  destoryParams(&initParams.parameters);
  return rc;
}

int GrkDecompress::shmBatchDecompress(DecompressInitParams* initParams)
{
  using namespace grk_plugin;

  setUpSignalHandler();

  // parse "GRK_MSGR_BATCH_IMAGE,width,stride,height,spp,depth" from batch_src
  std::string batchSrc(initParams->inputFolder.imgdirpath);
  Msg batchMsg(batchSrc);
  auto tag = batchMsg.next();
  if(tag != GRK_MSGR_BATCH_IMAGE)
  {
    spdlog::error("shmBatchDecompress: expected {} tag, got '{}'", GRK_MSGR_BATCH_IMAGE, tag);
    return 1;
  }
  uint32_t imgWidth = batchMsg.nextUint();
  uint32_t imgStride = batchMsg.nextUint();
  (void)imgStride;
  uint32_t imgHeight = batchMsg.nextUint();
  uint32_t imgSpp = batchMsg.nextUint();
  uint32_t imgDepth = batchMsg.nextUint();

  size_t uncompressedFrameSize = Messenger::uncompressedFrameSize(imgWidth, imgHeight, imgSpp);
  // conservative upper bound for compressed frame size
  size_t compressedFrameSize = (size_t)imgWidth * imgHeight * imgSpp * ((imgDepth + 7) / 8) * 3 / 2;
  if(compressedFrameSize < 4096)
    compressedFrameSize = 4096;
  const size_t numFrames = 8;

  setMessengerLogger(new MessengerLogger("[SHM-CPU-D] "));

  // shared state for flush synchronization
  std::atomic<uint32_t> framesProcessed{0};
  std::atomic<uint32_t> flushTarget{0};
  std::atomic<bool> flushRequested{false};
  std::mutex flushMutex;
  std::condition_variable flushCv;

  auto finishFrame = [&](uint32_t clientFrameId, const BufferSrc& uncompressedSlot,
                         size_t uncompressedLen) {
    messenger_->send(GRK_MSGR_BATCH_SUBMIT_UNCOMPRESSED, clientFrameId, uncompressedSlot.frameId_,
                     uncompressedLen);

    uint32_t count = ++framesProcessed;
    if(flushRequested.load() && count >= flushTarget.load())
    {
      std::lock_guard<std::mutex> lk(flushMutex);
      flushCv.notify_all();
    }
  };
  auto failFrame = [&](uint32_t clientFrameId, uint32_t compressedFrameId) {
    messenger_->send(GRK_MSGR_BATCH_PROCESSSED_COMPRESSED, compressedFrameId);
    BufferSrc emptySlot;
    if(messenger_->availableBuffers_.waitAndPop(emptySlot))
      finishFrame(clientFrameId, emptySlot, 0);
  };

  auto processor = [&](std::string message) {
    Msg msg(message);
    auto msgTag = msg.next();

    if(msgTag == GRK_MSGR_BATCH_SUBMIT_COMPRESSED)
    {
      auto clientFrameId = msg.nextUint();
      auto compressedFrameId = msg.nextUint();
      auto compressedLength = msg.nextUint();
      uint8_t* compressedPtr = messenger_->getCompressedFrame(compressedFrameId);
      if(!compressedPtr || !compressedLength)
      {
        spdlog::error("shmBatchDecompress: null compressed frame {}", compressedFrameId);
        failFrame(clientFrameId, compressedFrameId);
        return;
      }

      // decompress from memory buffer
      grk_decompress_parameters dparams{};
      grk_stream_params streamParams{};
      streamParams.buf = compressedPtr;
      streamParams.buf_len = compressedLength;
      streamParams.is_read_stream = true;

      grk_object* codec = grk_decompress_init(&streamParams, &dparams);
      if(!codec)
      {
        spdlog::error("shmBatchDecompress: grk_decompress_init failed for frame {}", clientFrameId);
        failFrame(clientFrameId, compressedFrameId);
        return;
      }
      grk_header_info headerInfo{};
      if(!grk_decompress_read_header(codec, &headerInfo))
      {
        spdlog::error("shmBatchDecompress: read_header failed for frame {}", clientFrameId);
        grk_object_unref(codec);
        failFrame(clientFrameId, compressedFrameId);
        return;
      }
      if(!grk_decompress(codec, nullptr))
      {
        spdlog::error("shmBatchDecompress: decompress failed for frame {}", clientFrameId);
        grk_object_unref(codec);
        failFrame(clientFrameId, compressedFrameId);
        return;
      }
      grk_image* image = grk_decompress_get_image(codec);
      if(!image)
      {
        spdlog::error("shmBatchDecompress: get_image returned null for frame {}", clientFrameId);
        grk_object_unref(codec);
        failFrame(clientFrameId, compressedFrameId);
        return;
      }
      bool hasBatchShape = image->numcomps >= imgSpp;
      for(uint32_t c = 0; hasBatchShape && c < imgSpp; ++c)
        hasBatchShape = image->comps[c].w == imgWidth && image->comps[c].h == imgHeight;
      if(!hasBatchShape)
      {
        spdlog::error("shmBatchDecompress: frame {} does not match the batch's {}x{}x{}",
                      clientFrameId, imgWidth, imgHeight, imgSpp);
        grk_object_unref(codec);
        failFrame(clientFrameId, compressedFrameId);
        return;
      }

      // done reading compressed buffer — release it back to client
      messenger_->send(GRK_MSGR_BATCH_PROCESSSED_COMPRESSED, compressedFrameId);

      // get an uncompressed buffer slot from the server queue
      BufferSrc uncompressedSlot;
      if(!messenger_->availableBuffers_.waitAndPop(uncompressedSlot))
      {
        spdlog::error("shmBatchDecompress: no uncompressed buffer available");
        grk_object_unref(codec);
        return;
      }

      // copy decompressed pixels (planar int16_t or int32_t → interleaved 16-bit)
      auto* dst16 = reinterpret_cast<uint16_t*>(uncompressedSlot.framePtr_);
      for(uint32_t y = 0; y < imgHeight; ++y)
      {
        for(uint32_t x = 0; x < imgWidth; ++x)
        {
          for(uint32_t c = 0; c < imgSpp; ++c)
          {
            auto& comp = image->comps[c];
            size_t index = (size_t)y * comp.stride + x;
            dst16[(y * imgWidth + x) * imgSpp + c] =
                comp.data_type == GRK_INT_16 ? (uint16_t)static_cast<int16_t*>(comp.data)[index]
                                             : (uint16_t)static_cast<int32_t*>(comp.data)[index];
          }
        }
      }
      grk_object_unref(codec);

      finishFrame(clientFrameId, uncompressedSlot, uncompressedFrameSize);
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

  // for decompress: server manages uncompressed output buffers, not compressed
  {
    BufferSrc dummy;
    while(messenger_->availableBuffers_.pop(dummy))
      ;
    for(size_t i = 0; i < numFrames; ++i)
      messenger_->availableBuffers_.push(BufferSrc(0, i, messenger_->getUncompressedFrame(i)));
  }

  // tell client the buffer layout (using DECOMPRESS_INIT so client fills compressed buffers)
  messenger_->send(GRK_MSGR_BATCH_DECOMPRESS_INIT, imgWidth, imgStride, imgHeight, imgSpp, imgDepth,
                   compressedFrameSize, numFrames);

  // wait until shutdown
  while(messenger_->running)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

  delete messenger_;
  messenger_ = nullptr;

  return 0;
}

} // namespace grk
