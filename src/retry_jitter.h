/*
 * Copyright (C) 2026 James Pearce
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#ifndef __RETRY_JITTER_H__
#define __RETRY_JITTER_H__

#include <stdint.h>

// A deterministic jitter for retry gaps: the same seed and count always give
// the same value, so tests are exact. splitmix64's finaliser over seed and n
static inline uint64_t
retry_jitter_mix(uint64_t x)
{
  x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27; x *= 0x94d049bb133111ebULL;
  x ^= x >> 31;
  return x;
}

// 0..2500: hundredths of a percent, so 0..25 %
static inline uint32_t
retry_jitter_permyriad(uint64_t seed, unsigned n)
{
  return (uint32_t)(retry_jitter_mix(seed ^ ((uint64_t)n * 0x9e3779b97f4a7c15ULL)) % 2501);
}

static inline uint64_t
retry_jitter_ms(uint64_t gap_ms, uint64_t seed, unsigned n)
{
  return gap_ms * retry_jitter_permyriad(seed, n) / 10000;
}

#endif /* !__RETRY_JITTER_H__ */
