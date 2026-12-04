/*
 * Copyright 2021 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef __APPLE__
#include <sys/signalfd.h>
#else
#include <sys/event.h>
#undef LIST_ENTRY
#endif
#include "render_worker.h"

/* One and only one of ENABLE_RENDER_SERVER_WORKER_* must be set.
 *
 * With ENABLE_RENDER_SERVER_WORKER_PROCESS, each worker is a subprocess
 * forked from the server process.
 *
 * With ENABLE_RENDER_SERVER_WORKER_THREAD, each worker is a thread of the
 * server process.
 *
 * With ENABLE_RENDER_SERVER_WORKER_MINIJAIL, each worker is a subprocess
 * forked from the server process, jailed with minijail.
 */
#if (ENABLE_RENDER_SERVER_WORKER_PROCESS + ENABLE_RENDER_SERVER_WORKER_THREAD +          \
     ENABLE_RENDER_SERVER_WORKER_MINIJAIL) != 1
#error "no worker defined"
#endif

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
#include "c11/threads.h"
#endif
#include <unistd.h>

struct minijail;

struct render_worker_jail {
   int max_worker_count;

   int sigchld_fd;
   struct minijail *minijail;

   struct list_head workers;
   int worker_count;
};

struct render_worker {
#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
   thrd_t thread;
#else
   pid_t pid;
#endif
   bool destroyed;
   bool reaped;
#if defined(__APPLE__) && defined(ENABLE_RENDER_SERVER_WORKER_PROCESS)
   uint64_t spawn_ns;
   /* A neptune worker on the D3DMetal backend: the one whose deaths can
    * come from its shader cache. */
   bool d3dmetal;
#endif

   struct list_head head;

   char thread_data[];
};

#ifdef ENABLE_RENDER_SERVER_WORKER_MINIJAIL

#include <fcntl.h>
#include <libminijail.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stdio.h>
#include <sys/stat.h>

static bool
load_bpf_program(struct sock_fprog *prog, const char *path)
{
   int fd = -1;
   void *data = NULL;

   fd = open(path, O_RDONLY);
   if (fd < 0)
      goto fail;

   const off_t size = lseek(fd, 0, SEEK_END);
   if (size <= 0 || size % sizeof(struct sock_filter))
      goto fail;
   lseek(fd, 0, SEEK_SET);

   data = malloc(size);
   if (!data)
      goto fail;

   off_t cur = 0;
   while (cur < size) {
      const ssize_t r = read(fd, (char *)data + cur, size - cur);
      if (r <= 0)
         goto fail;
      cur += r;
   }

   close(fd);

   prog->len = size / sizeof(struct sock_filter);
   prog->filter = data;

   return true;

fail:
   if (data)
      free(data);
   if (fd >= 0)
      close(fd);
   return false;
}

static struct minijail *
create_minijail(enum render_worker_jail_seccomp_filter seccomp_filter,
                const char *seccomp_path)
{
   struct minijail *j = minijail_new();

   /* TODO namespaces and many more */
   minijail_no_new_privs(j);

   if (seccomp_filter != RENDER_WORKER_JAIL_SECCOMP_NONE) {
      if (seccomp_filter == RENDER_WORKER_JAIL_SECCOMP_BPF) {
         struct sock_fprog prog;
         if (!load_bpf_program(&prog, seccomp_path)) {
            minijail_destroy(j);
            return NULL;
         }

         minijail_set_seccomp_filters(j, &prog);
         free(prog.filter);
      } else {
         if (seccomp_filter == RENDER_WORKER_JAIL_SECCOMP_MINIJAIL_POLICY_LOG)
            minijail_log_seccomp_filter_failures(j);
         minijail_parse_seccomp_filters(j, seccomp_path);
      }

      minijail_use_seccomp_filter(j);
   }

   return j;
}

static pid_t
fork_minijail(const struct minijail *template)
{
   struct minijail *j = minijail_new();
   if (!j)
      return -1;

   /* is this faster? */
   if (minijail_copy_jail(template, j)) {
      minijail_destroy(j);
      return -1;
   }

   pid_t pid = minijail_fork(j);
   minijail_destroy(j);

   return pid;
}

#endif /* ENABLE_RENDER_SERVER_WORKER_MINIJAIL */

#ifndef ENABLE_RENDER_SERVER_WORKER_THREAD

#ifdef __APPLE__
static int
create_sigchld_fd(void)
{
   /* On macOS, use kqueue to monitor SIGCHLD */
   int kq = kqueue();
   if (kq == -1) {
      render_log("failed to create kqueue");
      return -1;
   }

   /* Set up kqueue to monitor SIGCHLD signal */
   struct kevent kev;
   EV_SET(&kev, SIGCHLD, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
   
   if (kevent(kq, &kev, 1, NULL, 0, NULL) == -1) {
      render_log("failed to add SIGCHLD to kqueue");
      close(kq);
      return -1;
   }

   /* Block SIGCHLD so it's only handled through kqueue */
   sigset_t set;
   sigemptyset(&set);
   sigaddset(&set, SIGCHLD);
   if (sigprocmask(SIG_BLOCK, &set, NULL) == -1) {
      render_log("failed to block SIGCHLD");
      close(kq);
      return -1;
   }

   return kq;
}
#else
static int
create_sigchld_fd(void)
{
   /* restore the ability of waitid() to catch SIGCHLD, in case parent disabled
    * it (e.g. virgl_test_server) */
   struct sigaction sa = { 0 };
   sa.sa_handler = SIG_DFL;
   int ret = sigaction(SIGCHLD, &sa, NULL);
   if (ret) {
      render_log("failed to set sigaction for SIGCHLD");
      return ret;
   }

   const int signum = SIGCHLD;

   sigset_t set;
   if (sigemptyset(&set) || sigaddset(&set, signum)) {
      render_log("failed to initialize sigset_t");
      return -1;
   }

   int fd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
   if (fd < 0) {
      render_log("failed to create signalfd");
      return -1;
   }

   if (sigprocmask(SIG_BLOCK, &set, NULL)) {
      render_log("failed to call sigprocmask");
      close(fd);
      return -1;
   }

   return fd;
}
#endif /* __APPLE__ */

#endif /* !ENABLE_RENDER_SERVER_WORKER_THREAD */

#if defined(ENABLE_RENDER_SERVER_WORKER_PROCESS)

#include <stdio.h>
#include <time.h>
#ifdef __APPLE__
#include <sys/stat.h>
#include <limits.h>
#include <removefile.h>
#endif

static uint64_t
render_worker_now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#ifdef __APPLE__
/* D3DMetal keeps an on-disk shader cache which every worker opens when it
 * creates its device, at <user cache dir>/<bundle id>/d3dm/<process>/
 * shaders.cache.  A worker killed or crashed while writing it can leave a
 * slot which makes every later worker that reads it crash inside device
 * creation, until the cache is deleted: D3D in the guest then fails for
 * good, across VM and app restarts.  So when workers keep dying right after
 * they start, the cache of this process is moved aside (the previous one
 * moved aside is deleted) and the next workers make a new one.  Only the
 * caches of UTM's own bundles are touched. */
#define RENDER_WORKER_EARLY_DEATH_NS (30ull * 1000000000ull)
#define RENDER_WORKER_EARLY_DEATH_WINDOW_NS (120ull * 1000000000ull)
#define RENDER_WORKER_EARLY_DEATHS 3

static void
render_worker_move_shader_cache_aside(void)
{
   /* The render server runs in the app sandbox, where the user cache dir is
    * already the bundle's own: D3DMetal's cache of this process is
    * <user cache dir>/d3dm/<process>/shaders.cache, and nothing else is
    * touched. */
   char cache[PATH_MAX], path[PATH_MAX], aside[PATH_MAX];
   if (!confstr(_CS_DARWIN_USER_CACHE_DIR, cache, sizeof(cache)))
      return;
   snprintf(path, sizeof(path), "%s/d3dm/%s/shaders.cache", cache,
            getprogname());
   struct stat st;
   if (stat(path, &st)) {
      render_log("workers keep dying as they start: no D3DMetal shader cache "
                 "at %s", path);
      return;
   }
   snprintf(aside, sizeof(aside), "%s.damaged", path);
   removefile(aside, NULL, REMOVEFILE_RECURSIVE);
   if (!rename(path, aside))
      render_log("workers keep dying as they start: moved the D3DMetal "
                 "shader cache aside to %s", aside);
}

static void
render_worker_note_early_death(void)
{
   static uint64_t deaths[RENDER_WORKER_EARLY_DEATHS];
   static unsigned next;
   static bool moved;
   const uint64_t now = render_worker_now_ns();
   deaths[next++ % RENDER_WORKER_EARLY_DEATHS] = now;
   const uint64_t oldest = deaths[next % RENDER_WORKER_EARLY_DEATHS];
   if (!oldest || now - oldest > RENDER_WORKER_EARLY_DEATH_WINDOW_NS)
      return;
   /* Once per server: a damaged cache stays damaged across restarts, so one
    * move is enough, and workers a guest keeps crashing for other reasons
    * cannot make the shared cache be rebuilt over and over. */
   if (moved)
      return;
   moved = true;
   render_worker_move_shader_cache_aside();
}
#endif /* __APPLE__ */

/* The one Neptune caps worker (render_worker_neptune_caps_start): whether
 * it was started and whether its answer was asked for, its socket, its pid
 * until it is reaped (-1 after), when its answer is given up on, when it
 * is killed if it has not exited by then (0 until the answer is read), and
 * whether that kill was ours.  Only the server's thread reaps it -- the
 * jail's SIGCHLD reaper, render_worker_neptune_caps_expire or the jail's
 * teardown -- and each clears the pid, so it is never signalled after its
 * pid is free.  The socket stays open until the worker is gone and the
 * answer asked for: an answer written before the question is kept, and the
 * worker never writes to a closed socket. */
static struct {
   bool started;
   bool asked;
   bool killed;
   pid_t pid;
   int fd;
   uint64_t deadline_ns;
   uint64_t exit_deadline_ns;
} render_worker_caps = { .pid = -1, .fd = -1 };

/* How long the caps worker is given to exit by itself once its answer is
 * read: it is then in the back end's teardown, and a D3DMetal worker killed
 * while writing its shader cache can damage the cache for every later
 * worker (see above). */
#define RENDER_WORKER_CAPS_EXIT_GRACE_NS (5ull * 1000000000ull)

/* The caps worker has been reaped, with `siginfo` its waitid status. */
static void
render_worker_caps_reaped(const siginfo_t *siginfo)
{
   const pid_t pid = render_worker_caps.pid;
   render_worker_caps.pid = -1;
   if (render_worker_caps.asked && render_worker_caps.fd >= 0) {
      close(render_worker_caps.fd);
      render_worker_caps.fd = -1;
   }

   /* As for the jail's workers, quiet only for our own kill. */
   if ((siginfo->si_code == CLD_KILLED && !render_worker_caps.killed) ||
       siginfo->si_code == CLD_DUMPED)
      render_log("neptune caps worker %d DIED on signal %d%s", pid,
                 siginfo->si_status,
                 siginfo->si_code == CLD_DUMPED ? " (core dumped)" : "");
   else if (siginfo->si_code == CLD_EXITED && siginfo->si_status != 0)
      render_log("neptune caps worker %d exited with status %d", pid,
                 siginfo->si_status);
}

/* Reaps the caps worker if it has exited by `deadline_ns`, polling;
 * whether it is gone. */
static bool
render_worker_caps_wait_exit(uint64_t deadline_ns)
{
   while (render_worker_caps.pid >= 0) {
      siginfo_t siginfo = { 0 };
      const int ret = waitid(P_PID, (id_t)render_worker_caps.pid, &siginfo,
                             WEXITED | WNOHANG);
      if (ret < 0 && errno == EINTR)
         continue;
      if (ret < 0 || siginfo.si_pid == render_worker_caps.pid) {
         render_worker_caps_reaped(&siginfo);
         break;
      }
      if (render_worker_now_ns() >= deadline_ns)
         return false;
      usleep(10000);
   }
   return true;
}

/* SIGKILLs the caps worker, if it is still there, and reaps it. */
static void
render_worker_caps_kill(void)
{
   if (render_worker_caps.pid < 0)
      return;
   render_log("neptune caps worker %d has not exited; killing it",
              render_worker_caps.pid);
   render_worker_caps.killed = true;
   kill(render_worker_caps.pid, SIGKILL);
   siginfo_t siginfo = { 0 };
   while (waitid(P_PID, (id_t)render_worker_caps.pid, &siginfo, WEXITED) < 0 &&
          errno == EINTR)
      ;
   render_worker_caps_reaped(&siginfo);
}

/* The server is going: the caps worker gets what is left of its grace, or
 * a whole one when it has not answered yet, and is killed after that. */
static void
render_worker_caps_fini(void)
{
   if (render_worker_caps.pid >= 0) {
      uint64_t deadline_ns = render_worker_now_ns() + RENDER_WORKER_CAPS_EXIT_GRACE_NS;
      if (render_worker_caps.exit_deadline_ns &&
          render_worker_caps.exit_deadline_ns < deadline_ns)
         deadline_ns = render_worker_caps.exit_deadline_ns;
      if (!render_worker_caps_wait_exit(deadline_ns))
         render_worker_caps_kill();
   }
   if (render_worker_caps.fd >= 0) {
      close(render_worker_caps.fd);
      render_worker_caps.fd = -1;
   }
}

#endif /* ENABLE_RENDER_SERVER_WORKER_PROCESS */

static void
render_worker_jail_add_worker(struct render_worker_jail *jail,
                              struct render_worker *worker)
{
   list_add(&worker->head, &jail->workers);
   jail->worker_count++;
}

static void
render_worker_jail_remove_worker(struct render_worker_jail *jail,
                                 struct render_worker *worker)
{
   list_del(&worker->head);
   jail->worker_count--;

   free(worker);
}

static struct render_worker *
render_worker_jail_reap_any_worker(struct render_worker_jail *jail, bool block)
{
#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
   (void)jail;
   (void)block;
   return NULL;
#else
   const int options = WEXITED | (block ? 0 : WNOHANG);
   siginfo_t siginfo;
   pid_t pid;
   while (true) {
      memset(&siginfo, 0, sizeof(siginfo));
      const int ret = waitid(P_ALL, 0, &siginfo, options);
      pid = ret ? 0 : siginfo.si_pid;
      if (!pid)
         return NULL;
#if defined(ENABLE_RENDER_SERVER_WORKER_PROCESS)
      /* Not a jail worker, so not returned: NULL would tell the caller
       * that nothing more has exited, and a worker which died with it
       * would stay a zombie holding its jail slot. */
      if (render_worker_caps.pid >= 0 && pid == render_worker_caps.pid) {
         render_worker_caps_reaped(&siginfo);
         continue;
      }
#endif
      break;
   }

   struct render_worker *reaped = NULL;
   list_for_each_entry (struct render_worker, worker, &jail->workers, head) {
      if (worker->pid == pid) {
         worker->reaped = true;
         reaped = worker;
         break;
      }
   }

   /* A worker dying abnormally strands its guest context on dead rings
    * (the app spins forever); make such exits loud.
    *
    * But destroying a context SIGKILLs its worker by design (see
    * render_worker_destroy: "kill to make sure the worker exits in finite
    * time"), and that is by far the common case -- tens of times per session.
    * Reporting our own kill as a death made every teardown look like a crash
    * and buried the real ones, so say nothing when we are the killer. */
   const bool killed_by_us = reaped && reaped->destroyed;
   if ((siginfo.si_code == CLD_KILLED && !killed_by_us) ||
       siginfo.si_code == CLD_DUMPED)
      render_log("worker %d DIED on signal %d%s", pid, siginfo.si_status,
                 siginfo.si_code == CLD_DUMPED ? " (core dumped)" : "");
   else if (siginfo.si_code == CLD_EXITED && siginfo.si_status != 0)
      render_log("worker %d exited with status %d", pid, siginfo.si_status);

#if defined(__APPLE__) && defined(ENABLE_RENDER_SERVER_WORKER_PROCESS)
   /* A crash, not a kill from outside (memory pressure, a user, a test):
    * only a crash says anything about the cache. */
   if (reaped && reaped->d3dmetal && !killed_by_us &&
       (siginfo.si_code == CLD_KILLED || siginfo.si_code == CLD_DUMPED) &&
       siginfo.si_status != SIGKILL && siginfo.si_status != SIGTERM &&
       render_worker_now_ns() - reaped->spawn_ns < RENDER_WORKER_EARLY_DEATH_NS)
      render_worker_note_early_death();
#endif

   if (!reaped)
      render_log("unknown child process %d", pid);

   return reaped;
#endif
}

struct render_worker_jail *
render_worker_jail_create(int max_worker_count,
                          enum render_worker_jail_seccomp_filter seccomp_filter,
                          const char *seccomp_path)
{
   struct render_worker_jail *jail = calloc(1, sizeof(*jail));
   if (!jail)
      return NULL;

   jail->max_worker_count = max_worker_count;
   jail->sigchld_fd = -1;
   list_inithead(&jail->workers);

#ifndef ENABLE_RENDER_SERVER_WORKER_THREAD
   jail->sigchld_fd = create_sigchld_fd();
   if (jail->sigchld_fd < 0)
      goto fail;
#endif

#if defined(ENABLE_RENDER_SERVER_WORKER_MINIJAIL)
   jail->minijail = create_minijail(seccomp_filter, seccomp_path);
   if (!jail->minijail)
      goto fail;
#else
   /* TODO RENDER_WORKER_JAIL_SECCOMP_BPF */
   if (seccomp_filter != RENDER_WORKER_JAIL_SECCOMP_NONE)
      goto fail;
   (void)seccomp_path;
#endif

   return jail;

fail:
   free(jail);
   return NULL;
}

static void
render_worker_jail_wait_workers(struct render_worker_jail *jail)
{
   while (jail->worker_count) {
      struct render_worker *worker =
         render_worker_jail_reap_any_worker(jail, true /* block */);
      if (worker) {
         assert(worker->destroyed && worker->reaped);
         render_worker_jail_remove_worker(jail, worker);
      }
   }
}

void
render_worker_jail_destroy(struct render_worker_jail *jail)
{
#if defined(ENABLE_RENDER_SERVER_WORKER_PROCESS)
   /* Not in the jail, so not among the workers waited for below. */
   render_worker_caps_fini();
#endif
   render_worker_jail_wait_workers(jail);

#if defined(ENABLE_RENDER_SERVER_WORKER_MINIJAIL)
   minijail_destroy(jail->minijail);
#endif

   if (jail->sigchld_fd >= 0)
      close(jail->sigchld_fd);

   free(jail);
}

int
render_worker_jail_get_sigchld_fd(const struct render_worker_jail *jail)
{
   return jail->sigchld_fd;
}

static bool
render_worker_jail_drain_sigchld_fd(struct render_worker_jail *jail)
{
   if (jail->sigchld_fd < 0)
      return true;

#ifdef __APPLE__
   /* On macOS, drain kqueue events */
   do {
      struct kevent events[8];
      struct timespec timeout = {0, 0}; /* non-blocking */
      int nevents = kevent(jail->sigchld_fd, NULL, 0, events, 8, &timeout);
      
      if (nevents == -1) {
         if (errno == EINTR)
            continue;
         render_log("failed to read kqueue events");
         return false;
      }
      
      if (nevents == 0)
         break; /* no more events */
         
      /* Process SIGCHLD events - we don't need to do anything special
       * as the signal count is in events[i].data, but we just need to drain */
      if (nevents < 8)
         break; /* got fewer events than requested, so we're done */
         
   } while (true);
#else
   /* On Linux, drain signalfd */
   do {
      struct signalfd_siginfo siginfos[8];
      const ssize_t r = read(jail->sigchld_fd, siginfos, sizeof(siginfos));
      if (r == sizeof(siginfos))
         continue;
      if (r > 0 || (r < 0 && errno == EAGAIN))
         break;

      render_log("failed to read signalfd");
      return false;
   } while (true);
#endif

   return true;
}

bool
render_worker_jail_reap_workers(struct render_worker_jail *jail)
{
   if (!render_worker_jail_drain_sigchld_fd(jail))
      return false;

   do {
      struct render_worker *worker =
         render_worker_jail_reap_any_worker(jail, false /* block */);
      if (!worker)
         break;

      assert(worker->reaped);
      if (worker->destroyed)
         render_worker_jail_remove_worker(jail, worker);
   } while (true);

   return true;
}

void
render_worker_jail_detach_workers(struct render_worker_jail *jail)
{
   /* free workers without killing nor reaping */
   list_for_each_entry_safe (struct render_worker, worker, &jail->workers, head)
      render_worker_jail_remove_worker(jail, worker);
}

#if defined(ENABLE_RENDER_SERVER_WORKER_PROCESS) && defined(__APPLE__)

#include <crt_externs.h>
#include <mach/machine.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "render_context.h"
#include "virglrenderer.h"

/* On macOS, fork() without exec() inherits stale XPC connections
 * (Mach port based), breaking Metal shader compilation in worker
 * subprocesses.  posix_spawn() atomically creates a fresh process
 * image without an intermediate forked state.
 *
 * POSIX_SPAWN_CLOEXEC_DEFAULT closes all fds by default in the child;
 * only ctx_fd is explicitly inherited via addinherit_np.
 */

static pid_t
render_worker_spawn(const struct render_context_args *ctx_args)
{
   /* for devenv without installing server */
   char *const server_path = getenv("RENDER_SERVER_EXEC_PATH");
   const char *exec_path = server_path ? server_path : RENDER_SERVER_EXEC_PATH;

   char fd_str[16];
   char id_str[16];
   char flags_str[16];
   snprintf(fd_str, sizeof(fd_str), "%d", ctx_args->ctx_fd);
   snprintf(id_str, sizeof(id_str), "%u", ctx_args->ctx_id);
   snprintf(flags_str, sizeof(flags_str), "%u", ctx_args->init_flags);

   char *const argv[] = {
      (char *)exec_path,
      "--worker-context-fd",
      fd_str,
      "--worker-context-id",
      id_str,
      "--worker-context-init-flags",
      flags_str,
      "--worker-context-name",
      (char *)ctx_args->ctx_name,
      ctx_args->neptune_caps ? "--worker-neptune-caps" : NULL,
      NULL,
   };

   posix_spawnattr_t attr;
   if (posix_spawnattr_init(&attr) != 0)
      return -1;
   posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);

   /* The universal server binary carries one neptune D3D backend per slice:
    * x86_64 = d3dmetal-native (Apple D3DMetal is x86_64-only, runs under
    * Rosetta), arm64 = dxmt-native (native).  NPT_BACKEND selects the slice
    * for neptune workers; unset or "d3dmetal" keeps the historical x86_64
    * behavior.  Requesting a slice only matters for a universal binary;
    * CPU_TYPE_ANY last lets a thin build fall back to normal grading
    * instead of failing with EBADARCH. */
   if (ctx_args->init_flags & VIRGL_RENDERER_NEPTUNE) {
      const char *backend = getenv("NPT_BACKEND");
      const bool use_dxmt = backend && !strcmp(backend, "dxmt");
      if (backend && *backend && !use_dxmt && strcmp(backend, "d3dmetal"))
         render_log("unknown NPT_BACKEND '%s', using d3dmetal", backend);
      cpu_type_t cpu_pref[] = { use_dxmt ? CPU_TYPE_ARM64 : CPU_TYPE_X86_64,
                                CPU_TYPE_ANY };
      cpu_subtype_t cpu_subpref[] = { CPU_SUBTYPE_ANY, CPU_SUBTYPE_ANY };
      size_t ocount = 0;
      posix_spawnattr_setarchpref_np(&attr, 2, cpu_pref, cpu_subpref, &ocount);
   }

   posix_spawn_file_actions_t file_actions;
   if (posix_spawn_file_actions_init(&file_actions) != 0) {
      posix_spawnattr_destroy(&attr);
      return -1;
   }
   posix_spawn_file_actions_addinherit_np(&file_actions, STDIN_FILENO);
   posix_spawn_file_actions_addinherit_np(&file_actions, STDOUT_FILENO);
   posix_spawn_file_actions_addinherit_np(&file_actions, STDERR_FILENO);
   posix_spawn_file_actions_addinherit_np(&file_actions, ctx_args->ctx_fd);

   pid_t pid;
   int ret = posix_spawn(&pid, exec_path, &file_actions, &attr, argv, *_NSGetEnviron());

   posix_spawn_file_actions_destroy(&file_actions);
   posix_spawnattr_destroy(&attr);

   if (ret != 0) {
      render_log("posix_spawn failed: %s", strerror(ret));
      return -1;
   }

   return pid;
}

#endif /* ENABLE_RENDER_SERVER_WORKER_PROCESS && __APPLE__ */

#if defined(ENABLE_RENDER_SERVER_WORKER_PROCESS)

#include "render_context.h"
#include "virglrenderer.h"

#ifndef __APPLE__
#include <sys/syscall.h>
#include <syslog.h>
#include <unistd.h>

/* In the forked caps worker: close every fd it inherited from the server
 * but its socket (`keep`) and stdio.  It would otherwise hold the server's
 * socket to the client, its SIGCHLD fd and anything else it had open, and
 * the client would not see the server's socket hang up while the worker
 * lives on after the server.  syslog's socket is among them, so it is
 * closed through syslog, which must not send to an fd number reused later,
 * and opened again. */
static void
render_worker_caps_close_inherited_fds(int keep)
{
   closelog();
#ifdef SYS_close_range
   if (!syscall(SYS_close_range, (unsigned)keep + 1, ~0u, 0u)) {
      if (keep > 3)
         syscall(SYS_close_range, 3u, (unsigned)keep - 1, 0u);
      render_log_init();
      return;
   }
#endif
   long max = sysconf(_SC_OPEN_MAX);
   if (max < 0)
      max = 1024;
   for (long fd = 3; fd < max; fd++) {
      if (fd != keep)
         close((int)fd);
   }
   render_log_init();
}
#endif /* !__APPLE__ */

/* The longest the caps worker is given, from when it is started: loading
 * the back end and making its devices takes about a second, and much more
 * with a cold shader cache. */
#define RENDER_WORKER_CAPS_DEADLINE_NS (60ull * 1000000000ull)

/* A worker made for one question (RENDER_CLIENT_OP_NEPTUNE_CAPS): it loads
 * the Neptune back end in the slice the back end lives in, writes its
 * answer -- a uint32_t size and that many bytes -- and exits.  Started
 * ahead of the question (RENDER_CLIENT_OP_NEPTUNE_CAPS_START), so that the
 * back end loads while the guest boots rather than while the first capset
 * fetch waits for it. */
void
render_worker_neptune_caps_start(void)
{
   if (render_worker_caps.started)
      return;
   render_worker_caps.started = true;

   int fds[2];
   if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds))
      return;

   struct render_context_args args = {
      .init_flags = VIRGL_RENDERER_NEPTUNE,
      .ctx_fd = fds[1],
      .neptune_caps = true,
   };
   snprintf(args.ctx_name, sizeof(args.ctx_name), "neptune-caps");
#ifdef __APPLE__
   const pid_t pid = render_worker_spawn(&args);
#else
   /* A forked worker needs no exec: the child answers and ends here, and
    * never returns to the server's loop. */
   const pid_t pid = fork();
   if (pid == 0) {
      render_worker_caps_close_inherited_fds(fds[1]);
      _exit(render_neptune_caps_main(&args) ? 0 : 1);
   }
#endif
   close(fds[1]);
   if (pid < 0) {
      close(fds[0]);
      return;
   }
   render_worker_caps.pid = pid;
   render_worker_caps.fd = fds[0];
   render_worker_caps.deadline_ns =
      render_worker_now_ns() + RENDER_WORKER_CAPS_DEADLINE_NS;
}

/* How long the rest of an answer which has begun to arrive is waited for,
 * per read, whatever the deadline. */
#define RENDER_WORKER_CAPS_READ_MS 2000

/* The worker's answer, waited for until its deadline: the server does
 * nothing else meanwhile.  The worker then exits by itself, reaped by the
 * jail's reaper on its SIGCHLD, and is killed only if it is still there
 * after its grace (render_worker_neptune_caps_expire): an exit which hangs
 * in the back end's teardown must not hold the server, and one which is
 * only slow must not be cut short. */
size_t
render_worker_neptune_caps(void *out, size_t max)
{
   render_worker_neptune_caps_start();
   if (render_worker_caps.asked || render_worker_caps.fd < 0)
      return 0;
   render_worker_caps.asked = true;

   uint8_t buf[sizeof(uint32_t) + RENDER_NEPTUNE_CAPS_MAX];
   size_t got = 0;
   uint32_t size = 0;
   bool ok = false;
   while (true) {
      /* The deadline bounds the wait for the answer to begin only: an
       * answer which is already in is read however late the question
       * comes (the first fetch can come long after the worker was
       * started, when the guest's driver is installed after its boot),
       * and so is the rest of one which has begun. */
      int timeout_ms = RENDER_WORKER_CAPS_READ_MS;
      if (!got) {
         const uint64_t now = render_worker_now_ns();
         timeout_ms = now < render_worker_caps.deadline_ns
            ? (int)((render_worker_caps.deadline_ns - now + 999999) / 1000000)
            : 0;
      }
      struct pollfd pfd = { .fd = render_worker_caps.fd, .events = POLLIN };
      const int n = poll(&pfd, 1, timeout_ms);
      if (n < 0 && errno == EINTR)
         continue;
      if (n < 0)
         break;
      if (n == 0) {
         if (got) {
            render_log("neptune caps: the worker's answer stopped short");
            break;
         }
         if (timeout_ms == 0) {
            render_log("neptune caps: the worker did not answer");
            break;
         }
         continue;
      }
      const ssize_t r = read(render_worker_caps.fd, buf + got, sizeof(buf) - got);
      if (r < 0 && errno == EINTR)
         continue;
      if (r <= 0)
         break;
      got += (size_t)r;
      if (got >= sizeof(size)) {
         memcpy(&size, buf, sizeof(size));
         if (size > RENDER_NEPTUNE_CAPS_MAX)
            break;
         if (got >= sizeof(size) + size) {
            ok = true;
            break;
         }
      }
   }
   if (render_worker_caps.pid >= 0) {
      render_worker_caps.exit_deadline_ns =
         render_worker_now_ns() + RENDER_WORKER_CAPS_EXIT_GRACE_NS;
   } else {
      close(render_worker_caps.fd);
      render_worker_caps.fd = -1;
   }

   if (!ok || size > max)
      return 0;
   memcpy(out, buf + sizeof(size), size);
   return size;
}

int
render_worker_neptune_caps_timeout_ms(void)
{
   if (render_worker_caps.pid < 0 || !render_worker_caps.exit_deadline_ns)
      return -1;
   const uint64_t now = render_worker_now_ns();
   if (now >= render_worker_caps.exit_deadline_ns)
      return 0;
   return (int)((render_worker_caps.exit_deadline_ns - now + 999999) / 1000000);
}

void
render_worker_neptune_caps_expire(void)
{
   if (render_worker_caps.pid >= 0 && render_worker_caps.exit_deadline_ns &&
       render_worker_now_ns() >= render_worker_caps.exit_deadline_ns)
      render_worker_caps_kill();
}

#endif /* ENABLE_RENDER_SERVER_WORKER_PROCESS */

struct render_worker *
render_worker_create(struct render_worker_jail *jail,
                     int (*thread_func)(void *thread_data),
                     void *thread_data,
                     size_t thread_data_size)
{
   if (jail->worker_count >= jail->max_worker_count) {
      render_log("too many workers");
      return NULL;
   }

   struct render_worker *worker = calloc(1, sizeof(*worker) + thread_data_size);
   if (!worker)
      return NULL;

   memcpy(worker->thread_data, thread_data, thread_data_size);

   bool ok;
#if defined(ENABLE_RENDER_SERVER_WORKER_PROCESS)
#ifdef __APPLE__
   {
      const struct render_context_args *ctx_args =
         (const struct render_context_args *)worker->thread_data;
      worker->pid = render_worker_spawn(ctx_args);
      ok = worker->pid >= 0;
      worker->spawn_ns = render_worker_now_ns();
      const char *backend = getenv("NPT_BACKEND");
      worker->d3dmetal = (ctx_args->init_flags & VIRGL_RENDERER_NEPTUNE) &&
                         !(backend && !strcmp(backend, "dxmt"));
   }
#else
   worker->pid = fork();
   ok = worker->pid >= 0;
#endif
   (void)thread_func;
#elif defined(ENABLE_RENDER_SERVER_WORKER_THREAD)
   ok = thrd_create(&worker->thread, thread_func, worker->thread_data) == thrd_success;
#elif defined(ENABLE_RENDER_SERVER_WORKER_MINIJAIL)
   worker->pid = fork_minijail(jail->minijail);
   ok = worker->pid >= 0;
   (void)thread_func;
#endif
   if (!ok) {
      free(worker);
      return NULL;
   }

   render_worker_jail_add_worker(jail, worker);

   return worker;
}

void
render_worker_destroy(struct render_worker_jail *jail, struct render_worker *worker)
{
   assert(render_worker_is_record(worker));

#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
   /* we trust the thread to clean up and exit in finite time */
   thrd_join(worker->thread, NULL);
   worker->reaped = true;
#else
   /* kill to make sure the worker exits in finite time */
   if (!worker->reaped)
      kill(worker->pid, SIGKILL);
#endif

   worker->destroyed = true;

   if (worker->reaped)
      render_worker_jail_remove_worker(jail, worker);
}

bool
render_worker_is_record(const struct render_worker *worker)
{
   /* return false if called from the worker itself */
#ifdef ENABLE_RENDER_SERVER_WORKER_THREAD
   return !thrd_equal(worker->thread, thrd_current());
#else
   return worker->pid > 0;
#endif
}
