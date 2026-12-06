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

#pragma once

#include <setjmp.h>
#include <cassert>
#ifdef _WIN32
#define HAVE_BOOLEAN
typedef unsigned char boolean;
#include <basetsd.h>
#endif

#include "grk_apps_config.h"
#include "ImageFormat.h"
#include "grok.h"
#include "spdlogwrapper.h"
#ifndef GROK_HAVE_LIBJPEG
#error GROK_HAVE_LIBJPEG_NOT_DEFINED
#endif /* GROK_HAVE_LIBJPEG */

#include "common.h"
#include "FileStandardIO.h"

#include "jpeglib.h"
#include "iccjpeg.h"
#include "convert.h"

struct my_error_mgr
{
  struct jpeg_error_mgr pub; /* "public" fields */

  jmp_buf setjmp_buffer; /* for return to caller */
};

typedef struct my_error_mgr* my_error_ptr;

METHODDEF(void) my_error_exit(j_common_ptr cinfo)
{
  /* cinfo->err really points to a my_error_mgr struct, so coerce pointer */
  my_error_ptr myerr = (my_error_ptr)cinfo->err;

  /* Always display the message. */
  /* We could postpone this until after returning, if we chose. */
  (*cinfo->err->output_message)(cinfo);

  /* Return control to the setjmp point */
  longjmp(myerr->setjmp_buffer, 1);
}

/*
 * SOME FINE POINTS:
 *
 * In the code below, we ignored the return value of jpeg_read_scanlines,
 * which is the number of scanlines actually read.  We could get away with
 * this because we asked for only one line at a time and we weren't using
 * a suspending data source.  See libjpeg.txt for more info.
 *
 * We cheated a bit by calling alloc_sarray() after jpeg_start_decompress();
 * we should have done it beforehand to ensure that the space would be
 * counted against the JPEG max_memory setting.  In some systems the above
 * code would risk an out-of-memory error.  However, in general we don't
 * know the output image dimensions before jpeg_start_decompress(), unless we
 * call jpeg_calc_output_dimensions().  See libjpeg.txt for more about this.
 *
 * Scanlines are returned in the same order as they appear in the JPEG file,
 * which is standardly top-to-bottom.  If you must emit data bottom-to-top,
 * you can use one of the virtual arrays provided by the JPEG memory manager
 * to invert the data.  See wrbmp.c for an example.
 *
 * As with compression, some operating modes may require temporary files.
 * On some systems you may need to set up a signal handler to ensure that
 * temporary files are deleted if the program is interrupted.  See libjpeg.txt.
 */

class JPEGFormat : public ImageFormat, public IStripReader
{
public:
  JPEGFormat(void);
  ~JPEGFormat() override;
  bool writeHeader(void) override;
  bool writeImage() override;
  bool writeImageBand(uint32_t yBegin, uint32_t yEnd) override;
  bool supportsIncrementalBandWrite(void) const override
  {
    return true;
  }
  using ImageFormat::writeStrip;
  bool writeFinish(void) override;
  std::optional<ImageFileHeader> readHeader(const std::string& filename,
                                            grk_cparameters* parameters) override;
  grk_image* readPixels(grk_cparameters* parameters, grk_data_type dataType) override;
  grk_image* readStripHeader(grk_cparameters* parameters, grk_data_type dataType) override;
  bool pushStrips(grk_object* codec, grk_data_type dataType) override;

private:
  grk_image* startImage(grk_cparameters* parameters, grk_data_type dataType, bool allocData);
  template<typename T>
  bool readRows(uint32_t rows, T* const* planes, size_t stride);
  bool destroyDecompress(void);
  bool finishDecompress(void);
  template<typename T>
  bool pushStrips(grk_object* codec);
  JSAMPARRAY rowBuffer_ = nullptr;
  bool imagetojpeg(grk_image* image, const char* filename, uint32_t compression_level);

  bool success;
  uint8_t* buffer;
  int32_t* buffer32s;
  J_COLOR_SPACE color_space;
  int32_t adjust;
  bool readFromStdin;

  /* This struct contains the JPEG compression parameters and pointers to
   * working space (which is allocated as needed by the JPEG library).
   * It is possible to have several such structures, representing multiple
   * compression/decompression processes, in existence at once.  We refer
   * to any one struct (and its associated working data) as a "JPEG object".
   */
  struct jpeg_compress_struct cinfo;
  struct jpeg_decompress_struct decompressInfo_;
  struct my_error_mgr decompressErrorManager_;
  int32_t const* planes[4];
  grk::PlanarToInterleaved<int32_t>* interleaver_;
  grk::PlanarToInterleaved<int16_t>* interleaver16_;
};

inline std::optional<ImageFileHeader>
    JPEGFormat::readHeader(const std::string& filename,
                           [[maybe_unused]] grk_cparameters* parameters)
{
  /* In this example we want to open the input file before doing anything else,
   * so that the setjmp() error recovery below can assume the file is open.
   * VERY IMPORTANT: use "b" option to fopen() if you are on a machine that
   * requires it in order to read binary files.
   */
  delete fileIO_;
  fileIO_ = new FileStandardIO();
  if(!fileIO_->open(filename, "rb"))
  {
    spdlog::error("can't open {}", filename);
    return std::nullopt;
  }

  /* Step 1: allocate and initialize JPEG decompression object */

  /* We set up the normal JPEG error routines, then override error_exit. */
  decompressInfo_.err = jpeg_std_error(&decompressErrorManager_.pub);
  decompressErrorManager_.pub.error_exit = my_error_exit;
  /* Establish the setjmp return context for my_error_exit to use. */
  if(setjmp(decompressErrorManager_.setjmp_buffer))
    goto cleanup;
  /* Now we can initialize the JPEG decompression object. */
  jpeg_create_decompress(&decompressInfo_);
  setup_read_icc_profile(&decompressInfo_);
  // save APP1 markers for EXIF extraction
  jpeg_save_markers(&decompressInfo_, JPEG_APP0 + 1, 0xFFFF);

  /* Step 2: specify data source (eg, a file) */
  jpeg_stdio_src(&decompressInfo_, fileIO_->getFileHandle());

  /* Step 3: read file parameters with jpeg_read_header() */

  jpeg_read_header(&decompressInfo_, TRUE);
  /* We can ignore the return value from jpeg_read_header since
   *   (a) suspension is not possible with the stdio data source, and
   *   (b) we passed TRUE to reject a tables-only JPEG file as an error.
   * See libjpeg.txt for more info.
   */
  jpeg_calc_output_dimensions(&decompressInfo_);

  if(decompressInfo_.data_precision != 8)
  {
    spdlog::error("jpegtoimage: Unsupported image_ precision {}", decompressInfo_.data_precision);
    goto cleanup;
  }
  // cmptparm[]/planes[] are sized for at most 3 components; a 4-component
  // (Adobe CMYK/YCCK) JPEG would otherwise overflow those stack arrays.
  if(decompressInfo_.output_components > 3)
  {
    spdlog::error("jpegtoimage: Unsupported number of components {}",
                  decompressInfo_.output_components);
    goto cleanup;
  }
  return ImageFileHeader{(uint16_t)decompressInfo_.output_components, 8};
cleanup:
  jpeg_destroy_decompress(&decompressInfo_);
  fileIO_->close();
  return std::nullopt;
}

inline bool JPEGFormat::destroyDecompress(void)
{
  jpeg_destroy_decompress(&decompressInfo_);
  if(decompressErrorManager_.pub.num_warnings != 0)
  {
    spdlog::warn("JPEG library reported {} of corrupt data warnings",
                 (int)decompressErrorManager_.pub.num_warnings);
  }
  return fileIO_->close();
}

inline bool JPEGFormat::finishDecompress(void)
{
  if(setjmp(decompressErrorManager_.setjmp_buffer))
  {
    destroyDecompress();
    return false;
  }
  jpeg_finish_decompress(&decompressInfo_);
  return destroyDecompress();
}

inline grk_image* JPEGFormat::startImage(grk_cparameters* parameters, grk_data_type dataType,
                                         bool allocData)
{
  JDIMENSION w = decompressInfo_.image_width;
  JDIMENSION h = decompressInfo_.image_height;
  uint16_t decompress_num_comps = (uint16_t)decompressInfo_.output_components;
  grk_image_comp cmptparm[3]; /* mono or RGB */
  JOCTET* icc_data_ptr = nullptr;
  unsigned int icc_data_len = 0;
  // locals assigned after setjmp keep their value through libjpeg's longjmp only when volatile
  grk_image* volatile image = nullptr;

  if(setjmp(decompressErrorManager_.setjmp_buffer))
    goto cleanup;

  // read ICC profile
  if(!read_icc_profile(&decompressInfo_, &icc_data_ptr, &icc_data_len))
  {
    spdlog::warn("jpegtoimage: Failed to read ICC profile");
  }

  jpeg_start_decompress(&decompressInfo_);

  memset(&cmptparm[0], 0, 3 * sizeof(grk_image_comp));
  for(int j = 0; j < decompress_num_comps; j++)
  {
    cmptparm[j].prec = 8;
    cmptparm[j].data_type = dataType;
    cmptparm[j].dx = 1;
    cmptparm[j].dy = 1;
    cmptparm[j].w = w;
    cmptparm[j].h = h;
  }

  image = grk_image_new(decompress_num_comps, &cmptparm[0],
                        decompress_num_comps == 3 ? GRK_CLRSPC_SRGB : GRK_CLRSPC_GRAY, allocData);
  if(!image)
    goto cleanup;
  if(icc_data_ptr && icc_data_len)
    copyICC(image, icc_data_ptr, icc_data_len);
  free(icc_data_ptr);
  icc_data_ptr = nullptr;
  // extract EXIF from APP1 markers
  for(auto marker = decompressInfo_.marker_list; marker; marker = marker->next)
  {
    if(marker->marker == (JPEG_APP0 + 1) && marker->data_length >= 6 &&
       memcmp(marker->data, "Exif\0\0", 6) == 0)
    {
      size_t exif_len = marker->data_length - 6;
      if(exif_len > 0)
      {
        createMeta(image);
        image->meta->exif_len = exif_len;
        image->meta->exif_buf = new uint8_t[exif_len];
        memcpy(image->meta->exif_buf, marker->data + 6, exif_len);
      }
      break;
    }
  }
  /* set image offset and reference grid */
  image->x0 = parameters->image_offset_x0;
  image->x1 = !image->x0 ? (w - 1) * 1 + 1 : image->x0 + (w - 1) * 1 + 1;
  if(image->x1 <= image->x0)
  {
    spdlog::error("jpegtoimage: Bad value for image->x1({}) vs. "
                  "image->x0({}).",
                  image->x1, image->x0);
    goto cleanup;
  }

  image->y0 = parameters->image_offset_y0;
  image->y1 = !image->y0 ? (h - 1) * 1 + 1 : image->y0 + (h - 1) * 1 + 1;

  if(image->y1 <= image->y0)
  {
    spdlog::error("jpegtoimage: Bad value for image->y1({}) vs. "
                  "image->y0({}).",
                  image->y1, image->y0);
    goto cleanup;
  }

  // libjpeg frees JPOOL_IMAGE allocations when decompression finishes or fails
  rowBuffer_ = (*decompressInfo_.mem->alloc_sarray)(
      (j_common_ptr)&decompressInfo_, JPOOL_IMAGE,
      decompressInfo_.output_width * (JDIMENSION)decompressInfo_.output_components, 1);
  return image;

cleanup:
  free(icc_data_ptr);
  destroyDecompress();
  if(image)
    grk_object_unref(&image->obj);
  return nullptr;
}

template<typename T>
bool JPEGFormat::readRows(uint32_t rows, T* const* planes, size_t stride)
{
  if(setjmp(decompressErrorManager_.setjmp_buffer))
    return false;
  JDIMENSION w = decompressInfo_.output_width;
  uint16_t numcomps = (uint16_t)decompressInfo_.output_components;
  T* rowPlanes[3];
  for(uint32_t r = 0; r < rows; ++r)
  {
    jpeg_read_scanlines(&decompressInfo_, rowBuffer_, 1);
    for(uint16_t c = 0; c < numcomps; ++c)
      rowPlanes[c] = planes[c] + r * stride;
    grk::hwy_deinterleave((const uint8_t*)rowBuffer_[0], rowPlanes, w, numcomps);
  }
  return true;
}

inline grk_image* JPEGFormat::readPixels(grk_cparameters* parameters, grk_data_type dataType)
{
  auto image = startImage(parameters, dataType, true);
  if(!image)
    return nullptr;
  bool read = readSamplesAs(dataType, [&](auto sample) {
    using T = decltype(sample);
    T* planes[3];
    for(uint16_t c = 0; c < image->numcomps; ++c)
      planes[c] = (T*)image->comps[c].data;
    return readRows<T>(decompressInfo_.output_height, planes, image->comps[0].stride);
  });
  bool closed = read ? finishDecompress() : destroyDecompress();
  if(read && closed)
    return image;
  grk_object_unref(&image->obj);
  return nullptr;
}

inline grk_image* JPEGFormat::readStripHeader(grk_cparameters* parameters, grk_data_type dataType)
{
  return startImage(parameters, dataType, false);
}

template<typename T>
bool JPEGFormat::pushStrips(grk_object* codec)
{
  uint32_t width = decompressInfo_.output_width;
  uint32_t height = decompressInfo_.output_height;
  auto numcomps = (uint16_t)decompressInfo_.output_components;
  uint32_t rowsPerStrip = (std::min)(stripReadRows, height);
  std::vector<T*> planePointers(numcomps);
  auto readStrip = [&](uint32_t strip, const std::vector<T*>& planes) {
    uint32_t rows = (std::min)(rowsPerStrip, height - strip * rowsPerStrip);
    for(uint16_t c = 0; c < numcomps; ++c)
      planePointers[c] = planes[c];
    return readRows<T>(rows, planePointers.data(), width);
  };
  if(!pushStripsReadAhead<T>(codec, numcomps, width, height, rowsPerStrip, readStrip))
  {
    destroyDecompress();
    return false;
  }
  return finishDecompress();
}

inline bool JPEGFormat::pushStrips(grk_object* codec, grk_data_type dataType)
{
  return readSamplesAs(dataType, [&](auto sample) { return pushStrips<decltype(sample)>(codec); });
}

inline JPEGFormat::JPEGFormat(void)
    : success(true), buffer(nullptr), buffer32s(nullptr), color_space(JCS_UNKNOWN), adjust(0),
      readFromStdin(false), planes{0, 0, 0}, interleaver_(nullptr), interleaver16_(nullptr)
{}

inline JPEGFormat::~JPEGFormat()
{
  delete interleaver_;
  delete interleaver16_;
}

inline bool JPEGFormat::writeHeader(void)
{
  if(isHeaderWritten())
    return true;

  int32_t firstAlpha = -1;
  size_t numAlphaChannels = 0;
  uint32_t width = image_->decompress_width;

  // actual bits per sample
  uint8_t prec = image_->decompress_prec;
  uint16_t decompress_num_comps = image_->decompress_num_comps;
  uint32_t sgnd = image_->comps[0].sgnd;
  adjust = sgnd ? (int32_t)(1 << (prec - 1)) : 0;

  uint32_t i = 0;

  struct my_error_mgr jerr;

  /* Step 1: allocate and initialize JPEG compression object */

  /* We have to set up the error handler first, in case the initialization
   * step fails.  (Unlikely, but it could happen if you are out of memory.)
   * This routine fills in the contents of struct jerr, and returns jerr's
   * address which we place into the link field in cinfo.
   */

  /* This struct represents a JPEG error handler.  It is declared separately
   * because applications often want to supply a specialized error handler
   * (see the second half of this file for an example).  But here we just
   * take the easy way out and use the standard error handler, which will
   * print a message on stderr and return 1 if compression fails.
   * Note that this struct must live as long as the main JPEG parameter
   * struct, to avoid dangling-pointer problems.
   */
  // sub-sampling not supported at the moment
  if(isFinalOutputSubsampled(image_))
  {
    spdlog::error("JPEGFormat::writeHeader: subsampling not currently supported.");
    return false;
  }

  switch(image_->color_space)
  {
    case GRK_CLRSPC_SRGB: /**< sRGB */
      color_space = JCS_RGB;
      break;
    case GRK_CLRSPC_GRAY: /**< grayscale */
      color_space = JCS_GRAYSCALE;
      break;
    case GRK_CLRSPC_SYCC: /**< YUV */
      color_space = JCS_YCbCr;
      break;
    case GRK_CLRSPC_EYCC: /**< e-YCC */
      color_space = JCS_YCCK;
      break;
    case GRK_CLRSPC_CMYK: /**< CMYK */
      color_space = JCS_CMYK;
      break;
    default:
      if(decompress_num_comps == 3)
        color_space = JCS_RGB;
      else if(decompress_num_comps == 1)
        color_space = JCS_GRAYSCALE;
      else
      {
        spdlog::error("JPEGFormat::writeHeader: unrecognized colour space");
      }
      break;
  }

  if(image_->decompress_num_comps > 4)
  {
    spdlog::error("JPEGFormat::writeHeader: number of components {} "
                  "is greater than 4.",
                  image_->decompress_num_comps);
    return false;
  }
  if(!allComponentsSanityCheck(image_, true))
    return false;

  if(prec != 1 && prec != 2 && prec != 4 && prec != 8)
  {
    spdlog::error("JPEGFormat::writeHeader: can not create {}\n\twrong bit_depth {}", fileName_,
                  prec);
    return false;
  }
  // Alpha channels
  for(i = 0U; i < decompress_num_comps; ++i)
  {
    if(image_->comps[i].type)
    {
      if(firstAlpha == -1)
        firstAlpha = 0;
      numAlphaChannels++;
    }
  }
  // We assume that alpha channels occur as last channels in image_.
  if(numAlphaChannels && ((uint32_t)firstAlpha + numAlphaChannels >= decompress_num_comps))
  {
    spdlog::warn("JPEGFormat::writeHeader: PNG requires that alpha channels occur"
                 " as last channels in image_.");
    numAlphaChannels = 0;
  }
  buffer = new uint8_t[width * decompress_num_comps];
  buffer32s = new int32_t[width * decompress_num_comps];

  planes[0] = (int32_t*)image_->comps[0].data;
  for(i = 1U; i < decompress_num_comps; ++i)
    planes[i] = (int32_t*)image_->comps[i].data;

  /* We set up the normal JPEG error routines, then override error_exit. */
  cinfo.err = jpeg_std_error(&jerr.pub);
  jerr.pub.error_exit = my_error_exit;
  /* Establish the setjmp return context for my_error_exit to use. */
  if(setjmp(jerr.setjmp_buffer))
  {
    /* If we get here, the JPEG code has signalled an error.
     * We need to clean up the JPEG object, close the input file, and return.
     */
    jpeg_destroy_compress(&cinfo);
    return false;
  }
  /* Now we can initialize the JPEG compression object. */
  jpeg_create_compress(&cinfo);

  /* Step 2: specify data destination (eg, a file) */
  /* Note: steps 2 and 3 can be done in either order. */

  /* Here we use the library-supplied code to send compressed data to a
   * stdio stream.  You can also write your own code to do something else.
   * VERY IMPORTANT: use "b" option to fopen() if you are on a machine that
   * requires it in order to write binary files.
   */
  if(!openFile())
    return false;

  jpeg_stdio_dest(&cinfo, fileIO_->getFileHandle());

  /* Step 3: set parameters for compression */

  /* First we supply a description of the input image_.
   * Four fields of the cinfo struct must be filled in:
   */
  cinfo.image_width = width;
  cinfo.image_height = image_->decompress_height;
  cinfo.input_components = (int)decompress_num_comps; /* # of color components per pixel */
  cinfo.in_color_space = color_space; /* colorspace of input image_ */

  /* Now use the library's routine to set default compression parameters.
   * (You must set at least cinfo.in_color_space before calling this,
   * since the defaults depend on the source color space.)
   */
  jpeg_set_defaults(&cinfo);

  /* Now you can set any non-default parameters you wish to.
   * Here we just illustrate the use of quality (quantization table) scaling:
   */
  jpeg_set_quality(&cinfo,
                   (int)((compressionLevel_ == GRK_DECOMPRESS_COMPRESSION_LEVEL_DEFAULT)
                             ? 90
                             : compressionLevel_),
                   (boolean)TRUE /* limit to baseline-JPEG values */);

  // set resolution
  if(image_->capture_resolution[0] > 0 && image_->capture_resolution[1] > 0)
  {
    cinfo.density_unit = 2; // dots per cm
    cinfo.X_density = (uint16_t)(image_->capture_resolution[0] / 100.0 + 0.5);
    cinfo.Y_density = (uint16_t)(image_->capture_resolution[1] / 100.0 + 0.5);
  }

  /* Step 4: Start compressor */

  /* TRUE ensures that we will write a complete interchange-JPEG file.
   * Pass TRUE unless you are very sure of what you're doing.
   */
  jpeg_start_compress(&cinfo, (boolean)TRUE);
  if(image_->meta && image_->meta->color.icc_profile_buf)
  {
    write_icc_profile(&cinfo, image_->meta->color.icc_profile_buf,
                      image_->meta->color.icc_profile_len);
  }
  if(image_->meta && image_->meta->exif_buf && image_->meta->exif_len)
  {
    // APP1 EXIF marker: "Exif\0\0" prefix + TIFF-structured data
    auto exif_app1_len = image_->meta->exif_len + 6;
    auto exif_app1 = new uint8_t[exif_app1_len];
    memcpy(exif_app1, "Exif\0\0", 6);
    memcpy(exif_app1 + 6, image_->meta->exif_buf, image_->meta->exif_len);
    jpeg_write_marker(&cinfo, JPEG_APP0 + 1, exif_app1, (unsigned int)exif_app1_len);
    delete[] exif_app1;
  }
  writeState_ = IMAGE_FORMAT_HEADER_WRITTEN;

  return true;
}

inline bool JPEGFormat::writeImage(void)
{
  return writeImageBand(0, cinfo.image_height);
}

inline bool JPEGFormat::writeImageBand(uint32_t yBegin, uint32_t yEnd)
{
  // The input range is relative to the band buffer. libjpeg tracks output rows
  // across all bands in the image.
  const auto remainingRows = cinfo.image_height - cinfo.next_scanline;
  if(yBegin > yEnd || yEnd > image_->comps[0].h || yEnd - yBegin > remainingRows)
  {
    spdlog::error("JPEGFormat: invalid band [{}, {}) with {} input and {} remaining output rows",
                  yBegin, yEnd, image_->comps[0].h, remainingRows);
    return false;
  }
  const auto endScanline = cinfo.next_scanline + (yEnd - yBegin);
  auto stride = image_->comps[0].stride;
  bool isInt16 = image_->comps[0].data_type == GRK_INT_16;
  if(isInt16)
  {
    if(!interleaver16_)
    {
      interleaver16_ = grk::InterleaverFactory<int16_t>::makeInterleaver(8);
      if(!interleaver16_)
        return false;
    }
    int16_t* bandPlanes16[4];
    for(uint16_t i = 0; i < image_->decompress_num_comps; ++i)
      bandPlanes16[i] = (int16_t*)image_->comps[i].data + (uint64_t)yBegin * stride;
    int16_t adjust16 = (int16_t)adjust;
    while(cinfo.next_scanline < endScanline)
    {
      interleaver16_->interleave(bandPlanes16, image_->decompress_num_comps, (uint8_t*)buffer,
                                 image_->decompress_width, stride, image_->decompress_width, 1,
                                 adjust16);
      JSAMPROW row_pointer[1];
      row_pointer[0] = buffer;
      jpeg_write_scanlines(&cinfo, row_pointer, 1);
    }
  }
  else
  {
    if(!interleaver_)
    {
      interleaver_ = grk::InterleaverFactory<int32_t>::makeInterleaver(8);
      if(!interleaver_)
        return false;
    }
    int32_t* bandPlanes[4];
    for(uint16_t i = 0; i < image_->decompress_num_comps; ++i)
      bandPlanes[i] = (int32_t*)image_->comps[i].data + (uint64_t)yBegin * stride;
    while(cinfo.next_scanline < endScanline)
    {
      interleaver_->interleave(bandPlanes, image_->decompress_num_comps, (uint8_t*)buffer,
                               image_->decompress_width, stride, image_->decompress_width, 1,
                               adjust);
      JSAMPROW row_pointer[1];
      row_pointer[0] = buffer;
      jpeg_write_scanlines(&cinfo, row_pointer, 1);
    }
  }

  return true;
}

inline bool JPEGFormat::writeFinish(void)
{
  /* Step 6: Finish compression */
  jpeg_finish_compress(&cinfo);

  /* Step 7: release JPEG compression object */

  /* This is an important step since it will release a good deal of memory. */
  jpeg_destroy_compress(&cinfo);

  delete[] buffer;
  delete[] buffer32s;

  /* After finish_compress, we can close the output file. */
  return ImageFormat::writeFinish() && success;
}
