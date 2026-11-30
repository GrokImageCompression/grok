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

#include <new>

#include "TFSingleton.h"
#include "TileFutureManager.h"

#include "geometry.h"
#include "ISparseCanvas.h"
#include "grk_restrict.h"
#include "CodeStreamLimits.h"
#include "TileWindow.h"
#include "Quantizer.h"
#include "Logger.h"
#include "buffer.h"
#include "GrkObjectWrapper.h"
#include "TileFutureManager.h"
#include "ImageComponentFlow.h"
#include "IStream.h"
#include "FetchCommon.h"
#include "TPFetchSeq.h"
#include "GrkImageMeta.h"
#include "GrkImage.h"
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
#include "ICoder.h"
#include "CoderPool.h"
#include "BitIO.h"

#include "TagTree.h"

#include "CodeblockCompress.h"

#include "CodeblockDecompress.h"
#include "Precinct.h"
#include "Subband.h"
#include "Resolution.h"

#include "CodecScheduler.h"
#include "TileComponentWindow.h"
#include "canvas/tile/Tile.h"
#include "mct.h"
#include "ITileProcessor.h"
#include "CoderFactory.h"
#include "DecompressScheduler.h"

namespace grk
{

DecompressScheduler::DecompressScheduler(uint16_t numcomps, uint8_t prec, CoderPool* streamPool,
                                         WaveletPoolData* waveletPoolData)
    : SchedulerStandard(numcomps), prec_(prec), blocksByTile_(TileBlocks(numcomps)),
      differentialInfo_(new DifferentialInfo[numcomps]), prePostProc_(nullptr),
      streamPool_(streamPool), waveletPoolData_(waveletPoolData)
{
  for(uint16_t compno = 0; compno < numcomps; ++compno)
    waveletReverse_.push_back(nullptr);
}
DecompressScheduler::~DecompressScheduler()
{
  for(const auto& wav : waveletReverse_)
    delete wav;

  for(uint16_t compno = 0; compno < numcomps_; ++compno)
  {
    for(auto& block : blocksByTile_[compno])
      block.release();
    blocksByTile_[compno].clear();
  }

  delete[] differentialInfo_;
  DecompressScheduler::release();
}

void DecompressScheduler::release(void)
{
  SchedulerStandard::release();
  delete prePostProc_;
  prePostProc_ = nullptr;
}

bool DecompressScheduler::scheduleT1(ITileProcessor* tileProcessor)
{
  auto tcp = tileProcessor->getTCP();
  auto mct = tileProcessor->getMCT();
  auto doPostT1 = tileProcessor->doPostT1();
  FlowComponent* mctPostProc = nullptr;
  // schedule MCT post processing
  if(doPostT1 && tileProcessor->needsMctDecompress())
    mctPostProc = genPrePostProc();
  uint32_t num_threads = (uint32_t)TFSingleton::num_threads();
  bool cacheAll =
      (tileProcessor->getTileCacheStrategy() & GRK_TILE_CACHE_ALL) == GRK_TILE_CACHE_ALL;
  bool inlineWindowDecode = doPostT1 && !tileProcessor->getTile()->comps_->isWholeTileDecoding();
  bool hasMctFlow = mctPostProc != nullptr;
  uint32_t mctCompHasBlocks = 0;

  auto scheduleMct = [&]() {
    if(!(doPostT1 && numcomps_ >= 3 && mctPostProc && mctCompHasBlocks == 3))
      return true;
    if(tcp->mct_ == 2)
      return false;
    if(tcp->tccps_->qmfbid_ == 1)
      mct->schedule_decompress_rev(mctPostProc, true);
    else
      mct->schedule_decompress_irrev(mctPostProc, true);

    return true;
  };

  auto runWindowComponents = [&](uint16_t firstComponent, uint16_t lastComponent) {
    auto& executor = TFSingleton::get();
    if(executor.this_worker_id() >= 0)
      executor.corun(static_cast<tf::Taskflow&>(*this));
    else
      executor.run(static_cast<tf::Taskflow&>(*this)).wait();

    bool success = !tileProcessor->hasError();
    for(uint16_t componentNumber = firstComponent; componentNumber <= lastComponent;
        ++componentNumber)
    {
      if(imageComponentFlow_[componentNumber] &&
         !tileProcessor->transferDecompressedComponent(componentNumber))
        success = false;
      delete imageComponentFlow_[componentNumber];
      imageComponentFlow_[componentNumber] = nullptr;
      delete waveletReverse_[componentNumber];
      waveletReverse_[componentNumber] = nullptr;
      if(!cacheAll)
      {
        for(auto& block : blocksByTile_[componentNumber])
          block.release();
        blocksByTile_[componentNumber].clear();
      }
    }
    clear();

    return success;
  };

  uint8_t resMin = std::numeric_limits<uint8_t>::max();
  uint8_t resMax = 0;
  for(uint16_t compno = 0; compno < numcomps_; ++compno)
  {
    auto tilec = tileProcessor->getTile()->comps_ + compno;
    uint8_t resBegin =
        cacheAll ? (uint8_t)tilec->currentPacketProgressionState_.numResolutionsRead() : 0;
    uint8_t resUpperBound = tilec->nextPacketProgressionState_.numResolutionsRead();

    resMin = std::min(resMin, resBegin);
    resMax = std::max(resMax, resUpperBound);
  }
  ResolutionChecker rChecker(numcomps_, tileProcessor->getTile()->comps_, cacheAll);
  uint32_t maxDimension = 0;
  for(uint16_t componentNumber = 0; componentNumber < numcomps_; ++componentNumber)
  {
    auto window = (tileProcessor->getTile()->comps_ + componentNumber)->windowUnreducedBounds();
    maxDimension = std::max({maxDimension, window.width(), window.height()});
  }

  for(uint16_t compno = 0; compno < numcomps_; ++compno)
  {
    // skip components not selected for decoding
    if(!tileProcessor->shouldDecodeComponent(compno))
      continue;

    // schedule blocks
    auto tccp = tcp->tccps_ + compno;
    // nominal code block dimensions
    uint16_t cbw = tccp->cblkw_expn_ ? (uint16_t)(1 << tccp->cblkw_expn_) : 0;
    uint16_t cbh = tccp->cblkh_expn_ ? (uint16_t)(1 << tccp->cblkh_expn_) : 0;
    auto activePool = &coderPool_;
    if(streamPool_ && streamPool_->contains(tccp->cblkw_expn_, tccp->cblkh_expn_))
      activePool = streamPool_;
    if(!cacheAll)
    {
      activePool->makeCoders(
          num_threads, tccp->cblkw_expn_, tccp->cblkh_expn_,
          [tcp, cbw, cbh, tileProcessor]() -> std::shared_ptr<t1::ICoder> {
            return std::shared_ptr<t1::ICoder>(t1::CoderFactory::makeCoder(
                tcp->isHT(), false, cbw, cbh, tileProcessor->getTileCacheStrategy()));
          });
    }
    auto tilec = tileProcessor->getTile()->comps_ + compno;
    auto wholeTileDecoding = tilec->isWholeTileDecoding();
    auto diffInfo = differentialInfo_ + compno;
    // resolutions missing from a truncated stream decode as empty bands
    uint8_t numRes = tilec->nextPacketProgressionState_.numResolutionsRead()
                         ? tilec->resolutions_to_decompress_
                         : 0;

    // 1. create blocks and store in blocksByRes
    auto& componentBlocks = blocksByTile_[compno];
    // When not caching all, clear stale blocks from previous decompress
    // to avoid accumulating entries that exceed the ImageComponentFlow's resFlows_ array.
    if(!cacheAll)
    {
      for(auto& block : componentBlocks)
        block.release();
      componentBlocks.clear();
    }
    diffInfo->layersDecompressed_ = tcp->layersToDecompress_;
    bool finalLayer = tcp->layersToDecompress_ == tcp->numLayers_;

    auto resBounds = rChecker.getResBounds(compno);
    uint8_t resno = resBounds.first;
    uint8_t resUpperBound = resBounds.second;
    ResBlocks resBlocks;
    for(; resno < resUpperBound; ++resno)
    {
      auto res = tilec->resolutions_ + resno;
      if(wholeTileDecoding)
      {
        size_t numBlocks = resBlocks.blocks_.size();
        for(uint8_t bandIndex = 0; bandIndex < res->numBands_; ++bandIndex)
          for(auto precinct : res->band[bandIndex].precincts_)
            numBlocks += precinct->getNumCblks();
        resBlocks.blocks_.reserve(numBlocks);
      }
      for(uint8_t bandIndex = 0; bandIndex < res->numBands_; ++bandIndex)
      {
        auto band = res->band + bandIndex;
        auto paddedBandWindow = tilec->getBandWindowPadded(resno, band->orientation_);
        for(auto precinct : band->precincts_)
        {
          auto scheduleBlock = [&](uint32_t cblkno) {
            auto cblk = precinct->getDecompressBlock(cblkno);
            resBlocks.blocks_.emplace_back(cacheAll);
            auto block = &resBlocks.blocks_.back();
            block->x = cblk->x0();
            block->y = cblk->y0();
            bool htBlock = tcp->isHT() && !cblk->isPart1Block();
            block->postProcessor_ =
                htBlock ? t1::DecompressBlockPostProcessor<int32_t>(
                              [tilec](int32_t* srcData, t1::DecompressBlockExec* block,
                                      uint16_t stride) {
                                tilec->postProcessBlockHT(srcData, block, stride);
                              })
                        : t1::DecompressBlockPostProcessor<int32_t>(
                              [tilec](int32_t* srcData, t1::DecompressBlockExec* block,
                                      [[maybe_unused]] uint16_t stride) {
                                tilec->postProcessBlock(srcData, block);
                              });
            block->bandIndex = bandIndex;
            block->bandNumbps = band->maxBitPlanes_;
            block->bandOrientation = band->orientation_;
            block->cblk = cblk;
            block->cblk_sty = tccp->cblkStyle_;
            block->qmfbid = tccp->qmfbid_;
            block->qShift = tilec->qShift();
            block->resno = resno;
            block->roishift = tccp->roishift_;
            // WaveletReverse97_16 uses a 2/K inverse to keep HH coefficients in int16 range
            bool gainFreeStep = tilec->is16BitDwt() && tccp->qmfbid_ == 0;
            block->stepsize =
                gainFreeStep ? band->stepsize_ / (float)(1u << band->log2Gain()) : band->stepsize_;
            block->k_msbs = (uint8_t)(band->maxBitPlanes_ - cblk->numbps());
            if(htBlock)
              block->k_msbs = (uint8_t)(block->k_msbs + cblk->htPlaceholderBitPlanes());
            block->R_b = prec_ + band->log2Gain();
          };
          if(wholeTileDecoding)
          {
            for(uint32_t cblkno = 0; cblkno < precinct->getNumCblks(); ++cblkno)
              scheduleBlock(cblkno);
          }
          else
          {
            precinct->forEachCodeBlockIn(paddedBandWindow, scheduleBlock);
          }
        }
      }
      // combine first two resolutions together into single resBlock
      if(componentBlocks.size() == 1 && resno == 1 && !resBlocks.blocks_.empty())
      {
        resBlocks.combine(componentBlocks[0]);
        componentBlocks[0] = std::move(resBlocks);
        resBlocks.clear();
        continue;
      }
      // combine first two resolutions together into single resBlock
      if(resno == 0 && resUpperBound > 1)
      {
        continue;
      }
      else if(!resBlocks.blocks_.empty())
      {
        componentBlocks.push_back(std::move(resBlocks));
        resBlocks.clear();
      }
    }
    if(componentBlocks.empty())
    {
      grklog.warn("No code blocks for component %d", compno);
    }
    else
    {
      // a truncated stream can declare hundreds of components with no code blocks
      if(!wholeTileDecoding)
      {
        try
        {
          tilec->allocRegionWindow(numRes);
        }
        catch([[maybe_unused]] const std::runtime_error& ex)
        {
          for(auto& block : componentBlocks)
            block.release();
          componentBlocks.clear();
          continue;
        }
        catch([[maybe_unused]] const std::bad_alloc& baex)
        {
          return false;
        }
      }
      if(!tilec->allocWindow())
      {
        grklog.error("Not enough memory for tile data");
        return false;
      }
      // 2. prepare for decompression
      if(compno < 3)
        mctCompHasBlocks++;
      if(imageComponentFlow_[compno])
        delete imageComponentFlow_[compno];
      imageComponentFlow_[compno] = new ImageComponentFlow(numRes);
      if(!tileProcessor->getTile()->comps_->isWholeTileDecoding())
        imageComponentFlow_[compno]->setRegionDecompression();

      // 3. decompress
      resno = 0;
    }
    const size_t samplesPerTask = 64 * 64;
    const size_t blocksPerTask =
        cbw && cbh ? std::max<size_t>(1, samplesPerTask / ((size_t)cbw * cbh)) : 1;
    for(auto& rblocks : componentBlocks)
    {
      Resflow* resFlow = imageComponentFlow_[compno]->resFlows_ + resno;
      auto& blocks = rblocks.blocks_;
      for(size_t first = 0; first < blocks.size(); first += blocksPerTask)
      {
        const size_t last = std::min(blocks.size(), first + blocksPerTask);
        auto batchFunc = [activePool, tileProcessor, &blocks, first, last, tccp, cbw, cbh, cacheAll,
                          finalLayer] {
          std::shared_ptr<t1::ICoder> pooled;
          if(!cacheAll)
            pooled = activePool->getCoder((size_t)TFSingleton::get().this_worker_id(),
                                          tccp->cblkw_expn_, tccp->cblkh_expn_);
          for(size_t i = first; i < last; i++)
          {
            auto& block = blocks[i];
            block.finalLayer_ = finalLayer;
            try
            {
              std::unique_ptr<t1::ICoder> newCoder;
              auto coder = pooled.get();
              if(block.needsCachedCoder())
              {
                newCoder.reset(t1::CoderFactory::makeCoder(tileProcessor->getTCP()->isHT(), false,
                                                           cbw, cbh,
                                                           tileProcessor->getTileCacheStrategy()));
                coder = newCoder.get();
              }
              block.open(coder);
              newCoder.release();
            }
            catch(const std::bad_alloc&)
            {
              tileProcessor->setError();
              grklog.error("Out of memory decoding code block");
              return;
            }
            catch(const std::runtime_error& rerr)
            {
              grklog.error(rerr.what());
            }
          }
        };
        resFlow->blocks_->nextTask().work(batchFunc);
      }
      resno++;
    }
    tilec->currentPacketProgressionState_ = tilec->nextPacketProgressionState_;

    auto imageFlow = getImageComponentFlow(compno);
    if(imageFlow)
    {
      // compose blocks and wavelet
      imageFlow->addTo(*this);
      // generate dependency graph
      graph(compno);
    }
    // MCT components clamp after the inverse colour transform, never in the wavelet.
    // a Part 2 level may end without a vertical pass. the float 9/7 canvas holds float
    // bits the fused shift would corrupt, so that one stays standalone.
    bool isMctComp = tileProcessor->needsMctDecompress(compno) && tcp->mct_ == 1;
    bool partialCanFuse = tccp->qmfbid_ == 1 || tilec->is16BitDwt();
    bool fuseDcShift = numRes > 1 && !tccp->usesPart2Transform() && !isMctComp &&
                       (tileProcessor->getTCP()->wholeTileDecompress_ || partialCanFuse);
    if(numRes > 0)
    {
      if(waveletReverse_[compno])
        delete waveletReverse_[compno];

      // scratch is sized off the decoded region (the tile-component window,
      // i.e. the tile intersected with any decode window), not the nominal
      // tile grid: a codestream can declare a tile far larger than the image
      // (XTsiz/YTsiz), and a decode window can ask for a small region of a
      // huge image, either of which would otherwise drive a giant scratch.
      // the pool is shared across the tile's components and grows in place,
      // so every component must pass the SAME maxDim or a reallocation would
      // race a concurrent component's decode: take the max over all of them.
      // compute DC shift for the wavelet to fuse
      DcShiftParam dcShift;
      if(fuseDcShift)
      {
        auto img_comp = tileProcessor->getHeaderImage()->comps + compno;
        dcShift.shift = tccp->dcLevelShift_;
        if(img_comp->sgnd)
        {
          dcShift.min = -(1 << (img_comp->prec - 1));
          dcShift.max = (1 << (img_comp->prec - 1)) - 1;
        }
        else
        {
          dcShift.min = 0;
          dcShift.max = (1 << img_comp->prec) - 1;
        }
        // a zero shift still needs the clamp, the standalone pass below is
        // skipped whenever the wavelet is trusted with it
        dcShift.enabled = true;
      }

      const TransformKernel* kernel = nullptr;
      if(tccp->atkIndex_)
        kernel = &tcp->cp_->transformKernels_.at(tccp->atkIndex_);
      waveletReverse_[compno] = new WaveletReverse(
          tileProcessor->getScheduler(), tilec, compno, tilec->windowUnreducedBounds(), numRes,
          (tcp->tccps_ + compno)->qmfbid_, maxDimension,
          tileProcessor->getTCP()->wholeTileDecompress_, waveletPoolData_, dcShift, tccp, kernel);

      if(!waveletReverse_[compno]->decompress())
        return false;
    }

    // post processing
    auto imageComponentFlow = getImageComponentFlow(compno);
    if(imageComponentFlow)
    {
      if(mctPostProc && compno < 3)
      {
        // link to MCT
        imageComponentFlow->getFinalFlowT1()->precede(*mctPostProc);
      }
      else if(doPostT1)
      {
        // use with either custom MCT, or no MCT
        if(!tileProcessor->needsMctDecompress(compno) || tcp->mct_ == 2)
        {
          // standalone DC shift when wavelet didn't fuse it
          if(!fuseDcShift)
          {
            auto dcPostProc = imageComponentFlow->getPrePostProc(*this);
            imageComponentFlow->getFinalFlowT1()->precede(*dcPostProc);
            if((tcp->tccps_ + compno)->qmfbid_ == 1)
              mct->schedule_decompress_dc_shift_rev(dcPostProc, compno);
            else
              mct->schedule_decompress_dc_shift_irrev(dcPostProc, compno);
          }
        }
      }
    }

    if(inlineWindowDecode && (!hasMctFlow || compno >= 2))
    {
      bool completesMctGroup = hasMctFlow && mctPostProc;
      if(completesMctGroup && !scheduleMct())
        return false;
      uint16_t firstComponent = completesMctGroup ? 0 : compno;
      if(!runWindowComponents(firstComponent, compno))
        return false;
      if(completesMctGroup)
      {
        delete prePostProc_;
        prePostProc_ = nullptr;
        mctPostProc = nullptr;
      }
    }
  }

  if(!inlineWindowDecode && !scheduleMct())
    return false;

  return true;
}

FlowComponent* DecompressScheduler::genPrePostProc(void)
{
  delete prePostProc_;
  prePostProc_ = new FlowComponent();
  prePostProc_->addTo(*this);

  return prePostProc_;
}

} // namespace grk
