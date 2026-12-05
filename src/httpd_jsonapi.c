/*
 * Copyright (C) 2017 Christian Meffert <christian.meffert@googlemail.com>
 *
 * Adapted from httpd_adm.c:
 * Copyright (C) 2015 Stuart NAIFEH <stu@naifeh.org>
 *
 * Adapted from httpd_daap.c and httpd.c:
 * Copyright (C) 2009-2011 Julien BLACHE <jb@jblache.org>
 * Copyright (C) 2010 Kai Elwert <elwertk@googlemail.com>
 *
 * Adapted from mt-daapd:
 * Copyright (C) 2003-2007 Ron Pedde <ron@pedde.com>
 *
 * Modified for owntone-mini. Modifications Copyright (C) 2026 James Pearce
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

#include <unistd.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <event2/buffer.h>

#include "httpd_internal.h"
#include "owntone_config.h"
#include "queue.h"
#include "logger.h"
#include "misc.h"
#include "misc_json.h"
#include "player.h"
#include "evchan.h"
#include "upnp_follow.h"
#include "outputs.h"
#include "input.h"
#include "httpd_jsonapi_errors.h"

// How long an API request waits for the player thread to take up a command
#define JSONAPI_PLAYER_TIMEOUT_MS 5000



static inline void
safe_json_add_string(json_object *obj, const char *key, const char *value)
{
  if (value)
    json_object_object_add(obj, key, json_object_new_string(value));
}

static inline void
safe_json_add_string_from_int64(json_object *obj, const char *key, int64_t value)
{
  char tmp[100];
  int ret;

  if (value > 0)
    {
      ret = snprintf(tmp, sizeof(tmp), "%" PRIi64, value);
      if (ret < sizeof(tmp))
	json_object_object_add(obj, key, json_object_new_string(tmp));
    }
}

static inline void
safe_json_add_int_from_string(json_object *obj, const char *key, const char *value)
{
  int intval;
  int ret;

  if (!value)
    return;

  ret = safe_atoi32(value, &intval);
  if (ret == 0)
    json_object_object_add(obj, key, json_object_new_int(intval));
}

static inline void
safe_json_add_time_from_string(json_object *obj, const char *key, const char *value)
{
  uint32_t tmp;
  time_t timestamp;
  struct tm tm;
  char result[32];

  if (!value)
    return;

  if (safe_atou32(value, &tmp) != 0)
    {
      DPRINTF(E_LOG, L_WEB, "Error converting timestamp to uint32_t: %s\n", value);
      return;
    }

  if (!tmp)
    return;

  timestamp = tmp;
  if (gmtime_r(&timestamp, &tm) == NULL)
    {
      DPRINTF(E_LOG, L_WEB, "Error converting timestamp to gmtime: %s\n", value);
      return;
    }

  strftime(result, sizeof(result), "%FT%TZ", &tm);

  json_object_object_add(obj, key, json_object_new_string(result));
}

static inline void
safe_json_add_date_from_string(json_object *obj, const char *key, const char *value)
{
  int64_t tmp;
  time_t timestamp;
  struct tm tm;
  char result[32];

  if (!value)
    return;

  if (safe_atoi64(value, &tmp) != 0)
    {
      DPRINTF(E_LOG, L_WEB, "Error converting timestamp to int64_t: %s\n", value);
      return;
    }

  if (!tmp)
    return;

  timestamp = tmp;
  if (localtime_r(&timestamp, &tm) == NULL)
    {
      DPRINTF(E_LOG, L_WEB, "Error converting timestamp to localtime: %s\n", value);
      return;
    }

  strftime(result, sizeof(result), "%F", &tm);

  json_object_object_add(obj, key, json_object_new_string(result));
}

// Writes the JSON body of an error reply: the error name, and when there is one
// the field it is about and a human sentence. Returns the status code, so a
// handler can "return jsonapi_reply_error(...)".
static int
jsonapi_reply_error_detail(struct httpd_request *hreq, int status_code, const char *name, const char *field, const char *message)
{
  json_object *jreply;
  int ret;

  CHECK_NULL(L_WEB, jreply = json_object_new_object());
  safe_json_add_string(jreply, "error", name);
  if (field)
    safe_json_add_string(jreply, "field", field);
  if (message)
    safe_json_add_string(jreply, "message", message);

  httpd_header_add(hreq->out_headers, "Content-Type", "application/json");
  ret = evbuffer_add_printf(hreq->out_body, "%s", json_object_to_json_string_ext(jreply, JSON_C_TO_STRING_NOSLASHESCAPE));
  if (ret < 0)
    DPRINTF(E_WARN, L_WEB, "Failed to write error response body\n");

  jparse_free(jreply);
  return status_code;
}

static int
jsonapi_reply_error(struct httpd_request *hreq, int status_code, const char *name)
{
  return jsonapi_reply_error_detail(hreq, status_code, name, NULL, NULL);
}

static int
jsonapi_reply_error_field(struct httpd_request *hreq, int status_code, const char *name, const char *field)
{
  return jsonapi_reply_error_detail(hreq, status_code, name, field, NULL);
}

static int
jsonapi_reply_unknown_setting(struct httpd_request *hreq, const char *category, const char *option)
{
  char field[96];

  snprintf(field, sizeof(field), "%s/%s", category, option);
  return jsonapi_reply_error_field(hreq, HTTP_NOTFOUND, "unknown_setting", field);
}

/* ---- Flat settings table backed by owntone_config ---- */
#define SETTING_TYPE_INT  0
#define SETTING_TYPE_BOOL 1
#define SETTING_TYPE_STR  2

struct setting_entry {
  const char *category;
  const char *name;
  int         type;
  const char *config_key;
};

static const struct setting_entry settings_table[] = {
  { "misc",   "loglevel",          SETTING_TYPE_INT,  "loglevel"          },
  { "misc",   "pipe_path",         SETTING_TYPE_STR,  "pipe_path"         },
  { "misc",   "pipe_autostart",    SETTING_TYPE_BOOL, "pipe_autostart"    },
  { "misc",   "ipv6",              SETTING_TYPE_BOOL, "ipv6"              },
  { "misc",   "user_agent",        SETTING_TYPE_STR,  "user_agent"        },
  { "player", "start_buffer_ms",   SETTING_TYPE_INT,  "start_buffer_ms"   },
  { "player", "uncompressed_alac",           SETTING_TYPE_BOOL, "uncompressed_alac"           },
  { "player", "device_removal_grace_period", SETTING_TYPE_INT,  "device_removal_grace_period" },
  { "player", "buffered_audio_enabled",      SETTING_TYPE_BOOL, "buffered_audio_enabled"      },
  { "player", "buffered_encoder_budget",     SETTING_TYPE_INT,  "buffered_encoder_budget"     },
  { "player", "tv_proxy_leader_audio_suppress", SETTING_TYPE_BOOL, "tv_proxy_leader_audio_suppress" },
  { "player", "pipe_sample_rate",            SETTING_TYPE_INT,  "pipe_sample_rate"            },
  { "player", "pipe_bits_per_sample",        SETTING_TYPE_INT,  "pipe_bits_per_sample"        },
  { "player", "resample_quality",            SETTING_TYPE_STR,  "resample_quality"            },
  { "player", "device_volume_echo",          SETTING_TYPE_STR,  "device_volume_echo"          },
  { "player", "airplay_setpeers",            SETTING_TYPE_STR,  "airplay_setpeers"            },
  { "player", "upnp_volume_follow",          SETTING_TYPE_BOOL, "upnp_volume_follow"          },
  { "player", "upnp_event_port",             SETTING_TYPE_INT,  "upnp_event_port"             },
};

static const struct setting_entry *
settings_entry_lookup(const char *category, const char *name)
{
  size_t i;

  for (i = 0; i < ARRAY_SIZE(settings_table); i++)
    {
      if (strcasecmp(settings_table[i].category, category) == 0 &&
          strcasecmp(settings_table[i].name, name) == 0)
        return &settings_table[i];
    }
  return NULL;
}

/* --------------------------- REPLY HANDLERS ------------------------------- */
static int
jsonapi_reply_settings_option_get(struct httpd_request *hreq)
{
  const char *categoryname = hreq->path_parts[2];
  const char *optionname   = hreq->path_parts[3];
  const struct setting_entry *entry;
  const char *live_pipe_path;
  char value[16];
  json_object *jreply;

  entry = settings_entry_lookup(categoryname, optionname);
  if (!entry)
    {
      DPRINTF(E_LOG, L_WEB, "Unknown setting '%s/%s'\n", categoryname, optionname);
      return jsonapi_reply_unknown_setting(hreq, categoryname, optionname);
    }

  CHECK_NULL(L_WEB, jreply = json_object_new_object());
  json_object_object_add(jreply, "name", json_object_new_string(entry->name));
  json_object_object_add(jreply, "type", json_object_new_int(entry->type));

  if (entry->type == SETTING_TYPE_INT)
    json_object_object_add(jreply, "value", json_object_new_int(config_get_int(entry->config_key, 0)));
  else if (entry->type == SETTING_TYPE_BOOL)
    json_object_object_add(jreply, "value", json_object_new_boolean(config_get_bool(entry->config_key, false)));
  else if (strcmp(entry->config_key, "pipe_path") == 0)
    {
      live_pipe_path = db_queue_get_pipe_path();
      if (live_pipe_path)
        json_object_object_add(jreply, "value", json_object_new_string(live_pipe_path));
      else
        json_object_object_add(jreply, "value", json_object_new_null());
    }
  else if (strcmp(entry->config_key, "user_agent") == 0)
    // Absent from the settings file means "derive from the running build",
    // not empty - report the effective value, matching what airplay.c and
    // raop.c actually send, so the API never reports a blank when a real
    // default is in force.
    json_object_object_add(jreply, "value", json_object_new_string(config_get_str("user_agent", PACKAGE_NAME "/" PACKAGE_VERSION)));
  else if (strcmp(entry->config_key, "device_volume_echo") == 0)
    {
      // Not written to the file by default, so report the mode the player uses
      config_get_str_copy("device_volume_echo", "reporter", value, sizeof(value));
      json_object_object_add(jreply, "value", json_object_new_string(value));
    }
  else if (strcmp(entry->config_key, "airplay_setpeers") == 0)
    {
      // Not written to the file by default, so report the mode airplay.c uses
      config_get_str_copy("airplay_setpeers", "auto", value, sizeof(value));
      json_object_object_add(jreply, "value", json_object_new_string(value));
    }
  else
    json_object_object_add(jreply, "value", json_object_new_string(config_get_str(entry->config_key, "")));

  CHECK_ERRNO(L_WEB, evbuffer_add_printf(hreq->out_body, "%s", json_object_to_json_string(jreply)));
  jparse_free(jreply);
  return HTTP_OK;
}

// Rejects control characters (which evrtsp_add_header() also rejects, but
// only by returning -1 and dropping the header silently, leaving the
// request with no User-Agent at all) and anything over 255 bytes. An empty
// string is accepted - it is the sentinel that resets the setting to its
// derived default.
static int
user_agent_validate(const char *value)
{
  size_t i;
  size_t len;

  if (!value)
    return -1;

  len = strlen(value);
  if (len > 255)
    return -1;

  for (i = 0; i < len; i++)
    {
      if ((unsigned char)value[i] < 0x20 || (unsigned char)value[i] == 0x7f)
        return -1;
    }

  return 0;
}

static int
jsonapi_reply_settings_option_put(struct httpd_request *hreq)
{
  const char *categoryname = hreq->path_parts[2];
  const char *optionname   = hreq->path_parts[3];
  const struct setting_entry *entry;
  const char *value;
  char errmsg[256];
  json_object *request;
  json_object *jreply;
  bool restart_required;
  int intval = 0;
  int ret = 0;

  entry = settings_entry_lookup(categoryname, optionname);
  if (!entry)
    {
      DPRINTF(E_LOG, L_WEB, "Unknown setting '%s/%s'\n", categoryname, optionname);
      return jsonapi_reply_unknown_setting(hreq, categoryname, optionname);
    }

  request = jparse_obj_from_evbuffer(hreq->in_body);
  if (!request)
    {
      DPRINTF(E_LOG, L_WEB, "Missing request body for setting '%s/%s'\n", categoryname, optionname);
      return jsonapi_reply_error(hreq, HTTP_BADREQUEST, "invalid_body");
    }

  if (entry->type == SETTING_TYPE_INT && jparse_contains_key(request, "value", json_type_int))
    {
      intval = jparse_int_from_obj(request, "value");
      ret = config_set_int(entry->config_key, intval);
    }
  else if (entry->type == SETTING_TYPE_BOOL && jparse_contains_key(request, "value", json_type_boolean))
    ret = config_set_bool(entry->config_key, jparse_bool_from_obj(request, "value"));
  else if (entry->type == SETTING_TYPE_STR && jparse_contains_key(request, "value", json_type_string))
    {
      value = jparse_str_from_obj(request, "value");
      if (strcmp(entry->config_key, "pipe_path") == 0)
        {
          ret = pipe_path_validate(value);
          if (ret < 0)
            {
              snprintf(errmsg, sizeof(errmsg), "Invalid pipe_path: '%s' does not exist, is not a FIFO, or is not accessible", value);
              DPRINTF(E_LOG, L_WEB, "%s\n", errmsg);
              jparse_free(request);
              return jsonapi_reply_error_detail(hreq, HTTP_BADREQUEST, "invalid_value", "value", errmsg);
            }
        }
      else if (strcmp(entry->config_key, "user_agent") == 0)
        {
          ret = user_agent_validate(value);
          if (ret < 0)
            {
              snprintf(errmsg, sizeof(errmsg), "Invalid user_agent: must be at most 255 bytes with no control characters");
              DPRINTF(E_LOG, L_WEB, "%s\n", errmsg);
              jparse_free(request);
              return jsonapi_reply_error_detail(hreq, HTTP_BADREQUEST, "invalid_value", "value", errmsg);
            }
        }
      else if (strcmp(entry->config_key, "device_volume_echo") == 0)
        {
          if (strcmp(value, "off") != 0 && strcmp(value, "reporter") != 0 && strcmp(value, "group") != 0)
            {
              snprintf(errmsg, sizeof(errmsg), "Invalid device_volume_echo: must be 'off', 'reporter' or 'group'");
              DPRINTF(E_LOG, L_WEB, "%s\n", errmsg);
              jparse_free(request);
              return jsonapi_reply_error_detail(hreq, HTTP_BADREQUEST, "invalid_value", "value", errmsg);
            }
        }
      else if (strcmp(entry->config_key, "airplay_setpeers") == 0)
        {
          if (strcmp(value, "auto") != 0 && strcmp(value, "all") != 0 && strcmp(value, "off") != 0)
            {
              snprintf(errmsg, sizeof(errmsg), "Invalid airplay_setpeers: must be 'auto', 'all' or 'off'");
              DPRINTF(E_LOG, L_WEB, "%s\n", errmsg);
              jparse_free(request);
              return jsonapi_reply_error_detail(hreq, HTTP_BADREQUEST, "invalid_value", "value", errmsg);
            }
        }

      if (strcmp(entry->config_key, "user_agent") == 0 && value[0] == '\0')
        ret = config_delete(entry->config_key);
      else
        ret = config_set_str(entry->config_key, value);
    }
  else
    {
      DPRINTF(E_LOG, L_WEB, "Invalid value for setting '%s/%s': %s\n", categoryname, optionname, json_object_to_json_string(request));
      jparse_free(request);
      return jsonapi_reply_error_field(hreq, HTTP_BADREQUEST, "invalid_value", "value");
    }

  if (ret < 0)
    {
      DPRINTF(E_LOG, L_WEB, "Error changing setting '%s/%s'\n", categoryname, optionname);
      jparse_free(request);
      return HTTP_INTERNAL;
    }

  if (strcmp(entry->config_key, "device_removal_grace_period") == 0)
    player_set_device_removal_grace_secs(intval);

  if (strcmp(entry->config_key, "upnp_volume_follow") == 0)
    upnp_follow_settings_changed();

  // The logger threshold is read once at startup, so a persisted change must
  // also be applied to the running logger to take effect without a restart.
  if (strcmp(entry->config_key, "loglevel") == 0)
    logger_severity_set(intval);

  restart_required = config_restart_required_get();

  CHECK_NULL(L_WEB, jreply = json_object_new_object());
  json_object_object_add(jreply, "restart_required", json_object_new_boolean(restart_required));
  CHECK_ERRNO(L_WEB, evbuffer_add_printf(hreq->out_body, "%s", json_object_to_json_string(jreply)));

  DPRINTF(E_INFO, L_WEB, "Setting '%s/%s' changed to '%s'\n",
          categoryname,
          optionname,
          json_object_to_json_string_ext(request, JSON_C_TO_STRING_NOSLASHESCAPE));
  jparse_free(jreply);
  jparse_free(request);
  return HTTP_OK;
}
/*
 * Endpoint to retrieve informations about the library
 *
 * Example response:
 *
 * {
 *  "artists": 84,
 *  "albums": 151,
 *  "songs": 3085,
 *  "db_playtime": 687824,
 *  "updating": false
 *}
 */
static int
jsonapi_reply_library(struct httpd_request *hreq)
{
  json_object *jreply;

  CHECK_NULL(L_WEB, jreply = json_object_new_object());

  json_object_object_add(jreply, "updating", json_object_new_boolean(false));
  json_object_object_add(jreply, "songs", json_object_new_int(1));
  json_object_object_add(jreply, "Healthy", json_object_new_boolean(true));
  json_object_object_add(jreply, "restart_required", json_object_new_boolean(config_restart_required_get()));

  CHECK_ERRNO(L_WEB, evbuffer_add_printf(hreq->out_body, "%s", json_object_to_json_string(jreply)));
  jparse_free(jreply);

  return HTTP_OK;
}

static int
jsonapi_reply_config(struct httpd_request *hreq)
{
  json_object *jreply;
  json_object *jbuildopts;
  json_object *japi_features;
  char **buildopts;
  int i;

  CHECK_NULL(L_WEB, jreply = json_object_new_object());
  CHECK_NULL(L_WEB, jbuildopts = json_object_new_array());

  buildopts = buildopts_get();
  for (i = 0; buildopts[i]; i++)
    json_object_array_add(jbuildopts, json_object_new_string(buildopts[i]));

  json_object_object_add(jreply, "product_name", json_object_new_string(PACKAGE_NAME));
  json_object_object_add(jreply, "version", json_object_new_string(PACKAGE_VERSION));
  json_object_object_add(jreply, "websocket_port", json_object_new_int(0));
  json_object_object_add(jreply, "buildoptions", jbuildopts);
  json_object_object_add(jreply, "restart_required", json_object_new_boolean(config_restart_required_get()));
  json_object_object_add(jreply, "live_offset", json_object_new_boolean(true));
  // The notifier's protocol version (0 when it is off) and where to find it
  json_object_object_add(jreply, "event_channel", json_object_new_int(evchan_enabled() ? EVCHAN_PROTOCOL_VERSION : 0));
  if (evchan_enabled())
    json_object_object_add(jreply, "event_socket", json_object_new_string(evchan_socket_path()));
  else
    json_object_object_add(jreply, "event_socket", NULL);
  // The API features this build has, by name: "mute" means PUT
  // /api/outputs/{id} takes muted and the output rows carry it;
  // "async_outputs" means speaker writes answer without waiting for the
  // speaker, whose outcome follows as its state; "output_state" means the
  // event channel sends every speaker transition as an output_state event;
  // "recovery" means the output rows carry session.retry and output_state
  // events carry retry_state
  CHECK_NULL(L_WEB, japi_features = json_object_new_array());
  json_object_array_add(japi_features, json_object_new_string("mute"));
  json_object_array_add(japi_features, json_object_new_string("async_outputs"));
  json_object_array_add(japi_features, json_object_new_string("output_state"));
  json_object_array_add(japi_features, json_object_new_string("recovery"));
  json_object_object_add(jreply, "api_features", japi_features);

  CHECK_ERRNO(L_WEB, evbuffer_add_printf(hreq->out_body, "%s", json_object_to_json_string(jreply)));
  jparse_free(jreply);

  return HTTP_OK;
}


/*
 * Endpoint to rescan: applies pipe settings already in the store (pipe_path,
 * pipe_autostart) to the running input and refreshes the in-memory queue item.
 * Does not read the settings file: the store is authoritative while the daemon
 * runs. Returns 204 No Content on success.
 */
static int
jsonapi_reply_update(struct httpd_request *hreq)
{
  const char *old_pipe_path;
  char *old_pipe_path_saved;
  int ret;

  /* Save the current live pipe_path, so we can roll back the store if the
   * input module rejects the value in it. */
  old_pipe_path = db_queue_get_pipe_path();
  old_pipe_path_saved = old_pipe_path ? strdup(old_pipe_path) : NULL;

  ret = player_input_config_reload();
  if (ret < 0)
    {
      /* Roll back the in-memory config to the previously live path so
       * GET /api/settings/misc/pipe_path continues to report what is
       * actually running. */
      if (old_pipe_path_saved)
        config_set_str("pipe_path", old_pipe_path_saved);
      free(old_pipe_path_saved);
      return jsonapi_reply_error(hreq, HTTP_INTERNAL, "rescan_failed");
    }

  /* If pipe_path changed (ret > 0), update the queue item to match. */
  if (ret > 0)
    db_queue_set_pipe(config_get_str("pipe_path", NULL));

  free(old_pipe_path_saved);
  return HTTP_NOCONTENT;
}


struct outputs_param
{
  json_object *output;
  uint64_t output_id;
  int output_volume;
};

static json_object *
speaker_session_to_json(struct player_speaker_info *spk)
{
  json_object *session = json_object_new_object();
  json_object *retry;

  json_object_object_add(session, "state", json_object_new_string(output_phase_name(spk->phase)));
  json_object_object_add(session, "failure", json_object_new_string(output_failure_name(spk->last_failure)));
  json_object_object_add(session, "held", json_object_new_boolean(spk->held));
  json_object_object_add(session, "holdable", json_object_new_boolean(spk->holdable));

  retry = json_object_new_object();
  json_object_object_add(retry, "state", json_object_new_string(output_recovery_state_name(spk->retry_state)));
  json_object_object_add(retry, "due_ms", json_object_new_int(spk->retry_due_ms));
  json_object_object_add(retry, "attempt", json_object_new_int(spk->retry_attempt));
  json_object_object_add(session, "retry", retry);

  return session;
}

static const char *
volume_follow_to_string(enum output_volume_follow follow)
{
  switch (follow)
    {
      case OUTPUT_VOLUME_FOLLOW_SEARCHING:     return "searching";
      case OUTPUT_VOLUME_FOLLOW_UPNP:          return "upnp";
      case OUTPUT_VOLUME_FOLLOW_UNKNOWN_SCALE: return "unknown_scale";
      default:                                 return "none";
    }
}

static json_object *
speaker_to_json(struct player_speaker_info *spk)
{
  json_object *output;
  json_object *supported_formats;
  json_object *supported_modes;
  char output_id[21];
  enum media_format format;

  output = json_object_new_object();

  supported_formats = json_object_new_array();
  for (format = MEDIA_FORMAT_FIRST; format <= MEDIA_FORMAT_LAST; format = MEDIA_FORMAT_NEXT(format))
    {
      if (format & spk->supported_formats)
	json_object_array_add(supported_formats, json_object_new_string(media_format_to_string(format)));
    }

  // supported_modes lists concrete protocols (not "auto"); auto is always
  // a valid preference regardless and is omitted from the capability list.
  // airplay2_buffered (AAC-LC) is offered for any AirPlay 2-capable device,
  // even before the device's own /info response has confirmed it, since it
  // is a near-universal baseline; the session itself falls back to realtime
  // if the receiver turns out not to support it. airplay2_buffered_24 is only
  // listed once actually learned/persisted. The two surround modes are listed
  // only when learned AND the device is eligible for surround (a standalone
  // Apple TV) - that eligibility is already applied to supported_modes, so the
  // surround bits are simply absent for anything else.
  supported_modes = json_object_new_array();
  if (spk->supported_modes & OUTPUT_MODE_RAOP)
    json_object_array_add(supported_modes, json_object_new_string("raop"));
  if (spk->supported_modes & OUTPUT_MODE_AIRPLAY2)
    {
      json_object_array_add(supported_modes, json_object_new_string("airplay2"));
      json_object_array_add(supported_modes, json_object_new_string("airplay2_buffered"));
    }
  if (spk->supported_modes & OUTPUT_MODE_AIRPLAY2_BUFFERED_24)
    json_object_array_add(supported_modes, json_object_new_string("airplay2_buffered_24"));
  if (spk->supported_modes & OUTPUT_MODE_AIRPLAY2_SURROUND_STEREO)
    json_object_array_add(supported_modes, json_object_new_string("airplay2_surround_stereo"));
  if (spk->supported_modes & OUTPUT_MODE_AIRPLAY2_SURROUND_UPMIX)
    json_object_array_add(supported_modes, json_object_new_string("airplay2_surround_upmix"));

  snprintf(output_id, sizeof(output_id), "%" PRIu64, spk->id);
  json_object_object_add(output, "id", json_object_new_string(output_id));
  json_object_object_add(output, "name", json_object_new_string(spk->name));
  json_object_object_add(output, "type", json_object_new_string(spk->output_type));
  json_object_object_add(output, "selected", json_object_new_boolean(spk->selected));
  json_object_object_add(output, "has_password", json_object_new_boolean(spk->has_password));
  json_object_object_add(output, "requires_auth", json_object_new_boolean(spk->requires_auth));
  json_object_object_add(output, "needs_auth_key", json_object_new_boolean(spk->needs_auth_key));
  json_object_object_add(output, "pin_pending", json_object_new_boolean(spk->pin_pending));
  json_object_object_add(output, "members_missing", json_object_new_int(spk->members_missing));
  json_object_object_add(output, "volume", json_object_new_int(spk->absvol));
  json_object_object_add(output, "muted", json_object_new_boolean(spk->muted));
  json_object_object_add(output, "offset_ms", json_object_new_int(spk->offset_ms));
  json_object_object_add(output, "format", json_object_new_string(media_format_to_string(spk->format)));
  json_object_object_add(output, "supported_formats", supported_formats);
  json_object_object_add(output, "mode", json_object_new_string(spk->mode));
  json_object_object_add(output, "supported_modes", supported_modes);
  json_object_object_add(output, "session", speaker_session_to_json(spk));
  json_object_object_add(output, "has_homepods", json_object_new_boolean(spk->has_homepods));
  json_object_object_add(output, "volume_follow", json_object_new_string(volume_follow_to_string(spk->volume_follow)));

  return output;
}

static void
speaker_enum_cb(struct player_speaker_info *spk, void *arg)
{
  json_object *outputs;
  json_object *output;

  outputs = arg;

  output = speaker_to_json(spk);
  json_object_array_add(outputs, output);
}

/*
 * GET /api/outputs/[output_id]
 */
static int
jsonapi_reply_outputs_get_byid(struct httpd_request *hreq)
{
  struct player_speaker_info speaker_info;
  uint64_t output_id;
  json_object *jreply;
  int ret;

  ret = safe_atou64(hreq->path_parts[2], &output_id);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_WEB, "No valid output id given to outputs endpoint '%s'\n", hreq->path);

      return jsonapi_reply_error(hreq, HTTP_BADREQUEST, "invalid_output_id");
    }

  ret = player_speaker_get_byid(&speaker_info, output_id);

  if (ret < 0)
    {
      DPRINTF(E_LOG, L_WEB, "No output found for '%s'\n", hreq->path);

      return jsonapi_reply_error(hreq, HTTP_BADREQUEST, "unknown_output");
    }

  jreply = speaker_to_json(&speaker_info);
  CHECK_ERRNO(L_WEB, evbuffer_add_printf(hreq->out_body, "%s", json_object_to_json_string(jreply)));

  jparse_free(jreply);

  return HTTP_OK;
}

// The "mode" field of PUT /api/outputs/[output_id]. Unknown mode strings are a
// bad request (-2); unsupported-but-valid modes are handled inside
// player_speaker_mode_set (warn + no-op). airplay2_surround_stereo/_upmix are
// accepted here for any device. They select a 5.1 AAC buffered stream, but
// only for a standalone Apple TV; on any other device the output falls through
// to the realtime path rather than erroring, so the API does not reject them.
static int
output_mode_put(json_object *request, uint64_t output_id)
{
  const char *mode_str = jparse_str_from_obj(request, "mode");

  if (!mode_str ||
      (strcmp(mode_str, "auto") != 0 &&
       strcmp(mode_str, "raop") != 0 &&
       strcmp(mode_str, "airplay2") != 0 &&
       strcmp(mode_str, "airplay2_buffered") != 0 &&
       strcmp(mode_str, "airplay2_buffered_24") != 0 &&
       strcmp(mode_str, "airplay2_surround_stereo") != 0 &&
       strcmp(mode_str, "airplay2_surround_upmix") != 0))
    return -2;

  return player_speaker_mode_set(output_id, output_mode_from_string(mode_str));
}

// What a request that is refused says: the error name and the field it is about
#define OUTPUT_PUT_FAIL(name, field) \
  do { err_name = (name); err_field = (field); goto error; } while (0)

/*
 * PUT /api/outputs/[output_id]
 */
static int
jsonapi_reply_outputs_put_byid(struct httpd_request *hreq)
{
  const char *err_name = "rejected";
  const char *err_field = NULL;
  uint64_t output_id;
  json_object *request = NULL;
  bool has_selected;
  bool selected;
  bool pin_select;
  bool mode_after_disable;
  int include_tv;
  int volume;
  int start_volume;
  int offset_ms;
  const char *pin;
  const char *format;
  int ret;

  ret = safe_atou64(hreq->path_parts[2], &output_id);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_WEB, "No valid output id given to outputs endpoint '%s'\n", hreq->path);
      OUTPUT_PUT_FAIL("invalid_output_id", NULL);
    }

  request = jparse_obj_from_evbuffer(hreq->in_body);
  if (!request)
    {
      DPRINTF(E_LOG, L_WEB, "Failed to parse incoming request\n");
      OUTPUT_PUT_FAIL("invalid_body", NULL);
    }

  if (jparse_contains_key(request, "offset_ms", json_type_int))
    {
      offset_ms = jparse_int_from_obj(request, "offset_ms");
      ret = player_speaker_offset_ms_set(output_id, offset_ms);
      if (ret < 0)
	OUTPUT_PUT_FAIL("rejected", "offset_ms");
    }

  has_selected = jparse_contains_key(request, "selected", json_type_boolean);
  selected = has_selected && jparse_bool_from_obj(request, "selected");

  // The mode goes before an enable, so the speaker starts in the backend asked
  // for instead of starting in its old one and being stopped and restarted in
  // the new one a moment later (which also lost the level it was sent). It
  // goes after a disable, so the preference is recorded on the stopped speaker
  // rather than restarting it just before the stop.
  mode_after_disable = has_selected && !selected;
  if (!mode_after_disable && jparse_contains_key(request, "mode", json_type_string))
    {
      ret = output_mode_put(request, output_id);
      if (ret < 0)
        OUTPUT_PUT_FAIL(ret == -2 ? "invalid_value" : "rejected", "mode");
    }

  // Before the enable, so a speaker switched on in the same request starts
  // silent
  if (jparse_contains_key(request, "muted", json_type_boolean))
    {
      ret = player_speaker_mute_set(output_id, jparse_bool_from_obj(request, "muted"));
      if (ret < 0)
	OUTPUT_PUT_FAIL("rejected", "muted");
    }

  // A PIN with selected true is one request: the authorise, and the start it
  // unlocks once the PIN has paired the speaker (or the new PIN start when the
  // receiver refuses it), at the level given. selected, volume and pin are
  // not applied again below
  pin_select = selected && jparse_contains_key(request, "pin", json_type_string);
  if (pin_select)
    {
      pin = jparse_str_from_obj(request, "pin");
      if (!pin || strlen(pin) > OUTPUTS_PIN_MAX)
	OUTPUT_PUT_FAIL("invalid_value", "pin");

      include_tv = -1;
      if (jparse_contains_key(request, "include_tv", json_type_boolean))
	include_tv = jparse_bool_from_obj(request, "include_tv") ? 1 : 0;

      start_volume = -1;
      if (jparse_contains_key(request, "volume", json_type_int))
	{
	  start_volume = jparse_int_from_obj(request, "volume");
	  if (start_volume < 0 || start_volume > 100)
	    OUTPUT_PUT_FAIL("invalid_value", "volume");
	}

      ret = player_speaker_authorize_then_select(output_id, pin, include_tv, start_volume);
      if (ret == -4)
	{
	  jparse_free(request);
	  return jsonapi_reply_error(hreq, HTTP_CONFLICT, "reselect_required");
	}
      if (ret == -5)
	{
	  jparse_free(request);
	  return jsonapi_reply_error(hreq, HTTP_CONFLICT, "group_not_present");
	}
      if (ret == -6)
	{
	  jparse_free(request);
	  return jsonapi_reply_error(hreq, HTTP_CONFLICT, "busy");
	}
      if (ret < 0)
	OUTPUT_PUT_FAIL("rejected", "pin");
    }

  if (has_selected && !pin_select)
    {
      include_tv = -1;
      if (jparse_contains_key(request, "include_tv", json_type_boolean))
	include_tv = jparse_bool_from_obj(request, "include_tv") ? 1 : 0;

      // A volume sent with the enable is the level the speakers start at
      start_volume = -1;
      if (selected && jparse_contains_key(request, "volume", json_type_int))
	{
	  start_volume = jparse_int_from_obj(request, "volume");
	  if (start_volume < 0 || start_volume > 100)
	    OUTPUT_PUT_FAIL("invalid_value", "volume"); // refused before anything is started
	}

      // Accepted means in flight or done: the outcome, a failure or a PIN
      // asked for included, reaches clients as the speaker's state
      ret = selected ? player_speaker_enable(output_id, include_tv, start_volume) : player_speaker_disable(output_id);
      if (ret == -4)
	{
	  jparse_free(request);
	  return jsonapi_reply_error(hreq, HTTP_CONFLICT, "reselect_required");
	}
      if (ret == -5)
	{
	  jparse_free(request);
	  return jsonapi_reply_error(hreq, HTTP_CONFLICT, "group_not_present");
	}
      if (ret < 0)
	OUTPUT_PUT_FAIL("rejected", "selected");
    }

  if (mode_after_disable && jparse_contains_key(request, "mode", json_type_string))
    {
      ret = output_mode_put(request, output_id);
      if (ret < 0)
        OUTPUT_PUT_FAIL(ret == -2 ? "invalid_value" : "rejected", "mode");
    }

  if (!pin_select && jparse_contains_key(request, "volume", json_type_int))
    {
      volume = jparse_int_from_obj(request, "volume");
      if (volume < 0 || volume > 100)
	OUTPUT_PUT_FAIL("invalid_value", "volume");

      ret = player_volume_setabs_speaker(output_id, volume);
      if (ret < 0)
	OUTPUT_PUT_FAIL("rejected", "volume");
    }

  // A speaker that paused itself is held, and its hold ended, on the
  // supervisor's word only
  if (jparse_contains_key(request, "hold", json_type_boolean))
    {
      ret = player_speaker_hold_set(output_id, jparse_bool_from_obj(request, "hold"));
      if (ret == -2)
	{
	  jparse_free(request);
	  return jsonapi_reply_error(hreq, HTTP_CONFLICT, "not_holdable");
	}
      if (ret < 0)
	OUTPUT_PUT_FAIL("rejected", "hold");
    }

  if (!pin_select && jparse_contains_key(request, "pin", json_type_string))
    {
      pin = jparse_str_from_obj(request, "pin");
      if (pin && strlen(pin) > OUTPUTS_PIN_MAX)
	OUTPUT_PUT_FAIL("invalid_value", "pin");
      ret = pin ? player_speaker_authorize(output_id, pin) : 0;
      if (ret == -6)
	{
	  jparse_free(request);
	  return jsonapi_reply_error(hreq, HTTP_CONFLICT, "busy");
	}
      if (ret < 0)
	OUTPUT_PUT_FAIL("rejected", "pin");

    }

  if (jparse_contains_key(request, "format", json_type_string))
    {
      format = jparse_str_from_obj(request, "format");
      if (format && media_format_from_string(format) == MEDIA_FORMAT_UNKNOWN)
	OUTPUT_PUT_FAIL("invalid_value", "format");
      ret = format ? player_speaker_format_set(output_id, media_format_from_string(format)) : 0;
      if (ret < 0)
	OUTPUT_PUT_FAIL("rejected", "format");
    }

  jparse_free(request);
  return HTTP_NOCONTENT;

 error:
  jparse_free(request);
  return jsonapi_reply_error_field(hreq, HTTP_BADREQUEST, err_name, err_field);
}
/*
 * Endpoint "/api/outputs"
 */
static int
jsonapi_reply_outputs(struct httpd_request *hreq)
{
  json_object *outputs;
  json_object *jreply;

  outputs = json_object_new_array();

  player_speaker_enumerate(speaker_enum_cb, outputs);

  jreply = json_object_new_object();
  json_object_object_add(jreply, "outputs", outputs);

  CHECK_ERRNO(L_WEB, evbuffer_add_printf(hreq->out_body, "%s", json_object_to_json_string(jreply)));

  jparse_free(jreply);

  return HTTP_OK;
}
static int
jsonapi_reply_outputs_set(struct httpd_request *hreq)
{
  json_object *request;
  json_object *outputs;
  json_object *output_id;
  int nspk, i, ret;
  uint64_t *ids;

  request = jparse_obj_from_evbuffer(hreq->in_body);
  if (!request)
    {
      DPRINTF(E_LOG, L_WEB, "Failed to parse incoming request\n");
      return jsonapi_reply_error(hreq, HTTP_BADREQUEST, "invalid_body");
    }

  DPRINTF(E_DBG, L_WEB, "Received select-outputs post request: %s\n", json_object_to_json_string(request));

  ret = jparse_array_from_obj(request, "outputs", &outputs);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_WEB, "Missing outputs in request body: %s\n", json_object_to_json_string(request));
      jparse_free(request);
      return jsonapi_reply_error_field(hreq, HTTP_BADREQUEST, "missing_field", "outputs");
    }

  nspk = json_object_array_length(outputs);

  CHECK_NULL(L_WEB, ids = calloc((nspk + 1), sizeof(uint64_t)));
  ids[0] = nspk;

  for (i = 0; i < nspk; i++)
    {
      output_id = json_object_array_get_idx(outputs, i);
      ret = safe_atou64(json_object_get_string(output_id), &ids[i + 1]);
      if (ret < 0)
	{
	  DPRINTF(E_LOG, L_WEB, "Failed to convert output id: %s\n", json_object_to_json_string(request));
	  free(ids);
	  jparse_free(request);
	  return jsonapi_reply_error_field(hreq, HTTP_BADREQUEST, "invalid_value", "outputs");
	}
    }

  player_speaker_set(ids);
  free(ids);
  jparse_free(request);

  return HTTP_NOCONTENT;
}

static int
play_item_with_id(struct httpd_request *hreq, const char *param)
{
  uint32_t item_id;
  struct db_queue_item *queue_item;
  int ret;

  ret = safe_atou32(param, &item_id);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_WEB, "No valid item id given '%s'\n", param);

      return jsonapi_reply_error_field(hreq, HTTP_BADREQUEST, "invalid_value", "item_id");
    }

  queue_item = db_queue_fetch_byitemid(item_id);
  if (!queue_item)
    {
      DPRINTF(E_LOG, L_WEB, "No queue item with item id '%d'\n", item_id);

      return jsonapi_reply_error(hreq, HTTP_BADREQUEST, "unknown_item");
    }

  player_playback_stop();
  ret = player_playback_start_byitem(queue_item);
  free_queue_item(queue_item, 0);

  if (ret < 0)
    {
      DPRINTF(E_LOG, L_WEB, "Failed to start playback from item with id '%d'\n", item_id);

      return HTTP_INTERNAL;
    }

  return HTTP_NOCONTENT;
}

static int
play_item_at_position(struct httpd_request *hreq, const char *param)
{
  uint32_t position;
  struct db_queue_item *queue_item;
  int ret;

  ret = safe_atou32(param, &position);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_WEB, "No valid position given '%s'\n", param);

      return jsonapi_reply_error_field(hreq, HTTP_BADREQUEST, "invalid_value", "position");
    }

  queue_item = db_queue_fetch_bypos(position, 0);
  if (!queue_item)
    {
      DPRINTF(E_LOG, L_WEB, "No queue item at position '%d'\n", position);

      return jsonapi_reply_error(hreq, HTTP_BADREQUEST, "unknown_item");
    }

  player_playback_stop();
  ret = player_playback_start_byitem(queue_item);
  free_queue_item(queue_item, 0);

  if (ret < 0)
    {
      DPRINTF(E_LOG, L_WEB, "Failed to start playback from position '%d'\n", position);

      return HTTP_INTERNAL;
    }

  return HTTP_NOCONTENT;
}

static int
jsonapi_reply_player_play(struct httpd_request *hreq)
{
  const char *param;
  int ret;

  if ((param = httpd_query_value_find(hreq->query, "item_id")))
    {
      return play_item_with_id(hreq, param);
    }
  else if ((param = httpd_query_value_find(hreq->query, "position")))
    {
      return play_item_at_position(hreq, param);
    }

  ret = player_playback_start();
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_WEB, "Error starting playback.\n");
      return HTTP_INTERNAL;
    }

  return HTTP_NOCONTENT;
}
static int
jsonapi_reply_player_stop(struct httpd_request *hreq)
{
  int ret;

  ret = player_playback_stop();
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_WEB, "Error stopping playback.\n");
      return HTTP_INTERNAL;
    }

  return HTTP_NOCONTENT;
}
/*
 * PUT /api/metadata
 *
 * Update the current track metadata and push it to all active AirPlay outputs.
 * Body: {"title":"...", "artist":"...", "album":"...", "artwork_url":"pipe-pict://current"}
 * All fields are optional.
 */
static int
metadata_api_finalize_cb(struct output_metadata *metadata)
{
  // API-driven metadata push: no playback position context needed
  (void)metadata;
  return 0;
}

static int
jsonapi_reply_metadata_put(struct httpd_request *hreq)
{
  json_object *request;
  struct db_queue_item qi;
  const char *title;
  const char *artist;
  const char *album;
  const char *artwork_url;

  request = jparse_obj_from_evbuffer(hreq->in_body);
  if (!request)
    {
      DPRINTF(E_LOG, L_WEB, "PUT /api/metadata: failed to parse JSON body\n");
      return jsonapi_reply_error(hreq, HTTP_BADREQUEST, "invalid_body");
    }

  memset(&qi, 0, sizeof(qi));
  qi.id = 1; // single-pipe queue always has id 1

  title       = jparse_str_from_obj(request, "title");
  artist      = jparse_str_from_obj(request, "artist");
  album       = jparse_str_from_obj(request, "album");
  artwork_url = jparse_str_from_obj(request, "artwork_url");

  // The only artwork there is is the picture the pipe input holds in memory;
  // a path is not read
  if (artwork_url && strcmp(artwork_url, INPUT_PIPE_ARTWORK_URL) != 0)
    {
      jparse_free(request);
      return jsonapi_reply_error_field(hreq, HTTP_BADREQUEST, "invalid_value", "artwork_url");
    }

  qi.title       = title       ? (char *)title       : NULL;
  qi.artist      = artist      ? (char *)artist      : NULL;
  qi.album       = album       ? (char *)album       : NULL;
  qi.artwork_url = artwork_url ? (char *)artwork_url : NULL;

  db_queue_item_update(&qi);

  outputs_metadata_send(1, false, metadata_api_finalize_cb);

  jparse_free(request);
  return HTTP_NOCONTENT;
}

static struct httpd_uri_map adm_handlers[] =
  {
    /* Outputs */
    { HTTPD_METHOD_GET,    "^/api/outputs$",                               jsonapi_reply_outputs },
    { HTTPD_METHOD_GET,    "^/api/outputs/[[:digit:]]+$",                  jsonapi_reply_outputs_get_byid },
    { HTTPD_METHOD_PUT,    "^/api/outputs/[[:digit:]]+$",                  jsonapi_reply_outputs_put_byid },
    { HTTPD_METHOD_PUT,    "^/api/outputs/set$",                           jsonapi_reply_outputs_set },

    /* Player */
    { HTTPD_METHOD_PUT,    "^/api/player/stop$",                           jsonapi_reply_player_stop },
    { HTTPD_METHOD_PUT,    "^/api/player/play$",                           jsonapi_reply_player_play },

    /* Metadata */
    { HTTPD_METHOD_PUT,    "^/api/metadata$",                              jsonapi_reply_metadata_put },

    /* Server info, library (health check) and update (config reload) */
    { HTTPD_METHOD_GET,    "^/api/config$",                                jsonapi_reply_config },
    { HTTPD_METHOD_GET,    "^/api/library$",                               jsonapi_reply_library },
    { HTTPD_METHOD_PUT,    "^/api/update$",                                jsonapi_reply_update },

    /* Settings */
    { HTTPD_METHOD_GET,    "^/api/settings/[A-Za-z0-9_]+/[A-Za-z0-9_]+$",  jsonapi_reply_settings_option_get },
    { HTTPD_METHOD_PUT,    "^/api/settings/[A-Za-z0-9_]+/[A-Za-z0-9_]+$",  jsonapi_reply_settings_option_put },

    { 0, NULL, NULL }
  };


/* ------------------------------- JSON API --------------------------------- */

// Sends the reply for a status the handler (or the dispatcher) settled on. An
// error reply that has no body yet gets one with the generic name of its
// status, so that every refusal carries a JSON body.
static void
jsonapi_send_status(struct httpd_request *hreq, int status_code)
{
  if (status_code == HTTP_OK)
    {
      httpd_header_add(hreq->out_headers, "Content-Type", "application/json");
      httpd_send_reply(hreq, status_code, "OK", HTTPD_SEND_NO_GZIP);
      return;
    }

  if (status_code == HTTP_NOCONTENT)
    {
      httpd_send_reply(hreq, status_code, "No Content", HTTPD_SEND_NO_GZIP);
      return;
    }

  if (status_code == HTTP_NOTMODIFIED)
    {
      httpd_send_reply(hreq, HTTP_NOTMODIFIED, NULL, HTTPD_SEND_NO_GZIP);
      return;
    }

  // Anything else that is not an error status is a mistake in a handler
  if (status_code < 400)
    status_code = HTTP_INTERNAL;

  if (evbuffer_get_length(hreq->out_body) == 0)
    jsonapi_reply_error(hreq, status_code, jsonapi_generic_error_name(status_code));
  else if (!httpd_header_find(hreq->out_headers, "Content-Type"))
    httpd_header_add(hreq->out_headers, "Content-Type", "application/json");

  httpd_send_reply(hreq, status_code, jsonapi_reason(status_code), HTTPD_SEND_NO_GZIP);
}

static void
jsonapi_request(struct httpd_request *hreq)
{
  int status_code;

  if (!httpd_request_is_authorized(hreq))
    {
      return;
    }

  if (!hreq->handler)
    {
      DPRINTF(E_LOG, L_WEB, "Unrecognized JSON API request: '%s'\n", hreq->uri);
      jsonapi_reply_error(hreq, HTTP_BADREQUEST, "unknown_endpoint");
      jsonapi_send_status(hreq, HTTP_BADREQUEST);
      return;
    }

  // A body that is not JSON is not for this API; a request with no body at all
  // needs no content type
  if (hreq->method != HTTPD_METHOD_GET && hreq->in_body && evbuffer_get_length(hreq->in_body) > 0
      && !content_type_is_json(httpd_header_find(hreq->in_headers, "Content-Type")))
    {
      DPRINTF(E_LOG, L_WEB, "JSON API request '%s' from %s refused: body is not application/json\n", hreq->uri, hreq->peer_address ? hreq->peer_address : "?");
      jsonapi_reply_error(hreq, HTTP_UNSUPPORTEDMEDIA, "unsupported_media_type");
      jsonapi_send_status(hreq, HTTP_UNSUPPORTEDMEDIA);
      return;
    }

  // The player thread takes up a command at once or the loop is in trouble;
  // do not park an API worker for ever on it
  player_command_timeout_set(JSONAPI_PLAYER_TIMEOUT_MS);
  status_code = hreq->handler(hreq);
  player_command_timeout_set(0);

  if (player_command_timed_out())
    {
      evbuffer_drain(hreq->out_body, evbuffer_get_length(hreq->out_body));
      httpd_header_remove(hreq->out_headers, "Content-Type");
      status_code = jsonapi_reply_error(hreq, HTTP_SERVUNAVAIL, "player_unresponsive");
    }

  if (status_code >= 400)
    DPRINTF(E_LOG, L_WEB, "JSON api request failed with error code %d (%s)\n", status_code, hreq->uri);

  jsonapi_send_status(hreq, status_code);
}

static int
jsonapi_init(void)
{
  return 0;
}

static void
jsonapi_deinit(void)
{
}

struct httpd_module httpd_jsonapi =
{
  .name = "JSON API",
  .type = MODULE_JSONAPI,
  .logdomain = L_WEB,
  // Clients poll this API (now-playing status etc.) far more often than the
  // other httpd modules, so its per-request line in httpd.c is quieter than
  // the E_DBG default to avoid drowning out everything else at that level.
  .req_log_severity = E_SPAM,
  .subpaths = { "/api/", NULL },
  .handlers = adm_handlers,
  .init = jsonapi_init,
  .deinit = jsonapi_deinit,
  .request = jsonapi_request,
};
