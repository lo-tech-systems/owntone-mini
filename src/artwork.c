/*
 * artwork.c — compatibility shim for owntone-minimal
 *
 * Implements artwork_get_by_queue_item_id() without the SQLite artwork cache.
 * The pipe input (src/inputs/pipe.c) holds the current track's picture
 * entirely in RAM and marks it with INPUT_PIPE_ARTWORK_URL; that is the only
 * artwork there is, and it is served straight from memory via
 * pipe_metadata_artwork_get() -- there is no file, so there is nothing here
 * that can go stale or disappear mid-read. An artwork_url that names anything
 * else is not served.
 *
 * Minimal replacement for the OwnTone module of the same name, written for
 * owntone-mini.
 *
 * Copyright (C) 2026 James Pearce
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#include <stdint.h>
#include <string.h>

#include <event2/buffer.h>

#include "artwork.h"
#include "input.h"  /* pipe_metadata_artwork_get, INPUT_PIPE_ARTWORK_URL */
#include "db.h"     /* db_queue_fetch_byitemid, free_queue_item */
#include "logger.h"

int
artwork_get_by_queue_item_id(struct evbuffer *evbuf, int item_id,
                             int max_w, int max_h, int format)
{
  struct db_queue_item *qi;
  const char *url;
  int fmt;

  (void)max_w;
  (void)max_h;
  (void)format;

  qi = db_queue_fetch_byitemid((uint32_t)item_id);
  if (!qi)
    {
      DPRINTF(E_DBG, L_MISC, "artwork: queue item %d not found\n", item_id);
      return -1;
    }

  url = qi->artwork_url;
  if (!url)
    {
      free_queue_item(qi, 0);
      return -1;
    }

  if (strcmp(url, INPUT_PIPE_ARTWORK_URL) != 0)
    {
      DPRINTF(E_DBG, L_MISC, "artwork: not serving artwork_url '%s'\n", url);
      free_queue_item(qi, 0);
      return -1;
    }

  fmt = pipe_metadata_artwork_get(evbuf);
  free_queue_item(qi, 0);
  return fmt;
}
