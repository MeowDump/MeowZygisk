#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

#include <fcntl.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/timerfd.h>
#include <sys/syscall.h>

#include "daemon.h"
#include "socket_utils.h"
#include "utils.h"

#include "monitor.h"

#define SOCKET_NAME "init_monitor"
#define MONITOR_MESSAGE_MAX 65536
#define MAX_DAEMON_RESTARTS 3
#define STATE_JSON_PATH "/data/adb/rezygisk/state.json"
#define EVENTS_PATH "/data/adb/rezygisk/events"

/* Idle-detach lifecycle (see enter_idle_state / zygote_death_callback).
   QUIESCENCE_SECONDS is how long the system must be free of new zygote
   injections before the monitor releases its ptrace attachment on init. The
   marker file is a no-reflash kill switch that keeps init attached forever. */
#define QUIESCENCE_SECONDS 8
#define IDLE_DETACH_DISABLE_MARKER "/data/adb/rezygisk/disable_idle_detach"

/* pidfd_open(2) was added in Linux 5.3; the syscall number is stable but may be
   missing from older headers. */
#ifndef __NR_pidfd_open
  #define __NR_pidfd_open 434
#endif

#define STOPPED_WITH(sig, event) (WIFSTOPPED(sigchld_status) && (sigchld_status >> 8 == ((sig) | ((event) << 8))))

static bool update_status(const char *message);

/* Idle-detach helpers, defined further below. */
static int sys_pidfd_open(pid_t pid);
static void arm_quiescence_timer(void);
static void close_zygote_pidfds(void);
static bool enter_idle_state(void);
static bool setup_idle_detach(void);
void quiescence_timer_callback();
void zygote_death_callback();

const char *monitor_stop_reason = NULL;

struct environment_information {
  char *root_impl;
  char **modules;
  uint32_t modules_len;
};

static struct environment_information environment_information64;
static struct environment_information environment_information32;

enum ptracer_tracing_state {
  TRACING,
  STOPPING,
  STOPPED,
  EXITING,
  /* Injected and quiescent: detached from init, watching zygote pidfds for a
     restart. Logically healthy/active, reported to the UI the same as TRACING. */
  IDLE
};

enum ptracer_tracing_state tracing_state = TRACING;

/* Set while an INTERRUPT has been sent to init to move it into a ptrace-stop so
   the monitor can detach into IDLE. Distinguishes that detach from a STOPPING
   detach in the SIGCHLD EVENT_STOP handler. */
static bool detach_to_idle = false;

/* Whether the idle-detach lifecycle is usable this session (kernel support and
   no kill-switch marker). When false the monitor keeps init attached forever,
   exactly as it did before idle-detach existed. */
static bool idle_detach_enabled = false;

/* timerfd that fires once the system has been quiescent for QUIESCENCE_SECONDS. */
static int quiescence_timer_fd = -1;

struct rezygiskd_status {
  bool supported;
  bool zygote_injected;
  bool daemon_running;
  bool daemon_reported_error;
  int daemon_restarts;
  pid_t daemon_pid;
  char *daemon_info;
  char *daemon_error_info;
  /* The zygote process this ABI last injected, and a pidfd watching it while
     the monitor is IDLE (both -1 when unknown / not watching). */
  pid_t zygote_pid;
  int zygote_pidfd;
};

struct rezygiskd_status status64 = {
  .supported = false,
  .zygote_injected = false,
  .daemon_running = false,
  .daemon_pid = -1,
  .daemon_info = NULL,
  .daemon_error_info = NULL,
  .zygote_pid = -1,
  .zygote_pidfd = -1
};
struct rezygiskd_status status32 = {
  .supported = false,
  .zygote_injected = false,
  .daemon_running = false,
  .daemon_pid = -1,
  .daemon_info = NULL,
  .daemon_error_info = NULL,
  .zygote_pid = -1,
  .zygote_pidfd = -1
};

int monitor_epoll_fd;
bool monitor_events_running = true;
typedef void (*monitor_event_callback_t)();

bool monitor_events_init() {
  monitor_epoll_fd = epoll_create1(EPOLL_CLOEXEC);
  if (monitor_epoll_fd == -1) {
    PLOGE("epoll_create");

    return false;
  }

  return true;
}

bool monitor_events_register_event(monitor_event_callback_t event_cb, int fd, uint32_t events) {
  struct epoll_event ev = {
    .data.ptr = (void *)event_cb,
    .events = events
  };

  if (epoll_ctl(monitor_epoll_fd, EPOLL_CTL_ADD, fd, &ev) == -1) {
    PLOGE("epoll_ctl");

    return false;
  }

  return true;
}

void monitor_events_stop() {
  monitor_events_running = false;
}

static int sys_pidfd_open(pid_t pid) {
  return (int)syscall(__NR_pidfd_open, pid, (unsigned int)0);
}

/* (Re)start the quiescence countdown. Called whenever a zygote is (re)injected,
   so the monitor only considers detaching after activity settles down. */
static void arm_quiescence_timer(void) {
  if (!idle_detach_enabled || quiescence_timer_fd < 0) return;

  struct itimerspec its = {
    .it_interval = { .tv_sec = 0, .tv_nsec = 0 },
    .it_value = { .tv_sec = QUIESCENCE_SECONDS, .tv_nsec = 0 }
  };

  if (timerfd_settime(quiescence_timer_fd, 0, &its, NULL) == -1)
    PLOGE("arm quiescence timer");
}

/* Unregister and close every zygote pidfd. Idempotent: safe to call when none
   are open, and safe to call twice (e.g. when two zygotes die in one epoll
   batch). EPOLL_CTL_DEL failing is harmless here. */
static void close_zygote_pidfds(void) {
  struct rezygiskd_status *statuses[2] = { &status64, &status32 };

  for (int i = 0; i < 2; i++) {
    if (statuses[i]->zygote_pidfd < 0) continue;

    epoll_ctl(monitor_epoll_fd, EPOLL_CTL_DEL, statuses[i]->zygote_pidfd, NULL);
    close(statuses[i]->zygote_pidfd);
    statuses[i]->zygote_pidfd = -1;
  }
}

/* Transition TRACING -> IDLE. init has already been moved into a ptrace-stop by
   the caller (an INTERRUPT whose EVENT_STOP brought us here), so it is safe to
   detach. Opens a pidfd per injected zygote *before* detaching so that a death
   racing the detach is still delivered to the epoll loop. Any failure aborts the
   whole transition and returns false, leaving the caller to resume TRACING. */
static bool enter_idle_state(void) {
  if (!idle_detach_enabled) return false;

  /* Re-validate under the init stop: a fork may have slipped in between arming
     the timer and this point, clearing zygote_injected. */
  if (!status64.supported && !status32.supported) return false;
  if (status64.supported && (!status64.zygote_injected || status64.zygote_pid <= 0)) return false;
  if (status32.supported && (!status32.zygote_injected || status32.zygote_pid <= 0)) return false;

  struct rezygiskd_status *statuses[2] = { &status64, &status32 };
  int watched = 0;

  for (int i = 0; i < 2; i++) {
    if (!statuses[i]->supported) continue;

    int pfd = sys_pidfd_open(statuses[i]->zygote_pid);
    if (pfd < 0) {
      PLOGE("pidfd_open zygote %d", statuses[i]->zygote_pid);

      close_zygote_pidfds();

      return false;
    }

    statuses[i]->zygote_pidfd = pfd;

    /* A pidfd signals termination with EPOLLIN (never EPOLLHUP), so it is safe
       with the loop's EPOLLERR|EPOLLHUP teardown. */
    if (!monitor_events_register_event(zygote_death_callback, pfd, EPOLLIN)) {
      LOGE("failed to register zygote pidfd for %d", statuses[i]->zygote_pid);

      close_zygote_pidfds();

      return false;
    }

    watched++;
  }

  if (watched == 0) return false;

  if (ptrace(PTRACE_DETACH, 1, 0, 0) == -1) {
    PLOGE("failed to detach init for idle");

    close_zygote_pidfds();

    return false;
  }

  tracing_state = IDLE;

  LOGI("Detached from init (idle); watching %d zygote(s) via pidfd for restart", watched);

  update_status(NULL);

  return true;
}

/* A watched zygote terminated while the monitor was IDLE. Re-attach to init so
   its TRACEFORK catches the replacement fork, then return to TRACING.

   This re-seize races init's own restart path: the pidfd becomes readable the
   instant the zygote becomes a zombie, which is also when init is first notified,
   and our response is a single PTRACE_SEIZE/INTERRUPT pair versus init's
   userspace reap-and-restart sequence. The window is therefore tiny but not
   provably empty; this cannot be verified from source and needs on-device
   testing. If the race were ever lost, the replacement zygote would run
   un-injected until the next restart or reboot -- degraded, never fatal. */
void zygote_death_callback() {
  /* Idempotent: simultaneous deaths dispatch this callback twice within one
     epoll batch, and the second call must do nothing. */
  if (tracing_state != IDLE) return;

  LOGI("Zygote died while idle; re-attaching to init to catch the restart");

  close_zygote_pidfds();

  if (ptrace(PTRACE_SEIZE, 1, 0, PTRACE_O_TRACEFORK) == -1) {
    PLOGE("failed to re-seize init after zygote death");

    /* Monitoring cannot be re-established; report the honest state rather than
       pretend to be tracing. Recovery happens on the next boot. */
    tracing_state = STOPPED;
    monitor_stop_reason = "failed to re-attach to init";

    update_status(NULL);

    return;
  }

  /* Interrupt so the TRACEFORK option is active before init can fork again. */
  ptrace(PTRACE_INTERRUPT, 1, 0, 0);

  tracing_state = TRACING;

  /* Expect fresh injection of whatever restarts. */
  if (status64.supported) status64.zygote_injected = false;
  if (status32.supported) status32.zygote_injected = false;

  monitor_stop_reason = NULL;

  update_status(NULL);
}

/* The system has been quiescent for QUIESCENCE_SECONDS. If everything that
   should be injected is injected, begin the detach into IDLE by interrupting
   init; the actual detach completes in the SIGCHLD EVENT_STOP handler. */
void quiescence_timer_callback() {
  /* Drain the timerfd so it stops being readable. */
  uint64_t expirations;
  while (read(quiescence_timer_fd, &expirations, sizeof(expirations)) > 0) { }

  if (!idle_detach_enabled) return;
  if (tracing_state != TRACING) return;
  /* A detach is already in flight. */
  if (detach_to_idle) return;

  if (!status64.supported && !status32.supported) return;
  if (status64.supported && (!status64.zygote_injected || status64.zygote_pid <= 0)) return;
  if (status32.supported && (!status32.zygote_injected || status32.zygote_pid <= 0)) return;

  LOGI("System quiescent; requesting detach from init");

  detach_to_idle = true;

  ptrace(PTRACE_INTERRUPT, 1, 0, 0);
}

/* Decide whether idle-detach can run this session and, if so, create and
   register the quiescence timer. Returns false (keeping init attached for the
   whole session) on any missing kernel feature or the kill-switch marker. */
static bool setup_idle_detach(void) {
  if (access(IDLE_DETACH_DISABLE_MARKER, F_OK) == 0) {
    LOGI("Idle-detach disabled by marker %s", IDLE_DETACH_DISABLE_MARKER);

    return false;
  }

  /* Probe pidfd_open support with our own pid. */
  int probe = sys_pidfd_open(getpid());
  if (probe < 0) {
    LOGW("pidfd_open unsupported (%s); idle-detach unavailable", strerror(errno));

    return false;
  }
  close(probe);

  quiescence_timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  if (quiescence_timer_fd < 0) {
    PLOGE("timerfd_create; idle-detach unavailable");

    return false;
  }

  if (!monitor_events_register_event(quiescence_timer_callback, quiescence_timer_fd, EPOLLIN)) {
    LOGE("failed to register quiescence timer; idle-detach unavailable");

    close(quiescence_timer_fd);
    quiescence_timer_fd = -1;

    return false;
  }

  return true;
}

void monitor_events_loop() {
  /* Control socket + signalfd + quiescence timerfd + up to two zygote pidfds. */
  struct epoll_event events[8];
  while (monitor_events_running) {
    int nfds = epoll_wait(monitor_epoll_fd, events, 8, -1);
    if (nfds == -1 && errno != EINTR) {
      PLOGE("epoll_wait");

      monitor_events_running = false;

      break;
    }

    for (int i = 0; i < nfds; i++) {
      if (events[i].events & (EPOLLERR | EPOLLHUP)) {
        LOGE("Failed event on fd %d: %s", ((struct epoll_event *)&events[i])->data.fd, strerror(errno));

        monitor_events_running = false;

        break;
      }

      ((monitor_event_callback_t)events[i].data.ptr)();

      if (!monitor_events_running) break;
    }
  }

  if (monitor_epoll_fd >= 0) close(monitor_epoll_fd);
  monitor_epoll_fd = -1;
}

int monitor_sock_fd;

bool rezygiskd_listener_init() {
  monitor_sock_fd = socket(PF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (monitor_sock_fd == -1) {
    PLOGE("socket create");

    return false;
  }

  struct sockaddr_un addr = {
    .sun_family = AF_UNIX,
    .sun_path = { 0 }
  };

  int path_len = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s", rezygiskd_get_path(), SOCKET_NAME);
  if (path_len < 0 || (size_t)path_len >= sizeof(addr.sun_path)) {
    LOGE("monitor socket path is too long");
    close(monitor_sock_fd);
    monitor_sock_fd = -1;
    return false;
  }

  socklen_t socklen = sizeof(sa_family_t) + (socklen_t)path_len;
  if (bind(monitor_sock_fd, (struct sockaddr *)&addr, socklen) == -1) {
    PLOGE("bind socket");

    return false;
  }

  return true;
}

struct message_reader {
  const uint8_t *data;
  size_t len;
  size_t pos;
};

static bool message_read(struct message_reader *reader, void *out, size_t len) {
  if (len > reader->len - reader->pos) return false;

  memcpy(out, reader->data + reader->pos, len);
  reader->pos += len;

  return true;
}

static char *message_read_string(struct message_reader *reader) {
  uint32_t len = 0;
  if (!message_read(reader, &len, sizeof(len))) return NULL;
  if (len > reader->len - reader->pos) return NULL;

  char *str = malloc((size_t)len + 1);
  if (str == NULL) {
    PLOGE("malloc message string");

    return NULL;
  }

  memcpy(str, reader->data + reader->pos, len);
  str[len] = '\0';
  reader->pos += len;

  return str;
}

static void free_environment_information(struct environment_information *info) {
  free(info->root_impl);
  info->root_impl = NULL;

  if (info->modules) {
    for (uint32_t i = 0; i < info->modules_len; i++) {
      free(info->modules[i]);
    }

    free(info->modules);
    info->modules = NULL;
  }

  info->modules_len = 0;
}

static void handle_daemon_info(struct message_reader *reader, bool is_64bit) {
  struct environment_information info = { 0 };

  info.root_impl = message_read_string(reader);
  if (info.root_impl == NULL) {
    LOGE("Malformed MeowZygiskd%s info: root implementation", is_64bit ? "64" : "32");

    return;
  }

  uint32_t modules_len = 0;
  if (!message_read(reader, &modules_len, sizeof(modules_len)) || modules_len > REZYGISK_MAX_MODULES) {
    LOGE("Malformed MeowZygiskd%s info: modules length", is_64bit ? "64" : "32");

    free_environment_information(&info);

    return;
  }

  if (modules_len > 0) {
    info.modules = calloc(modules_len, sizeof(char *));
    if (info.modules == NULL) {
      PLOGE("calloc MeowZygiskd%s modules", is_64bit ? "64" : "32");

      free_environment_information(&info);

      return;
    }
  }

  for (uint32_t i = 0; i < modules_len; i++) {
    info.modules[i] = message_read_string(reader);
    if (info.modules[i] == NULL) {
      LOGE("Malformed MeowZygiskd%s info: module %u", is_64bit ? "64" : "32", i);

      info.modules_len = i;
      free_environment_information(&info);

      return;
    }

    LOGD("MeowZygiskd%s module %u: %s", is_64bit ? "64" : "32", i, info.modules[i]);
  }

  info.modules_len = modules_len;

  struct environment_information *target = is_64bit ? &environment_information64 : &environment_information32;
  free_environment_information(target);
  *target = info;

  LOGD("MeowZygiskd%s root impl: %s", is_64bit ? "64" : "32", target->root_impl);
}

static void handle_daemon_error_info(struct message_reader *reader, bool is_64bit) {
  char *error_info = message_read_string(reader);
  if (error_info == NULL) {
    LOGE("Malformed MeowZygiskd%s error info", is_64bit ? "64" : "32");

    return;
  }

  struct rezygiskd_status *status = is_64bit ? &status64 : &status32;
  free(status->daemon_error_info);
  status->daemon_error_info = error_info;
  status->daemon_reported_error = true;

  LOGD("MeowZygiskd%s error info: %s", is_64bit ? "64" : "32", error_info);
}

void rezygiskd_listener_callback() {
  static uint8_t buf[MONITOR_MESSAGE_MAX];

  while (1) {
    ssize_t nread = recv(monitor_sock_fd, buf, sizeof(buf), MSG_TRUNC);
    if (nread == -1) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;

      PLOGE("read socket");

      break;
    }

    if (nread == 0) continue;

    if ((size_t)nread > sizeof(buf)) {
      LOGE("Discarding oversized monitor message (%zd bytes)", nread);

      continue;
    }

    struct message_reader reader = {
      .data = buf,
      .len = (size_t)nread,
      .pos = 1
    };

    uint8_t cmd = buf[0];
    switch (cmd) {
      case START: {
        if (tracing_state == STOPPING) {
          LOGI("Continue tracing init");

          tracing_state = TRACING;
        } else if (tracing_state == STOPPED || tracing_state == IDLE) {
          LOGI("Start tracing init");

          /* If we were IDLE, stop watching zygotes and re-attach from scratch.
             In both STOPPED and IDLE init is currently detached, so SEIZE is
             the correct way back in. */
          detach_to_idle = false;
          close_zygote_pidfds();

          if (ptrace(PTRACE_SEIZE, 1, 0, PTRACE_O_TRACEFORK) == -1) {
            PLOGE("failed to seize init");
            update_status("Unable to trace init");
            break;
          }

          if (ptrace(PTRACE_INTERRUPT, 1, 0, 0) == -1) {
            PLOGE("failed to interrupt init");
            ptrace(PTRACE_DETACH, 1, 0, SIGCONT);
            update_status("Unable to interrupt init");
            break;
          }

          tracing_state = TRACING;
        }

        monitor_stop_reason = NULL;
        update_status(NULL);

        break;
      }
      case STOP: {
        if (tracing_state == TRACING) {
          LOGI("Stop tracing requested");

          tracing_state = STOPPING;
          monitor_stop_reason = "user requested";

          detach_to_idle = false;

          ptrace(PTRACE_INTERRUPT, 1, 0, 0);
          update_status(NULL);
        } else if (tracing_state == IDLE) {
          LOGI("Stop tracing requested (was idle)");

          /* Already detached from init; just drop the zygote watchers. */
          detach_to_idle = false;
          close_zygote_pidfds();

          tracing_state = STOPPED;
          monitor_stop_reason = "user requested";

          update_status(NULL);
        }

        break;
      }
      case EXIT: {
        LOGI("Prepare for exit ...");

        tracing_state = EXITING;
        monitor_stop_reason = "user requested";

        update_status(NULL);
        monitor_events_stop();

        break;
      }
      case ZYGOTE64_INJECTED:
      case ZYGOTE32_INJECTED: {
        LOGI("Received Zygote%s injected command", cmd == ZYGOTE64_INJECTED ? "64" : "32");

        struct rezygiskd_status *status = cmd == ZYGOTE64_INJECTED ? &status64 : &status32;
        status->zygote_injected = true;

        update_status(NULL);

        /* A fresh injection restarts the quiescence countdown toward idle. */
        arm_quiescence_timer();

        break;
      }
      case DAEMON64_SET_INFO:
      case DAEMON32_SET_INFO: {
        LOGD("Received MeowZygiskd%s info", cmd == DAEMON64_SET_INFO ? "64" : "32");

        handle_daemon_info(&reader, cmd == DAEMON64_SET_INFO);
        update_status(NULL);

        break;
      }
      case DAEMON64_SET_ERROR_INFO:
      case DAEMON32_SET_ERROR_INFO: {
        LOGD("Received MeowZygiskd%s error info", cmd == DAEMON64_SET_ERROR_INFO ? "64" : "32");

        handle_daemon_error_info(&reader, cmd == DAEMON64_SET_ERROR_INFO);
        update_status(NULL);

        break;
      }
      default: {
        LOGW("Unknown monitor command %u", cmd);

        break;
      }
    }

    if (!monitor_events_running) break;
  }
}

void rezygiskd_listener_stop() {
  if (monitor_sock_fd >= 0) close(monitor_sock_fd);
  monitor_sock_fd = -1;
}

#define MAX_RETRY_COUNT 5

#define CREATE_ZYGOTE_START_COUNTER(abi)             \
  struct timespec last_zygote##abi = {               \
    .tv_sec = 0,                                     \
    .tv_nsec = 0                                     \
  };                                                 \
                                                     \
  int count_zygote ## abi = 0;                       \
  bool should_stop_inject ## abi() {                 \
    struct timespec now = {};                        \
    clock_gettime(CLOCK_MONOTONIC, &now);            \
    if (now.tv_sec - last_zygote ## abi.tv_sec < 30) \
      count_zygote ## abi++;                         \
    else                                             \
      count_zygote ## abi = 0;                       \
                                                     \
    last_zygote##abi = now;                          \
                                                     \
    return count_zygote##abi >= MAX_RETRY_COUNT;     \
  }

CREATE_ZYGOTE_START_COUNTER(64)
CREATE_ZYGOTE_START_COUNTER(32)

/* INFO: The monitor blocks SIGCHLD for its signalfd. The mask is inherited through
           fork and exec, so it is reset for every program the monitor starts. */
static void reset_signal_mask(void) {
  sigset_t mask;
  sigemptyset(&mask);
  sigprocmask(SIG_SETMASK, &mask, NULL);
}

static bool ensure_daemon_created(bool is_64bit) {
  struct rezygiskd_status *status = is_64bit ? &status64 : &status32;
  if (status->daemon_pid != -1) {
    if (status->daemon_running) {
      LOGI("MeowZygiskd%s already running", is_64bit ? "64" : "32");

      return true;
    }

    /* INFO: A daemon that reported an unsupported environment would fail again. */
    if (status->daemon_reported_error || status->daemon_restarts >= MAX_DAEMON_RESTARTS) return false;

    status->daemon_restarts++;
    LOGW("Restarting MeowZygiskd%s (attempt %d/%d)", is_64bit ? "64" : "32", status->daemon_restarts, MAX_DAEMON_RESTARTS);

    /* INFO: Surface the restart in the WebUI, which has no access to the logs. */
    int event_fd = open(EVENTS_PATH, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (event_fd >= 0) {
      dprintf(event_fd, "daemon_restart %s-bit attempt %d/%d\n", is_64bit ? "64" : "32", status->daemon_restarts, MAX_DAEMON_RESTARTS);
      close(event_fd);
    }
  }

  pid_t pid = fork();
  if (pid < 0) {
    PLOGE("create MeowZygiskd%s", is_64bit ? "64" : "32");

    return false;
  }

  if (pid == 0) {
    reset_signal_mask();

    const char *daemon_name = is_64bit ? "./bin/zygiskd64" : "./bin/zygiskd32";
    execl(daemon_name, daemon_name, NULL);

    PLOGE("exec MeowZygiskd%s failed", is_64bit ? "64" : "32");

    _exit(1);
  }

  free(status->daemon_error_info);
  status->daemon_error_info = NULL;

  status->supported = true;
  status->daemon_pid = pid;
  status->daemon_running = true;

  return true;
}

#define CHECK_DAEMON_EXIT(abi)                                    \
  if (status##abi.supported && pid == status##abi.daemon_pid) {   \
    char status_str[64];                                          \
    parse_status(sigchld_status, status_str, sizeof(status_str)); \
                                                                  \
    LOGW("daemon" #abi " pid %d exited: %s", pid, status_str);    \
    status##abi.daemon_running = false;                           \
                                                                  \
    if (!status##abi.daemon_error_info) {                         \
      status##abi.daemon_error_info = strdup(status_str);         \
      if (!status##abi.daemon_error_info)                         \
        LOGE("malloc daemon" #abi " error info failed");          \
    }                                                             \
                                                                  \
    update_status(NULL);                                          \
                                                                  \
    continue;                                                     \
  }

#define APP_PROCESS "/system/bin/app_process"
#define APP_PROCESS_64 APP_PROCESS "64"
#define APP_PROCESS_32 APP_PROCESS "32"

#define PRE_INJECT(abi, is_64)                                        \
  if (strcmp(program, APP_PROCESS_ ## abi) == 0) {                    \
    tracer = "./bin/zygisk-ptrace" # abi;                             \
    is_tango = false;                                                 \
                                                                      \
    if (should_stop_inject ## abi()) {                                \
      LOGW("Zygote" # abi " restart too much times, stop injecting"); \
                                                                      \
      tracing_state = STOPPING;                                       \
      monitor_stop_reason = "Zygote crashed";                         \
      ptrace(PTRACE_INTERRUPT, 1, 0, 0);                              \
                                                                      \
      break;                                                          \
    }                                                                 \
                                                                      \
    if (!ensure_daemon_created(is_64)) {                              \
      LOGW("MeowZygiskd " #abi "-bit not running, stop injecting");     \
                                                                      \
      tracing_state = STOPPING;                                       \
      monitor_stop_reason = "ReZygiskd not running";                  \
      ptrace(PTRACE_INTERRUPT, 1, 0, 0);                              \
                                                                      \
      break;                                                          \
    }                                                                 \
                                                                      \
    status ## abi.zygote_injected = false;                            \
    update_status(NULL);                                              \
  }

#define PRE_INJECT_TANGO                                           \
  if (strcmp(program, "/system_ext/bin/tango_translator") == 0) {  \
    tracer = "./bin/zygisk-ptrace32";                              \
    is_tango = true;                                               \
                                                                   \
    if (should_stop_inject32()) {                                  \
      LOGW("Tango restart too many times, stop injecting");        \
                                                                   \
      tracing_state = STOPPING;                                    \
      monitor_stop_reason = "Zygote crashed";                      \
      ptrace(PTRACE_INTERRUPT, 1, 0, 0);                           \
                                                                   \
      break;                                                       \
    }                                                              \
                                                                   \
    if (!ensure_daemon_created(false)) {                           \
      LOGW("MeowZygiskd 32-bit not running, stop injecting");        \
                                                                   \
      tracing_state = STOPPING;                                    \
      monitor_stop_reason = "ReZygiskd not running";               \
      ptrace(PTRACE_INTERRUPT, 1, 0, 0);                           \
                                                                   \
      break;                                                       \
    }                                                              \
                                                                   \
    status32.zygote_injected = false;                              \
    update_status(NULL);                                           \
  }

int sigchld_signal_fd;
struct signalfd_siginfo sigchld_fdsi;
int sigchld_status;

pid_t *sigchld_process;
size_t sigchld_process_count = 0;

static bool claim_init_tracer() {
  if (ptrace(PTRACE_SEIZE, 1, 0, PTRACE_O_TRACEFORK) == -1) {
    /* INFO: In cases where, for example, 2 ReZygisks were executed, the second
               process won't be able to seize init due to limitations of ptrace.
               In this case, we should just exit the second process to avoid
               conflicts. */
    if (errno == EPERM) {
      LOGW("Another process is already tracing init");

      update_status("❌ Multiple Zygisks functioning");
    } else {
      PLOGE("failed to seize init");
    }

    return false;
  }

  return true;
}

bool sigchld_listener_init() {
  sigchld_process = NULL;

  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGCHLD);

  if (sigprocmask(SIG_BLOCK, &mask, NULL) == -1) {
    PLOGE("set sigprocmask");

    return false;
  }

  sigchld_signal_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
  if (sigchld_signal_fd == -1) {
    PLOGE("create signalfd");

    return false;
  }

  return true;
}

void sigchld_listener_callback() {
  while (1) {
    ssize_t s = read(sigchld_signal_fd, &sigchld_fdsi, sizeof(sigchld_fdsi));
    if (s == -1) {
      if (errno == EAGAIN) break;

      PLOGE("read signalfd");

      continue;
    }

    if (s != sizeof(sigchld_fdsi)) {
      LOGE("read %zu != %zu", s, sizeof(sigchld_fdsi));

      continue;
    }

    if (sigchld_fdsi.ssi_signo != SIGCHLD) {
      LOGE("No sigchld received");

      continue;
    }

    int pid;
    while ((pid = waitpid(-1, &sigchld_status, __WALL | WNOHANG)) != 0) {
      if (pid == -1) {
        if (errno == EINTR) continue;
        if (errno != ECHILD) PLOGE("waitpid");

        break;
      }

      if (pid == 1) {
        if (STOPPED_WITH(SIGTRAP, PTRACE_EVENT_FORK)) {
          long child_pid;

          ptrace(PTRACE_GETEVENTMSG, pid, 0, &child_pid);

          LOGV("Forked %ld", child_pid);
        } else if (STOPPED_WITH(SIGTRAP, PTRACE_EVENT_STOP) && detach_to_idle) {
          detach_to_idle = false;

          /* init is stopped; try to detach into IDLE. On any failure fall back
             to active tracing by simply continuing init (TRACEFORK stays set). */
          if (enter_idle_state()) continue;

          LOGW("Idle transition aborted; staying attached to init");

          ptrace(PTRACE_CONT, 1, 0, 0);

          continue;
        } else if (STOPPED_WITH(SIGTRAP, PTRACE_EVENT_STOP) && tracing_state == STOPPING) {
          if (ptrace(PTRACE_DETACH, 1, 0, 0) == -1) PLOGE("failed to detach init");

          tracing_state = STOPPED;

          LOGI("Stopped tracing init");

          continue;
        }

        if (WIFSTOPPED(sigchld_status)) {
          if (WPTEVENT(sigchld_status) == 0) {
            if (WSTOPSIG(sigchld_status) != SIGSTOP && WSTOPSIG(sigchld_status) != SIGTSTP && WSTOPSIG(sigchld_status) != SIGTTIN && WSTOPSIG(sigchld_status) != SIGTTOU) {
              LOGW("Injecting signal sent to init: %s %d", sigabbrev_np(WSTOPSIG(sigchld_status)), WSTOPSIG(sigchld_status));

              ptrace(PTRACE_CONT, pid, 0, WSTOPSIG(sigchld_status));

              continue;
            } else {
              LOGW("Suppressing stop signal sent to init: %s %d", sigabbrev_np(WSTOPSIG(sigchld_status)), WSTOPSIG(sigchld_status));
            }
          }

          ptrace(PTRACE_CONT, pid, 0, 0);
        }

        continue;
      }

      CHECK_DAEMON_EXIT(64)
      CHECK_DAEMON_EXIT(32)

      pid_t state = 0;
      for (size_t i = 0; i < sigchld_process_count; i++) {
        if (sigchld_process[i] != pid) continue;

        state = sigchld_process[i];

        break;
      }

      if (state == 0) {
        LOGV("New process %d attached", pid);

        for (size_t i = 0; i < sigchld_process_count; i++) {
          if (sigchld_process[i] != 0) continue;

          sigchld_process[i] = pid;

          goto ptrace_process;
        }

        pid_t *new_sigchld_process = (pid_t *)realloc(sigchld_process, sizeof(pid_t) * (sigchld_process_count + 1));
        if (new_sigchld_process == NULL) {
          PLOGE("realloc sigchld_process");

          continue;
        }
        sigchld_process = new_sigchld_process;

        sigchld_process[sigchld_process_count] = pid;
        sigchld_process_count++;

        ptrace_process:

        if (ptrace(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_TRACEEXEC) == -1) {
          PLOGE("set ptrace options for %d", pid);
          ptrace(PTRACE_DETACH, pid, 0, 0);
          for (size_t i = 0; i < sigchld_process_count; i++) {
            if (sigchld_process[i] == pid) {
              sigchld_process[i] = 0;
              break;
            }
          }
          continue;
        }

        if (ptrace(PTRACE_CONT, pid, 0, 0) == -1) {
          PLOGE("continue process %d", pid);
          ptrace(PTRACE_DETACH, pid, 0, 0);
          for (size_t i = 0; i < sigchld_process_count; i++) {
            if (sigchld_process[i] == pid) {
              sigchld_process[i] = 0;
              break;
            }
          }
        }

        continue;
      } else {
        if (STOPPED_WITH(SIGTRAP, PTRACE_EVENT_EXEC)) {
          char program[PATH_MAX];
          if (get_program(pid, program, sizeof(program)) == -1) {
            LOGW("failed to get program %d", pid);

            continue;
          }

          LOGV("%d program %s", pid, program);

          const char *tracer = NULL;
          bool is_tango = false;

          do {
            if (tracing_state != TRACING) {
              LOGD("Stopped injecting %d because status is not set to tracing", pid);

              break;
            }

            PRE_INJECT(64, true)
            PRE_INJECT(32, false)
            PRE_INJECT_TANGO

            if (tracer != NULL) {
              /* Record which zygote this pid is, so IDLE can watch it by pidfd.
                 app_process64 is the 64-bit zygote; app_process32 and the tango
                 translator are the 32-bit side. */
              if (strcmp(program, APP_PROCESS_64) == 0) status64.zygote_pid = pid;
              else status32.zygote_pid = pid;

              LOGD("Stopping %d (program: %s, tracer: %s, tango: %s)", pid, program, tracer, is_tango ? "yes" : "no");

              if (kill(pid, SIGSTOP) == -1) {
                PLOGE("failed to stop process %d", pid);
                break;
              }
              if (ptrace(PTRACE_CONT, pid, 0, 0) == -1) {
                PLOGE("failed to continue process %d", pid);
                break;
              }
              pid_t waited_pid = waitpid(pid, &sigchld_status, __WALL);
              if (waited_pid != pid) {
                if (waited_pid == -1) PLOGE("waitpid while stopping process %d", pid);
                else LOGE("waitpid returned %d while stopping process %d", waited_pid, pid);
                break;
              }

              if (!STOPPED_WITH(SIGSTOP, 0)) {
                LOGE("Failed to stop process %d", pid);

                break;
              }

              LOGD("Detaching %d", pid);
              ptrace(PTRACE_DETACH, pid, 0, SIGSTOP);

              {
                sigchld_status = 0;
                int p = fork_dont_care();

                if (p == 0) {
                  reset_signal_mask();

                  char pid_str[32];
                  snprintf(pid_str, sizeof(pid_str), "%d", pid);

                  LOGI("exec tracer command: %s trace %s --restart%s", tracer, pid_str, is_tango ? " --tango" : "");

                  /* INFO: Only restart companions if it's not the first time */
                  if ((strcmp(program, APP_PROCESS_64) == 0 && count_zygote64 > 1) || ((strcmp(program, APP_PROCESS_32) == 0 || is_tango) && count_zygote32 > 1)) {
                    if (is_tango) {
                      execl(tracer, basename(tracer), "trace", pid_str, "--restart", "--tango", NULL);
                    } else {
                      execl(tracer, basename(tracer), "trace", pid_str, "--restart", NULL);
                    }
                  } else {
                    if (is_tango) {
                      execl(tracer, basename(tracer), "trace", pid_str, "--tango", NULL);
                    } else {
                      execl(tracer, basename(tracer), "trace", pid_str, NULL);
                    }
                  }

                  PLOGE("exec");

                  kill(pid, SIGCONT);
                  exit(1);
                } else if (p == -1) {
                  PLOGE("fork");

                  kill(pid, SIGCONT);
                }
              }
            }
          } while (false);
        } else {
          char status_str[64];
          parse_status(sigchld_status, status_str, sizeof(status_str));

          LOGW("process %d received unknown sigchld_status %s", pid, status_str);
        }

        for (size_t i = 0; i < sigchld_process_count; i++) {
          if (sigchld_process[i] != pid) continue;

          sigchld_process[i] = 0;

          break;
        }

        if (WIFSTOPPED(sigchld_status)) {
          LOGV("detach process %d", pid);

          ptrace(PTRACE_DETACH, pid, 0, 0);
        }
      }
    }
  }
}

void sigchld_listener_stop() {
  if (sigchld_signal_fd >= 0) close(sigchld_signal_fd);
  sigchld_signal_fd = -1;

  if (sigchld_process != NULL) free(sigchld_process);
  sigchld_process = NULL;
  sigchld_process_count = 0;
}

/* Whole module.prop is kept in these two sections, split around the
   "description=" line that update_status replaces with a live status. */
static char pre_section[4096];
static char post_section[4096];

/* Tracks whether both sections still hold the whole file. If a module.prop is
   ever too large to fit, update_status leaves it untouched instead of rewriting
   a truncated copy of it and losing keys. */
static bool prop_sections_complete = true;

/* Appends src to dst, stopping at the end of the buffer instead of writing past
   it the way strcat does. Returns false when src had to be cut short. */
static bool append_text(char *dst, size_t size, const char *src) {
  size_t used = strlen(dst);
  if (used + 1 >= size) return false;

  size_t room = size - used - 1;
  size_t len = strlen(src);
  bool complete = len <= room;
  if (!complete) len = room;

  memcpy(dst + used, src, len);
  dst[used + len] = '\0';

  return complete;
}

#define APPEND_STATUS(text) (void) append_text(status_text, sizeof(status_text), text)

#define WRITE_STATUS_ABI(suffix)                                                     \
  if (status ## suffix.supported) {                                                  \
    APPEND_STATUS("  |  Zygisk " # suffix "-bit: ");                                 \
                                                                                     \
    if (tracing_state != TRACING && tracing_state != IDLE) APPEND_STATUS("❌");      \
    else if (status ## suffix.zygote_injected)                                       \
      APPEND_STATUS("✅");                                                           \
    else APPEND_STATUS("⚠️");                                                        \
                                                                                     \
    if (!status ## suffix.zygote_injected && !status ## suffix.daemon_running) {     \
      if (status ## suffix.daemon_error_info) {                                      \
        APPEND_STATUS("(MeowZygiskd: ");                                               \
        APPEND_STATUS(status ## suffix.daemon_error_info);                           \
        APPEND_STATUS(")");                                                          \
      } else {                                                                       \
        APPEND_STATUS("(MeowZygiskd: not running)");                                   \
      }                                                                              \
    }                                                                                \
  }

static bool update_status(const char *message) {
  /* Rewriting the file from an incomplete snapshot would drop its keys. */
  if (!prop_sections_complete) return false;

  FILE *prop = fopen("/data/adb/modules/rezygisk/module.prop", "w");
  if (prop == NULL) {
    PLOGE("failed to open prop");

    return false;
  }

  if (message) {
    fprintf(prop, "%s%s %s", pre_section, message, post_section);
    fclose(prop);

    return true;
  }

  char status_text[256] = "Status: ";
  switch (tracing_state) {
    case TRACING: [[fallthrough]];
    /* IDLE is a healthy, fully-injected state; it just isn't holding init. */
    case IDLE: {
      strcat(status_text, "✅");

      break;
    }
    case STOPPING: [[fallthrough]];
    case STOPPED: {
      strcat(status_text, "⛔");

      break;
    }
    case EXITING: {
      strcat(status_text, "❌");

      break;
    }
  }

  WRITE_STATUS_ABI(64)
  WRITE_STATUS_ABI(32)

  fprintf(prop, "%s%s %s", pre_section, status_text, post_section);
  fclose(prop);

  if (environment_information64.root_impl || environment_information32.root_impl) {
    FILE *json = fopen(STATE_JSON_PATH ".tmp", "we");
    if (json == NULL) {
      PLOGE("failed to open state.json");

      return false;
    }

    fprintf(json, "{\n");
    fprintf(json, "  \"root\": \"%s\",\n", environment_information64.root_impl ? environment_information64.root_impl : environment_information32.root_impl);

    fprintf(json, "  \"monitor\": {\n");
    /* The UI only knows the original states; IDLE is reported as TRACING since
       it is functionally active (injected, watching for restarts). */
    fprintf(json, "    \"state\": \"%d\"", tracing_state == IDLE ? TRACING : tracing_state);
    if (monitor_stop_reason) fprintf(json, ",\n    \"reason\": \"%s\",\n", monitor_stop_reason);
    else fprintf(json, "\n");

    if (status64.supported || status32.supported)
      fprintf(json, "  },\n");
    else
      fprintf(json, "  }\n");

    if (status64.supported || status32.supported) {
      fprintf(json, "  \"rezygiskd\": {\n");
      if (status64.supported) {
        fprintf(json, "    \"64\": {\n");
        fprintf(json, "      \"state\": %d,\n", status64.daemon_running);
        if (status64.daemon_error_info) fprintf(json, "      \"reason\": \"%s\",\n", status64.daemon_error_info);
        fprintf(json, "      \"modules\": [");

        if (environment_information64.modules) for (uint32_t i = 0; i < environment_information64.modules_len; i++) {
          if (i > 0) fprintf(json, ", ");
          fprintf(json, "\"%s\"", environment_information64.modules[i]);
        }

        fprintf(json, "]\n");
        fprintf(json, "    }");
        if (status32.supported) fprintf(json, ",\n");
        else fprintf(json, "\n");
      }

      if (status32.supported) {
        fprintf(json, "    \"32\": {\n");
        fprintf(json, "      \"state\": %d,\n", status32.daemon_running);
        if (status32.daemon_error_info) fprintf(json, "      \"reason\": \"%s\",\n", status32.daemon_error_info);
        fprintf(json, "      \"modules\": [");

        if (environment_information32.modules) for (uint32_t i = 0; i < environment_information32.modules_len; i++) {
          if (i > 0) fprintf(json, ", ");
          fprintf(json, "\"%s\"", environment_information32.modules[i]);
        }

        fprintf(json, "]\n");
        fprintf(json, "    }\n");
      }

      fprintf(json, "  },\n");

      fprintf(json, "  \"zygote\": {\n");
      if (status64.supported) {
        fprintf(json, "    \"64\": %d", status64.zygote_injected);
        if (status32.supported) fprintf(json, ",\n");
        else fprintf(json, "\n");
      }
      if (status32.supported) {
        fprintf(json, "    \"32\": %d\n", status32.zygote_injected);
      }
      fprintf(json, "  }\n");
    }

    fprintf(json, "}\n");

    /* INFO: Readers such as the WebUI must never observe a partially written file. */
    bool json_written = !ferror(json);
    if (fclose(json) != 0) json_written = false;

    if (!json_written || rename(STATE_JSON_PATH ".tmp", STATE_JSON_PATH) == -1) {
      PLOGE("failed to write state.json");

      unlink(STATE_JSON_PATH ".tmp");
    }
  } else {
    if (remove(STATE_JSON_PATH) == -1 && errno != ENOENT) {
      PLOGE("failed to remove state.json");
    }
  }

  LOGI("status updated: %s", status_text);

  return true;
}

static bool prepare_environment() {
  FILE *orig_prop = fopen("/data/adb/modules/rezygisk/module.prop", "r");
  if (orig_prop == NULL) {
    PLOGE("failed to open orig prop");

    return false;
  }

  bool after_description = false;
  /* Set while reading the rest of a description longer than the read buffer. */
  bool skip_description_value = false;

  char line[1024];
  while (fgets(line, sizeof(line), orig_prop) != NULL) {
    bool line_is_complete = strchr(line, '\n') != NULL;

    if (strncmp(line, "description=", strlen("description=")) == 0) {
      skip_description_value = !line_is_complete;

      if (!append_text(pre_section, sizeof(pre_section), "description=")) prop_sections_complete = false;
      /* The previous value is dropped on purpose: keeping it prepended the old
         status to the new one at every boot, which grew module.prop until a
         strcat overflowed and aborted the monitor. Only the line break is kept so
         the keys below the description stay on their own line. */
      if (!append_text(post_section, sizeof(post_section), "\n")) prop_sections_complete = false;

      after_description = true;

      continue;
    }

    if (skip_description_value) {
      skip_description_value = !line_is_complete;

      continue;
    }

    if (after_description) {
      if (!append_text(post_section, sizeof(post_section), line)) prop_sections_complete = false;
    } else {
      if (!append_text(pre_section, sizeof(pre_section), line)) prop_sections_complete = false;
    }
  }

  fclose(orig_prop);

  return true;
}

void init_monitor() {
  LOGI("MeowZygisk %s", ZKSU_VERSION);

  if (!prepare_environment()) exit(1);

  if (!claim_init_tracer()) exit(1);

  monitor_events_init();

  if (!rezygiskd_listener_init()) {
    LOGE("failed to create socket");

    close(monitor_epoll_fd);

    exit(1);
  }

  monitor_events_register_event(rezygiskd_listener_callback, monitor_sock_fd, EPOLLIN | EPOLLET);

  if (sigchld_listener_init() == false) {
    LOGE("failed to create signalfd");

    rezygiskd_listener_stop();
    close(monitor_epoll_fd);

    exit(1);
  }

  monitor_events_register_event(sigchld_listener_callback, sigchld_signal_fd, EPOLLIN | EPOLLET);

  /* Optional: once the system quiesces, release init to hide the ptrace signal,
     while still catching restarts via zygote pidfds. Disabled cleanly (init
     stays attached for the whole session) if the kernel lacks pidfd/timerfd or
     the user dropped the kill-switch marker. */
  idle_detach_enabled = setup_idle_detach();
  if (idle_detach_enabled)
    LOGI("Idle-detach enabled: init will be released once zygotes are injected and the system is quiescent");
  else
    LOGI("Idle-detach disabled: init stays attached for the whole session");

  monitor_events_loop();

  /* INFO: Once it stops the loop, we cannot access the epool data, so we
             either manually call the stops or save to a structure. */
  rezygiskd_listener_stop();
  sigchld_listener_stop();

  close_zygote_pidfds();
  if (quiescence_timer_fd >= 0) {
    close(quiescence_timer_fd);
    quiescence_timer_fd = -1;
  }

  if (status64.daemon_info) free(status64.daemon_info);
  if (status64.daemon_error_info) free(status64.daemon_error_info);
  if (status32.daemon_info) free(status32.daemon_info);
  if (status32.daemon_error_info) free(status32.daemon_error_info);

  free_environment_information(&environment_information64);
  free_environment_information(&environment_information32);

  LOGI("Terminating MeowZygisk monitor");
}

int send_control_command(enum rezygiskd_command cmd) {
  int sockfd = socket(PF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (sockfd == -1) return -1;

  struct sockaddr_un addr = {
    .sun_family = AF_UNIX,
    .sun_path = { 0 }
  };

  int path_len = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s", rezygiskd_get_path(), SOCKET_NAME);
  if (path_len < 0 || (size_t)path_len >= sizeof(addr.sun_path)) {
    close(sockfd);
    return -1;
  }

  socklen_t socklen = sizeof(sa_family_t) + (socklen_t)path_len;

  uint8_t cmd_op = cmd;
  ssize_t nsend = sendto(sockfd, (void *)&cmd_op, sizeof(cmd_op), 0, (struct sockaddr *)&addr, socklen);

  close(sockfd);

  return nsend != sizeof(cmd_op) ? -1 : 0;
}
