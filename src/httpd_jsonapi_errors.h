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

#ifndef __HTTPD_JSONAPI_ERRORS_H__
#define __HTTPD_JSONAPI_ERRORS_H__

#include <stdbool.h>

// Pure helpers for the JSON API's error replies, with no libevent in them so
// that a test can link them alone.

// True when a Content-Type header value names application/json, with or
// without parameters ("application/json; charset=utf-8"). NULL is false.
bool
content_type_is_json(const char *content_type);

// The error name an empty reply of this status gets: "bad_request",
// "unauthorized", "forbidden", "not_found", "conflict",
// "unsupported_media_type", "unavailable", and "internal" for anything else.
const char *
jsonapi_generic_error_name(int status);

// The reason phrase of a status the JSON API sends ("Internal Server Error"
// for anything it does not know).
const char *
jsonapi_reason(int status);

#endif /* !__HTTPD_JSONAPI_ERRORS_H__ */
