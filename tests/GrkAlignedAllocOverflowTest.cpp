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

#include <cstdio>

#include "util/MemManager.h"

int main()
{
  constexpr size_t alignment = grk::grk_buffer_alignment_bytes;
  constexpr size_t max_aligned_size = SIZE_MAX - (alignment - 1);
  if(grk::grk_aligned_malloc(alignment, max_aligned_size + 1))
  {
    std::fputs("aligned allocation accepted a size that overflows alignment rounding\n", stderr);
    return 1;
  }

#ifdef __linux__
  if(grk::grk_aligned_malloc(max_aligned_size))
  {
    std::fputs("aligned allocation accepted a size that overflows page rounding\n", stderr);
    return 1;
  }

  constexpr size_t page_bytes = 4096;
  constexpr size_t max_page_aligned_size = SIZE_MAX - (page_bytes - 1);
  if(grk::grk_aligned_malloc(max_page_aligned_size))
  {
    std::fputs("aligned allocation accepted a size that overflows the mapping span\n", stderr);
    return 1;
  }
#endif

  return 0;
}
