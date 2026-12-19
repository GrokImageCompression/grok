/*
 * mercury streaming full-image fast path.
 * See mercury_fastpath.h. Decodes eligible streams through mercury's
 * C API using grok's own part-1 block coder (mercury_grok_t1_decode
 * shim), filling multiTileComposite_'s planes directly.
 */

#include "mercury_fastpath.h"
#include "mercury_header.h"

#if defined(GRK_MERCURY_BUILD)

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <vector>
#include <cstring>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <stdexcept>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "TFSingleton.h"
#include "grk_fseek.h"
#include "geometry.h"
#include "grk_exceptions.h"
#include "CodeStreamLimits.h"
#include "TileWindow.h"
#include "Quantizer.h"
#include "Logger.h"
#include "buffer.h"
#include "GrkObjectWrapper.h"
#include "TileFutureManager.h"
#include "FlowComponent.h"
#include "IStream.h"
#include "MarkerCache.h"
#include "FetchCommon.h"
#include "TPFetchSeq.h"
#include "GrkImage.h"
#include "IDecompressor.h"
#include "MemStream.h"
#include "StreamGenerator.h"
#include "MarkerParser.h"
#include "PLMarker.h"
#include "SIZMarker.h"
#include "PPMMarker.h"
namespace grk
{
struct ITileProcessor;
}
#include "CodeStream.h"
#include "PacketLengthCache.h"
#include "TLMMarker.h"
#include "ICoder.h"
#include "CoderPool.h"
#include "BitIO.h"
#include "TileProcessor.h"
#include "TileCache.h"
#include "TileCompletion.h"
#include "CodeStreamDecompress.h"
#include "WaveletInt16Rules.h"

#include "mercury_capi.h"

/* grok's part-1 block coder behind mercury's BlockCoder contract —
 * compiled into libgrokj2k on this branch (t1/part1/mercury_t1_shim.cpp). */
extern "C" const int32_t* mercury_grok_t1_decode(const uint8_t*, int32_t, int32_t, int32_t, int32_t,
                                                 int32_t, int32_t, int32_t, int32_t, const int32_t*,
                                                 int32_t);

namespace grk
{

namespace
{
  template<typename T>
  static inline void writeRow(void* plane, size_t off, const T* src, uint64_t width)
  {
    memcpy((T*)plane + off, src, width * sizeof(T));
  }

  struct RowCtx
  {
    void** planes;
    uint32_t* strides;
    size_t sampleBytes;
  };

  void* planeRowOpen(void* c, uint32_t row, uint64_t, void** comps, uint32_t numComps)
  {
    auto ctx = (RowCtx*)c;
    for(uint32_t i = 0; i < numComps; i++)
      comps[i] =
          static_cast<uint8_t*>(ctx->planes[i]) + (size_t)row * ctx->strides[i] * ctx->sampleBytes;
    return nullptr;
  }

  void planeRowClose(void*, void*) {}

  void planeRowsDone(void*, uint32_t) {}

  template<typename T>
  void compRowSink(void* c, uint32_t comp, uint32_t row, const T* samples, uint64_t width)
  {
    auto ctx = (RowCtx*)c;
    writeRow(ctx->planes[comp], (size_t)row * ctx->strides[comp], samples, width);
  }

  // Streaming band mode: rows accumulate in a rows_per_strip-high scratch
  // window that is flushed through ioBandCallback_ (yBegin/yEnd are
  // band-relative, matching the classic drain loop's contract), then the
  // window slides down the image. Peak memory is O(strip), not O(image).
  struct BandCtx
  {
    grk_io_band_callback cb;
    void* cbUserData;
    GrkImage* scratch;
    std::vector<void*> planes;
    std::vector<uint32_t> strides;
    uint32_t bandRows; // scratch window height
    uint32_t height; // full image height
    uint32_t filled = 0;
    uint32_t bandsFlushed = 0;
    bool cbFailed = false;
  };

  template<typename T>
  void bandSink(void* c, uint32_t row, const T* const* comps, uint32_t numComps, uint64_t width)
  {
    auto ctx = (BandCtx*)c;
    if(ctx->cbFailed)
      return;
    for(uint32_t i = 0; i < numComps; i++)
      writeRow(ctx->planes[i], (size_t)ctx->filled * ctx->strides[i], comps[i], width);
    ctx->filled++;
    if(ctx->filled == ctx->bandRows || row + 1 == ctx->height)
    {
      if(!ctx->cb(0, ctx->filled, ctx->scratch, ctx->cbUserData))
      {
        ctx->cbFailed = true;
        return;
      }
      ctx->bandsFlushed++;
      uint32_t remaining = ctx->height - (row + 1);
      for(uint16_t i = 0; i < ctx->scratch->numcomps; i++)
      {
        auto comp = ctx->scratch->comps + i;
        comp->y0 += ctx->filled;
        comp->h = std::min(ctx->bandRows, remaining);
      }
      ctx->filled = 0;
    }
  }

  // One band per tile row, which is what classic's tileCompletion_ hands the
  // consumer: yEnd counts canvas rows while each component carries its own y0
  // and height, something a rows_per_strip window cannot express.
  struct TileRowBand
  {
    uint32_t yEnd;
    std::vector<uint32_t> y0;
    std::vector<uint32_t> h;
  };

  struct TileRowBandCtx
  {
    grk_io_band_callback cb;
    void* cbUserData;
    GrkImage* scratch;
    std::vector<void*> planes;
    std::vector<uint32_t> strides;
    std::vector<TileRowBand> bands;
    size_t current = 0;
    std::vector<uint32_t> filled; // rows of the current band, per component
    uint32_t bandsFlushed = 0;
    bool cbFailed = false;
  };

  // Components interleave in no fixed order, so a band is ready only once each
  // has delivered its whole height. A tile row a decode window emptied carries
  // no rows and passes straight through.
  void flushCompleteBands(TileRowBandCtx* ctx)
  {
    while(ctx->current < ctx->bands.size())
    {
      const auto& band = ctx->bands[ctx->current];
      bool complete = true;
      for(size_t c = 0; c < ctx->filled.size(); c++)
        complete = complete && ctx->filled[c] == band.h[c];
      if(!complete)
        return;
      if(band.yEnd > 0)
      {
        for(uint16_t c = 0; c < ctx->scratch->numcomps; c++)
        {
          auto comp = ctx->scratch->comps + c;
          comp->y0 = band.y0[c];
          comp->h = band.h[c];
        }
        if(!ctx->cb(0, band.yEnd, ctx->scratch, ctx->cbUserData))
        {
          ctx->cbFailed = true;
          return;
        }
        ctx->bandsFlushed++;
      }
      ctx->current++;
      std::fill(ctx->filled.begin(), ctx->filled.end(), 0u);
    }
  }

  template<typename T>
  void tileRowBandRow(TileRowBandCtx* ctx, uint32_t comp, const T* samples, uint64_t width)
  {
    writeRow(ctx->planes[comp], (size_t)ctx->filled[comp] * ctx->strides[comp], samples, width);
    ctx->filled[comp]++;
  }

  template<typename T>
  void tileRowBandCompSink(void* c, uint32_t comp, uint32_t, const T* samples, uint64_t width)
  {
    auto ctx = (TileRowBandCtx*)c;
    if(ctx->cbFailed)
      return;
    flushCompleteBands(ctx);
    if(ctx->cbFailed)
      return;
    tileRowBandRow(ctx, comp, samples, width);
    flushCompleteBands(ctx);
  }

  template<typename T>
  void tileRowBandSink(void* c, uint32_t, const T* const* comps, uint32_t numComps, uint64_t width)
  {
    auto ctx = (TileRowBandCtx*)c;
    if(ctx->cbFailed)
      return;
    flushCompleteBands(ctx);
    if(ctx->cbFailed)
      return;
    for(uint32_t i = 0; i < numComps; i++)
      tileRowBandRow(ctx, i, comps[i], width);
    flushCompleteBands(ctx);
  }

  // read_at source over one contiguous span. read-only, so concurrent
  // read_at calls need no lock.
  struct MemReader
  {
    const uint8_t* base = nullptr;
    uint64_t size = 0;
  };
  int32_t memReadAt(void* ctx, uint8_t* buf, uint64_t off, uint64_t len)
  {
    auto* self = static_cast<MemReader*>(ctx);
    if(off > self->size || len > self->size - off)
      return 0;
    memcpy(buf, self->base + off, (size_t)len);
    return 1;
  }

  struct StreamReader
  {
    IStream* stream = nullptr;
    uint64_t size = 0;
    bool concurrent = false;
    std::mutex mutex;
  };
  int32_t streamReadAt(void* ctx, uint8_t* buf, uint64_t off, uint64_t len)
  {
    auto* self = static_cast<StreamReader*>(ctx);
    if(self->concurrent)
      return self->stream->readAt(off, buf, (size_t)len) ? 1 : 0;
    // reads_cannot_overlap sources and curl fetchers have one read cursor
    std::lock_guard<std::mutex> lock(self->mutex);
    return self->stream->readAt(off, buf, (size_t)len) ? 1 : 0;
  }
} // namespace

#if defined(_WIN32)
namespace
{
  // Positioned reader over a Win32 handle for mercury's read_at callback. The
  // callback runs concurrently on many decode threads; the handle is opened with
  // FILE_FLAG_OVERLAPPED so each ReadFile carries its own offset and event and
  // runs independently, with no shared file cursor and no serialization.
  struct Win32PositionedReader
  {
    HANDLE handle = INVALID_HANDLE_VALUE;

    ~Win32PositionedReader()
    {
      if(handle != INVALID_HANDLE_VALUE)
        CloseHandle(handle);
    }

    bool open(const std::string& path)
    {
      handle = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
      return handle != INVALID_HANDLE_VALUE;
    }

    uint64_t size() const
    {
      LARGE_INTEGER s{};
      return GetFileSizeEx(handle, &s) ? (uint64_t)s.QuadPart : 0;
    }
  };

  // One reusable completion event per decode thread: overlapped waits must not
  // share an event, and a thread only ever has one read in flight at a time.
  struct OverlappedEvent
  {
    HANDLE handle = CreateEventW(nullptr, TRUE /* manual reset */, FALSE, nullptr);
    ~OverlappedEvent()
    {
      if(handle)
        CloseHandle(handle);
    }
  };

  // mercury read_at contract: nonzero on success, 0 on failure (see capi.rs).
  int32_t win32ReadAt(void* ctx, uint8_t* buf, uint64_t off, uint64_t len)
  {
    auto* self = static_cast<Win32PositionedReader*>(ctx);
    thread_local OverlappedEvent event;
    if(!event.handle)
      return 0;
    uint64_t done = 0;
    while(done < len)
    {
      uint64_t pos = off + done;
      OVERLAPPED ov{};
      ov.Offset = (DWORD)(pos & 0xFFFFFFFFu);
      ov.OffsetHigh = (DWORD)(pos >> 32);
      ov.hEvent = event.handle;
      ResetEvent(event.handle);
      DWORD chunk = (DWORD)std::min<uint64_t>(len - done, 0x40000000u);
      DWORD got = 0;
      if(!ReadFile(self->handle, buf + done, chunk, &got, &ov))
      {
        if(GetLastError() != ERROR_IO_PENDING ||
           !GetOverlappedResult(self->handle, &ov, &got, TRUE))
          return 0; // error or EOF before the buffer was filled
      }
      if(got == 0)
        return 0;
      done += (uint64_t)got;
    }
    return 1;
  }
} // namespace
#else
namespace
{
  // mercury read_at contract: nonzero on success, 0 on failure
  int32_t fdReadAt(void* ctx, uint8_t* buf, uint64_t off, uint64_t len)
  {
    int fd = *static_cast<int*>(ctx);
    uint64_t done = 0;
    while(done < len)
    {
      ssize_t got = pread(fd, buf + done, (size_t)(len - done), (off_t)(off + done));
      if(got <= 0)
        return 0;
      done += (uint64_t)got;
    }
    return 1;
  }
} // namespace
#endif

namespace
{
  // mercury plans keep a pointer to memReader or streamReader
  struct MercuryReaders
  {
    MemReader memReader;
    std::vector<uint8_t> networkStreamBytes;
    StreamReader streamReader;
    bool fromPath = false;
#if defined(_WIN32)
    Win32PositionedReader win32reader;
#else
    int fd = -1;
    ~MercuryReaders()
    {
      if(fd >= 0)
        close(fd);
    }
#endif
  };

  struct ReadSource
  {
    mercury_read_at_fn read = nullptr;
    void* ctx = nullptr;
    uint64_t size = 0;
  };

  struct TileBytes
  {
    struct Span
    {
      uint64_t fileOffset;
      uint64_t length;
      uint64_t bufferOffset;
    };
    std::vector<Span> spans;
    std::unique_ptr<uint8_t[]> bytes;
    ReadSource source;
    std::atomic<uint64_t>& bufferedBytes;
    uint64_t reserved;
    TileBytes(ReadSource source, std::atomic<uint64_t>& bufferedBytes, uint64_t reserved)
        : source(source), bufferedBytes(bufferedBytes), reserved(reserved)
    {}
    ~TileBytes()
    {
      bufferedBytes -= reserved;
    }
  };

  int32_t tileBytesReadAt(void* ctx, uint8_t* buf, uint64_t off, uint64_t len)
  {
    auto* self = static_cast<TileBytes*>(ctx);
    auto after = std::upper_bound(
        self->spans.begin(), self->spans.end(), off,
        [](uint64_t offset, const TileBytes::Span& span) { return offset < span.fileOffset; });
    if(after != self->spans.begin())
    {
      const auto& span = *(after - 1);
      if(off + len <= span.fileOffset + span.length)
      {
        memcpy(buf, self->bytes.get() + span.bufferOffset + (off - span.fileOffset), (size_t)len);
        return 1;
      }
    }
    // packet header windows can run past the end of a tile-part
    return self->source.read(self->source.ctx, buf, off, len);
  }

  std::unique_ptr<TileBytes> readTileBytes(std::vector<MercuryTlmEntry> parts,
                                           const ReadSource& source,
                                           std::atomic<uint64_t>& bufferedBytes,
                                           uint64_t maxBufferedBytes)
  {
    std::sort(parts.begin(), parts.end(), [](const MercuryTlmEntry& a, const MercuryTlmEntry& b) {
      return a.offset < b.offset;
    });
    uint64_t total = 0;
    for(const auto& part : parts)
      total += part.length;
    if(bufferedBytes.fetch_add(total) + total > maxBufferedBytes)
    {
      bufferedBytes -= total;
      return nullptr;
    }
    auto tileBytes = std::make_unique<TileBytes>(source, bufferedBytes, total);
    // page faults inside streamReadAt's mutex made warm full decodes 4-11% slower
    tileBytes->bytes.reset(new uint8_t[total]());
    uint64_t bufferOffset = 0;
    auto& spans = tileBytes->spans;
    for(const auto& part : parts)
    {
      if(!spans.empty() && spans.back().fileOffset + spans.back().length == part.offset)
        spans.back().length += part.length;
      else
        spans.push_back({part.offset, part.length, bufferOffset});
      bufferOffset += part.length;
    }
    for(const auto& span : spans)
      if(!source.read(source.ctx, tileBytes->bytes.get() + span.bufferOffset, span.fileOffset,
                      span.length))
        throw std::runtime_error("tile-part read failed");
    return tileBytes;
  }

  ReadSource pathReadSource(MercuryReaders& readers)
  {
#if defined(_WIN32)
    return ReadSource{win32ReadAt, &readers.win32reader, readers.win32reader.size()};
#else
    struct stat pathStat;
    if(fstat(readers.fd, &pathStat) != 0)
      throw std::runtime_error("fstat failed");
    return ReadSource{fdReadAt, &readers.fd, (uint64_t)pathStat.st_size};
#endif
  }

  MercuryPlan* warpPlan(const MercuryMainHeader& header, const MercuryDecodeParams& params,
                        MercuryReaders& readers, uint8_t* err, size_t errCap)
  {
    if(readers.fromPath)
    {
#if defined(_WIN32)
      return mercury_warp_loom(&header, &params, win32ReadAt, &readers.win32reader,
                               readers.win32reader.size(), /*local_file=*/true, err, errCap);
#else
      return mercury_warp_loom_fd(&header, &params, readers.fd, err, errCap);
#endif
    }
    if(readers.streamReader.stream)
      return mercury_warp_loom(&header, &params, streamReadAt, &readers.streamReader,
                               readers.streamReader.size, /*local_file=*/false, err, errCap);
    return mercury_warp_loom(&header, &params, memReadAt, &readers.memReader,
                             readers.memReader.size, /*local_file=*/false, err, errCap);
  }

  MercurySotChain* openSotChain(const MercuryMainHeader& header, MercuryReaders& readers,
                                const MercurySotChainTiles& tiles, uint8_t* err, size_t errCap)
  {
    if(readers.fromPath)
    {
#if defined(_WIN32)
      return mercury_sot_chain_open(&header, win32ReadAt, &readers.win32reader,
                                    readers.win32reader.size(), /*local_file=*/true, &tiles, err,
                                    errCap);
#else
      return mercury_sot_chain_open_fd(&header, readers.fd, &tiles, err, errCap);
#endif
    }
    if(readers.streamReader.stream)
      return mercury_sot_chain_open(&header, streamReadAt, &readers.streamReader,
                                    readers.streamReader.size, /*local_file=*/false, &tiles, err,
                                    errCap);
    return mercury_sot_chain_open(&header, memReadAt, &readers.memReader, readers.memReader.size,
                                  /*local_file=*/false, &tiles, err, errCap);
  }

  using SotChainPtr = std::unique_ptr<MercurySotChain, decltype(&mercury_sot_chain_close)>;

  // null when the TLM already holds every part of the slated tiles
  SotChainPtr openWalkedTLMSotChain(const MercuryMainHeader& header, MercuryReaders& readers,
                                    const TLMMarker& tlm, Rect16 slated, uint16_t gridWidth,
                                    uint32_t numTiles, uint8_t* err, size_t errCap)
  {
    SotChainPtr chain{nullptr, mercury_sot_chain_close};
    std::vector<uint8_t> needed(numTiles, 0);
    bool anyNeeded = false;
    for(uint16_t ty = slated.y0; ty < slated.y1; ty++)
      for(uint16_t tx = slated.x0; tx < slated.x1; tx++)
      {
        uint16_t tileIndex = (uint16_t)(ty * gridWidth + tx);
        needed[tileIndex] = !tlm.tileComplete(tileIndex);
        anyNeeded |= needed[tileIndex] != 0;
      }
    if(!anyNeeded)
      return chain;
    const auto& tileParts = tlm.getTileParts();
    std::vector<uint8_t> partsSeen(numTiles);
    for(uint32_t t = 0; t < numTiles; t++)
      partsSeen[t] = tileParts[t] ? (uint8_t)std::min<size_t>(tileParts[t]->size(), UINT8_MAX) : 0;
    const auto& walk = tlm.sotWalk();
    MercurySotWalk resume{};
    if(walk)
      resume = {walk->nextSot, walk->trustNumTileParts, walk->reachedEnd};
    MercurySotChainTiles chainTiles{needed.data(), numTiles, walk ? &resume : nullptr,
                                    partsSeen.data()};
    chain.reset(openSotChain(header, readers, chainTiles, err, errCap));
    if(!chain)
      throw std::runtime_error((const char*)err);
    return chain;
  }

  bool stepWalkedTLMSotChain(MercurySotChain* chain, TLMMarker& tlm, MercuryChartedPart& charted,
                             bool& ended, uint8_t* err, size_t errCap)
  {
    if(mercury_sot_chain_next(chain, &charted, &ended, err, errCap) != MERCURY_OK)
      return false;
    MercurySotWalk walk;
    mercury_sot_chain_walk(chain, &walk);
    if(!ended &&
       !tlm.addWalkedTilePart(charted.part.tile, charted.part.offset, charted.part.length,
                              charted.tile_part, charted.num_tile_parts, charted.completes_tile))
    {
      tlm.clearSotWalk();
      snprintf((char*)err, errCap, "tile %u: tile-part %u out of sequence", charted.part.tile,
               charted.tile_part);
      return false;
    }
    tlm.setSotWalk(SotWalkPosition{walk.next_sot, walk.trust_tnsot, walk.reached_end});
    return true;
  }

  struct AsyncTile
  {
    uint16_t index = 0;
    uint16_t tileY = 0;
    // decode window of this tile on the full resolution canvas
    Rect32 window;
    bool needsWholeTile = false;
    std::vector<MercuryTlmEntry> parts;
    bool charted = false;
    MercuryPlan* plan = nullptr;
    // plan reads point into these bytes until the weave ends
    std::unique_ptr<TileBytes> bytes;
    // rows written per component, read by swath waits while the weave runs
    std::unique_ptr<std::atomic<uint32_t>[]> filledRows;
    bool rowOverflow = false;
    bool allocFailed = false;
    std::vector<uint32_t> compRows;
    std::vector<std::unique_ptr<GrkImage, RefCountedDeleter<GrkImage>>> bands;
    uint32_t bandRows = 0;
    uint32_t releasedBands = 0;
    uint32_t neededBands = 0;
    bool started = false;
    bool complete = false;
    uint64_t imageBytes = 0;
  };

  struct MercuryTileState;
  struct TileSinkCtx
  {
    MercuryTileState* state;
    AsyncTile* tile;
  };

  struct TileWeave
  {
    TileSinkCtx sink;
    std::chrono::steady_clock::time_point started;
  };

  void tileWeaveDone(void* ctx, int32_t rc);

  template<typename T>
  bool inlineTileRowSink(void* c, uint32_t row, const T* const* comps, uint32_t numComps,
                         uint64_t width);
  template<typename T>
  bool inlineTileCompRowSink(void* c, uint32_t comp, uint32_t row, const T* samples,
                             uint64_t width);
  template<typename T>
  void tileCompRowSink(void* c, uint32_t comp, uint32_t row, const T* samples, uint64_t width);
  void* tileRowOpen(void* c, uint32_t row, uint64_t width, void** comps, uint32_t numComps);
  void tileRowClose(void* c, void* rowHandle);
  void tileRowsDone(void* c, uint32_t rows);

  enum class TileSamples
  {
    Int32,
    Int16,
    Uint16
  };

  size_t tileSampleBytes(TileSamples samples)
  {
    return samples == TileSamples::Int32 ? sizeof(int32_t) : sizeof(int16_t);
  }

  // one mercury plan per tile, woven on the taskflow executor under classic's back-pressure
  struct MercuryTileState final : MercuryAsyncDecode
  {
    std::unique_ptr<MercuryCodingHeader> header;
    MercuryDecodeParams decodeParams;
    std::vector<MercuryTlmEntry> tlmEntries;
    std::unique_ptr<MercuryReaders> readers;
    const GrkImage* composite = nullptr;
    // grk_decompress_get_image reads this after the full wait
    GrkImage* compositeOut = nullptr;
    std::function<bool()> postProcessComposite;
    bool reduceImageBounds = false;
    grk_data_type outType = GRK_INT_32;
    TileSamples tileSamples = TileSamples::Int32;
    bool uniformSubsampling = true;
    uint8_t reduce = 0;
    TileCompletion* completion = nullptr;
    tf::Executor* executor = nullptr;
    std::shared_ptr<std::atomic<bool>> coresWarming;
    std::atomic<bool>* success = nullptr;
    uint16_t numTileCols = 0;
    uint16_t tileX0 = 0;
    uint16_t tileX1 = 0;
    uint16_t tileY0 = 0;
    bool keepReleasedTiles = false;
    std::vector<std::unique_ptr<AsyncTile>> tiles;
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> cancel{false};
    std::atomic<bool> failed{false};
    std::thread scheduler;
    std::thread feeder;
    std::vector<tf::Future<void>> decodes;
    static constexpr int32_t maxRowsAhead = 2;
    uint32_t maxTilesInFlight = 1;
    int32_t rowsAhead = maxRowsAhead;
    // TileCompletion::wait calls tileRowsReady with its mutex locked
    int32_t clearedTileY = -1;
    static constexpr uint32_t loneTileBandRows = 1024;
    static constexpr uint32_t maxBandsAhead = 4;
    bool unbounded = false;
    // full resolution canvas rows of the latest swath wait
    bool swathSeen = false;
    uint32_t swathY0 = 0;
    uint32_t swathY1 = 0;
    std::atomic<uint32_t> inFlight{0};
    std::atomic<uint32_t> peakInFlight{0};
    std::atomic<uint64_t> warpNs{0};
    std::atomic<uint64_t> weaveNs{0};
    static constexpr uint64_t maxBufferedTileBytes = 256ull << 20;
    std::atomic<uint64_t> bufferedTileBytes{0};
    std::optional<ReadSource> tileByteSource;
    uint64_t maxHeldTileBytes = 0;
    // open while some slated tile is not charted, on streams without TLM
    SotChainPtr sotChain{nullptr, mercury_sot_chain_close};
    TLMMarker* walkedTLM = nullptr;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    bool decodeOnCaller = false;
    uint32_t pauses = 0;
    size_t nextTile = 0;
    MercuryWeaving* openWeaving = nullptr;
    std::unique_ptr<TileWeave> openWeave;

    enum class DecodeStep
    {
      Progressed,
      Paused,
      Finished
    };

    ~MercuryTileState() override
    {
      if(std::getenv("GRK_MERCURY_DEBUG"))
      {
        double wallMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
                .count();
        fprintf(stderr,
                "mercury tiles: %u tiles, rows ahead %d, peak concurrency %u, pauses %u, "
                "warp %.1f ms, weave %.1f ms (summed), wall %.1f ms\n",
                (uint32_t)tiles.size(), rowsAhead, peakInFlight.load(), pauses,
                (double)warpNs.load() / 1e6, (double)weaveNs.load() / 1e6, wallMs);
      }
      if(coresWarming)
        coresWarming->store(false, std::memory_order_relaxed);
      // mercury has no cancel entry, a running weave runs out while the sink drops rows
      cancel = true;
      cv.notify_all();
      if(openWeaving)
      {
        mercury_weave_close(openWeaving);
        openWeaving = nullptr;
        endTileDecode();
      }
      stop();
      for(auto& tile : tiles)
        if(tile->plan)
          mercury_unwarp_loom(tile->plan);
      // mercury ends a waiting packet feed once its plan is freed
      if(feeder.joinable())
        feeder.join();
    }

    void stop()
    {
      if(scheduler.joinable())
        scheduler.join();
      for(auto& decode : decodes)
        decode.wait();
      decodes.clear();
      std::unique_lock<std::mutex> lock(mutex);
      cv.wait(lock, [&] { return inFlight.load() == 0; });
    }

    void endTileDecode()
    {
      {
        std::lock_guard<std::mutex> lock(mutex);
        --inFlight;
      }
      cv.notify_all();
    }

    AsyncTile* tileAt(uint16_t tileIndex)
    {
      uint16_t tx = static_cast<uint16_t>(tileIndex % numTileCols);
      uint16_t ty = static_cast<uint16_t>(tileIndex / numTileCols);
      if(tx < tileX0 || tx >= tileX1 || ty < tileY0)
        return nullptr;
      size_t pos = (size_t)(ty - tileY0) * (tileX1 - tileX0) + (tx - tileX0);
      return pos < tiles.size() ? tiles[pos].get() : nullptr;
    }

    bool chartNextPart(uint8_t* err, size_t errCap)
    {
      MercuryChartedPart charted;
      bool ended = false;
      if(!stepWalkedTLMSotChain(sotChain.get(), *walkedTLM, charted, ended, err, errCap))
      {
        sotChain.reset();
        return false;
      }
      if(ended)
      {
        sotChain.reset();
        for(auto& slated : tiles)
          slated->charted = true;
        return true;
      }
      AsyncTile* owner = tileAt(charted.part.tile);
      // tile tasks read the parts of charted tiles without a lock
      if(!owner || owner->charted)
        return true;
      owner->parts.push_back(charted.part);
      owner->charted = charted.completes_tile;
      return true;
    }

    bool chartThrough(const AsyncTile& tile, uint8_t* err, size_t errCap)
    {
      while(sotChain && !tile.charted)
        if(!chartNextPart(err, errCap))
          return false;
      return true;
    }

    bool chartAheadWhileCached(uint8_t* err, size_t errCap)
    {
      const AsyncTile& last = *tiles.back();
      // tile tasks reading during the walk made each cached tile-part header read twice as slow
      while(sotChain && !last.charted && !mercury_sot_chain_reads_slow(sotChain.get()))
        if(!chartNextPart(err, errCap))
          return false;
      return true;
    }

    MercuryPlan* warp(AsyncTile& tile, uint8_t* err, size_t errCap)
    {
      MercuryMainHeader tileHeader = header->header;
      tileHeader.tlm = tile.parts.data();
      tileHeader.num_tlm = static_cast<uint32_t>(tile.parts.size());
      MercuryDecodeParams params = decodeParams;
      params.win_x0 = tile.window.x0;
      params.win_y0 = tile.window.y0;
      params.win_x1 = tile.window.x1;
      params.win_y1 = tile.window.y1;
      if(tileByteSource && tile.needsWholeTile)
      {
        try
        {
          tile.bytes =
              readTileBytes(tile.parts, *tileByteSource, bufferedTileBytes, maxBufferedTileBytes);
        }
        catch(const std::bad_alloc&)
        {
          snprintf((char*)err, errCap, "tile-part buffer allocation failed");
          return nullptr;
        }
        catch(const std::runtime_error& e)
        {
          snprintf((char*)err, errCap, "%s", e.what());
          return nullptr;
        }
      }
      if(tile.bytes)
        return mercury_warp_loom(&tileHeader, &params, tileBytesReadAt, tile.bytes.get(),
                                 tileByteSource->size, /*local_file=*/false, err, errCap);
      return warpPlan(tileHeader, params, *readers, err, errCap);
    }

    // reduced component rectangle of a tile window, mercury's comp_dims rule
    Rect32 compRect(const Rect32& window, uint16_t c) const
    {
      uint32_t dx = composite->comps[c].dx;
      uint32_t dy = composite->comps[c].dy;
      return Rect32(ceildivpow2<uint32_t>(ceildiv<uint32_t>(window.x0, dx), reduce),
                    ceildivpow2<uint32_t>(ceildiv<uint32_t>(window.y0, dy), reduce),
                    ceildivpow2<uint32_t>(ceildiv<uint32_t>(window.x1, dx), reduce),
                    ceildivpow2<uint32_t>(ceildiv<uint32_t>(window.y1, dy), reduce));
    }

    bool planMatchesTile(MercuryPlan* plan, const AsyncTile& tile, const char** why) const
    {
      MercuryImageInfo info;
      if(mercury_loom_info(plan, &info) != MERCURY_OK || info.num_comps != composite->numcomps)
      {
        *why = "plan image info disagrees with the headers";
        return false;
      }
      for(uint16_t c = 0; c < composite->numcomps; c++)
      {
        uint32_t prec = 0;
        int32_t sgnd = 0;
        uint32_t w = 0;
        uint32_t h = 0;
        Rect32 rect = compRect(tile.window, c);
        if(mercury_loom_comp_info(plan, c, &prec, &sgnd, &w, &h) != MERCURY_OK ||
           prec != composite->comps[c].prec || (sgnd != 0) != composite->comps[c].sgnd ||
           w != rect.width() || h != rect.height())
        {
          *why = "plan component info disagrees with the headers";
          return false;
        }
      }
      return true;
    }

    void completeTile(AsyncTile& tile)
    {
      tile.bytes.reset();
      {
        std::lock_guard<std::mutex> lock(mutex);
        tile.complete = true;
      }
      completion->complete(tile.index);
      cv.notify_all();
    }

    void failTile(AsyncTile& tile, const char* why)
    {
      if(!cancel)
        grklog.error("mercury tile %u: %s", (uint32_t)tile.index, why);
      *success = false;
      failed = true;
      {
        std::lock_guard<std::mutex> lock(mutex);
        tile.bands.clear();
      }
      completeTile(tile);
    }

    static void submitTask(void* ctx, mercury_host_run_fn run, void* pass)
    {
      auto* state = static_cast<MercuryTileState*>(ctx);
      if(state->coresWarming && state->coresWarming->load(std::memory_order_relaxed))
        state->coresWarming->store(false, std::memory_order_relaxed);
      state->executor->silent_async([run, pass]() { run(pass); });
    }

    void decodeTile(AsyncTile& tile)
    {
      struct TileDecodeEnd
      {
        MercuryTileState& state;
        bool handedToWeave = false;
        ~TileDecodeEnd()
        {
          if(!handedToWeave)
            state.endTileDecode();
        }
      } end{*this};
      if(cancel)
        return;
      if(failed || tile.window.empty())
      {
        completeTile(tile);
        return;
      }
      MercuryPlan* plan = tile.plan;
      tile.plan = nullptr;
      uint8_t err[256] = {0};
      auto warpStart = std::chrono::steady_clock::now();
      if(!plan)
        plan = warp(tile, err, sizeof err);
      warpNs += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - warpStart)
                    .count();
      if(!plan)
      {
        failTile(tile, (const char*)err);
        return;
      }
      const char* why = nullptr;
      if(!planMatchesTile(plan, tile, &why))
      {
        mercury_unwarp_loom(plan);
        failTile(tile, why);
        return;
      }
      std::vector<uint32_t> compRows(composite->numcomps);
      uint32_t maxRows = 0;
      bool hasSamples = false;
      for(uint16_t c = 0; c < composite->numcomps; c++)
      {
        Rect32 rect = compRect(tile.window, c);
        compRows[c] = rect.height();
        maxRows = std::max(maxRows, compRows[c]);
        hasSamples = hasSamples || !rect.empty();
      }
      // decode window edges can leave a tile with no samples once subsampled and reduced
      if(!hasSamples)
      {
        mercury_unwarp_loom(plan);
        completeTile(tile);
        return;
      }
      const bool banded = tiles.size() == 1 && uniformSubsampling && maxRows > loneTileBandRows;
      const uint32_t bandRows = banded ? loneTileBandRows : maxRows;
      std::vector<std::unique_ptr<GrkImage, RefCountedDeleter<GrkImage>>> bands;
      for(uint32_t top = 0; top < maxRows; top += bandRows)
      {
        auto band = emptyTileImage(tile);
        for(uint16_t c = 0; c < band->numcomps; c++)
        {
          auto comp = band->comps + c;
          uint32_t compTop = std::min(top, compRows[c]);
          comp->y0 += compTop;
          comp->h = std::min(bandRows, compRows[c] - compTop);
        }
        bands.push_back(std::move(band));
      }
      tile.filledRows = std::make_unique<std::atomic<uint32_t>[]>(composite->numcomps);
      tile.rowOverflow = false;
      tile.allocFailed = false;
      {
        std::lock_guard<std::mutex> lock(mutex);
        tile.compRows = std::move(compRows);
        tile.bands = std::move(bands);
        tile.bandRows = bandRows;
        tile.releasedBands = 0;
        tile.neededBands = 0;
        if(swathSeen && tile.bands.size() > 1)
          releaseBands(tile, swathY0, swathY1);
      }
      auto weave = std::make_unique<TileWeave>(
          TileWeave{TileSinkCtx{this, &tile}, std::chrono::steady_clock::now()});
      // mercury_weave frees the plan, mercury_unwarp_loom is only for plans never decoded
      if(decodeOnCaller)
      {
        MercuryInlineWeave inlineWeave = {};
        inlineWeave.t1 = mercury_grok_t1_decode;
        inlineWeave.samples = rowSamples();
        inlineWeave.per_component = !uniformSubsampling;
        if(tileSamples == TileSamples::Int16)
          inlineWeave.row_fn = inlineRowFn<int16_t>();
        else if(tileSamples == TileSamples::Uint16)
          inlineWeave.row_fn = inlineRowFn<uint16_t>();
        else
          inlineWeave.row_fn = inlineRowFn<int32_t>();
        inlineWeave.row_ctx = &weave->sink;
        MercuryWeaving* weaving = nullptr;
        int32_t rc = mercury_weave_open(plan, &inlineWeave, &weaving);
        if(rc != MERCURY_OK || !weaving)
        {
          finishTile(std::move(weave), rc);
          return;
        }
        end.handedToWeave = true;
        openWeaving = weaving;
        openWeave = std::move(weave);
        return;
      }
      MercuryHostedWeave hosted = {};
      hosted.t1 = mercury_grok_t1_decode;
      hosted.per_component = !uniformSubsampling;
      hosted.samples = rowSamples();
      if(tileSamples == TileSamples::Int16)
        hosted.row_fn = reinterpret_cast<const void*>(&tileCompRowSink<int16_t>);
      else if(tileSamples == TileSamples::Uint16)
        hosted.row_fn = reinterpret_cast<const void*>(&tileCompRowSink<uint16_t>);
      else
        hosted.row_fn = reinterpret_cast<const void*>(&tileCompRowSink<int32_t>);
      hosted.row_open = tileRowOpen;
      hosted.row_close = tileRowClose;
      hosted.rows_done = tileRowsDone;
      hosted.row_ctx = &weave->sink;
      hosted.submit = submitTask;
      hosted.submit_ctx = this;
      hosted.done = tileWeaveDone;
      hosted.done_ctx = weave.get();
      // tileWeaveDone can run on a worker before mercury_weave_hosted returns
      end.handedToWeave = true;
      TileWeave* handed = weave.release();
      int32_t rc = mercury_weave_hosted(plan, &hosted);
      if(rc == MERCURY_OK)
        return;
      end.handedToWeave = false;
      finishTile(std::unique_ptr<TileWeave>(handed), rc);
    }

    uint32_t rowSamples() const
    {
      if(tileSamples == TileSamples::Int16)
        return MERCURY_ROWS_I16;
      if(tileSamples == TileSamples::Uint16)
        return MERCURY_ROWS_U16;
      return MERCURY_ROWS_I32;
    }

    template<typename T>
    const void* inlineRowFn() const
    {
      if(uniformSubsampling)
        return reinterpret_cast<const void*>(&inlineTileRowSink<T>);
      return reinterpret_cast<const void*>(&inlineTileCompRowSink<T>);
    }

    DecodeStep advanceDecode()
    {
      if(openWeaving)
      {
        int32_t rc = mercury_weave_advance(openWeaving);
        if(rc == MERCURY_PAUSED)
        {
          pauses++;
          return DecodeStep::Paused;
        }
        // the plan reads the tile's bytes until its weave closes, and completeTile frees them
        mercury_weave_close(openWeaving);
        openWeaving = nullptr;
        finishTile(std::move(openWeave), rc);
        endTileDecode();
        return DecodeStep::Progressed;
      }
      if(nextTile == tiles.size())
        return DecodeStep::Finished;
      AsyncTile& tile = *tiles[nextTile++];
      uint8_t err[256] = {0};
      if(!chartThrough(tile, err, sizeof err))
      {
        failTile(tile, (const char*)err);
        return DecodeStep::Progressed;
      }
      {
        std::lock_guard<std::mutex> lock(mutex);
        tile.started = true;
        ++inFlight;
      }
      decodeTile(tile);
      return DecodeStep::Progressed;
    }

    void finishTile(std::unique_ptr<TileWeave> weave, int32_t rc)
    {
      AsyncTile& tile = *weave->sink.tile;
      weaveNs += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                     std::chrono::steady_clock::now() - weave->started)
                     .count();
      if(cancel)
        return;
      if(rc != MERCURY_OK)
      {
        failTile(tile, "weave failed");
        return;
      }
      if(tile.rowOverflow)
      {
        failTile(tile, "mercury delivered rows outside the tile window");
        return;
      }
      if(tile.allocFailed)
      {
        failTile(tile, "tile band allocation failed");
        return;
      }
      for(uint16_t c = 0; c < composite->numcomps; c++)
        if(tile.filledRows[c].load(std::memory_order_relaxed) != tile.compRows[c])
        {
          failTile(tile, "mercury delivered too few rows");
          return;
        }
      completeTile(tile);
    }

    std::unique_ptr<GrkImage, RefCountedDeleter<GrkImage>>
        emptyTileImage(const AsyncTile& tile) const
    {
      std::unique_ptr<GrkImage, RefCountedDeleter<GrkImage>> image(new GrkImage(),
                                                                   RefCountedDeleter<GrkImage>());
      composite->copyHeaderTo(image.get());
      image->x0 = tile.window.x0;
      image->y0 = tile.window.y0;
      image->x1 = tile.window.x1;
      image->y1 = tile.window.y1;
      if(reduceImageBounds)
      {
        image->x0 = ceildivpow2<uint32_t>(image->x0, reduce);
        image->y0 = ceildivpow2<uint32_t>(image->y0, reduce);
        image->x1 = ceildivpow2<uint32_t>(image->x1, reduce);
        image->y1 = ceildivpow2<uint32_t>(image->y1, reduce);
      }
      for(uint16_t c = 0; c < image->numcomps; c++)
      {
        auto comp = image->comps + c;
        Rect32 rect = compRect(tile.window, c);
        comp->x0 = rect.x0;
        comp->y0 = rect.y0;
        comp->w = rect.width();
        comp->h = rect.height();
        comp->data_type = tileSamples == TileSamples::Int32 ? GRK_INT_32 : GRK_INT_16;
        comp->data = nullptr;
        comp->owns_data = false;
        comp->stride = 0;
      }
      return image;
    }

    uint32_t tileRowAt(const AsyncTile& tile, uint32_t canvasY) const
    {
      Rect32 rect = compRect(tile.window, 0);
      uint32_t row =
          ceildivpow2<uint32_t>(ceildiv<uint32_t>(canvasY, composite->comps[0].dy), reduce);
      return std::min(std::max(row, rect.y0), rect.y1) - rect.y0;
    }

    void releaseBands(AsyncTile& tile, uint32_t swathY0, uint32_t swathY1)
    {
      tile.neededBands =
          std::max(tile.neededBands, ceildiv<uint32_t>(tileRowAt(tile, swathY1), tile.bandRows));
      uint32_t released = tileRowAt(tile, swathY0) / tile.bandRows;
      if(released <= tile.releasedBands)
        return;
      if(!keepReleasedTiles)
        for(uint32_t k = tile.releasedBands; k < released; k++)
          tile.bands[k].reset();
      tile.releasedBands = released;
    }

    bool joinBands(AsyncTile& tile)
    {
      if(tile.releasedBands > 0)
      {
        grklog.error("mercury tile %u: rows already released by swath waits", (uint32_t)tile.index);
        return false;
      }
      auto whole = emptyTileImage(tile);
      const size_t elem = tileSampleBytes(tileSamples);
      for(uint16_t c = 0; c < whole->numcomps; c++)
      {
        auto comp = whole->comps + c;
        if(comp->h == 0)
          continue;
        if(!GrkImage::allocData(comp))
        {
          grklog.error("mercury tile %u: tile image allocation failed", (uint32_t)tile.index);
          return false;
        }
        for(auto& band : tile.bands)
        {
          const auto& src = band->comps[c];
          if(!src.data)
            continue;
          if(src.stride != comp->stride)
          {
            grklog.error("mercury tile %u: band stride differs from the tile image",
                         (uint32_t)tile.index);
            return false;
          }
          memcpy(static_cast<uint8_t*>(comp->data) +
                     (size_t)(src.y0 - comp->y0) * comp->stride * elem,
                 src.data, (size_t)src.h * src.stride * elem);
        }
      }
      tile.bands.clear();
      tile.bands.push_back(std::move(whole));
      tile.bandRows = *std::max_element(tile.compRows.begin(), tile.compRows.end());
      return true;
    }

    bool waitForBand(AsyncTile& tile, uint32_t band, std::unique_lock<std::mutex>& lock)
    {
      auto bandAllowed = [&] {
        return cancel.load() || unbounded || band < tile.neededBands ||
               band < tile.releasedBands + maxBandsAhead;
      };
      if(!bandAllowed())
      {
        // TileCompletion::wait is only woken every 64 rows
        lock.unlock();
        completion->notifyProgress();
        lock.lock();
        cv.wait(lock, bandAllowed);
      }
      return keepReleasedTiles || band >= tile.releasedBands;
    }

    bool rowAllowed(const AsyncTile& tile, uint32_t comp)
    {
      if(tile.bands.size() <= 1 || comp >= composite->numcomps)
        return true;
      uint32_t band = tile.filledRows[comp].load(std::memory_order_relaxed) / tile.bandRows;
      std::lock_guard<std::mutex> lock(mutex);
      // rows decoded before a wait needs them only hold extra bands of memory on the calling thread
      return cancel.load() || unbounded || band < tile.neededBands;
    }

    GrkImage* rowOpen(AsyncTile& tile, uint32_t row, uint64_t width, void** comps,
                      uint32_t numComps)
    {
      std::unique_lock<std::mutex> lock(mutex);
      if(cancel || tile.rowOverflow || tile.allocFailed)
        return nullptr;
      if(numComps != composite->numcomps)
      {
        tile.rowOverflow = true;
        return nullptr;
      }
      for(uint32_t c = 0; c < numComps; c++)
      {
        if(row >= tile.compRows[c])
        {
          tile.rowOverflow = true;
          return nullptr;
        }
      }
      const uint32_t band = row / tile.bandRows;
      if(tile.bands.size() > 1 && !waitForBand(tile, band, lock))
        return nullptr;
      if(cancel)
        return nullptr;
      GrkImage* image = tile.bands[band].get();
      for(uint32_t c = 0; c < numComps; c++)
      {
        auto& comp = image->comps[c];
        if(width > comp.w)
        {
          tile.rowOverflow = true;
          return nullptr;
        }
        if(!comp.data && !GrkImage::allocData(&comp))
        {
          tile.allocFailed = true;
          return nullptr;
        }
      }
      const size_t elem = tileSampleBytes(tileSamples);
      for(uint32_t c = 0; c < numComps; c++)
      {
        auto& comp = image->comps[c];
        comps[c] = static_cast<uint8_t*>(comp.data) +
                   (size_t)(row - band * tile.bandRows) * comp.stride * elem;
      }
      // releaseBands may drop the band while a strip still writes into it
      return grk_ref(image);
    }

    void rowsDone(AsyncTile& tile, uint32_t rows)
    {
      const uint32_t before = tile.filledRows[0].load(std::memory_order_relaxed);
      for(uint16_t c = 0; c < composite->numcomps; c++)
        tile.filledRows[c].store(rows, std::memory_order_release);
      // a swath wait inside this tile can proceed once its rows are in
      if((before >> 6) != (rows >> 6))
        completion->notifyProgress();
    }

    template<typename T>
    void row(AsyncTile& tile, uint32_t comp, const T* samples, uint64_t width)
    {
      if(cancel || tile.rowOverflow || tile.allocFailed)
        return;
      if(comp >= composite->numcomps)
      {
        tile.rowOverflow = true;
        return;
      }
      uint32_t done = tile.filledRows[comp].load(std::memory_order_relaxed);
      if(done >= tile.compRows[comp])
      {
        tile.rowOverflow = true;
        return;
      }
      const uint32_t band = done / tile.bandRows;
      bool keep = true;
      std::unique_lock<std::mutex> lock(mutex, std::defer_lock);
      // releaseBands frees bands under the mutex
      if(tile.bands.size() > 1)
      {
        lock.lock();
        keep = waitForBand(tile, band, lock);
        if(cancel)
          return;
      }
      if(keep)
      {
        auto& c = tile.bands[band]->comps[comp];
        if(width > c.w)
        {
          tile.rowOverflow = true;
          return;
        }
        if(!c.data && !GrkImage::allocData(&c))
        {
          tile.allocFailed = true;
          return;
        }
        writeRow(c.data, (size_t)(done - band * tile.bandRows) * c.stride, samples, width);
      }
      if(lock.owns_lock())
        lock.unlock();
      tile.filledRows[comp].store(done + 1, std::memory_order_release);
      // a swath wait inside this tile can proceed once its rows are in
      if(((done + 1) & 63) == 0)
        completion->notifyProgress();
    }

    bool tileRowsReady(uint16_t tileIndex, uint32_t fullResY1)
    {
      std::lock_guard<std::mutex> lock(mutex);
      AsyncTile* tile = tileAt(tileIndex);
      if(!tile)
        return false;
      if(tile->complete)
        return true;
      // tile images are read without a wait right after a whole-tile swath wait
      if(fullResY1 >= tile->window.y1)
        return false;
      if(tile->bands.empty())
        return false;
      uint32_t y1 = fullResY1;
      for(uint16_t c = 0; c < composite->numcomps; c++)
      {
        uint32_t needed =
            ceildivpow2<uint32_t>(ceildiv<uint32_t>(y1, composite->comps[c].dy), reduce);
        uint32_t compY0 = compRect(tile->window, c).y0;
        needed = needed > compY0 ? needed - compY0 : 0;
        if(tile->filledRows[c].load(std::memory_order_acquire) < needed)
          return false;
      }
      return true;
    }

    bool heldBytesAllow(const AsyncTile& next) const
    {
      if(maxHeldTileBytes == 0)
        return true;
      uint64_t held = 0;
      for(const auto& tile : tiles)
        if(tile->started && !(tile->complete && tile->bands.empty()))
          held += tile->imageBytes;
      return held == 0 || held + next.imageBytes <= maxHeldTileBytes;
    }

    void run()
    {
      for(auto& tilePtr : tiles)
      {
        AsyncTile& tile = *tilePtr;
        int32_t ty = tile.tileY;
        uint8_t err[256] = {0};
        if(!chartThrough(tile, err, sizeof err))
        {
          failTile(tile, (const char*)err);
          continue;
        }
        {
          std::unique_lock<std::mutex> lock(mutex);
          // classic's back-pressure: rowsAhead tile rows past the cleared row, or a needed row
          cv.wait(lock, [&] {
            return cancel.load() || failed.load() ||
                   (inFlight.load() < maxTilesInFlight &&
                    (unbounded || ty < completion->getNeededTileY1() ||
                     (ty - clearedTileY <= rowsAhead && heldBytesAllow(tile))));
          });
          if(cancel)
            return;
          tile.started = true;
          uint32_t running = ++inFlight;
          peakInFlight = std::max(peakInFlight.load(), running);
        }
        tf::Taskflow flow;
        flow.emplace([this, &tile]() { decodeTile(tile); });
        decodes.push_back(executor->run(std::move(flow)));
      }
    }

    void start()
    {
      scheduler = std::thread([this] { run(); });
    }

    void onRowsReleased()
    {
      int32_t cleared = completion->getLastClearedTileY();
      uint32_t y0 = completion->getSwathY0();
      uint32_t y1 = completion->getSwathY1();
      {
        std::lock_guard<std::mutex> lock(mutex);
        clearedTileY = cleared;
        swathSeen = true;
        swathY0 = y0;
        swathY1 = y1;
        for(auto& tile : tiles)
        {
          if(tile->bands.size() > 1)
            releaseBands(*tile, swathY0, swathY1);
          else if(!keepReleasedTiles && tile->complete &&
                  static_cast<int32_t>(tile->tileY) <= cleared)
            tile->bands.clear();
        }
      }
      cv.notify_all();
    }

    GrkImage* imageForTile(uint16_t tileIndex) override
    {
      std::lock_guard<std::mutex> lock(mutex);
      AsyncTile* tile = tileAt(tileIndex);
      if(!tile || !tile->complete || tile->bands.empty())
        return nullptr;
      if(tile->bands.size() > 1 && !joinBands(*tile))
        return nullptr;
      if(outType == GRK_INT_32 && tileSamples != TileSamples::Int32 && !widenTileImage(*tile))
        return nullptr;
      return tile->bands[0].get();
    }

    template<typename T>
    static void widenRows(const grk_image_comp& narrow, grk_image_comp* wide)
    {
      for(uint32_t y = 0; y < narrow.h; y++)
      {
        auto src = static_cast<const T*>(narrow.data) + (size_t)y * narrow.stride;
        auto dst = static_cast<int32_t*>(wide->data) + (size_t)y * wide->stride;
        std::copy(src, src + narrow.w, dst);
      }
    }

    bool widenTileImage(AsyncTile& tile)
    {
      auto wide = emptyTileImage(tile);
      const GrkImage* narrow = tile.bands[0].get();
      for(uint16_t c = 0; c < wide->numcomps; c++)
      {
        auto comp = wide->comps + c;
        comp->data_type = GRK_INT_32;
        if(!narrow->comps[c].data)
          continue;
        if(!GrkImage::allocData(comp))
        {
          grklog.error("mercury tile %u: tile image allocation failed", (uint32_t)tile.index);
          return false;
        }
        if(tileSamples == TileSamples::Uint16)
          widenRows<uint16_t>(narrow->comps[c], comp);
        else
          widenRows<int16_t>(narrow->comps[c], comp);
      }
      tile.bands[0] = std::move(wide);
      return true;
    }

    void imagesForSwath(uint16_t tileIndex, uint32_t y0, uint32_t y1,
                        std::vector<GrkImage*>& out) override
    {
      std::lock_guard<std::mutex> lock(mutex);
      AsyncTile* tile = tileAt(tileIndex);
      if(!tile)
        return;
      for(auto& band : tile->bands)
      {
        if(!band)
          continue;
        const auto& c0 = band->comps[0];
        if(tile->bands.size() > 1 && (c0.y0 >= y1 || c0.y0 + c0.h <= y0))
          continue;
        out.push_back(band.get());
      }
    }

    void waitForTile(uint16_t tileIndex) override
    {
      std::unique_lock<std::mutex> lock(mutex);
      unbounded = true;
      cv.notify_all();
      AsyncTile* tile = tileAt(tileIndex);
      if(!tile)
        return;
      if(!decodeOnCaller)
      {
        cv.wait(lock, [&] { return tile->complete || cancel.load(); });
        return;
      }
      lock.unlock();
      while(!tile->complete)
      {
        if(advanceDecode() != DecodeStep::Progressed)
        {
          grklog.error("mercury tile %u: the decode stopped before the tile", (uint32_t)tileIndex);
          *success = false;
          return;
        }
      }
    }

    void finish() override
    {
      // a full wait lifts the back-pressure limit
      completion->setLastClearedTileY(INT16_MAX);
      {
        std::lock_guard<std::mutex> lock(mutex);
        clearedTileY = INT16_MAX;
        unbounded = true;
      }
      cv.notify_all();
      if(decodeOnCaller)
      {
        DecodeStep step = advanceDecode();
        while(step == DecodeStep::Progressed)
          step = advanceDecode();
        if(step == DecodeStep::Paused)
        {
          grklog.error("mercury: a full decode paused at a refused row");
          *success = false;
        }
      }
      stop();
    }

    void fillComposite() override
    {
      if(!compositeOut)
        return;
      GrkImage* out = compositeOut;
      compositeOut = nullptr;
      if(!*success)
        return;
      for(uint16_t c = 0; c < out->numcomps; c++)
      {
        auto comp = out->comps + c;
        comp->data_type = outType;
        if(comp->w && comp->h && !GrkImage::allocData(comp, true))
        {
          grklog.error("mercury: composite allocation failed");
          *success = false;
          return;
        }
      }
      std::lock_guard<std::mutex> lock(mutex);
      for(auto& tile : tiles)
      {
        bool released =
            !tile->compRows.empty() &&
            (tile->bands.empty() || std::any_of(tile->bands.begin(), tile->bands.end(),
                                                [](const auto& band) { return !band; }));
        if(released)
        {
          grklog.error("mercury tile %u: rows already released by swath waits",
                       (uint32_t)tile->index);
          *success = false;
          return;
        }
        for(auto& band : tile->bands)
          if(!out->composite(band.get()))
          {
            *success = false;
            return;
          }
      }
      if(!postProcessComposite())
        *success = false;
    }
  };

  template<typename T>
  bool inlineTileRowSink(void* c, uint32_t, const T* const* comps, uint32_t numComps,
                         uint64_t width)
  {
    auto ctx = static_cast<TileSinkCtx*>(c);
    if(!ctx->state->rowAllowed(*ctx->tile, 0))
      return false;
    for(uint32_t i = 0; i < numComps; i++)
      ctx->state->row(*ctx->tile, i, comps[i], width);
    return true;
  }

  template<typename T>
  bool inlineTileCompRowSink(void* c, uint32_t comp, uint32_t, const T* samples, uint64_t width)
  {
    auto ctx = static_cast<TileSinkCtx*>(c);
    if(!ctx->state->rowAllowed(*ctx->tile, comp))
      return false;
    ctx->state->row(*ctx->tile, comp, samples, width);
    return true;
  }

  template<typename T>
  void tileCompRowSink(void* c, uint32_t comp, uint32_t, const T* samples, uint64_t width)
  {
    auto ctx = static_cast<TileSinkCtx*>(c);
    ctx->state->row(*ctx->tile, comp, samples, width);
  }

  void* tileRowOpen(void* c, uint32_t row, uint64_t width, void** comps, uint32_t numComps)
  {
    auto ctx = static_cast<TileSinkCtx*>(c);
    return ctx->state->rowOpen(*ctx->tile, row, width, comps, numComps);
  }

  void tileRowClose(void*, void* rowHandle)
  {
    grk_unref(static_cast<GrkImage*>(rowHandle));
  }

  void tileRowsDone(void* c, uint32_t rows)
  {
    auto ctx = static_cast<TileSinkCtx*>(c);
    ctx->state->rowsDone(*ctx->tile, rows);
  }

  void tileWeaveDone(void* ctx, int32_t rc)
  {
    std::unique_ptr<TileWeave> weave(static_cast<TileWeave*>(ctx));
    MercuryTileState* state = weave->sink.state;
    state->finishTile(std::move(weave), rc);
    state->endTileDecode();
  }
} // namespace

#define MFP_BAIL(msg)                                      \
  do                                                       \
  {                                                        \
    if(std::getenv("GRK_MERCURY_DEBUG"))                   \
      fprintf(stderr, "mercury fastpath bail: %s\n", msg); \
    return false;                                          \
  } while(0)

static TileSamples narrowestTileSamples(const GrkImage* img)
{
  bool fitInt16 = true;
  bool fitUint16 = true;
  for(uint16_t c = 0; c < img->numcomps; c++)
  {
    const auto& comp = img->comps[c];
    fitInt16 = fitInt16 && comp.prec <= (comp.sgnd ? 16 : 15);
    fitUint16 = fitUint16 && !comp.sgnd && comp.prec <= 16;
  }
  if(fitInt16)
    return TileSamples::Int16;
  if(fitUint16)
    return TileSamples::Uint16;
  return TileSamples::Int32;
}

void fillMercuryCodingHeader(MercuryCodingHeader& coding, const CodingParams& cp,
                             TileCodingParams& tcp, const GrkImage& components,
                             const GrkImage& canvas)
{
  const uint16_t nc = components.numcomps;
  const auto& t0 = tcp.tccps_[0];
  coding.comps.resize(nc);
  for(uint16_t c = 0; c < nc; c++)
  {
    coding.comps[c].precision = components.comps[c].prec;
    coding.comps[c].is_signed = components.comps[c].sgnd != 0;
    coding.comps[c].xr_siz = components.comps[c].dx;
    coding.comps[c].yr_siz = components.comps[c].dy;
  }

  const uint8_t numres = t0.numresolutions_;
  if(t0.csty_ & CCP_CSTY_PRECINCT)
  {
    coding.precincts.resize(numres);
    for(uint8_t r = 0; r < numres; r++)
    {
      coding.precincts[r].width = 1u << t0.precWidthExp_[r];
      coding.precincts[r].height = 1u << t0.precHeightExp_[r];
    }
  }

  // Quantization: QCD from component 0, plus a per-component override for the
  // rest. Mercury applies each component's own quant; identical values decode
  // identically whether they originated in a QCD or a QCC marker.
  //
  // A component's band count follows its own resolution count (3*levels + 1);
  // use it rather than numStepSizes_, which grok's readQcd leaves at 0 for the
  // components it propagates the QCD to (it copies the stepsizes_ array but
  // not the count).
  auto fillQuant = [](const auto& t, std::vector<uint8_t>& ranges, std::vector<float>& steps,
                      MercuryQuant& q) {
    const uint32_t nbands = (uint32_t)(3 * (t.numresolutions_ - 1) + 1);
    q.guard_bits = t.numgbits_;
    // readQcd expands a derived QCD into one step per band, so mercury sees it expounded
    q.style = t.qntsty_ == CCP_QNTSTY_SIQNT ? CCP_QNTSTY_SEQNT : t.qntsty_;
    ranges.clear();
    steps.clear();
    if(t.qntsty_ == CCP_QNTSTY_NOQNT)
    {
      ranges.resize(nbands);
      for(uint32_t b = 0; b < nbands; b++)
        ranges[b] = t.stepsizes_[b].expn;
    }
    else
    {
      steps.resize(nbands);
      for(uint32_t b = 0; b < nbands; b++)
        steps[b] =
            (1.0f + (float)t.stepsizes_[b].mant / 2048.0f) / (float)(1u << t.stepsizes_[b].expn);
    }
    q.ranges = ranges.empty() ? nullptr : ranges.data();
    q.num_ranges = (uint32_t)ranges.size();
    q.steps = steps.empty() ? nullptr : steps.data();
    q.num_steps = (uint32_t)steps.size();
  };

  MercuryMainHeader& mhdr = coding.header;
  memset(&mhdr, 0, sizeof mhdr);
  fillQuant(t0, coding.qcdRanges, coding.qcdSteps, mhdr.qcd);

  coding.qcc.resize(nc > 1 ? (size_t)(nc - 1) : 0);
  coding.qccRanges.resize(coding.qcc.size());
  coding.qccSteps.resize(coding.qcc.size());
  for(uint16_t c = 1; c < nc; c++)
  {
    auto& ov = coding.qcc[c - 1];
    ov.comp = c;
    fillQuant(tcp.tccps_[c], coding.qccRanges[c - 1], coding.qccSteps[c - 1], ov.quant);
  }

  // Coding style: the COD fields below come from component 0, and a COC gives
  // each other component its own decomposition count, block size, block style,
  // wavelet, and precincts.
  coding.coc.resize(tcp.sawCoc_ && nc > 1 ? (size_t)(nc - 1) : 0);
  coding.cocPrecincts.resize(coding.coc.size());
  for(size_t i = 0; i < coding.coc.size(); i++)
  {
    const auto& t = tcp.tccps_[i + 1];
    auto& ov = coding.coc[i];
    ov.comp = (uint32_t)(i + 1);
    ov.num_levels = (uint8_t)(t.numresolutions_ - 1);
    ov.block_width = 1u << t.cblkw_expn_;
    ov.block_height = 1u << t.cblkh_expn_;
    ov.modes = t.cblkStyle_;
    ov.reversible = (t.qmfbid_ == 1);
    if(t.csty_ & CCP_CSTY_PRECINCT)
    {
      coding.cocPrecincts[i].resize(t.numresolutions_);
      for(uint8_t r = 0; r < t.numresolutions_; r++)
      {
        coding.cocPrecincts[i][r].width = 1u << t.precWidthExp_[r];
        coding.cocPrecincts[i][r].height = 1u << t.precHeightExp_[r];
      }
    }
    ov.precincts = coding.cocPrecincts[i].empty() ? nullptr : coding.cocPrecincts[i].data();
    ov.num_precincts = (uint32_t)coding.cocPrecincts[i].size();
  }

  // Main-header POC volume list; mercury clamps and rejects it the way
  // finalizePocs does, so hand it over raw.
  if(tcp.hasPoc())
  {
    coding.poc.resize(tcp.getNumProgressions());
    for(size_t i = 0; i < coding.poc.size(); i++)
    {
      const auto& prog = tcp.progressionOrderChange_[i];
      auto& vol = coding.poc[i];
      vol.res_s = prog.res_s;
      vol.comp_s = prog.comp_s;
      vol.lay_e = prog.lay_e;
      vol.res_e = prog.res_e;
      vol.comp_e = prog.comp_e;
      vol.order = (uint8_t)prog.progression;
    }
  }

  // SIZ canvas from the header image: under a decode window the composite's
  // bounds are the window rect, not the image, and tile geometry needs the
  // real canvas.
  mhdr.x_siz = canvas.x1;
  mhdr.y_siz = canvas.y1;
  mhdr.x_o_siz = canvas.x0;
  mhdr.y_o_siz = canvas.y0;
  mhdr.xt_siz = cp.t_width_;
  mhdr.yt_siz = cp.t_height_;
  mhdr.xt_o_siz = cp.tx0_;
  mhdr.yt_o_siz = cp.ty0_;
  mhdr.comps = coding.comps.data();
  mhdr.num_comps = nc;
  mhdr.order = (uint8_t)tcp.prg_;
  mhdr.num_layers = tcp.numLayers_;
  mhdr.use_ycc = (tcp.mct_ & 1) != 0;
  mhdr.num_levels = (uint8_t)(numres - 1);
  mhdr.block_width = 1u << t0.cblkw_expn_;
  mhdr.block_height = 1u << t0.cblkh_expn_;
  mhdr.modes = t0.cblkStyle_;
  mhdr.reversible = (t0.qmfbid_ == 1);
  mhdr.use_sop = (tcp.csty_ & CP_CSTY_SOP) != 0;
  mhdr.use_eph = (tcp.csty_ & CP_CSTY_EPH) != 0;
  mhdr.precincts = coding.precincts.empty() ? nullptr : coding.precincts.data();
  mhdr.num_precincts = (uint32_t)coding.precincts.size();
  mhdr.qcc = coding.qcc.empty() ? nullptr : coding.qcc.data();
  mhdr.num_qcc = (uint32_t)coding.qcc.size();
  mhdr.coc = coding.coc.empty() ? nullptr : coding.coc.data();
  mhdr.num_coc = (uint32_t)coding.coc.size();
  mhdr.poc = coding.poc.empty() ? nullptr : coding.poc.data();
  mhdr.num_poc = (uint32_t)coding.poc.size();
}

bool mercuryFastPath(CodeStreamDecompress& cs)
{
  const char* mercuryEnv = std::getenv("GRK_MERCURY");
  if(mercuryEnv && std::strcmp(mercuryEnv, "0") == 0)
    return false;
  const bool mercuryForced = mercuryEnv && std::strcmp(mercuryEnv, "1") == 0;
  // the per-tile path below allocates tile images and never needs the composite
  const bool asyncDecode =
      cs.cp_.asynchronous_ && cs.cp_.simulate_synchronous_ && cs.tileCompletion_;
  IStream* inputStream = cs.getStream();
  // classic makes fewer http requests than mercury for tiled images
  if(!mercuryForced && cs.cp_.t_grid_width_ * cs.cp_.t_grid_height_ > 1 && inputStream &&
     inputStream->isFromNetwork())
    MFP_BAIL("multi-tile network image");
  auto* headerTcp = cs.defaultTcp_.get();
  for(uint16_t c = 0; c < headerTcp->numComps_; ++c)
    if(headerTcp->tccps_[c].usesPart2Transform())
      return false;

  const std::string& path = cs.inputFilePath_;

  // Eligibility: full-image, all-components decode. Reduce, a quality layer
  // limit, and palette/ICC/channel-definition post-processing are handled;
  // everything else stays on the classic pipeline.
  auto& dec = cs.cp_.codingParams_.dec_;
  if(dec.skipAllocateComposite_ && !asyncDecode)
    MFP_BAIL("skipAllocate set");
  // The transcoder drives a T2-only decode to record packet lengths for
  // marker injection — it needs the classic parse, not pixels.
  if(cs.cp_.recordPacketLengths_)
    MFP_BAIL("packet-length recording (transcode) requested");
  // Async decode expects grk_decompress() to SCHEDULE work that later
  // grk_decompress_wait()/swath calls drain via the classic pipeline's
  // TileCompletion signalling. The fast path runs synchronously and never
  // arms that machinery, so a subsequent swath wait would block forever.
  if(cs.cp_.asynchronous_ && !asyncDecode)
    MFP_BAIL("asynchronous decode without tile completion");
  if(asyncDecode && cs.cp_.decompressCallback_)
    MFP_BAIL("asynchronous decode with a tile callback");
  if(asyncDecode && cs.ioBandCallback_)
    MFP_BAIL("asynchronous decode with a band callback");
  if(!cs.cp_.compsToDecompress_.empty())
    MFP_BAIL("component filter set");
  auto img = cs.multiTileComposite_.get();
  if(!img || !img->comps || img->numcomps == 0)
    MFP_BAIL("no composite image");
  // A decode window needs no bail: grok resolved it into region_ (canvas
  // coordinates, clipped) at read-header time, the composite already carries
  // the reduced window bounds, and mercury is handed the window below so it
  // skips the tiles, precincts, and synthesis rows outside it.
  // palette/ICC/channel-definition need no bail: the full-composite path runs
  // postProcess (same as classic's postMultiTile), and the band-callback path
  // hands raw strips to the consumer callback exactly as classic does, which is
  // where that post-processing happens. the A/B sweep confirms both are
  // bit-exact against classic.
  for(uint16_t c = 0; c < img->numcomps; c++)
    if(img->comps[c].data) // already allocated by someone else — bail
      MFP_BAIL("component data pre-allocated");

  // ── Hand grok's parsed main header to mercury ────────────────────────────
  // Mercury no longer parses the main header (SIZ/COD/QCD/QCC); grok already
  // has it. Every pointer in MercuryMainHeader is borrowed only for the
  // mercury_warp_loom_fd call, so the backing std::vectors below just need to
  // outlive that call (they live to the end of this function).
  auto* tcp = cs.defaultTcp_.get();
  if(!tcp || !tcp->tccps_)
    MFP_BAIL("no default tile coding params");
  const uint16_t nc = img->numcomps;
  const auto& t0 = tcp->tccps_[0];

  // Components of one size share a row, and mercury's joint row callback
  // carries the color transform; components of different sizes need the
  // per-component entries, which cannot.
  bool anySubsampled = false;
  bool uniformSubsampling = true;
  for(uint16_t c = 0; c < nc; c++)
  {
    anySubsampled = anySubsampled || img->comps[c].dx != 1 || img->comps[c].dy != 1;
    uniformSubsampling = uniformSubsampling && img->comps[c].dx == img->comps[0].dx &&
                         img->comps[c].dy == img->comps[0].dy;
  }
  // grok applies the MCT when components 0-2 match, so a later component of a
  // different size leaves no entry point that can both split and transform
  if(tcp->mct_ == 1 && nc >= 3 && img->componentsEqual(3, false))
    for(uint16_t c = 3; c < nc; c++)
      if(img->comps[c].dx != img->comps[0].dx || img->comps[c].dy != img->comps[0].dy)
        MFP_BAIL("MCT with a subsampled component");

  // Every component reduces by the same count, so the one with the fewest
  // resolutions binds.
  uint8_t fewestRes = t0.numresolutions_;
  for(uint16_t c = 1; c < nc; c++)
    fewestRes = std::min(fewestRes, tcp->tccps_[c].numresolutions_);
  // mercury's synthesis chain needs at least one decomposition level, so it
  // cannot produce resolution 0. classic already checked reduce < numresolutions.
  if(fewestRes < 2 || dec.reduce_ > fewestRes - 2)
    MFP_BAIL("reduce leaves no decomposition level");

  // mercury picks one sample path for the whole image, so every component has
  // to use the same wavelet
  for(uint16_t c = 1; c < nc; c++)
    if(tcp->tccps_[c].qmfbid_ != t0.qmfbid_)
      MFP_BAIL("mixed wavelet kernels across components");
  // mercury reads packet headers in the packet stream, and applies no ROI upshift
  if(cs.cp_.ppmMarkers_)
    MFP_BAIL("PPM present");
  for(uint16_t c = 0; c < nc; c++)
    if(tcp->tccps_[c].roishift_ != 0)
      MFP_BAIL("RGN present");

  // classic rejects this in validateQuantization at tile init, too late for the fast path
  if(tcp->mainQcdQntsty != CCP_QNTSTY_SIQNT)
    for(uint16_t c = 0; c < nc; c++)
    {
      const auto& t = tcp->tccps_[c];
      if(!t.fromQCC_ && !t.fromTileHeader_ && tcp->mainQcdNumStepSizes < t.numStepSizesNeeded())
        MFP_BAIL("main QCD has fewer step sizes than the sub-bands it covers");
    }

  auto coding = std::make_unique<MercuryCodingHeader>();
  fillMercuryCodingHeader(*coding, cs.cp_, *tcp, *img, *cs.headerImage_);
  MercuryMainHeader& mhdr = coding->header;
  // zero length: a raw code stream, which runs to the end of the file
  mhdr.codestream_off = cs.codestreamOffset_;
  mhdr.codestream_len = cs.codestreamLength_;
  mhdr.first_sot_off = cs.markerCache_->getTileStreamStart();

  // TLM tile-part table: with it, mercury reads only the tile-part headers of
  // the tiles it decodes instead of scanning the SOT chain. hasTLM() is false
  // when the app disabled TLM (GRK_RANDOM_ACCESS_TLM invalidates the marker).
  std::vector<MercuryTlmEntry> mhTlm;
  TLMMarker* walkedTLM =
      cs.cp_.tlmMarkers_->builtFromSotWalk() ? cs.cp_.tlmMarkers_.get() : nullptr;
  if(cs.cp_.hasTLM() && !walkedTLM)
  {
    const auto& tileParts = cs.cp_.tlmMarkers_->getTileParts();
    for(uint32_t t = 0; t < tileParts.size(); t++)
    {
      if(!tileParts[t])
        continue;
      for(const auto& part : *tileParts[t])
        mhTlm.push_back({part->offset_, part->length_, (uint16_t)t});
    }
  }
  mhdr.tlm = mhTlm.empty() ? nullptr : mhTlm.data();
  mhdr.num_tlm = (uint32_t)mhTlm.size();

  MercuryDecodeParams mparams;
  memset(&mparams, 0, sizeof mparams);
  mparams.reduce = dec.reduce_;
  mparams.int16_dwt = wholeImageUses16BitDwt(cs.defaultTcp_.get(), img, dec.irreversibleInt16_);
  mparams.int16_irreversible = dec.irreversibleInt16_ && mparams.int16_dwt;
  // same contract as classic's T2 packet skip: 0 decodes every layer, and a
  // limit at or above the stream's layer count is a full decode
  mparams.max_layers = dec.layersToDecompress_;
  // classic ignores PLT when a PLM is present or the app disabled it
  mparams.disable_plt =
      cs.cp_.plmMarkers_ != nullptr || (dec.disableRandomAccessFlags_ & GRK_RANDOM_ACCESS_PLT) != 0;
  const bool singleTile = cs.cp_.t_grid_width_ * cs.cp_.t_grid_height_ == 1;
  // single-tile plans run on the calling thread before any decode task starts
  if(singleTile)
    mparams.plan_threads = static_cast<uint32_t>(TFSingleton::num_threads());
  const uint32_t cores = static_cast<uint32_t>(TFSingleton::num_threads());
  mparams.host_threads = cores;
  // at 16 code blocks per slice one 2048 tile decodes on about 4 cores
  // one-block slices made TCI full resolution regions 9% slower and HiRISE ones 8 to 22% faster
  if(cs.tilesToDecompress_.getSlatedTileRect().area() < cores)
    mparams.slice_blocks = singleTile ? 1 : 2;
  // one strip made HiRISE regions up to 31% slower and saved tiled images no time
  if(singleTile)
    mparams.max_strips = std::max(1u, cores / 4);
  if(!cs.region_.empty())
  {
    mparams.win_x0 = cs.region_.x0;
    mparams.win_y0 = cs.region_.y0;
    mparams.win_x1 = cs.region_.x1;
    mparams.win_y1 = cs.region_.y1;
  }

  uint8_t err[256] = {0};
  MercuryPlan* plan = nullptr;
  // these back the read_at source and must outlive the decode below, so they
  // live at function scope. only one is used per call.
  auto readers = std::make_unique<MercuryReaders>();
  MemReader& memReader = readers->memReader;
  if(!path.empty())
  {
    readers->fromPath = true;
#if defined(_WIN32)
    // POSIX fds don't reach mercury's fd entry, drive it through the read_at
    // callback
    if(!readers->win32reader.open(path))
      MFP_BAIL("open failed");
#else
    readers->fd = open(path.c_str(), O_RDONLY);
    if(readers->fd < 0)
      MFP_BAIL("open failed");
#endif
  }
  else
  {
    // no file path: mercury needs random access, so serve buffer or callback
    // input from one contiguous span, and restore the stream cursor before
    // returning so a classic fallback resumes where header parsing left it
    IStream* stream = cs.getStream();
    if(!stream)
      MFP_BAIL("no input stream");
    // a failed media seek marks the stream at end, which would break the
    // classic fallback, so refuse unseekable streams before touching it
    if(!stream->hasSeek())
      MFP_BAIL("input stream not seekable");
    uint64_t savedPos = stream->tell();
    if(!stream->seek(0))
      MFP_BAIL("input stream seek to start failed");
    uint64_t len = stream->numBytesLeft();
    bool ok = len > 0;
    const char* streamFail = "input stream unreadable";
    if(ok && stream->supportsZeroCopy())
    {
      // read_at aliases the app's buffer at offset 0, no extra memory.
      memReader.base = stream->currPtr();
      ok = memReader.base != nullptr;
    }
    else if(ok && stream->isFromNetwork() &&
            (cs.region_.empty() || cs.region_ == cs.headerImage_->getBounds()))
    {
      // on demand reads of a 812 MB tile over http took more than 900 s, one whole read took 11 s
      auto& bytes = readers->networkStreamBytes;
      try
      {
        bytes.resize(len);
        ok = stream->readAt(0, bytes.data(), len);
      }
      catch(const std::bad_alloc&)
      {
        ok = false;
      }
      catch(const std::length_error&)
      {
        ok = false;
      }
      memReader.base = bytes.data();
      streamFail = "declared stream length too large";
    }
    else if(ok)
    {
      readers->streamReader.stream = stream;
      readers->streamReader.size = len;
      readers->streamReader.concurrent = stream->readAtIsConcurrent();
      // stream_len is declared by the application and can exceed the real length
      uint8_t lastByte;
      ok = stream->readAt(len - 1, &lastByte, 1);
      streamFail = "declared stream length too large";
    }
    if(!stream->seek(savedPos))
      grklog.warn("mercury fast path: failed to restore stream position %llu",
                  (unsigned long long)savedPos);
    if(!ok)
      MFP_BAIL(streamFail);
    memReader.size = len;
  }
  // full-resolution HiRISE regions use 21% more peak RSS when runs are fetched
  const bool fetchFromPath = readers->fromPath && (!singleTile || mparams.reduce > 0);
  mparams.fetch_window = fetchFromPath || readers->streamReader.stream != nullptr;
  // tiled images already fetch concurrently across tile tasks
  if(singleTile && (fetchFromPath || readers->streamReader.concurrent))
    mparams.fetch_threads = cores;
  mparams.stream_packets = asyncDecode && readers->streamReader.stream &&
                           !readers->streamReader.concurrent &&
                           TFSingleton::get().num_workers() > 0;
  mparams.fetch_in_feed = asyncDecode && TFSingleton::get().num_workers() > 0;

  if(asyncDecode)
  {
    if(img->decompress_num_comps != img->numcomps)
      MFP_BAIL("decompress_num_comps != numcomps");
    // a second decode on this codec joins the previous tiles first
    cs.mercuryAsync_.reset();
    auto state = std::make_unique<MercuryTileState>();
    state->header = std::move(coding);
    state->decodeParams = mparams;
    state->tlmEntries = std::move(mhTlm);
    state->readers = std::move(readers);
    if(walkedTLM)
    {
      state->walkedTLM = walkedTLM;
      try
      {
        state->sotChain = openWalkedTLMSotChain(
            state->header->header, *state->readers, *walkedTLM,
            cs.tilesToDecompress_.getSlatedTileRect(), cs.cp_.t_grid_width_,
            (uint32_t)cs.cp_.t_grid_width_ * cs.cp_.t_grid_height_, err, sizeof err);
      }
      catch(const std::runtime_error& e)
      {
        MFP_BAIL(e.what());
      }
    }
    state->composite = img;
    state->outType = mparams.int16_dwt ? GRK_INT_16 : GRK_INT_32;
    state->uniformSubsampling = uniformSubsampling;
    state->reduce = dec.reduce_;
    state->reduceImageBounds = cs.cp_.dw_reduced && dec.reduce_ > 0;
    if(!dec.skipAllocateComposite_)
    {
      state->compositeOut = img;
      state->postProcessComposite = [&cs, img]() { return cs.postProcess(img); };
    }
    state->success = &cs.success_;
    Rect16 slated = cs.tilesToDecompress_.getSlatedTileRect();
    state->numTileCols = cs.cp_.t_grid_width_;
    auto& readers = *state->readers;
    // the one tile of a single-tile image is the whole code stream
    const bool tiled = cs.cp_.t_grid_width_ * cs.cp_.t_grid_height_ > 1;
    // per code block segment reads from a path ran TCI 2.5x slower on windows than whole tiles
    if(tiled && readers.fromPath)
    {
      try
      {
        state->tileByteSource = pathReadSource(readers);
      }
      catch(const std::runtime_error& e)
      {
        MFP_BAIL(e.what());
      }
    }
    if(tiled && readers.streamReader.stream)
      // streamReadAt takes one mutex per read
      state->tileByteSource =
          ReadSource{streamReadAt, &readers.streamReader, readers.streamReader.size};
    state->tileX0 = slated.x0;
    state->tileX1 = slated.x1;
    state->tileY0 = slated.y0;
    // per-band reads revisit released tile rows when the tile image cache is on
    // grk_decompress_get_image composites every tile after the full wait
    const bool multiTile = (slated.x1 - slated.x0) * (slated.y1 - slated.y0) > 1;
    state->keepReleasedTiles = (cs.tileCache_->getStrategy() & GRK_TILE_CACHE_IMAGE) != 0 ||
                               (!dec.skipAllocateComposite_ && multiTile);
    state->tileSamples = state->outType == GRK_INT_16 ? TileSamples::Int16 : TileSamples::Int32;
    // only the swath copy and imageForTile read these tile images
    if(multiTile && !state->keepReleasedTiles)
      state->tileSamples = narrowestTileSamples(img);
    const GrkImage* canvas = cs.headerImage_;
    for(uint16_t ty = slated.y0; ty < slated.y1; ty++)
      for(uint16_t tx = slated.x0; tx < slated.x1; tx++)
      {
        auto tile = std::make_unique<AsyncTile>();
        tile->index = static_cast<uint16_t>(ty * cs.cp_.t_grid_width_ + tx);
        tile->tileY = ty;
        uint64_t tx0 = (uint64_t)cs.cp_.tx0_ + (uint64_t)tx * cs.cp_.t_width_;
        uint64_t ty0 = (uint64_t)cs.cp_.ty0_ + (uint64_t)ty * cs.cp_.t_height_;
        tile->window = Rect32((uint32_t)std::max<uint64_t>(tx0, img->x0),
                              (uint32_t)std::max<uint64_t>(ty0, img->y0),
                              (uint32_t)std::min<uint64_t>(tx0 + cs.cp_.t_width_, img->x1),
                              (uint32_t)std::min<uint64_t>(ty0 + cs.cp_.t_height_, img->y1));
        const Rect32 tileOnCanvas((uint32_t)std::max<uint64_t>(tx0, canvas->x0),
                                  (uint32_t)std::max<uint64_t>(ty0, canvas->y0),
                                  (uint32_t)std::min<uint64_t>(tx0 + cs.cp_.t_width_, canvas->x1),
                                  (uint32_t)std::min<uint64_t>(ty0 + cs.cp_.t_height_, canvas->y1));
        // whole-tile reads made cold TCI regions 2.9x slower on windows
        tile->needsWholeTile = dec.reduce_ == 0 && tile->window == tileOnCanvas;
        state->tiles.push_back(std::move(tile));
      }
    if(state->tiles.empty())
      MFP_BAIL("no tiles slated");
    for(const auto& part : state->tlmEntries)
      if(AsyncTile* tile = state->tileAt(part.tile))
        tile->parts.push_back(part);
    if(state->walkedTLM)
      for(auto& tile : state->tiles)
      {
        if(const auto& parts = state->walkedTLM->getTileParts()[tile->index])
          for(const auto& part : *parts)
            tile->parts.push_back({part->offset_, part->length_, tile->index});
        tile->charted = state->walkedTLM->tileComplete(tile->index);
      }
    if(!state->sotChain)
      for(auto& tile : state->tiles)
        tile->charted = true;
    for(auto& tile : state->tiles)
      for(uint16_t c = 0; c < img->numcomps; c++)
        tile->imageBytes +=
            state->compRect(tile->window, c).area() * tileSampleBytes(state->tileSamples);
    // SPOT6 translate on 48 cores took 3.5 s at 512 MB, 3.9 s at 1024 MB and 4.4 s uncapped
    if(!state->keepReleasedTiles)
      state->maxHeldTileBytes = 512ull << 20;
    // cold headers read before tile data made cold full-resolution TCI regions 5-7% slower
    if(!state->chartAheadWhileCached(err, sizeof err))
      MFP_BAIL((const char*)err);
    // a stream the plan stage rejects still falls back to classic
    AsyncTile& first = *state->tiles.front();
    if(!state->chartThrough(first, err, sizeof err))
      MFP_BAIL((const char*)err);
    // schedutil keeps cores that idled through the plan stage at low clocks
    // spinning made full-resolution HiRISE regions 1.5% slower and reduce 2 ones 17% faster
    if(singleTile && mparams.stream_packets && mparams.reduce > 0)
    {
      auto warming = std::make_shared<std::atomic<bool>>(true);
      auto& executor = TFSingleton::get();
      auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
      // decodeTile needs one free worker to submit the task that ends the spin
      for(size_t i = 1; i < executor.num_workers(); ++i)
        executor.silent_async([warming, deadline] {
          while(warming->load(std::memory_order_relaxed) &&
                std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        });
      state->coresWarming = std::move(warming);
    }
    first.plan = state->warp(first, err, sizeof err);
    if(!first.plan)
    {
      // classic's TLM route fails the whole decode at a corrupt tile-part header
      if(state->walkedTLM)
        state->walkedTLM->clearSotWalk();
      grklog.info("mercury fast path: plan rejected (%s), using classic pipeline", err);
      char bailMsg[300];
      snprintf(bailMsg, sizeof bailMsg, "plan rejected: %s", (const char*)err);
      MFP_BAIL(bailMsg);
    }
    const char* why = nullptr;
    if(!state->planMatchesTile(first.plan, first, &why))
      MFP_BAIL(why);
    // at 64 threads cores / 2 raised peak memory 30-60% and cores / 8 made full tiled reads 30% slower
    state->maxTilesInFlight = std::max<uint32_t>(1, cores / 4);
    // one thread per weave fills the cores only with about two tiles in flight per core
    const uint32_t cols = static_cast<uint32_t>(slated.x1 - slated.x0);
    state->rowsAhead = std::max<int32_t>(MercuryTileState::maxRowsAhead,
                                         static_cast<int32_t>((2 * cores + cols - 1) / cols));
    cs.tileCompletion_ = std::make_unique<TileCompletion>(
        cs.tileCache_.get(), cs.tileGridBounds(), cs.cp_.t_width_, cs.cp_.t_height_, nullptr,
        [raw = state.get()]() { raw->onRowsReleased(); }, slated);
    state->completion = cs.tileCompletion_.get();
    cs.tileCompletion_->setTileRowsReady(
        [raw = state.get()](uint16_t tileIndex, uint32_t fullResY1) {
          return raw->tileRowsReady(tileIndex, fullResY1);
        });
    state->executor = &TFSingleton::get();
    state->decodeOnCaller = state->executor->num_workers() == 0;
    cs.success_ = true;
    MercuryFeed* feed = mercury_loom_take_feed(first.plan);
    if(state->decodeOnCaller)
      cs.tileCompletion_->setAdvanceDecode([raw = state.get()]() {
        return raw->advanceDecode() == MercuryTileState::DecodeStep::Progressed;
      });
    else
      state->start();
    if(feed)
      state->feeder = std::thread([feed] { mercury_feed_run(feed); });
    grklog.info("mercury per-tile async path: %u tiles", (uint32_t)state->tiles.size());
    cs.mercuryAsync_ = std::move(state);
    return true;
  }

  // the sync plan reads indexed tile-parts like TLM entries instead of walking the SOT chain
  if(walkedTLM)
  {
    const Rect16 slated = cs.tilesToDecompress_.getSlatedTileRect();
    try
    {
      auto chain = openWalkedTLMSotChain(mhdr, *readers, *walkedTLM, slated, cs.cp_.t_grid_width_,
                                         (uint32_t)cs.cp_.t_grid_width_ * cs.cp_.t_grid_height_,
                                         err, sizeof err);
      for(bool ended = false; chain && !ended;)
      {
        MercuryChartedPart charted;
        if(!stepWalkedTLMSotChain(chain.get(), *walkedTLM, charted, ended, err, sizeof err))
          MFP_BAIL((const char*)err);
      }
    }
    catch(const std::runtime_error& e)
    {
      MFP_BAIL(e.what());
    }
    for(uint16_t ty = slated.y0; ty < slated.y1; ty++)
      for(uint16_t tx = slated.x0; tx < slated.x1; tx++)
      {
        uint16_t tileIndex = (uint16_t)(ty * cs.cp_.t_grid_width_ + tx);
        if(const auto& parts = walkedTLM->getTileParts()[tileIndex])
          for(const auto& part : *parts)
            mhTlm.push_back({part->offset_, part->length_, tileIndex});
      }
    mhdr.tlm = mhTlm.data();
    mhdr.num_tlm = (uint32_t)mhTlm.size();
  }

  // per code block reads from a path took 4,563 preads for one 131 KB single-tile file
  std::atomic<uint64_t> bufferedCodestreamBytes{0};
  std::unique_ptr<TileBytes> codestreamBytes;
  std::optional<ReadSource> codestreamSource;
  const bool windowCoversCanvas =
      cs.region_.empty() || (mparams.win_x0 <= mhdr.x_o_siz && mparams.win_y0 <= mhdr.y_o_siz &&
                             mparams.win_x1 >= mhdr.x_siz && mparams.win_y1 >= mhdr.y_siz);
  const bool decodesEveryByte = mparams.reduce == 0 && windowCoversCanvas &&
                                mparams.max_layers == 0 && (mhdr.num_tlm > 0 || singleTile);
  if(readers->fromPath && decodesEveryByte)
  {
    try
    {
      codestreamSource = pathReadSource(*readers);
      std::vector<MercuryTlmEntry> parts(mhdr.tlm, mhdr.tlm + mhdr.num_tlm);
      if(parts.empty())
      {
        const uint64_t codestreamEnd = mhdr.codestream_len
                                           ? mhdr.codestream_off + mhdr.codestream_len
                                           : codestreamSource->size;
        parts.push_back({mhdr.first_sot_off, codestreamEnd - mhdr.first_sot_off, 0});
      }
      codestreamBytes = readTileBytes(std::move(parts), *codestreamSource, bufferedCodestreamBytes,
                                      MercuryTileState::maxBufferedTileBytes);
    }
    catch(const std::bad_alloc&)
    {
      MFP_BAIL("tile-part buffer allocation failed");
    }
    catch(const std::runtime_error& e)
    {
      MFP_BAIL(e.what());
    }
  }
  plan = codestreamBytes
             ? mercury_warp_loom(&mhdr, &mparams, tileBytesReadAt, codestreamBytes.get(),
                                 codestreamSource->size, /*local_file=*/false, err, sizeof err)
             : warpPlan(mhdr, mparams, *readers, err, sizeof err);
  if(!plan)
  {
    // classic's TLM route fails the whole decode at a corrupt tile-part header
    if(walkedTLM)
      walkedTLM->clearSotWalk();
    grklog.info("mercury fast path: plan rejected (%s), using classic pipeline", err);
    char bailMsg[300];
    snprintf(bailMsg, sizeof bailMsg, "plan rejected: %s", (const char*)err);
    MFP_BAIL(bailMsg);
  }

  // The plan must describe the same image grok's headers do. The composite's
  // components already carry the reduced dimensions (SIZMarker reduces
  // headerImage_, which the composite is copied from), so this also confirms
  // mercury reduced the canvas the same way grok did.
  MercuryImageInfo info;
  if(mercury_loom_info(plan, &info) != MERCURY_OK || info.num_comps != img->numcomps)
  {
    mercury_unwarp_loom(plan);
    MFP_BAIL("plan image info disagrees with the headers");
  }
  for(uint16_t c = 0; c < img->numcomps; c++)
  {
    uint32_t prec = 0;
    int32_t sgnd = 0;
    uint32_t compWidth = 0;
    uint32_t compHeight = 0;
    if(mercury_loom_comp_info(plan, c, &prec, &sgnd, &compWidth, &compHeight) != MERCURY_OK ||
       prec != img->comps[c].prec || (sgnd != 0) != img->comps[c].sgnd ||
       img->comps[c].w != compWidth || img->comps[c].h != compHeight)
    {
      mercury_unwarp_loom(plan);
      MFP_BAIL("plan component info disagrees with the headers");
    }
  }

  const auto mercuryThreads = static_cast<uint32_t>(TFSingleton::num_threads());

  // Streaming band mode: the app registered an incremental band writer
  // (header already on disk), so decode into a sliding rows_per_strip
  // window instead of a full composite. After the first flushed band the
  // output is partially written, so a decode failure is terminal — no
  // classic fallback.
  if(cs.ioBandCallback_)
  {
    if(img->decompress_num_comps != img->numcomps)
    {
      mercury_unwarp_loom(plan);
      MFP_BAIL("decompress_num_comps != numcomps");
    }
    // Match grok's whole-image sample type (see composite branch below).
    grk_data_type outType = mparams.int16_dwt ? GRK_INT_16 : GRK_INT_32;
    bool is16 = outType == GRK_INT_16;
    auto scratch = std::unique_ptr<GrkImage, RefCountedDeleter<GrkImage>>(
        new GrkImage(), RefCountedDeleter<GrkImage>());
    img->copyHeaderTo(scratch.get());
    // A subsampled component makes the components' heights differ, which a
    // rows_per_strip window cannot hold, so mirror classic: one band per tile
    // row, each component carrying its own y0 and height.
    if(anySubsampled)
    {
      uint8_t reduce = dec.reduce_;
      std::vector<TileRowBand> bands;
      for(uint32_t ty = 0; ty < cs.cp_.t_grid_height_; ty++)
      {
        uint64_t rowY0 = (uint64_t)cs.cp_.ty0_ + (uint64_t)ty * cs.cp_.t_height_;
        uint32_t y0 = (uint32_t)std::max<uint64_t>(rowY0, img->y0);
        uint32_t y1 = (uint32_t)std::min<uint64_t>(rowY0 + cs.cp_.t_height_, img->y1);
        if(y0 >= y1)
          continue;
        TileRowBand band;
        band.yEnd = ceildivpow2<uint32_t>(y1, reduce) - ceildivpow2<uint32_t>(y0, reduce);
        for(uint16_t c = 0; c < scratch->numcomps; c++)
        {
          uint32_t dy = scratch->comps[c].dy;
          uint32_t compY0 = ceildivpow2<uint32_t>(ceildiv<uint32_t>(y0, dy), reduce);
          uint32_t compY1 = ceildivpow2<uint32_t>(ceildiv<uint32_t>(y1, dy), reduce);
          band.y0.push_back(compY0);
          band.h.push_back(compY1 - compY0);
        }
        bands.push_back(std::move(band));
      }
      for(uint16_t c = 0; c < scratch->numcomps; c++)
      {
        uint32_t total = 0;
        uint32_t tallest = 0;
        for(const auto& band : bands)
        {
          total += band.h[c];
          tallest = std::max(tallest, band.h[c]);
        }
        // the bands must cover the component's plane exactly, or a row would
        // land in the wrong band
        if(total != img->comps[c].h)
        {
          mercury_unwarp_loom(plan);
          MFP_BAIL("tile rows do not cover the component plane");
        }
        auto comp = scratch->comps + c;
        comp->data_type = outType;
        // a non-tile-aligned YTOsiz can make an interior row the tallest
        comp->h = tallest;
        if(!GrkImage::allocData(comp))
        {
          mercury_unwarp_loom(plan);
          MFP_BAIL("scratch band buffer alloc failed");
        }
      }
      TileRowBandCtx ctx;
      ctx.cb = cs.ioBandCallback_;
      ctx.cbUserData = cs.ioBandUserData_;
      ctx.scratch = scratch.get();
      ctx.bands = std::move(bands);
      ctx.filled.assign(scratch->numcomps, 0);
      for(uint16_t c = 0; c < scratch->numcomps; c++)
      {
        ctx.planes.push_back(scratch->comps[c].data);
        ctx.strides.push_back(scratch->comps[c].stride);
      }
      int32_t rc;
      if(uniformSubsampling)
        rc = is16 ? mercury_weave_i16(plan, mercury_grok_t1_decode, tileRowBandSink<int16_t>, &ctx,
                                      mercuryThreads)
                  : mercury_weave(plan, mercury_grok_t1_decode, tileRowBandSink<int32_t>, &ctx,
                                  mercuryThreads);
      else
        rc = is16 ? mercury_weave_comps_i16(plan, mercury_grok_t1_decode,
                                            tileRowBandCompSink<int16_t>, &ctx, mercuryThreads)
                  : mercury_weave_comps(plan, mercury_grok_t1_decode, tileRowBandCompSink<int32_t>,
                                        &ctx, mercuryThreads);
      // trailing bands a decode window emptied carry no rows to trigger them
      if(rc == MERCURY_OK && !ctx.cbFailed)
        flushCompleteBands(&ctx);
      if(rc != MERCURY_OK || ctx.cbFailed || ctx.current != ctx.bands.size())
      {
        if(ctx.bandsFlushed == 0 && !ctx.cbFailed)
          MFP_BAIL("decode failed before first band; falling back");
        grklog.error("mercury fast path: streaming decode failed (rc=%d) after %u bands written",
                     rc, ctx.bandsFlushed);
        cs.success_ = false;
        return true;
      }
      grklog.info("mercury fast path: streamed %ux%u x%u in %u tile-row bands", info.width,
                  info.height, info.num_comps, (uint32_t)ctx.bands.size());
      cs.success_ = true;
      return true;
    }
    uint32_t bandRows =
        scratch->rows_per_strip ? std::min(scratch->rows_per_strip, info.height) : info.height;
    for(uint16_t c = 0; c < scratch->numcomps; c++)
    {
      auto comp = scratch->comps + c;
      comp->data_type = outType;
      comp->h = bandRows;
      // allocCompositeData no-ops on single-tile images; allocate directly
      if(!GrkImage::allocData(comp))
      {
        mercury_unwarp_loom(plan);
        MFP_BAIL("scratch band buffer alloc failed");
      }
    }
    BandCtx ctx;
    ctx.cb = cs.ioBandCallback_;
    ctx.cbUserData = cs.ioBandUserData_;
    ctx.scratch = scratch.get();
    ctx.bandRows = bandRows;
    ctx.height = info.height;
    for(uint16_t c = 0; c < scratch->numcomps; c++)
    {
      ctx.planes.push_back(scratch->comps[c].data);
      ctx.strides.push_back(scratch->comps[c].stride);
    }
    int32_t rc =
        is16 ? mercury_weave_i16(plan, mercury_grok_t1_decode, bandSink<int16_t>, &ctx,
                                 mercuryThreads)
             : mercury_weave(plan, mercury_grok_t1_decode, bandSink<int32_t>, &ctx, mercuryThreads);
    if(rc != MERCURY_OK || ctx.cbFailed)
    {
      if(ctx.bandsFlushed == 0 && !ctx.cbFailed)
        MFP_BAIL("decode failed before first band; falling back");
      grklog.error("mercury fast path: streaming decode failed (rc=%d) after %u bands written", rc,
                   ctx.bandsFlushed);
      cs.success_ = false;
      return true;
    }
    grklog.info("mercury fast path: streamed %ux%u x%u in %u-row bands", info.width, info.height,
                info.num_comps, bandRows);
    cs.success_ = true;
    return true;
  }

  // Match grok's whole-image sample type so the API-visible comp->data_type
  // (and thus writers / grk_image consumers) is identical to the classic path.
  grk_data_type outType = mparams.int16_dwt ? GRK_INT_16 : GRK_INT_32;
  bool is16 = outType == GRK_INT_16;

  // Allocate planes (int16 or int32 per outType) and stream rows into them.
  std::vector<void*> planes(img->numcomps);
  std::vector<uint32_t> strides(img->numcomps);
  for(uint16_t c = 0; c < img->numcomps; c++)
  {
    auto comp = img->comps + c;
    comp->data_type = outType;
    if(!GrkImage::allocData(comp))
    {
      mercury_unwarp_loom(plan);
      return false;
    }
    planes[c] = comp->data;
    strides[c] = comp->stride;
  }
  RowCtx ctx{planes.data(), strides.data(), is16 ? sizeof(int16_t) : sizeof(int32_t)};
  int32_t rc;
  if(uniformSubsampling)
  {
    MercurySegmentSink segments{planeRowOpen, planeRowClose, planeRowsDone, &ctx};
    rc = mercury_weave_segments(plan, mercury_grok_t1_decode,
                                is16 ? MERCURY_ROWS_I16 : MERCURY_ROWS_I32, &segments,
                                mercuryThreads);
  }
  else
    rc = is16 ? mercury_weave_comps_i16(plan, mercury_grok_t1_decode, compRowSink<int16_t>, &ctx,
                                        mercuryThreads)
              : mercury_weave_comps(plan, mercury_grok_t1_decode, compRowSink<int32_t>, &ctx,
                                    mercuryThreads);
  // Classic runs postProcess on the composite after tile transfer
  // (postMultiTile) — precision/rescale, sycc/esycc->RGB, grey->RGB,
  // upsample, ICC. Mercury rows are the same final absolute samples the
  // composite holds at that point, so the same call applies here.
  if(rc != MERCURY_OK || !cs.postProcess(img))
  {
    if(rc != MERCURY_OK)
      grklog.warn("mercury fast path: decode failed (rc=%d) after plan accepted", rc);
    else
      grklog.warn("mercury fast path: postProcess failed, falling back to classic");
    for(uint16_t c = 0; c < img->numcomps; c++)
    {
      auto comp = img->comps + c;
      if(comp->owns_data && comp->data)
        grk_aligned_free(comp->data);
      comp->data = nullptr;
      comp->owns_data = false;
    }
    return false;
  }
  grklog.info("mercury fast path: decoded %ux%u x%u", info.width, info.height, info.num_comps);
  cs.success_ = true;
  return true;
}

} // namespace grk

#else // GRK_MERCURY_BUILD: fast path unavailable (GRK_BUILD_MERCURY=OFF)

namespace grk
{
bool mercuryFastPath(CodeStreamDecompress&)
{
  return false;
}
} // namespace grk

#endif // GRK_MERCURY_BUILD
