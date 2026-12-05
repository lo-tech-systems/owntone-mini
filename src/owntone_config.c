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
 *
 *
 * About config.c
 * --------------
 * Reads owntone-settings.json and exposes a simple flat accessor API.
 * Replaces conffile.c / libconfuse.
 *
 * The JSON file is the single source of truth for both startup settings and
 * runtime-settable parameters.  API-settable keys are written back to the file
 * by a worker thread on every PUT: tmp file, fsync, the previous file kept as
 * .bak, rename, directory fsync.
 *
 * Per-device AirPlay config lives under the "airplay_devices" object, keyed by
 * the mDNS-announced device name:
 *
 *   "airplay_devices": {
 *     "Living Room": { "max_volume": 11, "exclude": false, ... }
 *   }
 *
 * libhash is derived from the system hostname so that each host has a stable,
 * unique identity for AirPlay without requiring a user-visible server name.
 */

#ifdef HAVE_CONFIG_H
# include <config.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <pwd.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>

#include <json.h>

#include "logger.h"
#include "misc.h"
#include "owntone_config.h"
#include "settings_file.h"
#include "worker.h"


/* --------------------------------- Globals -------------------------------- */

uint64_t libhash;
uid_t    runas_uid;
gid_t    runas_gid;


/* --------------------------------- State ---------------------------------- */

static json_object *root;
static char        *config_path;
static bool         restart_required_pending;
static enum config_startup_actions config_startup_actions;

// The settings store is read and written from several threads (the player
// thread persists per-device state, worker threads service the JSON API), and
// json-c object graphs are not safe for concurrent access. Every public
// accessor takes this lock; *_unlocked helpers exist for internal reuse.
// Strings returned by the getters are borrowed from the store, so callers
// must copy them before the value can be replaced.
static pthread_mutex_t config_lck = PTHREAD_MUTEX_INITIALIZER;

// How long a deferred write waits, so that changes made close together are
// written once. Whole seconds, as taken by worker_execute().
#define CONFIG_FLUSH_DELAY_SEC 1

// Writers of the settings file serialise on this. It is held across the file
// write; config_lck is not, so readers never wait for file I/O.
static pthread_mutex_t config_write_lck = PTHREAD_MUTEX_INITIALIZER;

// Sequence number of the last snapshot taken (under config_lck) and of the
// last one written to the file (under config_write_lck). A snapshot older than
// what is already in the file is discarded, so two writers can never leave an
// older state in the file.
static uint64_t config_snapshot_seq;
static uint64_t config_written_seq;

// Deferred write state, under config_lck
static bool config_dirty;
// Delay in seconds of the earliest write arranged, or -1 when none is
static int config_flush_delay_scheduled = -1;


/* ----------------------- Built-in default config ------------------------- */

static json_object *
config_defaults_build(void)
{
  json_object *defaults;
  json_object *trusted_networks;
  json_object *event_users;

  defaults = json_object_new_object();
  if (!defaults)
    return NULL;

  trusted_networks = json_object_new_array();
  event_users = json_object_new_array();
  if (!trusted_networks || !event_users)
    {
      json_object_put(trusted_networks);
      json_object_put(event_users);
      json_object_put(defaults);
      return NULL;
    }

  json_object_array_add(trusted_networks, json_object_new_string("lan"));
  json_object_array_add(event_users, json_object_new_string("autostream"));

  json_object_object_add(defaults, "uid", json_object_new_string("owntone"));
  json_object_object_add(defaults, "server_name", json_object_new_string("owntone-mini"));
  // user_agent is deliberately absent here: absence means "derive from the
  // running build's PACKAGE_NAME/PACKAGE_VERSION" (see config_get_str()
  // callers), so the effective default always tracks the running build
  // instead of being frozen at whatever version first wrote the settings
  // file.
  json_object_object_add(defaults, "loglevel", json_object_new_int(3));
  json_object_object_add(defaults, "logfile", json_object_new_string("/var/log/owntone.log"));
  json_object_object_add(defaults, "pipe_path", json_object_new_string("/run/autostream-pipes/autostream.fifo"));
  json_object_object_add(defaults, "pipe_autostart", json_object_new_boolean(true));
  // Install default remains 44.1k/16-bit; the pipe format is API-settable
  // (see api_settable_keys[] below) and restart-coupled (see
  // config_key_requires_restart()) rather than reconciled at install time -
  // any move to a different default is a runtime/reconcile decision, not a
  // change to these built-in defaults.
  json_object_object_add(defaults, "pipe_sample_rate", json_object_new_int(44100));
  json_object_object_add(defaults, "pipe_bits_per_sample", json_object_new_int(16));
  // Read at filtergraph creation (per playback session), not cached at
  // startup, so a change takes effect on the next session with no restart -
  // see config_key_requires_restart() below, which deliberately omits this
  // key.
  json_object_object_add(defaults, "resample_quality", json_object_new_string("standard"));
  json_object_object_add(defaults, "ipv6", json_object_new_boolean(true));
  json_object_object_add(defaults, "start_buffer_ms", json_object_new_int(2250));
  // Default on: receivers advertising the lossless ALAC bufferStream get it
  // instead of AAC (better quality, far cheaper to encode - decisive on
  // small cores); receivers without it keep AAC, and the realtime path
  // sends uncompressed ALAC framing. LAN bandwidth cost is negligible.
  json_object_object_add(defaults, "uncompressed_alac", json_object_new_boolean(true));
  json_object_object_add(defaults, "buffered_audio_enabled", json_object_new_boolean(true));
  json_object_object_add(defaults, "buffered_encoder_budget", json_object_new_int(0));
  json_object_object_add(defaults, "tv_proxy_leader_audio_suppress", json_object_new_boolean(true));
  json_object_object_add(defaults, "device_removal_grace_period", json_object_new_int(180));
  json_object_object_add(defaults, "airplay_timing_port", json_object_new_int(0));
  json_object_object_add(defaults, "airplay_control_port", json_object_new_int(0));
  // Following the level a speaker sets itself through its UPnP renderer, and
  // the port the renderers' events arrive on (read at start)
  json_object_object_add(defaults, "upnp_volume_follow", json_object_new_boolean(true));
  json_object_object_add(defaults, "upnp_event_port", json_object_new_int(3690));
  // The notifier socket, and the users besides root and the daemon's own
  // that may connect to it. An empty path turns the notifier off. Read once at
  // start, so neither is API-settable.
  json_object_object_add(defaults, "event_socket", json_object_new_string("/run/owntone-mini/events.sock"));
  json_object_object_add(defaults, "event_socket_allowed_users", event_users);
  json_object_object_add(defaults, "trusted_networks", trusted_networks);
  json_object_object_add(defaults, "airplay_devices", json_object_new_object());

  return defaults;
}


/* -------------------- API-settable key registry --------------------------- */

static const char *api_settable_keys[] = {
  "loglevel",
  "pipe_path",
  "pipe_autostart",
  "ipv6",
  "start_buffer_ms",
  "uncompressed_alac",
  "device_removal_grace_period",
  "buffered_audio_enabled",
  "buffered_encoder_budget",
  "tv_proxy_leader_audio_suppress",
  "pipe_sample_rate",
  "pipe_bits_per_sample",
  "resample_quality",
  "user_agent",
  "device_volume_echo",
  "airplay_setpeers",
  "upnp_volume_follow",
  "upnp_event_port",
  NULL
};

static bool
config_key_requires_restart(const char *key)
{
  return (strcmp(key, "ipv6") == 0
       || strcmp(key, "start_buffer_ms") == 0
       || strcmp(key, "uncompressed_alac") == 0
       || strcmp(key, "pipe_sample_rate") == 0
       || strcmp(key, "pipe_bits_per_sample") == 0
       || strcmp(key, "user_agent") == 0
       || strcmp(key, "upnp_event_port") == 0);
}

bool
config_is_api_settable(const char *key)
{
  int i;
  for (i = 0; api_settable_keys[i]; i++)
    if (strcmp(key, api_settable_keys[i]) == 0)
      return true;
  return false;
}


/* ----------------------- Flat key accessors ------------------------------- */

static const char *
get_str_unlocked(const char *key, const char *fallback)
{
  json_object *val;

  if (!root)
    return fallback;
  if (!json_object_object_get_ex(root, key, &val))
    return fallback;
  if (json_object_is_type(val, json_type_null))
    return fallback;
  if (!json_object_is_type(val, json_type_string))
    return fallback;
  return json_object_get_string(val);
}

const char *
config_get_str(const char *key, const char *fallback)
{
  const char *ret;

  pthread_mutex_lock(&config_lck);
  ret = get_str_unlocked(key, fallback);
  pthread_mutex_unlock(&config_lck);
  return ret;
}

void
config_get_str_copy(const char *key, const char *fallback, char *buf, size_t len)
{
  pthread_mutex_lock(&config_lck);
  snprintf(buf, len, "%s", get_str_unlocked(key, fallback));
  pthread_mutex_unlock(&config_lck);
}

static int
get_int_unlocked(const char *key, int fallback)
{
  json_object *val;

  if (!root)
    return fallback;
  if (!json_object_object_get_ex(root, key, &val))
    return fallback;
  if (!json_object_is_type(val, json_type_int))
    return fallback;
  return json_object_get_int(val);
}

int
config_get_int(const char *key, int fallback)
{
  int ret;

  pthread_mutex_lock(&config_lck);
  ret = get_int_unlocked(key, fallback);
  pthread_mutex_unlock(&config_lck);
  return ret;
}

int
config_get_int_ranged(const char *key, int fallback, int lo, int hi)
{
  static const char *warned[8];
  int value;
  int i;

  value = config_get_int(key, fallback);
  if (value >= lo && value <= hi)
    return value;

  for (i = 0; i < (int)ARRAY_SIZE(warned) && warned[i]; i++)
    if (strcmp(warned[i], key) == 0)
      return fallback;

  if (i < (int)ARRAY_SIZE(warned))
    warned[i] = key;
  DPRINTF(E_WARN, L_MISC, "%s must be %d..%d; using %d\n", key, lo, hi, fallback);
  return fallback;
}

static bool
get_bool_unlocked(const char *key, bool fallback)
{
  json_object *val;

  if (!root)
    return fallback;
  if (!json_object_object_get_ex(root, key, &val))
    return fallback;
  if (!json_object_is_type(val, json_type_boolean))
    return fallback;
  return (bool)json_object_get_boolean(val);
}

bool
config_get_bool(const char *key, bool fallback)
{
  bool ret;

  pthread_mutex_lock(&config_lck);
  ret = get_bool_unlocked(key, fallback);
  pthread_mutex_unlock(&config_lck);
  return ret;
}

int
config_get_strlist_count(const char *key)
{
  json_object *arr;
  int ret = 0;

  pthread_mutex_lock(&config_lck);
  if (root && json_object_object_get_ex(root, key, &arr) && json_object_is_type(arr, json_type_array))
    ret = (int)json_object_array_length(arr);
  pthread_mutex_unlock(&config_lck);
  return ret;
}

const char *
config_get_strlist_item(const char *key, int index)
{
  json_object *arr;
  json_object *item;
  const char *ret = NULL;

  pthread_mutex_lock(&config_lck);
  if (root && json_object_object_get_ex(root, key, &arr) && json_object_is_type(arr, json_type_array)
      && index >= 0 && index < (int)json_object_array_length(arr))
    {
      item = json_object_array_get_idx(arr, index);
      if (item && json_object_is_type(item, json_type_string))
	ret = json_object_get_string(item);
    }
  pthread_mutex_unlock(&config_lck);
  return ret;
}


/* -------------------- Per-device AirPlay accessors ------------------------ */

static json_object *
get_device_obj(const char *device)
{
  json_object *devices;
  json_object *dev;

  if (!root || !device)
    return NULL;
  if (!json_object_object_get_ex(root, "airplay_devices", &devices))
    return NULL;
  if (!json_object_is_type(devices, json_type_object))
    return NULL;
  if (!json_object_object_get_ex(devices, device, &dev))
    return NULL;
  return dev;
}

const char *
config_get_device_str(const char *device, const char *key, const char *fallback)
{
  json_object *dev;
  json_object *val;
  const char *ret = fallback;

  pthread_mutex_lock(&config_lck);
  dev = get_device_obj(device);
  if (dev && json_object_object_get_ex(dev, key, &val)
      && !json_object_is_type(val, json_type_null) && json_object_is_type(val, json_type_string))
    ret = json_object_get_string(val);
  pthread_mutex_unlock(&config_lck);
  return ret;
}

int
config_get_device_int(const char *device, const char *key, int fallback)
{
  json_object *dev;
  json_object *val;
  int ret = fallback;

  pthread_mutex_lock(&config_lck);
  dev = get_device_obj(device);
  if (dev && json_object_object_get_ex(dev, key, &val) && json_object_is_type(val, json_type_int))
    ret = json_object_get_int(val);
  pthread_mutex_unlock(&config_lck);
  return ret;
}

bool
config_get_device_bool(const char *device, const char *key, bool fallback)
{
  json_object *dev;
  json_object *val;
  bool ret = fallback;

  pthread_mutex_lock(&config_lck);
  dev = get_device_obj(device);
  if (dev && json_object_object_get_ex(dev, key, &val) && json_object_is_type(val, json_type_boolean))
    ret = (bool)json_object_get_boolean(val);
  pthread_mutex_unlock(&config_lck);
  return ret;
}

int
config_get_device_reconnect(const char *device)
{
  json_object *dev;
  json_object *val;
  int ret = -1;

  pthread_mutex_lock(&config_lck);
  dev = get_device_obj(device);
  if (dev && json_object_object_get_ex(dev, "reconnect", &val)
      && !json_object_is_type(val, json_type_null) && json_object_is_type(val, json_type_boolean))
    ret = json_object_get_boolean(val) ? 1 : 0;
  pthread_mutex_unlock(&config_lck);
  return ret;
}

static void
config_log_file_state(const char *path, const struct stat *sb)
{
  DPRINTF(E_DBG, L_CONF,
          "Settings file state for '%s': uid=%lu gid=%lu mode=%04o\n",
          path,
          (unsigned long)sb->st_uid,
          (unsigned long)sb->st_gid,
          (unsigned int)(sb->st_mode & 07777));
}

int
config_ensure_exists(const char *path)
{
  struct stat sb;
  json_object *defaults;
  const char *json_str;
  char bak[PATH_MAX];
  int bak_errno;
  int ret;

  config_startup_actions = CONFIG_STARTUP_UNCHANGED;
  DPRINTF(E_DBG, L_CONF, "Checking for settings file '%s'\n", path);

  ret = settings_file_dir_ensure(path);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_CONF, "Could not create the settings directory for '%s': %s\n", path, strerror(-ret));
      return -1;
    }

  ret = stat(path, &sb);
  if (ret == 0)
    {
      DPRINTF(E_DBG, L_CONF, "Settings file already exists: '%s'\n", path);
      return 0;
    }

  if (errno != ENOENT)
    {
      DPRINTF(E_LOG, L_CONF, "Could not stat settings file '%s': %s\n", path, strerror(errno));
      return -1;
    }

  // The previous complete copy, if the file was lost between a backup and a
  // rename
  snprintf(bak, sizeof(bak), "%s%s", path, SETTINGS_FILE_BAK_EXT);
  if (access(bak, F_OK) == 0 && settings_file_copy(bak, path) == 0)
    {
      config_startup_actions |= CONFIG_STARTUP_RESTORED_BACKUP;
      DPRINTF(E_WARN, L_CONF, "Settings file missing, restored from '%s'\n", bak);
      return 0;
    }

  // The settings file used to live under the configuration directory. A start
  // on the default path takes a copy of it and leaves it where it is. A caller
  // that names a file with -c gets that file.
  if (strcmp(path, SETTINGS_FILE) == 0 && stat(SETTINGS_FILE_LEGACY, &sb) == 0 && S_ISREG(sb.st_mode))
    {
      ret = settings_file_copy(SETTINGS_FILE_LEGACY, path);
      if (ret == 0)
	{
	  config_startup_actions |= CONFIG_STARTUP_MIGRATED;
	  DPRINTF(E_LOG, L_CONF, "Settings copied from '%s' to '%s'; the old file is left in place\n", SETTINGS_FILE_LEGACY, path);
	  return 0;
	}
      if (ret == -EINVAL)
	DPRINTF(E_WARN, L_CONF, "Legacy settings file '%s' does not parse; starting from defaults\n", SETTINGS_FILE_LEGACY);
      else
	{
	  DPRINTF(E_LOG, L_CONF, "Could not copy settings from '%s' to '%s': %s\n", SETTINGS_FILE_LEGACY, path, strerror(-ret));
	  return -1;
	}
    }

  DPRINTF(E_WARN, L_CONF, "Settings file missing, creating defaults at '%s'\n", path);

  defaults = config_defaults_build();
  if (!defaults)
    {
      DPRINTF(E_LOG, L_CONF, "Could not build default settings for '%s'\n", path);
      return -1;
    }

  json_str = json_object_to_json_string_ext(defaults, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE);
  if (!json_str)
    {
      DPRINTF(E_LOG, L_CONF, "Failed to serialise settings to JSON\n");
      json_object_put(defaults);
      return -1;
    }

  ret = settings_file_write(path, json_str, strlen(json_str), &bak_errno);
  json_object_put(defaults);
  if (ret < 0)
    {
      DPRINTF(E_LOG, L_CONF, "Could not write settings file '%s': %s\n", path, strerror(-ret));
      return -1;
    }

  config_startup_actions |= CONFIG_STARTUP_BOOTSTRAPPED;
  DPRINTF(E_INFO, L_CONF, "Created default settings file '%s'\n", path);

  return 0;
}

// When started as root, gives the settings directory (only the default one: a
// caller that names another file does not get its directory taken over) and
// the backup file the runtime user as owner, so the daemon can replace the
// settings file after it drops privileges.
static void
config_ensure_companions_access(void)
{
  char dir[PATH_MAX];
  char bak[PATH_MAX];
  struct stat sb;
  char *slash;

  if (geteuid() != (uid_t)0)
    return;

  snprintf(dir, sizeof(dir), "%s", config_path);
  slash = strrchr(dir, '/');
  if (slash && slash != dir)
    {
      *slash = '\0';
      if (strcmp(dir, SETTINGS_DIR) == 0 && stat(dir, &sb) == 0 && S_ISDIR(sb.st_mode))
	{
	  if ((sb.st_uid != runas_uid || sb.st_gid != runas_gid) && chown(dir, runas_uid, runas_gid) < 0)
	    DPRINTF(E_WARN, L_CONF, "Could not change owner/group of settings directory '%s': %s\n", dir, strerror(errno));
	  if ((sb.st_mode & 0777) != SETTINGS_DIR_MODE && chmod(dir, SETTINGS_DIR_MODE) < 0)
	    DPRINTF(E_WARN, L_CONF, "Could not change mode of settings directory '%s': %s\n", dir, strerror(errno));
	}
    }

  snprintf(bak, sizeof(bak), "%s%s", config_path, SETTINGS_FILE_BAK_EXT);
  if (stat(bak, &sb) == 0 && S_ISREG(sb.st_mode))
    {
      if ((sb.st_uid != runas_uid || sb.st_gid != runas_gid) && chown(bak, runas_uid, runas_gid) < 0)
	DPRINTF(E_WARN, L_CONF, "Could not change owner/group of '%s': %s\n", bak, strerror(errno));
      if ((sb.st_mode & 0777) != SETTINGS_FILE_MODE && chmod(bak, SETTINGS_FILE_MODE) < 0)
	DPRINTF(E_WARN, L_CONF, "Could not change mode of '%s': %s\n", bak, strerror(errno));
    }
}

int
config_ensure_access(void)
{
  struct stat sb;
  mode_t desired_mode = SETTINGS_FILE_MODE;
  bool owner_mismatch;
  bool mode_mismatch;
  bool need_repair;
  bool attempted_repair = false;
  int ret;

  if (!config_path)
    return -1;

  config_ensure_companions_access();

  ret = stat(config_path, &sb);
  if (ret < 0)
    {
      DPRINTF(E_WARN, L_CONF, "Could not stat settings file '%s' for access check: %s\n", config_path, strerror(errno));
      return 0;
    }

  if (!S_ISREG(sb.st_mode))
    {
      DPRINTF(E_WARN, L_CONF, "Settings path is not a regular file, skipping access self-heal: '%s'\n", config_path);
      return 0;
    }

  config_log_file_state(config_path, &sb);

  owner_mismatch = (sb.st_uid != runas_uid || sb.st_gid != runas_gid);
  mode_mismatch = ((sb.st_mode & 0777) != desired_mode);
  need_repair = owner_mismatch || mode_mismatch;

  if (!need_repair)
    {
      DPRINTF(E_INFO, L_CONF, "Settings file access already matches runtime user for '%s'\n", config_path);
      return 0;
    }

  if (owner_mismatch)
    {
      DPRINTF(E_WARN, L_CONF,
              "Settings file owner/group does not match runtime user for '%s' (found %lu:%lu, expected %lu:%lu)\n",
              config_path,
              (unsigned long)sb.st_uid,
              (unsigned long)sb.st_gid,
              (unsigned long)runas_uid,
              (unsigned long)runas_gid);
    }

  if (mode_mismatch)
    {
      DPRINTF(E_WARN, L_CONF,
              "Settings file mode for '%s' is %04o, expected %04o\n",
              config_path,
              (unsigned int)(sb.st_mode & 0777),
              (unsigned int)desired_mode);
    }

  if (geteuid() != (uid_t)0)
    {
      DPRINTF(E_WARN, L_CONF, "Settings file access needs repair but process is not running as root; continuing\n");
      return 0;
    }

  if (owner_mismatch)
    {
      ret = chown(config_path, runas_uid, runas_gid);
      attempted_repair = true;
      config_startup_actions |= CONFIG_STARTUP_ACCESS_SELF_HEAL;
      if (ret < 0)
        DPRINTF(E_WARN, L_CONF, "Could not change owner/group of settings file '%s': %s\n", config_path, strerror(errno));
    }

  if (mode_mismatch)
    {
      ret = chmod(config_path, desired_mode);
      attempted_repair = true;
      config_startup_actions |= CONFIG_STARTUP_ACCESS_SELF_HEAL;
      if (ret < 0)
        DPRINTF(E_WARN, L_CONF, "Could not change mode of settings file '%s' to %04o: %s\n",
                config_path, (unsigned int)desired_mode, strerror(errno));
    }

  if (attempted_repair)
    {
      ret = stat(config_path, &sb);
      if (ret == 0)
        {
          config_log_file_state(config_path, &sb);

          owner_mismatch = (sb.st_uid != runas_uid || sb.st_gid != runas_gid);
          mode_mismatch = ((sb.st_mode & 0777) != desired_mode);
          if (!owner_mismatch && !mode_mismatch)
            DPRINTF(E_INFO, L_CONF, "Settings file access self-heal completed for '%s'\n", config_path);
          else
            DPRINTF(E_WARN, L_CONF, "Settings file access still differs from the expected runtime user for '%s'; continuing\n", config_path);
        }
      else
        DPRINTF(E_WARN, L_CONF, "Could not re-stat settings file '%s' after access self-heal: %s\n", config_path, strerror(errno));
    }

  return 0;
}

enum config_startup_actions
config_startup_actions_get(void)
{
  return config_startup_actions;
}

static json_object *
set_device_obj_prepare(const char *device)
{
  json_object *devices;
  json_object *dev;

  if (!root || !device)
    return NULL;

  if (!json_object_object_get_ex(root, "airplay_devices", &devices))
    {
      devices = json_object_new_object();
      if (!devices)
        return NULL;
      json_object_object_add(root, "airplay_devices", devices);
    }

  if (!json_object_object_get_ex(devices, device, &dev))
    {
      dev = json_object_new_object();
      if (!dev)
        return NULL;
      json_object_object_add(devices, device, dev);
    }

  return dev;
}

/* ----------------------- API write-back ----------------------------------- */

// Caller holds config_lck. Returns a private copy of the serialised store and
// sets *seq to its sequence number, or returns NULL.
static char *
config_snapshot_take(uint64_t *seq)
{
  const char *json_str;
  char *copy;

  if (!root || !config_path)
    return NULL;

  json_str = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE);
  if (!json_str)
    {
      DPRINTF(E_LOG, L_CONF, "Failed to serialise settings to JSON\n");
      return NULL;
    }

  copy = strdup(json_str);
  if (copy)
    *seq = ++config_snapshot_seq;

  return copy;
}

// Writes a snapshot to the settings file unless a newer one has already been
// written, and frees it. config_path is only set by config_load() before other
// threads exist and freed by config_unload() after they are gone, so it is
// read here without config_lck. Returns 0 on success (also when a newer
// snapshot made this one unnecessary), -1 when the file could not be written.
static int
config_snapshot_write(char *json, uint64_t seq)
{
  int bak_errno = 0;
  int ret = 0;

  pthread_mutex_lock(&config_write_lck);

  if (seq > config_written_seq)
    {
      DPRINTF(E_DBG, L_CONF, "Writing settings file '%s'\n", config_path);

      ret = settings_file_write(config_path, json, strlen(json), &bak_errno);
      if (ret < 0)
	DPRINTF(E_LOG, L_CONF, "Could not write settings file '%s': %s\n", config_path, strerror(-ret));
      else
	{
	  if (ret > 0)
	    DPRINTF(E_WARN, L_CONF, "Settings written but '%s%s' not refreshed: %s\n", config_path, SETTINGS_FILE_BAK_EXT, strerror(bak_errno));

	  config_written_seq = seq;
	  ret = 0;
	}
    }

  pthread_mutex_unlock(&config_write_lck);

  free(json);
  return ret < 0 ? -1 : 0;
}

// Caller holds config_lck, which is released here: the store is serialised
// under it and the file is written after it is let go. Returns 0 on success.
// Called by worker threads and at startup, never by the player thread.
static int
config_commit_unlock(void)
{
  char *json;
  uint64_t seq = 0;

  json = config_snapshot_take(&seq);
  pthread_mutex_unlock(&config_lck);
  if (!json)
    return -1;

  return config_snapshot_write(json, seq);
}

static uint64_t
config_monotonic_ms(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// Thread: worker
static void
config_flush_cb(void *arg)
{
  char *json = NULL;
  uint64_t seq = 0;
  uint64_t start_ms;
  int ret;

  pthread_mutex_lock(&config_lck);
  config_flush_delay_scheduled = -1;
  if (config_dirty && root)
    {
      json = config_snapshot_take(&seq);
      config_dirty = (json == NULL);
    }
  pthread_mutex_unlock(&config_lck);

  if (!json)
    return;

  start_ms = config_monotonic_ms();
  ret = config_snapshot_write(json, seq);
  if (ret < 0)
    {
      // Keep the change pending so that the next write, or the flush at
      // shutdown, tries again
      pthread_mutex_lock(&config_lck);
      config_dirty = true;
      pthread_mutex_unlock(&config_lck);
      return;
    }

  DPRINTF(E_INFO, L_CONF, "Settings written (deferred, %u ms)\n", (unsigned int)(config_monotonic_ms() - start_ms));
}

// Marks the store as changed and has a worker thread write it after delay_sec,
// unless a write at or before that time is already arranged. Never does I/O on
// the calling thread.
static void
config_flush_request(int delay_sec)
{
  bool schedule;

  pthread_mutex_lock(&config_lck);
  config_dirty = true;
  schedule = (config_flush_delay_scheduled < 0 || delay_sec < config_flush_delay_scheduled);
  if (schedule)
    config_flush_delay_scheduled = delay_sec;
  pthread_mutex_unlock(&config_lck);

  if (!schedule)
    return;

  if (worker_execute(config_flush_cb, NULL, 0, delay_sec) < 0)
    {
      // The change stays pending; the next request or the flush at shutdown
      // writes it
      pthread_mutex_lock(&config_lck);
      config_flush_delay_scheduled = -1;
      pthread_mutex_unlock(&config_lck);
    }
}

// Used by the per-device setters, which the player thread calls. The file is
// written by a worker thread: at once for a pairing key, a moment later for
// learned state, always synced to disk.
int
config_set_device_str(const char *device, const char *key, const char *value)
{
  json_object *dev;

  if (!key)
    return -1;

  pthread_mutex_lock(&config_lck);
  dev = set_device_obj_prepare(device);
  if (!dev)
    {
      pthread_mutex_unlock(&config_lck);
      return -1;
    }

  json_object_object_add(dev, key, value ? json_object_new_string(value) : NULL);

  pthread_mutex_unlock(&config_lck);

  config_flush_request(0);
  return 0;
}

int
config_set_device_int(const char *device, const char *key, int value)
{
  json_object *dev;

  if (!key)
    return -1;

  pthread_mutex_lock(&config_lck);
  dev = set_device_obj_prepare(device);
  if (!dev)
    {
      pthread_mutex_unlock(&config_lck);
      return -1;
    }

  json_object_object_add(dev, key, json_object_new_int(value));

  pthread_mutex_unlock(&config_lck);

  config_flush_request(0);
  return 0;
}

int
config_set_device_int_deferred(const char *device, const char *key, int value)
{
  json_object *dev;

  if (!key)
    return -1;

  pthread_mutex_lock(&config_lck);
  dev = set_device_obj_prepare(device);
  if (!dev)
    {
      pthread_mutex_unlock(&config_lck);
      return -1;
    }

  json_object_object_add(dev, key, json_object_new_int(value));
  pthread_mutex_unlock(&config_lck);

  config_flush_request(CONFIG_FLUSH_DELAY_SEC);
  return 0;
}

int
config_set_str(const char *key, const char *value)
{
  const char *current;
  int changed;
  int ret;

  if (!config_is_api_settable(key))
    return -1;

  pthread_mutex_lock(&config_lck);
  current = get_str_unlocked(key, NULL);
  changed = ((current == NULL && value != NULL)
          || (current != NULL && value == NULL)
          || (current && value && strcmp(current, value) != 0));

  json_object_object_add(root, key, value ? json_object_new_string(value) : NULL);
  ret = config_commit_unlock();
  if (ret == 0 && changed && config_key_requires_restart(key))
    {
      pthread_mutex_lock(&config_lck);
      restart_required_pending = true;
      pthread_mutex_unlock(&config_lck);
    }

  return ret;
}

// Remove a key entirely, rather than storing JSON null (config_set_str()
// with a NULL value would do that instead), so a cleared setting leaves no
// trace in the settings file and readers fall back to their built-in default.
int
config_delete(const char *key)
{
  int changed;
  int ret;

  if (!config_is_api_settable(key))
    return -1;

  pthread_mutex_lock(&config_lck);
  changed = (get_str_unlocked(key, NULL) != NULL);
  json_object_object_del(root, key);
  ret = config_commit_unlock();
  if (ret == 0 && changed && config_key_requires_restart(key))
    {
      pthread_mutex_lock(&config_lck);
      restart_required_pending = true;
      pthread_mutex_unlock(&config_lck);
    }

  return ret;
}

int
config_set_int(const char *key, int value)
{
  int current;
  int ret;

  if (!config_is_api_settable(key))
    return -1;

  if (strcmp(key, "start_buffer_ms") == 0 && (value < 300 || value > 3500))
    return -1;

  if (strcmp(key, "device_removal_grace_period") == 0 && (value < 0 || value > 3600))
    return -1;

  if (strcmp(key, "buffered_encoder_budget") == 0 && (value < 0 || value > 64))
    return -1;

  if (strcmp(key, "upnp_event_port") == 0 && (value < 1024 || value > 65535))
    return -1;

  // Mirrors the accepted sets pipe.c enforces at init (pipe.c ~1467/1474);
  // rejecting bad values here stops the API from persisting a config that
  // would make pipe_setup() DPRINTF(E_FATAL) and abort startup.
  if (strcmp(key, "pipe_sample_rate") == 0
      && value != 44100 && value != 48000 && value != 88200 && value != 96000)
    return -1;

  if (strcmp(key, "pipe_bits_per_sample") == 0 && value != 16 && value != 32)
    return -1;

  // loglevel follows the requested severity, clamped to the supported range
  // instead of being rejected, so the persisted value always matches what
  // logger_severity_set() will actually apply (no config/runtime divergence).
  if (strcmp(key, "loglevel") == 0)
    value = (value < E_FATAL) ? E_FATAL : (value > E_SPAM ? E_SPAM : value);

  pthread_mutex_lock(&config_lck);
  current = get_int_unlocked(key, INT_MIN);
  json_object_object_add(root, key, json_object_new_int(value));
  ret = config_commit_unlock();
  if (ret == 0 && current != value && config_key_requires_restart(key))
    {
      pthread_mutex_lock(&config_lck);
      restart_required_pending = true;
      pthread_mutex_unlock(&config_lck);
    }

  return ret;
}

int
config_set_bool(const char *key, bool value)
{
  bool current;
  int ret;

  if (!config_is_api_settable(key))
    return -1;

  pthread_mutex_lock(&config_lck);
  current = get_bool_unlocked(key, !value);
  json_object_object_add(root, key, json_object_new_boolean(value));
  ret = config_commit_unlock();
  if (ret == 0 && current != value && config_key_requires_restart(key))
    {
      pthread_mutex_lock(&config_lck);
      restart_required_pending = true;
      pthread_mutex_unlock(&config_lck);
    }

  return ret;
}

bool
config_restart_required_get(void)
{
  bool ret;

  pthread_mutex_lock(&config_lck);
  ret = restart_required_pending;
  pthread_mutex_unlock(&config_lck);
  return ret;
}


/* ----------------------- Load / unload ------------------------------------ */

/*
 * Fill in any settings keys absent from the loaded file with their built-in
 * defaults, then persist the result. This migrates a settings file written by
 * an older version forward as new keys are introduced, so every reader
 * (playback, JSON API) sees one consistent source of truth in the file instead
 * of relying on per-call fallbacks. Existing values are never changed - only
 * missing top-level keys are added; nested objects such as airplay_devices are
 * added whole when absent but not merged into. Runs once at startup, before any
 * other thread exists (so the unlocked accessors are safe), and writes the file
 * only when a key was actually added.
 */
static int
config_heal_defaults(void)
{
  json_object *defaults;
  json_object *existing;
  int added = 0;

  if (!root)
    return -1;

  defaults = config_defaults_build();
  if (!defaults)
    {
      DPRINTF(E_LOG, L_CONF, "Could not build defaults for settings self-heal\n");
      return -1;
    }

  json_object_object_foreach(defaults, key, val)
    {
      if (json_object_object_get_ex(root, key, &existing))
        continue;

      // json_object_get() takes an extra ref so the value outlives the
      // defaults tree freed below; root then owns it.
      json_object_object_add(root, key, json_object_get(val));
      added++;
      DPRINTF(E_INFO, L_CONF, "Settings self-heal: added missing key '%s'\n", key);
    }

  json_object_put(defaults);

  if (added == 0)
    return 0;

  config_startup_actions |= CONFIG_STARTUP_KEYS_HEALED;
  DPRINTF(E_WARN, L_CONF, "Settings file was missing %d key(s); writing defaults to '%s'\n", added, config_path);

  pthread_mutex_lock(&config_lck);
  return config_commit_unlock();
}

int
config_load(const char *path)
{
  char hostname[HOST_NAME_MAX + 1];
  struct passwd *pw;
  const char *uid;
  bool from_backup;

  config_path = strdup(path);
  if (!config_path)
    {
      fprintf(stderr, "config: out of memory\n");
      return -1;
    }

  root = settings_file_load(path, &from_backup);
  if (!root)
    {
      fprintf(stderr, "config: could not parse '%s' or '%s%s'\n", path, path, SETTINGS_FILE_BAK_EXT);
      free(config_path);
      config_path = NULL;
      return -1;
    }

  if (from_backup)
    {
      // The logger is not set up yet, so this goes to stderr like the other
      // messages here
      config_startup_actions |= CONFIG_STARTUP_RESTORED_BACKUP;
      fprintf(stderr, "config: '%s' did not parse, using '%s%s'\n", path, path, SETTINGS_FILE_BAK_EXT);
    }

  restart_required_pending = false;
  config_startup_actions &= ~CONFIG_STARTUP_ACCESS_SELF_HEAL;

  // libhash: stable 64-bit identity derived from hostname, used as the
  // AirPlay device ID (Client-Instance / DACP-ID headers, PTP clock seed).
  if (gethostname(hostname, sizeof(hostname)) < 0)
    strncpy(hostname, "localhost", sizeof(hostname) - 1);
  libhash = murmur_hash64(hostname, strlen(hostname), 0);

  // Resolve the uid to run as. config_load() runs before any other thread
  // exists, so the unlocked getter is fine here.
  uid = get_str_unlocked("uid", "owntone");
  pw = getpwnam(uid);
  if (!pw)
    {
      fprintf(stderr, "config: could not look up user '%s': %s\n", uid, strerror(errno));
      json_object_put(root);
      root = NULL;
      free(config_path);
      config_path = NULL;
      return -1;
    }

  runas_uid = pw->pw_uid;
  runas_gid = pw->pw_gid;

  // Migrate a file from an older version forward by writing any missing keys.
  // The write happens as root here; config_ensure_access() (called next from
  // main) restores the intended owner and mode on the rewritten file.
  config_heal_defaults();

  // A file read from the backup is rewritten now, so that the next start finds
  // a good main file
  if (from_backup && !(config_startup_actions & CONFIG_STARTUP_KEYS_HEALED))
    {
      pthread_mutex_lock(&config_lck);
      config_commit_unlock();
    }

  return 0;
}

/*
 * Reload JSON from the same file used by config_load().
 * Does not re-derive libhash or runas_uid — only refreshes the key/value store.
 * Returns 0 on success, -1 if no path is set or the file cannot be parsed.
 */
int
config_reload(void)
{
  json_object *new_root;

  if (!config_path)
    return -1;

  new_root = json_object_from_file(config_path);
  if (!new_root)
    {
      DPRINTF(E_LOG, L_CONF, "config_reload: could not parse '%s'\n", config_path);
      return -1;
    }

  pthread_mutex_lock(&config_lck);
  if (root)
    json_object_put(root);
  root = new_root;
  pthread_mutex_unlock(&config_lck);
  return 0;
}

void
config_unload(void)
{
  char *json = NULL;
  uint64_t seq = 0;

  // Changes that were left for a worker thread to write are written now,
  // since no worker thread is left to do it
  pthread_mutex_lock(&config_lck);
  if (config_dirty && root)
    {
      json = config_snapshot_take(&seq);
      config_dirty = (json == NULL);
    }
  pthread_mutex_unlock(&config_lck);

  if (json)
    config_snapshot_write(json, seq);

  pthread_mutex_lock(&config_lck);
  config_dirty = false;
  config_flush_delay_scheduled = -1;
  if (root)
    {
      json_object_put(root);
      root = NULL;
    }
  free(config_path);
  config_path = NULL;
  restart_required_pending = false;
  config_startup_actions = CONFIG_STARTUP_UNCHANGED;
  pthread_mutex_unlock(&config_lck);
}
