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

#include <bit>

#define BYPASS_CT_INIT 0xFF

/**
 * @brief Outputs a byte, doing bit-stuffing if necessary
 *
 * After a 0xff byte, the next byte must be smaller than 0x90
 * @param mqc @ref mqcoder
 *
 */
#define mqc_byteout(mqc)                            \
  {                                                 \
    assert((mqc)->bp >= ((mqc)->start - 1));        \
    if(*(mqc)->bp == 0xff)                          \
    {                                               \
      (mqc)->bp++;                                  \
      *(mqc)->bp = (uint8_t)(((mqc)->c) >> 20);     \
      (mqc)->c &= 0xfffff;                          \
      (mqc)->ct = 7;                                \
    }                                               \
    else                                            \
    {                                               \
      if(((mqc)->c & 0x8000000) == 0)               \
      {                                             \
        (mqc)->bp++;                                \
        *(mqc)->bp = (uint8_t)(((mqc)->c) >> 19);   \
        (mqc)->c &= 0x7ffff;                        \
        (mqc)->ct = 8;                              \
      }                                             \
      else                                          \
      {                                             \
        (*(mqc)->bp)++;                             \
        if(*(mqc)->bp == 0xff)                      \
        {                                           \
          (mqc)->c &= 0x7ffffff;                    \
          (mqc)->bp++;                              \
          *(mqc)->bp = (uint8_t)(((mqc)->c) >> 20); \
          (mqc)->c &= 0xfffff;                      \
          (mqc)->ct = 7;                            \
        }                                           \
        else                                        \
        {                                           \
          (mqc)->bp++;                              \
          *(mqc)->bp = (uint8_t)(((mqc)->c) >> 19); \
          (mqc)->c &= 0x7ffff;                      \
          (mqc)->ct = 8;                            \
        }                                           \
      }                                             \
    }                                               \
  }

/*
 * @brief Renormalize mqc->a and mqc->c while compressing, so that
 * mqc->a stays between 0x8000 and 0x10000
 *
 * @param mqc @ref mqcoder
 * @param a_ value of mqc->a
 * @param c_ value of mqc->c
 * @param ct value of mqc->ct
 */
#define mqc_renorme_macro(mqc, a_, c_, ct_) \
  {                                         \
    do                                      \
    {                                       \
      a_ <<= 1;                             \
      c_ <<= 1;                             \
      ct_--;                                \
      if(ct_ == 0)                          \
      {                                     \
        mqc->c = c_;                        \
        mqc_byteout(mqc);                   \
        c_ = mqc->c;                        \
        ct_ = mqc->ct;                      \
      }                                     \
    } while((a_ & 0x8000) == 0);            \
  }

#define mqc_codemps_macro(mqc, curctx, a, c, ct) \
  do                                             \
  {                                              \
    uint32_t state = *(curctx);                  \
    uint32_t qeval = mqc_qeval(state);           \
    a -= qeval;                                  \
    if((a & 0x8000) == 0)                        \
    {                                            \
      if(a < qeval)                              \
        a = qeval;                               \
      else                                       \
        c += qeval;                              \
      *curctx = mqc_next(state, 0);              \
      mqc_renorme_macro(mqc, a, c, ct);          \
    }                                            \
    else                                         \
    {                                            \
      c += qeval;                                \
    }                                            \
  } while(0)

#define mqc_codelps_macro(mqc, curctx, a, c, ct) \
  do                                             \
  {                                              \
    uint32_t state = *(curctx);                  \
    uint32_t qeval = mqc_qeval(state);           \
    a -= qeval;                                  \
    if(a < qeval)                                \
      c += qeval;                                \
    else                                         \
      a = qeval;                                 \
    *curctx = mqc_next(state, 1);                \
    mqc_renorme_macro(mqc, a, c, ct);            \
  } while(0)

#ifdef PLUGIN_DEBUG_ENCODE
#define mqc_encode_macro(mqc, curctx, a, c, ct, d)                                           \
  {                                                                                          \
    (mqc)->debug_mqc.context_number = ctxno;                                                 \
    nextCXD(&(mqc)->debug_mqc, d);                                                           \
    if(mqc_mps(*curctx) == (d))                                                              \
      mqc_codemps_macro(mqc, curctx, a, c, ct) else mqc_codelps_macro(mqc, curctx, a, c, ct) \
  }
#else
#define mqc_encode_macro(mqc, curctx, a, c, ct, d)                                    \
  {                                                                                   \
    uint32_t state = *(curctx);                                                       \
    uint32_t qeval = mqc_qeval(state);                                                \
    uint32_t lps = (uint32_t)(mqc_mps(state) != (d));                                 \
    a -= qeval;                                                                       \
    uint32_t aBelowQeval = a < qeval;                                                 \
    uint32_t addQevalMask = 0U - (aBelowQeval ^ lps ^ 1U);                            \
    c += qeval & addQevalMask;                                                        \
    a = (a & addQevalMask) | (qeval & ~addQevalMask);                                 \
    uint32_t renormMask = 0U - (uint32_t)(a < 0x8000);                                \
    *curctx = (mqc_next(state, lps) & renormMask) | (state & ~renormMask);            \
    /* a is at least 1 here, and at least 0x8000 when no renormalization is needed */ \
    uint32_t shift = (uint32_t)std::countl_zero(a) - 16;                              \
    if(shift < ct)                                                                    \
    {                                                                                 \
      a <<= shift;                                                                    \
      c <<= shift;                                                                    \
      ct = (uint8_t)(ct - shift);                                                     \
    }                                                                                 \
    else                                                                              \
    {                                                                                 \
      mqc_renorme_macro(mqc, a, c, ct);                                               \
    }                                                                                 \
  }
#endif
#ifdef PLUGIN_DEBUG_ENCODE
#define mqc_encode_branching_macro mqc_encode_macro
#else
#define mqc_encode_branching_macro(mqc, curctx, a, c, ct, d) \
  {                                                          \
    if(mqc_mps(*curctx) == (d))                              \
      mqc_codemps_macro(mqc, curctx, a, c, ct);              \
    else                                                     \
      mqc_codelps_macro(mqc, curctx, a, c, ct);              \
  }
#endif
#define mqc_bypass_enc_macro(mqc, c, ct, d)                                 \
  {                                                                         \
    if(ct == BYPASS_CT_INIT)                                                \
      ct = 8;                                                               \
    ct--;                                                                   \
    c = c + ((d) << ct);                                                    \
    if(ct == 0)                                                             \
    {                                                                       \
      *mqc->bp = (uint8_t)c;                                                \
      ct = 8;                                                               \
      /* If the previous byte was 0xff, make sure that the next msb is 0 */ \
      if(*mqc->bp == 0xff)                                                  \
        ct = 7;                                                             \
      mqc->bp++;                                                            \
      c = 0;                                                                \
    }                                                                       \
  }
