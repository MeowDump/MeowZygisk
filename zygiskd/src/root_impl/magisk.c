#include <stdlib.h>
#include <string.h>

#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <linux/limits.h>

#include "magisk.h"

#include "../utils.h"
#include "common.h"

#define SBIN_MAGISK LP_SELECT("/sbin/magisk32", "/sbin/magisk64")
#define BITLESS_SBIN_MAGISK "/sbin/magisk"
#define DEBUG_RAMDISK_MAGISK LP_SELECT("/debug_ramdisk/magisk32", "/debug_ramdisk/magisk64")
#define BITLESS_DEBUG_RAMDISK_MAGISK "/debug_ramdisk/magisk"

/* INFO: Longest path */
static char path_to_magisk[sizeof(DEBUG_RAMDISK_MAGISK)] = { 0 };

void magisk_get_existence(struct root_impl_state *state) {
  const char *magisk_files[] = {
    SBIN_MAGISK,
    BITLESS_SBIN_MAGISK,
    DEBUG_RAMDISK_MAGISK,
    BITLESS_DEBUG_RAMDISK_MAGISK
  };

  for (size_t i = 0; i < sizeof(magisk_files) / sizeof(magisk_files[0]); i++) {
    if (access(magisk_files[i], F_OK) != 0) continue;

    strcpy(path_to_magisk, magisk_files[i]);

    break;
  }

  if (path_to_magisk[0] == '\0') {
    state->state = Inexistent;

    return;
  }

  const char *argv[] = { "magisk", "-V", NULL };

  char magisk_version[32];
  if (!exec_command(magisk_version, sizeof(magisk_version), (const char *)path_to_magisk, argv)) {
    LOGE("Failed to execute magisk binary: %s", strerror(errno));

    state->state = Abnormal;

    return;
  }

  if (atoi(magisk_version) >= MIN_MAGISK_VERSION) state->state = Supported;
  else state->state = TooOld;
}

bool magisk_uid_granted_root(uid_t uid) {
  char sqlite_cmd[256];
  snprintf(sqlite_cmd, sizeof(sqlite_cmd), "select 1 from policies where uid=%u and policy=2 limit 1", (unsigned int)uid);

  const char *const argv[] = { "magisk", "--sqlite", sqlite_cmd, NULL };

  char result[32];
  if (!exec_command(result, sizeof(result), (const char *)path_to_magisk, argv)) {
    LOGE("Failed to execute magisk binary: %s", strerror(errno));

    return false;
  }

  return result[0] != '\0';
}

bool magisk_uid_should_umount(const char *const process) {
  /* INFO: The process name comes from the client, so it is embedded as a SQL string
             literal with single quotes doubled, never as raw SQL. Every character may
             need escaping, hence twice PROCESS_NAME_MAX_LEN. */
  char escaped_process[PROCESS_NAME_MAX_LEN * 2];
  size_t out = 0;
  for (size_t i = 0; process[i] != '\0' && i < PROCESS_NAME_MAX_LEN - 1; i++) {
    if (process[i] == '\'') escaped_process[out++] = '\'';
    escaped_process[out++] = process[i];
  }
  escaped_process[out] = '\0';

  char sqlite_cmd[64 + sizeof(escaped_process)];
  /* INFO: Find if process string starts with any data in "process" column */
  snprintf(sqlite_cmd, sizeof(sqlite_cmd), "SELECT 1 FROM denylist WHERE '%s' LIKE process || '%%' LIMIT 1", escaped_process);

  const char *const argv[] = { "magisk", "--sqlite", sqlite_cmd, NULL };

  char result[sizeof("1=1")];
  if (!exec_command(result, sizeof(result), (const char *)path_to_magisk, argv)) {
    LOGE("Failed to execute magisk binary: %s", strerror(errno));

    return false;
  }

  return result[0] != '\0';
}

static bool manager_package_matches_uid(uid_t uid, const char *package_name) {
  if (package_name == NULL || package_name[0] == '\0') return false;

  unsigned int user_id = (unsigned int)uid / 100000u;

  char data_path[PATH_MAX];
  int path_len = snprintf(data_path, sizeof(data_path),
                          "/data/user_de/%u/%s", user_id, package_name);
  if (path_len < 0 || (size_t)path_len >= sizeof(data_path)) return false;

  struct stat st;
  if (stat(data_path, &st) == -1) {
    if (errno != ENOENT) {
      LOGE("Failed to stat %s: %s", data_path, strerror(errno));
    }

    return false;
  }

  return st.st_uid == uid;
}

bool magisk_uid_is_manager(uid_t uid) {
  const char *const argv[] = {
    "magisk", "--sqlite",
    "select value from strings where key=\"requester\" limit 1",
    NULL
  };

  char output[128] = { 0 };
  if (!exec_command(output, sizeof(output), (const char *)path_to_magisk, argv)) {
    LOGE("Failed to execute magisk binary: %s", strerror(errno));
    return false;
  }

  if (strncmp(output, "value=", strlen("value=")) == 0) {
    const char *requester = output + strlen("value=");
    if (manager_package_matches_uid(uid, requester)) {
      LOGI("Detected Magisk Manager package: %s (uid=%u)", requester, uid);
      return true;
    }
  }

  static const char *const known_manager_packages[] = {
    "com.topjohnwu.magisk",
    "io.github.vvb2060.magisk",
    "io.github.seyud.weave"
  };

  for (size_t i = 0;
       i < sizeof(known_manager_packages) / sizeof(known_manager_packages[0]);
       i++) {
    const char *package_name = known_manager_packages[i];

    if (manager_package_matches_uid(uid, package_name)) {
      LOGI("Detected Magisk Manager package: %s (uid=%u)", package_name, uid);
      return true;
    }
  }

  return false;
}
