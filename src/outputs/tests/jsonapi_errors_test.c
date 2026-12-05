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

// Checks the pure helpers of the JSON API's error replies with no daemon and no
// framework. "make check" builds and runs it.
//
// Exits 0 when every case passes, 1 otherwise.

#include <stdio.h>
#include <string.h>

#include "../../httpd_jsonapi_errors.h"

static int cases_run;
static int cases_failed;

static void
check(const char *what, int ok)
{
  cases_run++;
  if (!ok)
    {
      cases_failed++;
      printf("FAIL %s\n", what);
    }
}

static void
check_str(const char *what, const char *got, const char *want)
{
  cases_run++;
  if (strcmp(got, want) != 0)
    {
      cases_failed++;
      printf("FAIL %s: got '%s', want '%s'\n", what, got, want);
    }
}

int
main(void)
{
  check("NULL is not json", !content_type_is_json(NULL));
  check("empty is not json", !content_type_is_json(""));
  check("application/json", content_type_is_json("application/json"));
  check("with a charset", content_type_is_json("application/json; charset=utf-8"));
  check("any case", content_type_is_json("Application/JSON"));
  check("a longer subtype is not json", !content_type_is_json("application/jsonx"));
  check("text/plain", !content_type_is_json("text/plain"));
  check("trailing tab", content_type_is_json("application/json\t"));
  check("trailing semicolon", content_type_is_json("application/json;"));

  check_str("400 name", jsonapi_generic_error_name(400), "bad_request");
  check_str("401 name", jsonapi_generic_error_name(401), "unauthorized");
  check_str("403 name", jsonapi_generic_error_name(403), "forbidden");
  check_str("404 name", jsonapi_generic_error_name(404), "not_found");
  check_str("409 name", jsonapi_generic_error_name(409), "conflict");
  check_str("415 name", jsonapi_generic_error_name(415), "unsupported_media_type");
  check_str("500 name", jsonapi_generic_error_name(500), "internal");
  check_str("503 name", jsonapi_generic_error_name(503), "unavailable");
  check_str("418 name", jsonapi_generic_error_name(418), "internal");

  check_str("400 reason", jsonapi_reason(400), "Bad Request");
  check_str("401 reason", jsonapi_reason(401), "Unauthorized");
  check_str("403 reason", jsonapi_reason(403), "Forbidden");
  check_str("404 reason", jsonapi_reason(404), "Not Found");
  check_str("409 reason", jsonapi_reason(409), "Conflict");
  check_str("415 reason", jsonapi_reason(415), "Unsupported Media Type");
  check_str("500 reason", jsonapi_reason(500), "Internal Server Error");
  check_str("503 reason", jsonapi_reason(503), "Service Unavailable");
  check_str("418 reason", jsonapi_reason(418), "Internal Server Error");

  printf("%d cases, %d failed\n", cases_run, cases_failed);
  return cases_failed ? 1 : 0;
}
