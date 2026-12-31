#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <linux/limits.h>
#include <unistd.h>

#include "constants.h"
#include "root_impl/common.h"
#include "utils.h"

struct Module {
  char *name;
  int lib_fd;
  int companion;
};

struct Context {
  struct Module *modules;
  size_t len;
};

#define PATH_MODULES_DIR "/data/adb/modules"
#define TMP_PATH "/data/adb/rezygisk"
#define CONTROLLER_SOCKET TMP_PATH "/init_monitor"
#define PATH_CP_NAME LP_SELECT("rezygisk_cp32", "rezygisk_cp64")
#define ZYGISKD_FILE PATH_MODULES_DIR "/rezygisk/bin/zygiskd" LP_SELECT("32", "64")
#define ZYGISKD_PATH "/data/adb/modules/rezygisk/bin/zygiskd" LP_SELECT("32", "64")
#define MAX_MODULE_NAME 128
#define MEOW_WHEEL_MODULE_NAME "meow-wheel"
#define CONTROLLER_MESSAGE_MAX 65536
#define CLIENT_TIMEOUT_SEC 10

#ifdef __aarch64__
  #define ARCH_STR "arm64-v8a"
#elif __arm__
  #define ARCH_STR "armeabi-v7a"
#elif __x86_64__
  #define ARCH_STR "x86_64"
#elif __i386__
  #define ARCH_STR "x86"
#else
  #error "Unsupported architecture"
  #define ARCH_STR "unknown"
#endif

static bool valid_module_name(const char *name) {
  if (name == NULL || name[0] == '\0') return false;

  size_t len = strnlen(name, MAX_MODULE_NAME + 1);
  if (len == 0 || len > MAX_MODULE_NAME) return false;

  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)name[i];
    if (!((c >= 'a' && c <= 'z') ||
          (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') ||
          c == '_' || c == '-' || c == '.')) {
      return false;
    }
  }

  return true;
}

static bool valid_module_library(const char *path, int *fd_out) {
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd == -1) return false;

  struct stat st;
  if (fstat(fd, &st) == -1 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
    close(fd);
    return false;
  }

  *fd_out = fd;
  return true;
}

static void load_modules(struct Context *restrict context) {
  context->len = 0;
  context->modules = NULL;

  size_t module_limit = REZYGISK_MAX_MODULES - 1;

  DIR *dir = opendir(PATH_MODULES_DIR);
  if (dir == NULL) {
    LOGE("Failed opening modules directory: %s.", PATH_MODULES_DIR);
    return;
  }

  LOGI("Loading modules for architecture: " ARCH_STR);

  struct dirent *entry;
  while ((entry = readdir(dir)) != NULL) {
    if (context->len >= module_limit) {
      LOGW("Module limit reached: %zu", module_limit);
      break;
    }

    if (entry->d_name[0] == '.' ||
        strcmp(entry->d_name, "rezygisk") == 0 ||
        strcmp(entry->d_name, MEOW_WHEEL_MODULE_NAME) == 0 ||
        strcmp(entry->d_name, "treat_wheel") == 0 ||
        !valid_module_name(entry->d_name)) {
      continue;
    }

    char module_dir[PATH_MAX];
    char so_path[PATH_MAX];
    char disabled[PATH_MAX];
    int written = snprintf(module_dir, sizeof(module_dir), "%s/%s", PATH_MODULES_DIR, entry->d_name);
    if (written < 0 || (size_t)written >= sizeof(module_dir)) continue;

    struct stat module_st;
    if (lstat(module_dir, &module_st) == -1 || !S_ISDIR(module_st.st_mode)) continue;

    written = snprintf(so_path, sizeof(so_path), "%s/zygisk/" ARCH_STR ".so", module_dir);
    if (written < 0 || (size_t)written >= sizeof(so_path)) continue;

    written = snprintf(disabled, sizeof(disabled), "%s/disable", module_dir);
    if (written < 0 || (size_t)written >= sizeof(disabled)) continue;

    if (access(disabled, F_OK) == 0) continue;

    int lib_fd = -1;
    if (!valid_module_library(so_path, &lib_fd)) continue;

    struct Module *tmp_modules = realloc(context->modules, (context->len + 1) * sizeof(struct Module));
    if (tmp_modules == NULL) {
      LOGE("Failed reallocating memory for modules.");
      close(lib_fd);
      break;
    }
    context->modules = tmp_modules;

    context->modules[context->len].name = strdup(entry->d_name);
    if (context->modules[context->len].name == NULL) {
      LOGE("Failed to allocate module name for \"%s\": %s", entry->d_name, strerror(errno));
      close(lib_fd);
      break;
    }

    context->modules[context->len].lib_fd = lib_fd;
    context->modules[context->len].companion = -1;
    context->len++;
  }

  closedir(dir);

  {
    struct Module *tmp_modules = realloc(context->modules, (context->len + 1) * sizeof(struct Module));
    if (tmp_modules == NULL) {
      LOGE("Failed reallocating memory for integrated Meow Wheel.");
    } else {
      context->modules = tmp_modules;
      context->modules[context->len].name = strdup(MEOW_WHEEL_MODULE_NAME);
      if (context->modules[context->len].name == NULL) {
        LOGE("Failed to allocate integrated Meow Wheel module name: %s", strerror(errno));
      } else {
        context->modules[context->len].lib_fd = -1;
        context->modules[context->len].companion = -1;
        context->len++;
        LOGI("Registered built-in Meow Wheel module.");
      }
    }
  }
}
static void free_modules(struct Context *restrict context) {
  for (size_t i = 0; i < context->len; i++) {
    free(context->modules[i].name);
    if (context->modules[i].companion >= 0) close(context->modules[i].companion);
    if (context->modules[i].lib_fd >= 0) close(context->modules[i].lib_fd);
  }

  free(context->modules);
}

struct controller_message {
  uint8_t data[CONTROLLER_MESSAGE_MAX];
  size_t len;
  bool overflow;
};

static void controller_message_put(struct controller_message *message, const void *data, size_t len) {
  if (message->overflow || len > sizeof(message->data) - message->len) {
    message->overflow = true;

    return;
  }

  memcpy(message->data + message->len, data, len);
  message->len += len;
}

static void controller_message_put_string(struct controller_message *message, const char *str) {
  uint32_t len = (uint32_t)strlen(str);
  controller_message_put(message, &len, sizeof(len));
  controller_message_put(message, str, len);
}

/* INFO: Each message is sent as a single datagram, so that messages from the 32-bit
           and 64-bit daemons can never be interleaved in the monitor. */
static bool controller_message_send(const struct controller_message *message) {
  if (message->overflow) {
    LOGE("Controller message exceeds %d bytes, not sending it", CONTROLLER_MESSAGE_MAX);

    return false;
  }

  unix_datagram_sendto(CONTROLLER_SOCKET, message->data, message->len);

  return true;
}

static void set_socket_timeout(int fd, time_t seconds) {
  struct timeval timeout = { .tv_sec = seconds, .tv_usec = 0 };
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

static int create_daemon_socket(void) {
  set_socket_create_context("u:r:zygote:s0");

  return unix_listener_from_path(PATH_CP_NAME);
}

static int spawn_companion(char *restrict argv[], char *restrict name, int lib_fd) {
  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == -1) {
    LOGE("Failed creating socket pair: %s", strerror(errno));

    return -1;
  }

  int daemon_fd = sockets[0];
  int companion_fd = sockets[1];

  pid_t pid = fork();
  if (pid < 0) {
    LOGE("Failed forking companion: %s", strerror(errno));

    close(companion_fd);
    close(daemon_fd);

    return -1;
  }

  if (pid > 0) {
    close(companion_fd);

    int status = 0;
    while (waitpid(pid, &status, 0) == -1 && errno == EINTR);

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      LOGE("Companion launcher for \"%s\" exited with status %d", name, status);

      close(daemon_fd);

      return -1;
    }

    if (write_string(daemon_fd, name) == -1) {
      LOGE("Failed writing module name.");

      close(daemon_fd);

      return -1;
    }

    if (lib_fd >= 0 && write_fd(daemon_fd, lib_fd) == -1) {
      LOGE("Failed sending library fd.");

      close(daemon_fd);

      return -1;
    }

    uint8_t response = 0;
    ssize_t ret = read_uint8_t(daemon_fd, &response);
    if (ret <= 0) {
      LOGE("Failed reading companion response.");

      close(daemon_fd);

      return -1;
    }

    switch (response) {
      /* INFO: Even without any entry, we should still just deal with it */
      case 0: {
        close(daemon_fd);

        return -2;
      }
      case 1: { return daemon_fd; }
      /* INFO: Any other response is a protocol error, so the socket is of no further
                 use and must be closed to avoid leaking the descriptor. */
      default: {
        close(daemon_fd);

        return -1;
      }
    }
  /* INFO: if pid == 0: */
  }

  close(daemon_fd);

  /* INFO: There is no case where this will fail with a valid fd. */
  /* INFO: Remove FD_CLOEXEC flag to avoid closing upon exec */
  if (fcntl(companion_fd, F_SETFD, 0) == -1) {
    LOGE("Failed removing FD_CLOEXEC flag: %s", strerror(errno));

    close(companion_fd);

    exit(1);
  }

  char *process = argv[0];
  char nice_name[256];
  char *last = strrchr(process, '/');
  if (last == NULL) {
    snprintf(nice_name, sizeof(nice_name), "%s", process);
  } else {
    snprintf(nice_name, sizeof(nice_name), "%s", last + 1);
  }

  char process_name[256];
  snprintf(process_name, sizeof(process_name), "%s-%s", nice_name, name);

  char companion_fd_str[32];
  snprintf(companion_fd_str, sizeof(companion_fd_str), "%d", companion_fd);

  char companion[] = "companion";
  char *eargv[] = { process_name, companion, companion_fd_str, NULL };
  if (non_blocking_execv(ZYGISKD_PATH, eargv) == -1) {
    LOGE("Failed executing companion: %s", strerror(errno));

    close(companion_fd);

    exit(1);
  }

  exit(0);
}

/* WARNING: Dynamic memory based */
void zygiskd_start(char *restrict argv[]) {
  /* INFO: When implementation is None or Multiple, it won't set the values
            for the context, causing it to have garbage values. In response
            to that, "= { 0 }" is used to ensure that the values are clean. */
  struct Context context = { 0 };

  struct root_impl impl;
  get_impl(&impl);
  if (impl.impl == None || impl.impl == Multiple) {
    const char *msg = NULL;
    if (impl.impl == None) msg = "Unsupported environment: Unknown root implementation";
    else msg = "Unsupported environment: Multiple root implementations found";

    LOGE("%s", msg);

    struct controller_message message = { .len = 0 };
    controller_message_put(&message, &(uint8_t){ DAEMON_SET_ERROR_INFO }, sizeof(uint8_t));
    controller_message_put_string(&message, msg);
    controller_message_send(&message);

    exit(EXIT_FAILURE);
  } else {
    load_modules(&context);

    char impl_name[LONGEST_ROOT_IMPL_NAME];
    stringify_root_impl_name(impl, impl_name);

    struct controller_message message = { .len = 0 };
    controller_message_put(&message, &(uint8_t){ DAEMON_SET_INFO }, sizeof(uint8_t));
    controller_message_put_string(&message, impl_name);

    uint32_t modules_len = (uint32_t)context.len;
    controller_message_put(&message, &modules_len, sizeof(modules_len));

    for (size_t i = 0; i < context.len; i++) {
      controller_message_put_string(&message, context.modules[i].name);
    }

    if (controller_message_send(&message)) {
      LOGI("Sent root implementation and modules information to controller socket");
    }
  }

  int socket_fd = create_daemon_socket();
  if (socket_fd == -1) {
    LOGE("Failed creating daemon socket");

    free_modules(&context);

    root_impl_cleanup();

    return;
  }

  struct sigaction sa = { .sa_handler = SIG_IGN };
  sigaction(SIGPIPE, &sa, NULL);

  bool first_process = true;
  while (1) {
    int client_fd = accept4(socket_fd, NULL, NULL, SOCK_CLOEXEC);
    if (client_fd == -1) {
      if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN) continue;

      LOGE("accept: %s", strerror(errno));

      if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
        sleep(1);

        continue;
      }

      break;
    }

    /* INFO: A client that stalls must not be able to block the daemon forever. */
    set_socket_timeout(client_fd, CLIENT_TIMEOUT_SEC);

    uint8_t action8 = 0;
    ssize_t len = read_uint8_t(client_fd, &action8);
    if (len != (ssize_t)sizeof(action8)) {
      if (len == -1) LOGE("read action: %s", strerror(errno));

      close(client_fd);

      continue;
    }

    enum DaemonSocketAction action = (enum DaemonSocketAction)action8;

    switch (action) {
      case ZygoteInjected: {
        unix_datagram_sendto(CONTROLLER_SOCKET, &(uint8_t){ ZYGOTE_INJECTED }, sizeof(uint8_t));

        break;
      }
      case ZygoteRestart: {
        for (size_t i = 0; i < context.len; i++) {
          if (context.modules[i].companion <= -1) continue;

          close(context.modules[i].companion);
          context.modules[i].companion = -1;
        }

        break;
      }
      case GetProcessFlags: {
        uint32_t uid = 0;
        ssize_t ret = read_uint32_t(client_fd, &uid);
        ASSURE_SIZE_READ("GetProcessFlags", "uid", ret, sizeof(uid), break);

        /* INFO: Only used for Magisk, as it saves process names and not UIDs. */
        char process[PROCESS_NAME_MAX_LEN];
        ret = read_string(client_fd, process, sizeof(process));
        if (ret == -1) {
          LOGE("Failed reading process name.");

          break;
        }

        uint32_t flags = 0;
        if (first_process) {
          flags |= PROCESS_IS_FIRST_STARTED;

          first_process = false;
        }

        if (uid_is_manager(uid)) {
          flags |= PROCESS_IS_MANAGER;
        } else {
          if (uid_granted_root(uid)) {
            flags |= PROCESS_GRANTED_ROOT;
          }
          if (uid_should_umount(uid, (const char *const)process)) {
            flags |= PROCESS_ON_DENYLIST;
          }
        }

        switch (impl.impl) {
          case None: { break; }
          case Multiple: { break; }
          case KernelSU: {
            flags |= PROCESS_ROOT_IS_KSU;

            break;
          }
          case APatch: {
            flags |= PROCESS_ROOT_IS_APATCH;

            break;
          }
          case Magisk: {
            flags |= PROCESS_ROOT_IS_MAGISK;

            break;
          }
        }

        ret = write_uint32_t(client_fd, flags);
        ASSURE_SIZE_WRITE("GetProcessFlags", "flags", ret, sizeof(flags), break);

        break;
      }
      case GetInfo: {
        uint32_t flags = 0;

        switch (impl.impl) {
          case None: { break; }
          case Multiple: { break; }
          case KernelSU: {
            flags |= PROCESS_ROOT_IS_KSU;

            break;
          }
          case APatch: {
            flags |= PROCESS_ROOT_IS_APATCH;

            break;
          }
          case Magisk: {
            flags |= PROCESS_ROOT_IS_MAGISK;

            break;
          }
        }

        ssize_t ret = write_uint32_t(client_fd, flags);
        ASSURE_SIZE_WRITE("GetInfo", "flags", ret, sizeof(flags), break);

        /* TODO: Use pid_t */
        uint32_t pid = (uint32_t)getpid();
        ret = write_uint32_t(client_fd, pid);
        ASSURE_SIZE_WRITE("GetInfo", "pid", ret, sizeof(pid), break);

        size_t modules_len = context.len;
        ret = write_size_t(client_fd, modules_len);
        ASSURE_SIZE_WRITE("GetInfo", "modules_len", ret, sizeof(modules_len), break);

        for (size_t i = 0; i < modules_len; i++) {
          ret = write_string(client_fd, context.modules[i].name);
          if (ret == -1) {
            LOGE("Failed writing module name.");

            break;
          }
        }

        break;
      }
      case ReadModules: {
        size_t clen = context.len;
        ssize_t ret = write_size_t(client_fd, clen);
        ASSURE_SIZE_WRITE("ReadModules", "len", ret, sizeof(clen), break);

        for (size_t i = 0; i < clen; i++) {
          char lib_path[PATH_MAX];
          if (strcmp(context.modules[i].name, MEOW_WHEEL_MODULE_NAME) == 0) {
            snprintf(lib_path, sizeof(lib_path), "@builtin/meow-wheel");
          } else {
            snprintf(lib_path, sizeof(lib_path), "/data/adb/modules/%s/zygisk/" ARCH_STR ".so", context.modules[i].name);
          }

          if (write_string(client_fd, lib_path) == -1) {
            LOGE("Failed writing module path.");

            break;
          }
        }

        break;
      }
      case RequestCompanionSocket: {
        size_t index = 0;
        ssize_t ret = read_size_t(client_fd, &index);
        ASSURE_SIZE_READ("RequestCompanionSocket", "index", ret, sizeof(index), break);

        if (index >= context.len) {
          LOGE("Invalid module index: %zu", index);

          ret = write_uint8_t(client_fd, 0);
          ASSURE_SIZE_WRITE("RequestCompanionSocket", "response", ret, sizeof(uint8_t), break);

          break;
        }

        struct Module *module = &context.modules[index];
        if (module->companion >= 0) {
          if (!check_unix_socket(module->companion, false)) {
            LOGE(" - Companion for module \"%s\" crashed", module->name);

            close(module->companion);
            module->companion = -1;
          }
        }

        if (module->companion <= -1) {
          module->companion = spawn_companion(argv, module->name, module->lib_fd);

          if (module->companion >= 0) {
            LOGI(" - Spawned companion for \"%s\": %d", module->name, module->companion);
          } else if (module->companion == -2) {
            LOGE(" - No companion spawned for \"%s\" because it has no entry.", module->name);
          } else {
            LOGE(" - Failed to spawn companion for \"%s\": %s", module->name, strerror(errno));
          }
        }

        /*
          INFO: Companion already exists or was created. In any way,
                 it should be in the while loop to receive fds now,
                 so just sending the file descriptor of the client is
                 safe.
        */
        if (module->companion >= 0) {
          LOGI(" - Sending companion fd socket of module \"%s\"", module->name);

          /* INFO: The socket is shared with the companion, which may block on it indefinitely. */
          set_socket_timeout(client_fd, 0);

          if (write_fd(module->companion, client_fd) == -1) {
            LOGE(" - Failed to send companion fd socket of module \"%s\"", module->name);

            ret = write_uint8_t(client_fd, 0);
            ASSURE_SIZE_WRITE("RequestCompanionSocket", "response", ret, sizeof(uint8_t), break);

            close(module->companion);
            module->companion = -1;
          }
        } else {
          LOGE(" - Failed to spawn companion for module \"%s\"", module->name);

          ret = write_uint8_t(client_fd, 0);
          ASSURE_SIZE_WRITE("RequestCompanionSocket", "response", ret, sizeof(uint8_t), break);
        }

        break;
      }
      case GetModuleDir: {
        size_t index = 0;
        ssize_t ret = read_size_t(client_fd, &index);
        ASSURE_SIZE_READ("GetModuleDir", "index", ret, sizeof(index), break);

        if (index >= context.len) {
          LOGE("Invalid module index: %zu", index);

          ret = write_uint8_t(client_fd, 0);
          ASSURE_SIZE_WRITE("GetModuleDir", "response", ret, sizeof(uint8_t), break);

          break;
        }

        char module_dir[PATH_MAX];
        if (strcmp(context.modules[index].name, MEOW_WHEEL_MODULE_NAME) == 0) {
          snprintf(module_dir, sizeof(module_dir), "%s/rezygisk/meow-wheel", PATH_MODULES_DIR);
        } else {
          snprintf(module_dir, sizeof(module_dir), "%s/%s", PATH_MODULES_DIR, context.modules[index].name);
        }

        int fd = open(module_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd == -1) {
          LOGE("Failed opening module directory \"%s\": %s", module_dir, strerror(errno));

          break;
        }

        if (write_fd(client_fd, fd) == -1) {
          LOGE("Failed sending module directory \"%s\" fd: %s", module_dir, strerror(errno));

          close(fd);

          break;
        }

        close(fd);

        break;
      }
      case UpdateMountNamespace: {
        pid_t pid = 0;
        ssize_t ret = read_uint32_t(client_fd, (uint32_t *)&pid);
        ASSURE_SIZE_READ("UpdateMountNamespace", "pid", ret, sizeof(pid), break);

        uint8_t mns_state = 0;
        ret = read_uint8_t(client_fd, &mns_state);
        ASSURE_SIZE_READ("UpdateMountNamespace", "mns_state", ret, sizeof(mns_state), break);

        uint32_t our_pid = (uint32_t)getpid();
        ret = write_uint32_t(client_fd, our_pid);
        ASSURE_SIZE_WRITE("UpdateMountNamespace", "our_pid", ret, sizeof(our_pid), break);

        if ((enum MountNamespaceState)mns_state == Clean)
          save_mns_fd(pid, Mounted, impl);

        int ns_fd = save_mns_fd(pid, (enum MountNamespaceState)mns_state, impl);
        if (ns_fd == -1) {
          LOGE("Failed to save mount namespace fd for pid %d: %s", pid, strerror(errno));

          ret = write_uint32_t(client_fd, (uint32_t)0);
          ASSURE_SIZE_WRITE("UpdateMountNamespace", "ns_fd", ret, sizeof(ns_fd), break);

          break;
        }

        ret = write_uint32_t(client_fd, (uint32_t)ns_fd);
        ASSURE_SIZE_WRITE("UpdateMountNamespace", "ns_fd", ret, sizeof(ns_fd), break);

        break;
      }
      case RemoveModule: {
        size_t index = 0;
        ssize_t ret = read_size_t(client_fd, &index);
        ASSURE_SIZE_READ("RemoveModule", "index", ret, sizeof(index), break);

        if (index >= context.len) {
          LOGE("Invalid module index: %zu", index);

          ret = write_uint8_t(client_fd, 0);
          ASSURE_SIZE_WRITE("RemoveModule", "response", ret, sizeof(uint8_t), break);

          break;
        }

        struct Module *module = &context.modules[index];
        if (module->companion >= 0) {
          close(module->companion);
          module->companion = -1;
        }

        /* INFO: The Zygote library only asks for a module's removal when it failed to load it
                   there, so remember that for the WebUI, which would otherwise keep showing the
                   module as injected. One "<bits> <module>" line per failure. */
        if (module->name) {
          int failed_fd = open(TMP_PATH "/load_failed", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
          if (failed_fd >= 0) {
            dprintf(failed_fd, "%s %s\n", LP_SELECT("32", "64"), module->name);
            close(failed_fd);
          }
        }

        free(module->name);
        module->name = NULL;

        if (module->lib_fd >= 0) {
          close(module->lib_fd);
          module->lib_fd = -1;
        }

        memmove(&context.modules[index], &context.modules[index + 1], (context.len - index - 1) * sizeof(struct Module));
        context.len--;

        ret = write_uint8_t(client_fd, 1);
        ASSURE_SIZE_WRITE("RemoveModule", "response", ret, sizeof(uint8_t), break);

        break;
      }
    }

    close(client_fd);
  }

  close(socket_fd);
  free_modules(&context);
  root_impl_cleanup();
}
