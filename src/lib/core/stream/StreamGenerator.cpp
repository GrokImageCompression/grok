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

#include "grk_fseek.h"
#include "buffer.h"
#include "CodeStreamLimits.h"
#include "TileWindow.h"
#include "MappedFile.h"
#include "Quantizer.h"
#include "IStream.h"
#include "StreamIO.h"
#include "FetchCommon.h"
#include "TPFetchSeq.h"
#include "MemStream.h"
#include "StreamGenerator.h"
#include "CurlFetcher.h"
#include "BufferedStream.h"

namespace grk
{

IStream* StreamGenerator::createCallbackStream(void)
{
  bool readStream = streamParams_.read_at_fn;
  if(readStream && !streamParams_.stream_len)
  {
    grklog.error("stream_len is required when read_at_fn is set.");
    return nullptr;
  }
  size_t doubleBufferLen = getDoubleBufferLength(streamParams_.double_buffer_len);

  if(readStream)
  {
    doubleBufferLen = std::min(doubleBufferLen, streamParams_.stream_len);
  }

  const bool largeInitialRead =
      streamParams_.from_network || streamParams_.initial_double_buffer_len;
  size_t initialDoubleBufferLen = 0;
  if(readStream && largeInitialRead)
    initialDoubleBufferLen = std::max(
        doubleBufferLen, getInitialDoubleBufferLength(streamParams_.initial_double_buffer_len));
  else if(readStream)
    initialDoubleBufferLen = doubleBufferLen;

  if(readStream)
  {
    initialDoubleBufferLen = std::min(initialDoubleBufferLen, streamParams_.stream_len);
  }

  auto stream = new BufferedStream(nullptr, initialDoubleBufferLen, doubleBufferLen, readStream);
  uint64_t dataLen = readStream ? streamParams_.stream_len : 0;
  stream->setUserData(streamParams_.user_data, streamParams_.free_user_data_fn, dataLen);
  stream->setFromNetwork(streamParams_.from_network);
  StreamCallbacks callbacks(&streamParams_);
  stream->setCallbacks(callbacks);

  if(readStream && !validateStream(stream))
  {
    delete stream;
    return nullptr;
  }

  return stream;
}

IStream* StreamGenerator::createFileStream(void)
{
  bool stdin_stdout = !streamParams_.file[0];
  if(streamParams_.is_read_stream && !stdin_stdout)
  {
    return createMappedFileReadStream(&streamParams_);
  }
  std::unique_ptr<FILE, decltype(&grkFreeFile)> ownedFile(nullptr, grkFreeFile);
  FILE* file = streamParams_.is_read_stream ? stdin : stdout;

  if(!stdin_stdout)
  {
    const char* mode = streamParams_.is_read_stream ? "rb" : "wb";
    ownedFile.reset(fopen(streamParams_.file, mode));
    file = ownedFile.get();
    if(!file)
    {
      grklog.error("Failed to open file %s.", streamParams_.file);
      return nullptr;
    }
  }

  auto stream = std::make_unique<BufferedStream>(
      nullptr, getInitialDoubleBufferLength(streamParams_.initial_double_buffer_len),
      getDoubleBufferLength(streamParams_.double_buffer_len), streamParams_.is_read_stream);
  uint64_t dataLen = streamParams_.is_read_stream ? getDataLengthFromFile(file) : 0;
  stream->setUserData(file, stdin_stdout ? nullptr : grkFreeFile, dataLen);
  ownedFile.release();
  StreamCallbacks callbacks(grkReadFromFile, nullptr, grkSeekInFile, grkWriteToFile);
  stream->setCallbacks(callbacks);

  if(streamParams_.is_read_stream && !validateStream(stream.get()))
    return nullptr;

  return stream.release();
}

// CurlSyncFetch Stream Creation (handles both HTTP/HTTPS and /vsis3/)
IStream* StreamGenerator::createCurlFetchStream(void)
{
  if(!streamParams_.is_read_stream)
  {
    grklog.error("CurlSyncFetch stream is only supported for reading.");
    return nullptr;
  }

#ifdef GRK_ENABLE_LIBCURL
  FetchAuth auth{};
  if(streamParams_.username[0])
    auth.username_ = streamParams_.username;
  if(streamParams_.password[0])
    auth.password_ = streamParams_.password;
  if(streamParams_.bearer_token[0])
    auth.session_token_ = streamParams_.bearer_token;
  if(streamParams_.region[0])
    auth.region_ = streamParams_.region;
  for(uint8_t i = 0; i < streamParams_.num_custom_headers; ++i)
  {
    if(streamParams_.custom_headers[i][0])
      auth.custom_headers_.emplace_back(streamParams_.custom_headers[i]);
  }
  if(streamParams_.s3_endpoint[0])
    auth.s3_endpoint_ = streamParams_.s3_endpoint;
  auth.s3_use_https_ = streamParams_.s3_use_https;
  auth.s3_use_virtual_hosting_ = streamParams_.s3_use_virtual_hosting;
  auth.s3_no_sign_request_ = streamParams_.s3_no_sign_request;
  auth.s3_allow_insecure_ = streamParams_.s3_allow_insecure;
  if(streamParams_.cookie[0])
    auth.cookie_ = streamParams_.cookie;
  if(streamParams_.cookie_file[0])
    auth.cookie_file_ = streamParams_.cookie_file;
  if(streamParams_.cookie_jar[0])
    auth.cookie_jar_ = streamParams_.cookie_jar;
  auth.netrc_ = streamParams_.netrc;
  if(streamParams_.netrc_file[0])
    auth.netrc_file_ = streamParams_.netrc_file;
  if(streamParams_.proxy[0])
    auth.proxy_ = streamParams_.proxy;
  if(streamParams_.proxy_userpwd[0])
    auth.proxy_userpwd_ = streamParams_.proxy_userpwd;
  if(streamParams_.request_payer[0])
    auth.request_payer_ = streamParams_.request_payer;
  if(streamParams_.user_agent[0])
    auth.user_agent_ = streamParams_.user_agent;
  auth.timeout_ = streamParams_.timeout;
  auth.connect_timeout_ = streamParams_.connect_timeout;
  auth.max_retry_ = streamParams_.max_retry;
  auth.retry_delay_ = streamParams_.retry_delay;
  auth.fetch_batch_size_ = streamParams_.fetch_batch_size;
  auth.http2_multiplex_ = streamParams_.http2_multiplex;
  grklog.debug("StreamGenerator: s3_allow_insecure: streamParams=%d, auth=%d",
               (int)streamParams_.s3_allow_insecure, (int)auth.s3_allow_insecure_);
  std::string_view file{streamParams_.file};
  bool isS3 = file.starts_with("/vsis3/") || file.starts_with("/vsis3_streaming/");
  bool isAZ = file.starts_with("/vsiaz/");
  bool isADLS = file.starts_with("/vsiadls/");
  bool isGS = file.starts_with("/vsigs/");
  // the fetcher starts a worker thread and a curl handle the moment it is
  // built, and both init and the stream constructor throw, so hold it until
  // the stream takes it over
  std::unique_ptr<CurlFetcher> fetcher;
  if(isS3)
    fetcher = std::make_unique<S3Fetcher>();
  else if(isAZ)
    fetcher = std::make_unique<AZFetcher>();
  else if(isADLS)
    fetcher = std::make_unique<ADLSFetcher>();
  else if(isGS)
    fetcher = std::make_unique<GSFetcher>();
  else
    fetcher = std::make_unique<HTTPFetcher>();
  fetcher->init(streamParams_.file, auth);
  uint64_t dataLen = fetcher->size();
  auto initial_double_buffer_len =
      getInitialDoubleBufferLength(streamParams_.initial_double_buffer_len);
  auto double_buffer_len = getDoubleBufferLength(streamParams_.double_buffer_len);
  initial_double_buffer_len = std::min(initial_double_buffer_len, (size_t)dataLen);
  double_buffer_len = std::min(double_buffer_len, (size_t)dataLen);
  auto stream =
      std::make_unique<BufferedStream>(nullptr, initial_double_buffer_len, double_buffer_len,
                                       true // read-only stream
      );
  auto fetcherOwnedByStream = fetcher.release();
  stream->setUserData(
      fetcherOwnedByStream, [](void* p) { delete static_cast<CurlFetcher*>(p); }, dataLen);
  StreamCallbacks callbacks(
      [](uint8_t* buffer, size_t numBytes, void* user_data) -> size_t {
        auto fetcher = static_cast<CurlFetcher*>(user_data);
        return fetcher->read(buffer, numBytes);
      },
      nullptr,
      [](uint64_t offset, void* user_data) -> bool {
        return static_cast<CurlFetcher*>(user_data)->seek(offset);
      },
      nullptr);
  stream->setCallbacks(callbacks);
  stream->setFetcher(fetcherOwnedByStream);

  if(!validateStream(stream.get()))
    return nullptr;

  return stream.release();
#else
  grklog.error("CurlSyncFetch stream unavailable: libcurl not enabled.");
  return nullptr;
#endif
}

} // namespace grk
