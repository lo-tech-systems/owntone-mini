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

#ifndef __AIRPLAY_LIMITS_H__
#define __AIRPLAY_LIMITS_H__

#include <stdint.h>
#include <stddef.h>

#include "airplay_common.h"

// How much of a buffered stream the sender may hold. Every buffered frame has
// a fixed play time one lead ahead of when it was written, so audio held for
// longer than that arrives late and is discarded by the receiver. The kernel
// is allowed about a quarter of a second of unsent audio, so the rest of a
// backlog sits in the daemon's own queue where its age is measured, and the
// queue is failed at two leads: a receiver that far behind is not draining.
// Rates are the format's PCM rate, an upper bound a compressed stream never
// reaches, so both limits err on the generous side.

#define AIRPLAY_NOTSENT_MS          250
#define AIRPLAY_NOTSENT_FLOOR       (16 * 1024)
#define AIRPLAY_BACKLOG_CAP_FLOOR   (256 * 1024)

static inline unsigned
airplay_format_bytes_per_ms(uint32_t format_id)
{
  switch (format_id)
    {
      case AIRPLAY_FORMAT_ID_ALAC48K_24_STEREO: return 288;   // 48000 x 2 x 3 bytes per second
      case AIRPLAY_FORMAT_ID_AAC_51:            return 96;
      default:                                  return 48;    // AAC-LC stereo, formats 22 and 23
    }
}

static inline int
airplay_notsent_lowat(unsigned bytes_per_ms)
{
  unsigned v = bytes_per_ms * AIRPLAY_NOTSENT_MS;

  return (int)(v > AIRPLAY_NOTSENT_FLOOR ? v : AIRPLAY_NOTSENT_FLOOR);
}

static inline size_t
airplay_backlog_cap_bytes(uint32_t lead_ms, unsigned bytes_per_ms)
{
  size_t v = 2 * (size_t)lead_ms * bytes_per_ms;

  return v > AIRPLAY_BACKLOG_CAP_FLOOR ? v : AIRPLAY_BACKLOG_CAP_FLOOR;
}

#endif /* !__AIRPLAY_LIMITS_H__ */
