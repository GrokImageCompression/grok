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

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

#include "Messenger.h"

using namespace grk_plugin;
using namespace std::chrono_literals;

struct FailingBatch
{
  std::string arguments;
  std::string submitTag;
  std::string returnTag;
  std::string releaseTag;
};

// grok encodes at most 16 bits, so every 40 bit frame fails
static const FailingBatch failingCompress = {
    " -G -2 -y GRK_MSGR_BATCH_IMAGE,64,64,64,3,40 -O j2k", GRK_MSGR_BATCH_SUBMIT_UNCOMPRESSED,
    GRK_MSGR_BATCH_SUBMIT_COMPRESSED, GRK_MSGR_BATCH_PROCESSSED_COMPRESSED};
static const FailingBatch failingDecompress = {
    " -G -2 -y GRK_MSGR_BATCH_IMAGE,64,64,64,3,12", GRK_MSGR_BATCH_SUBMIT_COMPRESSED,
    GRK_MSGR_BATCH_SUBMIT_UNCOMPRESSED, GRK_MSGR_BATCH_PROCESSED_UNCOMPRESSED};

int main(int argc, char** argv)
{
  if(argc < 3)
  {
    fprintf(stderr, "Usage: %s compress|decompress <path-to-grk_compress-or-grk_decompress>\n",
            argv[0]);
    return 1;
  }
  const auto& batch = std::string(argv[1]) == "compress" ? failingCompress : failingDecompress;
  setMessengerLogger(new MessengerLogger("[SHM-Client] "));

  const uint32_t numFrames = 4;
  const uint32_t truncatedCodestreamLength = 8;

  std::mutex returnedMutex;
  std::condition_variable returnedCondition;
  uint32_t framesReturned = 0;
  uint32_t framesWithData = 0;
  Messenger* messenger = nullptr;

  auto processor = [&](const std::string& message) {
    Msg msg(message);
    if(msg.next() != batch.returnTag)
      return;
    msg.nextUint();
    auto returnedFrameId = msg.nextUint();
    auto returnedLength = msg.nextUint();
    messenger->send(batch.releaseTag, returnedFrameId);
    std::lock_guard<std::mutex> lock(returnedMutex);
    ++framesReturned;
    if(returnedLength)
      ++framesWithData;
    returnedCondition.notify_one();
  };

  MessengerInit init(true, clientToGrokMessageBuf, clientSentSynch, grokReceiveReadySynch,
                     grokToClientMessageBuf, grokSentSynch, clientReceiveReadySynch, processor,
                     std::thread::hardware_concurrency());
  messenger = new Messenger(init);
  if(!messenger->launch(argv[2] + batch.arguments, "") || !messenger->waitForClientInit())
  {
    fprintf(stderr, "FAIL: %s did not start\n", argv[2]);
    delete messenger;
    return 1;
  }

  for(uint32_t i = 0; i < numFrames; ++i)
  {
    BufferSrc source;
    if(!messenger->availableBuffers_.waitAndPop(source))
    {
      fprintf(stderr, "FAIL: no buffer for frame %u\n", i);
      delete messenger;
      return 1;
    }
    // the compress server ignores the length
    messenger->send(batch.submitTag, i, source.frameId_, truncatedCodestreamLength);
  }

  bool allReturned = false;
  {
    std::unique_lock<std::mutex> lock(returnedMutex);
    allReturned =
        returnedCondition.wait_for(lock, 20s, [&] { return framesReturned == numFrames; });
  }
  if(allReturned)
    messenger->send(GRK_MSGR_BATCH_FLUSH, numFrames);
  messenger->send(GRK_MSGR_BATCH_SHUTDOWN);
  int exitCode = messenger->async_result_.get();
  delete messenger;

  if(!allReturned || framesWithData || exitCode)
  {
    fprintf(stderr, "FAIL: %u of %u frames returned, %u with data, exit code %d\n", framesReturned,
            numFrames, framesWithData, exitCode);
    return 1;
  }

  return 0;
}
