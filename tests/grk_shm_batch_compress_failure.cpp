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

int main(int argc, char** argv)
{
  if(argc < 2)
  {
    fprintf(stderr, "Usage: %s <path-to-grk_compress>\n", argv[0]);
    return 1;
  }
  setMessengerLogger(new MessengerLogger("[SHM-Client] "));

  const uint32_t numFrames = 4;
  // grok encodes at most 16 bits, so every frame fails
  const std::string failingImage = "GRK_MSGR_BATCH_IMAGE,64,64,64,3,40";

  std::mutex returnedMutex;
  std::condition_variable returnedCondition;
  uint32_t framesReturned = 0;
  uint32_t framesWithData = 0;
  Messenger* messenger = nullptr;

  auto processor = [&](const std::string& message) {
    Msg msg(message);
    if(msg.next() != GRK_MSGR_BATCH_SUBMIT_COMPRESSED)
      return;
    msg.nextUint();
    auto compressedFrameId = msg.nextUint();
    auto compressedLength = msg.nextUint();
    messenger->send(GRK_MSGR_BATCH_PROCESSSED_COMPRESSED, compressedFrameId);
    std::lock_guard<std::mutex> lock(returnedMutex);
    ++framesReturned;
    if(compressedLength)
      ++framesWithData;
    returnedCondition.notify_one();
  };

  MessengerInit init(true, clientToGrokMessageBuf, clientSentSynch, grokReceiveReadySynch,
                     grokToClientMessageBuf, grokSentSynch, clientReceiveReadySynch, processor,
                     std::thread::hardware_concurrency());
  messenger = new Messenger(init);
  if(!messenger->launch(std::string(argv[1]) + " -G -2 -y " + failingImage + " -O j2k", "") ||
     !messenger->waitForClientInit())
  {
    fprintf(stderr, "FAIL: grk_compress did not start\n");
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
    messenger->send(GRK_MSGR_BATCH_SUBMIT_UNCOMPRESSED, i, source.frameId_);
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
