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

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#include <string.h>
#include <strings.h>

#include "httpd_jsonapi_errors.h"

bool
content_type_is_json(const char *content_type)
{
  static const char json[] = "application/json";
  size_t len = sizeof(json) - 1;
  char next;

  if (!content_type || strncasecmp(content_type, json, len) != 0)
    return false;

  next = content_type[len];
  return (next == '\0' || next == ';' || next == ' ' || next == '\t');
}

const char *
jsonapi_generic_error_name(int status)
{
  switch (status)
    {
      case 400: return "bad_request";
      case 401: return "unauthorized";
      case 403: return "forbidden";
      case 404: return "not_found";
      case 409: return "conflict";
      case 415: return "unsupported_media_type";
      case 503: return "unavailable";
      default:  return "internal";
    }
}

const char *
jsonapi_reason(int status)
{
  switch (status)
    {
      case 200: return "OK";
      case 204: return "No Content";
      case 400: return "Bad Request";
      case 401: return "Unauthorized";
      case 403: return "Forbidden";
      case 404: return "Not Found";
      case 409: return "Conflict";
      case 415: return "Unsupported Media Type";
      case 503: return "Service Unavailable";
      default:  return "Internal Server Error";
    }
}
