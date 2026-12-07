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

#include <mutex>

namespace grk
{

class Codec
{
public:
  explicit Codec(grk::IStream* stream)
      : compressor_(nullptr), decompressor_(nullptr), stream_(stream)
  {
    obj.wrapper = new GrkObjectWrapperImpl<Codec>(this);
  }

  ~Codec()
  {
    delete compressor_;
    delete decompressor_;
  }

  Codec(const Codec&) = delete;
  Codec& operator=(const Codec&) = delete;

  static Codec* getImpl(grk_object* codec)
  {
    return ((GrkObjectWrapperImpl<Codec>*)codec->wrapper)->getWrappee();
  }

  grk_object obj;
  ICompressor* compressor_;
  IDecompressor* decompressor_;
  std::unique_ptr<grk::IStream> stream_;

  std::mutex decompressTileMutex_;
};

} // namespace grk