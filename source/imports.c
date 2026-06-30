/* imports.c -- libViewer_GP.so import resolution (Castle of Illusion)
 *
 * The dynlib_functions table below resolves every UND import of the engine:
 * NDK NativeActivity APIs (android_host.c), libc/bionic shims (libc_shim.c +
 * newlib), EGL/GLES2 (switch-mesa), the GNU C++ runtime, and FMOD Ex.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#define _GNU_SOURCE

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <wchar.h>
#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <malloc.h>
#include <semaphore.h>
#include <time.h>
#include <sys/time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <switch.h>

#include "config.h"
#include "so_util.h"
#include "util.h"
#include "libc_shim.h"
#include "android_host.h"
#include "opensl.h"
#include "fps_overlay.h"

extern uintptr_t __cxa_atexit;
extern uintptr_t __stack_chk_fail;

static char *__ctype_ptr_ = (char *)&_ctype_;
static uint64_t __stack_chk_guard_fake = 0x4242424242424242;

// bionic stdio globals the engine references directly. Point them at the fake
// __sF FILEs so writes are swallowed (is_fake_file), never a real FILE* deref.
FILE *stderr_fake = (FILE *)fake_sF[2];
static FILE *stdout_fake = (FILE *)fake_sF[1];

// ---------------------------------------------------------------------------
// logging / assert
// ---------------------------------------------------------------------------

int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
  (void)prio;
#ifdef DEBUG_LOG
  // drop the glue's per-event "New input event" spam (floods the log)
  if (fmt && strstr(fmt, "New input event")) return 0;
  va_list list;
  static char string[0x1000];
  va_start(list, fmt);
  vsnprintf(string, sizeof(string), fmt, list);
  va_end(list);
  debugPrintf("%s: %s\n", tag, string);
#else
  (void)tag; (void)fmt;
#endif
  return 0;
}

static void __assert2(const char *file, int line, const char *func, const char *expr) {
  debugPrintf("assertion failed:\n%s:%d (%s): %s\n", file, line, func ? func : "?", expr);
}

int __android_log_write(int prio, const char *tag, const char *text) {
  (void)prio;
#ifdef DEBUG_LOG
  debugPrintf("%s: %s\n", tag ? tag : "?", text ? text : "");
#else
  (void)tag; (void)text;
#endif
  return 0;
}

// ---------------------------------------------------------------------------
// dlopen/dlsym: route FMOD's dlopen("libOpenSLES.so") to the audout bridge
// (opensl.c). Other libs get a generic non-NULL handle with dlsym -> NULL.
// ---------------------------------------------------------------------------

#define DL_HANDLE_OPENSLES ((void *)0x5151)
#define DL_HANDLE_GENERIC  ((void *)0x5150)

static void *dlopen_fake(const char *name, int flag) {
  (void)flag;
  if (name && strstr(name, "OpenSLES")) {
    debugPrintf("dlopen(%s) -> OpenSL bridge\n", name);
    return DL_HANDLE_OPENSLES;
  }
  debugPrintf("dlopen(%s) -> generic\n", name ? name : "(null)");
  return DL_HANDLE_GENERIC;
}

static void *dlsym_fake(void *handle, const char *name) {
  if (handle == DL_HANDLE_OPENSLES)
    return opensl_dlsym(name);
  return NULL;
}

static int dlclose_fake(void *handle) { (void)handle; return 0; }
static const char *dlerror_fake(void) { return NULL; }

// fortified open used by libfmodex for non-O_CREAT opens
static int __open_2(const char *path, int flags) { return open(path, flags); }

// no-op on the SD fs
static int utime_fake(const char *path, const void *times) { (void)path; (void)times; return 0; }
static int chown_fake(const char *path, unsigned uid, unsigned gid) {
  (void)path; (void)uid; (void)gid; return 0;
}

// bionic pthread_once_t is a plain int; newlib's is a wider struct, so don't
// route to newlib. A guarded one-shot is all FMOD's single-threaded init needs.
static int pthread_once_fake(int *once, void (*init)(void)) {
  if (once && __atomic_exchange_n(once, 1, __ATOMIC_SEQ_CST) == 0 && init)
    init();
  return 0;
}

// ---------------------------------------------------------------------------
// fortified read/write/close/fcntl: the glue's command pipe uses fake fds
// (android_host.c); everything else is a real newlib fd.
// ---------------------------------------------------------------------------

ssize_t __read_chk(int fd, void *buf, size_t count, size_t buf_size) {
  (void)buf_size;
  if (android_fake_fd_is_fake(fd))
    return android_fake_fd_read(fd, buf, count);
  return read(fd, buf, count);
}

ssize_t __write_chk(int fd, const void *buf, size_t count, size_t buf_size) {
  (void)buf_size;
  if (android_fake_fd_is_fake(fd))
    return android_fake_fd_write(fd, buf, count);
  return write(fd, buf, count);
}

static int close_fake(int fd) {
  if (android_fake_fd_is_fake(fd))
    return android_fake_fd_close(fd);
  return close(fd);
}

static int fcntl_fake(int fd, int cmd, ...) {
  if (android_fake_fd_is_fake(fd))
    return 0; // O_NONBLOCK etc. on the fake pipe: accept silently
  va_list va;
  va_start(va, cmd);
  void *arg = va_arg(va, void *);
  va_end(va);
  return fcntl(fd, cmd, arg);
}

// ---------------------------------------------------------------------------
// pthread wrappers: bionic struct layouts differ from newlib, so the game's
// opaque pthread objects (>= 8 bytes on arm64) hold a pointer to the real one.
// ---------------------------------------------------------------------------

static int pthread_mutex_init_fake(pthread_mutex_t **uid, const int *attr) {
  pthread_mutex_t *m = calloc(1, sizeof(pthread_mutex_t));
  if (!m) return -1;
  const int recursive = (attr && *attr == 1); // bionic PTHREAD_MUTEX_RECURSIVE
  // honor recursive: the engine's CriticalSection self-deadlocks without it
  pthread_mutexattr_t a;
  pthread_mutexattr_init(&a);
  if (recursive)
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
  int ret = pthread_mutex_init(m, &a);
  pthread_mutexattr_destroy(&a);
  if (ret != 0) { free(m); return -1; }
  *uid = m;
  return 0;
}
static int pthread_mutex_destroy_fake(pthread_mutex_t **uid) {
  if (uid && *uid && (uintptr_t)*uid > 0x8000) {
    pthread_mutex_destroy(*uid);
    free(*uid);
    *uid = NULL;
  }
  return 0;
}
static int pthread_mutex_lock_fake(pthread_mutex_t **uid) {
  int ret = 0;
  if (!*uid) ret = pthread_mutex_init_fake(uid, NULL);
  else if ((uintptr_t)*uid == 0x4000) { int a = 1; ret = pthread_mutex_init_fake(uid, &a); }
  if (ret < 0) return ret;
  return pthread_mutex_lock(*uid);
}
static int pthread_mutex_unlock_fake(pthread_mutex_t **uid) {
  int ret = 0;
  if (!*uid) ret = pthread_mutex_init_fake(uid, NULL);
  else if ((uintptr_t)*uid == 0x4000) { int a = 1; ret = pthread_mutex_init_fake(uid, &a); }
  if (ret < 0) return ret;
  return pthread_mutex_unlock(*uid);
}
static int pthread_cond_init_fake(pthread_cond_t **cnd, const int *attr) {
  (void)attr;
  pthread_cond_t *c = calloc(1, sizeof(pthread_cond_t));
  if (!c) return -1;
  *c = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
  if (pthread_cond_init(c, NULL) < 0) { free(c); return -1; }
  *cnd = c;
  return 0;
}
static int pthread_cond_destroy_fake(pthread_cond_t **cnd) {
  if (cnd && *cnd) { pthread_cond_destroy(*cnd); free(*cnd); *cnd = NULL; }
  return 0;
}
static int pthread_cond_signal_fake(pthread_cond_t **cnd) {
  if (!*cnd && pthread_cond_init_fake(cnd, NULL) < 0) return -1;
  return pthread_cond_signal(*cnd);
}
static int pthread_cond_broadcast_fake(pthread_cond_t **cnd) {
  if (!*cnd && pthread_cond_init_fake(cnd, NULL) < 0) return -1;
  return pthread_cond_broadcast(*cnd);
}
static int pthread_cond_wait_fake(pthread_cond_t **cnd, pthread_mutex_t **mtx) {
  if (!*cnd && pthread_cond_init_fake(cnd, NULL) < 0) return -1;
  return pthread_cond_wait(*cnd, *mtx);
}
// Game code reads its stack-guard cookie from TPIDR_EL0+40 (bionic TLS), which
// the Switch leaves unset, so install a zeroed bionic-TLS buffer on each
// spawned thread before it enters game/glue code. Leaked on thread exit.
typedef struct {
  void *(*entry)(void *);
  void *arg;
  uint8_t tls[0x100];
} ThreadStart;

static void *pthread_trampoline(void *p) {
  ThreadStart *s = p;
  void *(*entry)(void *) = s->entry;
  void *arg = s->arg;
  memset(s->tls, 0, sizeof(s->tls));
  armSetTlsRw(s->tls);
  return entry(arg);
}

// bionic mutexattr is a small int we stash the type in; pthread_mutex_init_fake
// reads *attr == 1 (PTHREAD_MUTEX_RECURSIVE) to build a recursive mutex.
static int pthread_mutexattr_init_fake(int *attr) {
  if (attr) *attr = 0; // PTHREAD_MUTEX_NORMAL
  return 0;
}
static int pthread_mutexattr_settype_fake(int *attr, int type) {
  if (attr) *attr = type;
  return 0;
}

static int pthread_create_fake(pthread_t *thread, const void *unused, void *entry, void *arg) {
  (void)unused;
  ThreadStart *s = calloc(1, sizeof(*s));
  if (!s)
    return -1;
  s->entry = entry;
  s->arg = arg;
  int rc = pthread_create(thread, NULL, pthread_trampoline, s);
  debugPrintf("pthread_create(entry=%p) -> rc=%d tid=%lu\n", entry, rc, thread ? (unsigned long)*thread : 0);
  if (rc != 0)
    free(s);
  return rc;
}

// ---------------------------------------------------------------------------
// sockets: stub the BSD layer to failure (COI only uses it for optional
// telemetry, which degrades gracefully when offline)
// ---------------------------------------------------------------------------

static int socket_fail(void) { errno = EAFNOSUPPORT; return -1; }
static void *null_ptr(void) { return NULL; }
static int select_fake(int n, void *r, void *w, void *e, void *t) {
  (void)n; (void)r; (void)w; (void)e; (void)t;
  return 0; // nothing ready
}
static void fd_noop(void) {}

// ---------------------------------------------------------------------------
// misc libc bits
// ---------------------------------------------------------------------------

static int getpid_fake(void) { return 1; }
static void sincosf_local(float x, float *s, float *c) { *s = sinf(x); *c = cosf(x); }

// ---------------------------------------------------------------------------
// GL hooks (optional quality tweaks) + the OES program-binary fallback
// ---------------------------------------------------------------------------

static void glTexParameteriHook(GLenum target, GLenum param, GLint val) {
  if (val == GL_LINEAR_MIPMAP_NEAREST) // force trilinear
    val = GL_LINEAR_MIPMAP_LINEAR;
  glTexParameteri(target, param, val);
}

// the engine's precompiled GLES program binaries (Android driver format) can't
// load on mesa; no-op so the program stays unlinked and the engine recompiles.
static void glProgramBinaryOES_stub(GLuint program, GLenum binaryFormat,
    const void *binary, GLint length) {
  (void)program; (void)binaryFormat; (void)binary; (void)length;
}

static void glGetShaderInfoLogHook(GLuint shader, GLsizei maxLength, GLsizei *length, GLchar *infoLog) {
  glGetShaderInfoLog(shader, maxLength, length, infoLog);
  debugPrintf("shader info log:\n%s\n", infoLog);
}

// ---------------------------------------------------------------------------
// EGL/GL diagnostics: trace the graphics bring-up. The thread id is logged
// because a GL context is current per-thread.
// ---------------------------------------------------------------------------

static unsigned cur_tid(void) {
  u64 tid = 0;
  svcGetThreadId(&tid, CUR_THREAD_HANDLE);
  return (unsigned)tid;
}

// The game's config-selection yields NULL on mesa and then passes that NULL
// config on -> EGL_BAD_CONFIG. Pick a good ES2 config and substitute it for NULL.
static EGLConfig g_egl_config = NULL;
static EGLDisplay g_egl_dpy = NULL;

static void pick_egl_config(EGLDisplay dpy) {
  const EGLint attribs[] = {
    EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
    EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
    EGL_RED_SIZE,   8,
    EGL_GREEN_SIZE, 8,
    EGL_BLUE_SIZE,  8,
    EGL_ALPHA_SIZE, 8,
    EGL_DEPTH_SIZE, 24,
    EGL_STENCIL_SIZE, 8,
    EGL_NONE
  };
  EGLConfig cfg = NULL;
  EGLint n = 0;
  if (eglChooseConfig(dpy, attribs, &cfg, 1, &n) && n > 0) {
    g_egl_config = cfg;
  } else {
    // relax depth/stencil if the exact combo isn't available
    const EGLint relaxed[] = {
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
      EGL_DEPTH_SIZE, 16, EGL_NONE
    };
    if (eglChooseConfig(dpy, relaxed, &cfg, 1, &n) && n > 0)
      g_egl_config = cfg;
  }
  g_egl_dpy = dpy;
  debugPrintf("EGL: picked fallback config=%p (n=%d)\n", (void *)g_egl_config, n);
}

static EGLDisplay eglGetDisplayHook(EGLNativeDisplayType dpy) {
  EGLDisplay d = eglGetDisplay(dpy);
  debugPrintf("EGL[t%u]: eglGetDisplay(%p) -> %p\n", cur_tid(), (void *)dpy, (void *)d);
  return d;
}
static EGLBoolean eglInitializeHook(EGLDisplay dpy, EGLint *major, EGLint *minor) {
  EGLBoolean r = eglInitialize(dpy, major, minor);
  // the game never calls eglBindAPI; bind ES or mesa defaults to desktop GL and
  // rejects the ES config (re-bound per-thread at context creation)
  EGLBoolean bound = eglBindAPI(EGL_OPENGL_ES_API);
  debugPrintf("EGL: eglInitialize -> %d (v%d.%d) bindES=%d err=0x%x\n", r,
              major ? *major : -1, minor ? *minor : -1, bound, eglGetError());
  if (r)
    pick_egl_config(dpy);
  return r;
}
static EGLBoolean eglChooseConfigHook(EGLDisplay dpy, const EGLint *attrib,
    EGLConfig *configs, EGLint sz, EGLint *num) {
  EGLBoolean r = eglChooseConfig(dpy, attrib, configs, sz, num);
  debugPrintf("EGL: eglChooseConfig -> %d num=%d err=0x%x\n", r, num ? *num : -1, eglGetError());
  return r;
}
static EGLContext eglCreateContextHook(EGLDisplay dpy, EGLConfig cfg, EGLContext share, const EGLint *attrib) {
  eglBindAPI(EGL_OPENGL_ES_API); // per-thread; ensure ES is current here too
  if (!cfg && g_egl_config) { cfg = g_egl_config; debugPrintf("EGL: substituting config for NULL\n"); }
  EGLContext c = eglCreateContext(dpy, cfg, share, attrib);
  debugPrintf("EGL: eglCreateContext(cfg=%p) -> %p err=0x%x\n", (void *)cfg, (void *)c, eglGetError());
  return c;
}
static EGLSurface eglCreateWindowSurfaceHook(EGLDisplay dpy, EGLConfig cfg, EGLNativeWindowType win, const EGLint *attrib) {
  if (!cfg && g_egl_config) { cfg = g_egl_config; debugPrintf("EGL: substituting config for NULL (surface)\n"); }
  debugPrintf("EGL[t%u]: eglCreateWindowSurface(cfg=%p win=%p) ...\n", cur_tid(), (void *)cfg, (void *)win);
  EGLSurface s = eglCreateWindowSurface(dpy, cfg, win, attrib);
  debugPrintf("EGL[t%u]: eglCreateWindowSurface -> %p err=0x%x\n", cur_tid(), (void *)s, eglGetError());
  return s;
}
static EGLBoolean eglMakeCurrentHook(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx) {
  EGLBoolean r = eglMakeCurrent(dpy, draw, read, ctx);
  debugPrintf("EGL[t%u]: eglMakeCurrent(draw=%p ctx=%p) -> %d err=0x%x\n", cur_tid(), (void *)draw, (void *)ctx, r, eglGetError());
  if (r && ctx) {
    const char *ver = (const char *)glGetString(GL_VERSION);
    const char *rend = (const char *)glGetString(GL_RENDERER);
    debugPrintf("GL: version=%s renderer=%s\n", ver ? ver : "?", rend ? rend : "?");
  }
  return r;
}
static EGLBoolean eglSwapBuffersHook(EGLDisplay dpy, EGLSurface surf) {
  if (config.show_fps)
    fps_overlay_render();
  return eglSwapBuffers(dpy, surf);
}
static void glClearHook(GLbitfield mask) {
  glClear(mask);
  static int once = 0;
  if (!once) { once = 1; debugPrintf("GL: first glClear(0x%x) err=0x%x\n", mask, glGetError()); }
}

// engine does strstr/strlen on glGetString results without null-checking; mesa
// returns NULL with no context, so never hand it NULL
static const GLubyte *glGetStringHook(GLenum name) {
  const GLubyte *s = glGetString(name);
  return s ? s : (const GLubyte *)"";
}

// ---------------------------------------------------------------------------
// C++ runtime (GNU libstdc++/libsupc++): declare the imported symbols so the
// linker pulls them in; the table stores their addresses.
// ---------------------------------------------------------------------------

extern void __cxa_throw(void *, void *, void *);
extern void *__cxa_allocate_exception(size_t);
extern void __cxa_free_exception(void *);
extern void *__cxa_begin_catch(void *);
extern void __cxa_end_catch(void);
extern void __cxa_rethrow(void);
extern void __cxa_pure_virtual(void);
extern int __gxx_personality_v0(int, int, uint64_t, void *, void *);
extern void _ZSt9terminatev(void);          // std::terminate()
extern void _ZNSt9exceptionD2Ev(void *);     // std::exception::~exception()
extern char _ZTISt9exception[];              // typeinfo for std::exception
extern char _ZTIi[], _ZTIj[], _ZTIf[], _ZTIb[];
extern char _ZTVN10__cxxabiv116__enum_type_infoE[];
extern char _ZTVN10__cxxabiv117__class_type_infoE[];
extern char _ZTVN10__cxxabiv120__si_class_type_infoE[];
extern char _ZTVN10__cxxabiv121__vmi_class_type_infoE[];

// ---------------------------------------------------------------------------
// import table
// ---------------------------------------------------------------------------

DynLibFunction dynlib_functions[] = {
  // --- bionic stdio globals & logging ---
  { "__sF", (uintptr_t)&fake_sF },
  { "stdout", (uintptr_t)&stdout_fake },
  { "stderr", (uintptr_t)&stderr_fake },
  { "__android_log_print", (uintptr_t)&__android_log_print },
  { "__assert2", (uintptr_t)&__assert2 },
  { "android_set_abort_message", (uintptr_t)&android_set_abort_message_fake },

  // --- C runtime / errno / stack guard ---
  { "__cxa_atexit", (uintptr_t)&__cxa_atexit },
  { "__cxa_finalize", (uintptr_t)&ret0 },
  { "__errno", (uintptr_t)&__errno },
  { "__stack_chk_fail", (uintptr_t)&__stack_chk_fail },
  { "__stack_chk_guard", (uintptr_t)&__stack_chk_guard_fake },
  { "_ctype_", (uintptr_t)&__ctype_ptr_ },
  { "__register_atfork", (uintptr_t)&__register_atfork_fake },
  { "__system_property_get", (uintptr_t)&__system_property_get_fake },
  { "getauxval", (uintptr_t)&getauxval_fake },
  { "syscall", (uintptr_t)&syscall_fake },
  { "sysconf", (uintptr_t)&sysconf_fake },
  { "dl_iterate_phdr", (uintptr_t)&so_dl_iterate_phdr },
  { "abort", (uintptr_t)&abort },
  { "getpid", (uintptr_t)&getpid_fake },

  // --- fortify wrappers ---
  { "__memcpy_chk", (uintptr_t)&__memcpy_chk_fake },
  { "__memmove_chk", (uintptr_t)&__memmove_chk_fake },
  { "__memset_chk", (uintptr_t)&__memset_chk_fake },
  { "__strcat_chk", (uintptr_t)&__strcat_chk_fake },
  { "__strchr_chk", (uintptr_t)&__strchr_chk_fake },
  { "__strcpy_chk", (uintptr_t)&__strcpy_chk_fake },
  { "__strlen_chk", (uintptr_t)&__strlen_chk_fake },
  { "__strncat_chk", (uintptr_t)&__strncat_chk_fake },
  { "__strncpy_chk", (uintptr_t)&__strncpy_chk_fake },
  { "__strncpy_chk2", (uintptr_t)&__strncpy_chk2_fake },
  { "__vsnprintf_chk", (uintptr_t)&__vsnprintf_chk_fake },
  { "__vsprintf_chk", (uintptr_t)&__vsprintf_chk_fake },
  { "__read_chk", (uintptr_t)&__read_chk },
  { "__write_chk", (uintptr_t)&__write_chk },
  { "__fread_chk", (uintptr_t)&__fread_chk_fake },
  { "__fwrite_chk", (uintptr_t)&__fwrite_chk_fake },
  { "__FD_SET_chk", (uintptr_t)&fd_noop },
  { "__FD_ISSET_chk", (uintptr_t)&ret0 },
  { "__recvfrom_chk", (uintptr_t)&socket_fail },
  { "__sendto_chk", (uintptr_t)&socket_fail },

  // --- memory ---
  { "malloc", (uintptr_t)&malloc },
  { "free", (uintptr_t)&free },

  // --- math ---
  { "acosf", (uintptr_t)&acosf },
  { "asinf", (uintptr_t)&asinf },
  { "atanf", (uintptr_t)&atanf },
  { "atan2f", (uintptr_t)&atan2f },
  { "cosf", (uintptr_t)&cosf },
  { "sinf", (uintptr_t)&sinf },
  { "tanf", (uintptr_t)&tanf },
  { "powf", (uintptr_t)&powf },
  { "fmodf", (uintptr_t)&fmodf },
  { "log", (uintptr_t)&log },
  { "sin", (uintptr_t)&sin },
  { "sincosf", (uintptr_t)&sincosf_local },

  // --- string / wchar / ctype ---
  { "memchr", (uintptr_t)&memchr },
  { "memcmp", (uintptr_t)&memcmp },
  { "memcpy", (uintptr_t)&memcpy },
  { "memmove", (uintptr_t)&memmove },
  { "memset", (uintptr_t)&memset },
  { "strcasecmp", (uintptr_t)&strcasecmp },
  { "strchr", (uintptr_t)&strchr },
  { "strcmp", (uintptr_t)&strcmp },
  { "strerror", (uintptr_t)&strerror },
  { "strlen", (uintptr_t)&strlen },
  { "strncasecmp", (uintptr_t)&strncasecmp },
  { "strncmp", (uintptr_t)&strncmp },
  { "strstr", (uintptr_t)&strstr },
  { "strtod", (uintptr_t)&strtod },
  { "strtof", (uintptr_t)&strtof },
  { "strtok", (uintptr_t)&strtok },
  { "strtol", (uintptr_t)&strtol },
  { "strtold", (uintptr_t)&strtold },
  { "strtoll", (uintptr_t)&strtoll },
  { "strtoul", (uintptr_t)&strtoul },
  { "strtoull", (uintptr_t)&strtoull },
  { "atof", (uintptr_t)&atof },
  { "atoi", (uintptr_t)&atoi },
  { "rand", (uintptr_t)&rand },
  { "wcslen", (uintptr_t)&wcslen },
  { "wcstod", (uintptr_t)&wcstod },
  { "wcstof", (uintptr_t)&wcstof },
  { "wcstol", (uintptr_t)&wcstol },
  { "wcstold", (uintptr_t)&wcstold },
  { "wcstoll", (uintptr_t)&wcstoll },
  { "wcstoul", (uintptr_t)&wcstoul },
  { "wcstoull", (uintptr_t)&wcstoull },
  { "wmemchr", (uintptr_t)&wmemchr },
  { "wmemcmp", (uintptr_t)&wmemcmp },
  { "wmemcpy", (uintptr_t)&wmemcpy },
  { "wmemmove", (uintptr_t)&wmemmove },
  { "wmemset", (uintptr_t)&wmemset },

  // --- formatted I/O ---
  { "printf", (uintptr_t)&debugPrintf },
  { "snprintf", (uintptr_t)&snprintf },
  { "sscanf", (uintptr_t)&sscanf },
  { "swprintf", (uintptr_t)&swprintf },
  { "vasprintf", (uintptr_t)&vasprintf },
  { "vfprintf", (uintptr_t)&vfprintf_fake },
  { "fprintf", (uintptr_t)&fprintf_fake },
  { "fputc", (uintptr_t)&fputc_fake },

  // --- stdio file I/O ---
  { "fopen", (uintptr_t)&fopen_fake },
  { "fclose", (uintptr_t)&fclose_fake },
  { "fflush", (uintptr_t)&fflush_fake },
  { "fread", (uintptr_t)&fread_fake },
  { "fwrite", (uintptr_t)&fwrite_fake },
  { "fseek", (uintptr_t)&fseek_fake },
  { "ftell", (uintptr_t)&ftell },

  // --- low-level fds (fake-pipe aware) ---
  { "close", (uintptr_t)&close_fake },
  { "fcntl", (uintptr_t)&fcntl_fake },
  { "pipe", (uintptr_t)&android_pipe_fake },

  // --- time / sleep ---
  { "clock_gettime", (uintptr_t)&clock_gettime },
  { "time", (uintptr_t)&time },
  { "usleep", (uintptr_t)&usleep },

  // --- pthread ---
  { "pthread_create", (uintptr_t)&pthread_create_fake },
  { "pthread_self", (uintptr_t)&pthread_self },
  { "pthread_attr_init", (uintptr_t)&ret0 },
  { "pthread_attr_setdetachstate", (uintptr_t)&ret0 },
  { "pthread_mutexattr_init", (uintptr_t)&pthread_mutexattr_init_fake },
  { "pthread_mutexattr_settype", (uintptr_t)&pthread_mutexattr_settype_fake },
  { "pthread_condattr_init", (uintptr_t)&ret0 },
  { "pthread_mutex_init", (uintptr_t)&pthread_mutex_init_fake },
  { "pthread_mutex_destroy", (uintptr_t)&pthread_mutex_destroy_fake },
  { "pthread_mutex_lock", (uintptr_t)&pthread_mutex_lock_fake },
  { "pthread_mutex_unlock", (uintptr_t)&pthread_mutex_unlock_fake },
  { "pthread_cond_init", (uintptr_t)&pthread_cond_init_fake },
  { "pthread_cond_destroy", (uintptr_t)&pthread_cond_destroy_fake },
  { "pthread_cond_signal", (uintptr_t)&pthread_cond_signal_fake },
  { "pthread_cond_broadcast", (uintptr_t)&pthread_cond_broadcast_fake },
  { "pthread_cond_wait", (uintptr_t)&pthread_cond_wait_fake },
  { "pthread_rwlock_rdlock", (uintptr_t)&pthread_rwlock_rdlock_fake },
  { "pthread_rwlock_wrlock", (uintptr_t)&pthread_rwlock_wrlock_fake },
  { "pthread_rwlock_unlock", (uintptr_t)&pthread_rwlock_unlock_fake },

  // --- sockets (stubbed to offline) ---
  { "socket", (uintptr_t)&socket_fail },
  { "accept", (uintptr_t)&socket_fail },
  { "bind", (uintptr_t)&socket_fail },
  { "connect", (uintptr_t)&socket_fail },
  { "listen", (uintptr_t)&socket_fail },
  { "recvfrom", (uintptr_t)&socket_fail },
  { "sendto", (uintptr_t)&socket_fail },
  { "setsockopt", (uintptr_t)&socket_fail },
  { "shutdown", (uintptr_t)&socket_fail },
  { "select", (uintptr_t)&select_fake },
  { "gethostbyname", (uintptr_t)&null_ptr },
  { "inet_addr", (uintptr_t)&retm1 },
  { "inet_ntoa", (uintptr_t)&null_ptr },
  { "openlog", (uintptr_t)&ret0 },
  { "closelog", (uintptr_t)&ret0 },
  { "syslog", (uintptr_t)&ret0 },

  // --- NDK NativeActivity APIs (android_host.c) ---
  { "AAssetManager_open", (uintptr_t)&AAssetManager_open_fake },
  { "AAsset_close", (uintptr_t)&AAsset_close_fake },
  { "AAsset_getLength", (uintptr_t)&AAsset_getLength_fake },
  { "AAsset_read", (uintptr_t)&AAsset_read_fake },
  { "AAsset_seek", (uintptr_t)&AAsset_seek_fake },
  { "AAsset_openFileDescriptor", (uintptr_t)&AAsset_openFileDescriptor_fake },

  { "AConfiguration_new", (uintptr_t)&AConfiguration_new },
  { "AConfiguration_delete", (uintptr_t)&AConfiguration_delete },
  { "AConfiguration_fromAssetManager", (uintptr_t)&AConfiguration_fromAssetManager },
  { "AConfiguration_getMcc", (uintptr_t)&AConfiguration_getMcc },
  { "AConfiguration_getMnc", (uintptr_t)&AConfiguration_getMnc },
  { "AConfiguration_getLanguage", (uintptr_t)&AConfiguration_getLanguage },
  { "AConfiguration_getCountry", (uintptr_t)&AConfiguration_getCountry },
  { "AConfiguration_getOrientation", (uintptr_t)&AConfiguration_getOrientation },
  { "AConfiguration_getTouchscreen", (uintptr_t)&AConfiguration_getTouchscreen },
  { "AConfiguration_getDensity", (uintptr_t)&AConfiguration_getDensity },
  { "AConfiguration_getKeyboard", (uintptr_t)&AConfiguration_getKeyboard },
  { "AConfiguration_getNavigation", (uintptr_t)&AConfiguration_getNavigation },
  { "AConfiguration_getKeysHidden", (uintptr_t)&AConfiguration_getKeysHidden },
  { "AConfiguration_getNavHidden", (uintptr_t)&AConfiguration_getNavHidden },
  { "AConfiguration_getSdkVersion", (uintptr_t)&AConfiguration_getSdkVersion },
  { "AConfiguration_getScreenSize", (uintptr_t)&AConfiguration_getScreenSize },
  { "AConfiguration_getScreenLong", (uintptr_t)&AConfiguration_getScreenLong },
  { "AConfiguration_getUiModeType", (uintptr_t)&AConfiguration_getUiModeType },
  { "AConfiguration_getUiModeNight", (uintptr_t)&AConfiguration_getUiModeNight },

  { "AInputEvent_getType", (uintptr_t)&AInputEvent_getType },
  { "AInputQueue_attachLooper", (uintptr_t)&AInputQueue_attachLooper },
  { "AInputQueue_detachLooper", (uintptr_t)&AInputQueue_detachLooper },
  { "AInputQueue_finishEvent", (uintptr_t)&AInputQueue_finishEvent },
  { "AInputQueue_getEvent", (uintptr_t)&AInputQueue_getEvent },
  { "AInputQueue_preDispatchEvent", (uintptr_t)&AInputQueue_preDispatchEvent },
  { "AKeyEvent_getAction", (uintptr_t)&AKeyEvent_getAction },
  { "AKeyEvent_getKeyCode", (uintptr_t)&AKeyEvent_getKeyCode },
  { "AMotionEvent_getAction", (uintptr_t)&AMotionEvent_getAction },
  { "AMotionEvent_getAxisValue", (uintptr_t)&AMotionEvent_getAxisValue },
  { "AMotionEvent_getPointerCount", (uintptr_t)&AMotionEvent_getPointerCount },
  { "AMotionEvent_getPointerId", (uintptr_t)&AMotionEvent_getPointerId },
  { "AMotionEvent_getX", (uintptr_t)&AMotionEvent_getX },
  { "AMotionEvent_getY", (uintptr_t)&AMotionEvent_getY },

  { "ALooper_prepare", (uintptr_t)&ALooper_prepare },
  { "ALooper_addFd", (uintptr_t)&ALooper_addFd },
  { "ALooper_pollAll", (uintptr_t)&ALooper_pollAll },
  { "ALooper_wake", (uintptr_t)&ALooper_wake },

  { "ANativeActivity_finish", (uintptr_t)&ANativeActivity_finish },
  { "ANativeActivity_setWindowFlags", (uintptr_t)&ANativeActivity_setWindowFlags },
  { "ANativeWindow_getWidth", (uintptr_t)&ANativeWindow_getWidth },
  { "ANativeWindow_getHeight", (uintptr_t)&ANativeWindow_getHeight },
  { "ANativeWindow_setBuffersGeometry", (uintptr_t)&ANativeWindow_setBuffersGeometry },

  // --- EGL (switch-mesa); hooked for boot diagnostics ---
  { "eglGetDisplay", (uintptr_t)&eglGetDisplayHook },
  { "eglInitialize", (uintptr_t)&eglInitializeHook },
  { "eglChooseConfig", (uintptr_t)&eglChooseConfigHook },
  { "eglGetConfigAttrib", (uintptr_t)&eglGetConfigAttrib },
  { "eglCreateContext", (uintptr_t)&eglCreateContextHook },
  { "eglCreateWindowSurface", (uintptr_t)&eglCreateWindowSurfaceHook },
  { "eglMakeCurrent", (uintptr_t)&eglMakeCurrentHook },
  { "eglSwapBuffers", (uintptr_t)&eglSwapBuffersHook },
  { "eglDestroySurface", (uintptr_t)&eglDestroySurface },
  { "eglDestroyContext", (uintptr_t)&eglDestroyContext },

  // --- GLES2 (switch-mesa) ---
  { "glActiveTexture", (uintptr_t)&glActiveTexture },
  { "glAttachShader", (uintptr_t)&glAttachShader },
  { "glBindAttribLocation", (uintptr_t)&glBindAttribLocation },
  { "glBindBuffer", (uintptr_t)&glBindBuffer },
  { "glBindFramebuffer", (uintptr_t)&glBindFramebuffer },
  { "glBindRenderbuffer", (uintptr_t)&glBindRenderbuffer },
  { "glBindTexture", (uintptr_t)&glBindTexture },
  { "glBlendEquation", (uintptr_t)&glBlendEquation },
  { "glBlendEquationSeparate", (uintptr_t)&glBlendEquationSeparate },
  { "glBlendFunc", (uintptr_t)&glBlendFunc },
  { "glBlendFuncSeparate", (uintptr_t)&glBlendFuncSeparate },
  { "glBufferData", (uintptr_t)&glBufferData },
  { "glCheckFramebufferStatus", (uintptr_t)&glCheckFramebufferStatus },
  { "glClear", (uintptr_t)&glClearHook },
  { "glClearColor", (uintptr_t)&glClearColor },
  { "glColorMask", (uintptr_t)&glColorMask },
  { "glCompileShader", (uintptr_t)&glCompileShader },
  { "glCompressedTexImage2D", (uintptr_t)&glCompressedTexImage2D },
  { "glCreateProgram", (uintptr_t)&glCreateProgram },
  { "glCreateShader", (uintptr_t)&glCreateShader },
  { "glCullFace", (uintptr_t)&glCullFace },
  { "glDeleteBuffers", (uintptr_t)&glDeleteBuffers },
  { "glDeleteFramebuffers", (uintptr_t)&glDeleteFramebuffers },
  { "glDeleteProgram", (uintptr_t)&glDeleteProgram },
  { "glDeleteRenderbuffers", (uintptr_t)&glDeleteRenderbuffers },
  { "glDeleteShader", (uintptr_t)&glDeleteShader },
  { "glDeleteTextures", (uintptr_t)&glDeleteTextures },
  { "glDepthFunc", (uintptr_t)&glDepthFunc },
  { "glDepthMask", (uintptr_t)&glDepthMask },
  { "glDetachShader", (uintptr_t)&glDetachShader },
  { "glDisable", (uintptr_t)&glDisable },
  { "glDisableVertexAttribArray", (uintptr_t)&glDisableVertexAttribArray },
  { "glDrawArrays", (uintptr_t)&glDrawArrays },
  { "glDrawElements", (uintptr_t)&glDrawElements },
  { "glEnable", (uintptr_t)&glEnable },
  { "glEnableVertexAttribArray", (uintptr_t)&glEnableVertexAttribArray },
  { "glFramebufferRenderbuffer", (uintptr_t)&glFramebufferRenderbuffer },
  { "glFramebufferTexture2D", (uintptr_t)&glFramebufferTexture2D },
  { "glFrontFace", (uintptr_t)&glFrontFace },
  { "glGenBuffers", (uintptr_t)&glGenBuffers },
  { "glGenFramebuffers", (uintptr_t)&glGenFramebuffers },
  { "glGenRenderbuffers", (uintptr_t)&glGenRenderbuffers },
  { "glGenTextures", (uintptr_t)&glGenTextures },
  { "glGetAttribLocation", (uintptr_t)&glGetAttribLocation },
  { "glGetBooleanv", (uintptr_t)&glGetBooleanv },
  { "glGetError", (uintptr_t)&glGetError },
  { "glGetIntegerv", (uintptr_t)&glGetIntegerv },
  { "glGetProgramInfoLog", (uintptr_t)&glGetProgramInfoLog },
  { "glGetProgramiv", (uintptr_t)&glGetProgramiv },
  { "glGetShaderInfoLog", (uintptr_t)&glGetShaderInfoLogHook },
  { "glGetShaderiv", (uintptr_t)&glGetShaderiv },
  { "glGetString", (uintptr_t)&glGetStringHook },
  { "glGetUniformLocation", (uintptr_t)&glGetUniformLocation },
  { "glLinkProgram", (uintptr_t)&glLinkProgram },
  { "glPolygonOffset", (uintptr_t)&glPolygonOffset },
  { "glProgramBinaryOES", (uintptr_t)&glProgramBinaryOES_stub },
  { "glRenderbufferStorage", (uintptr_t)&glRenderbufferStorage },
  { "glShaderSource", (uintptr_t)&glShaderSource },
  { "glStencilFunc", (uintptr_t)&glStencilFunc },
  { "glStencilFuncSeparate", (uintptr_t)&glStencilFuncSeparate },
  { "glStencilMaskSeparate", (uintptr_t)&glStencilMaskSeparate },
  { "glStencilOp", (uintptr_t)&glStencilOp },
  { "glStencilOpSeparate", (uintptr_t)&glStencilOpSeparate },
  { "glTexImage2D", (uintptr_t)&glTexImage2D },
  { "glTexParameterf", (uintptr_t)&glTexParameterf },
  { "glTexParameteri", (uintptr_t)&glTexParameteri },
  { "glUniform1f", (uintptr_t)&glUniform1f },
  { "glUniform1i", (uintptr_t)&glUniform1i },
  { "glUniform3fv", (uintptr_t)&glUniform3fv },
  { "glUniform4fv", (uintptr_t)&glUniform4fv },
  { "glUniform4i", (uintptr_t)&glUniform4i },
  { "glUniformMatrix4fv", (uintptr_t)&glUniformMatrix4fv },
  { "glUseProgram", (uintptr_t)&glUseProgram },
  { "glVertexAttribPointer", (uintptr_t)&glVertexAttribPointer },
  { "glViewport", (uintptr_t)&glViewport },

  // --- C++ runtime (GNU libstdc++/libsupc++) ---
  { "__cxa_throw", (uintptr_t)&__cxa_throw },
  { "__cxa_allocate_exception", (uintptr_t)&__cxa_allocate_exception },
  { "__cxa_free_exception", (uintptr_t)&__cxa_free_exception },
  { "__cxa_begin_catch", (uintptr_t)&__cxa_begin_catch },
  { "__cxa_end_catch", (uintptr_t)&__cxa_end_catch },
  { "__cxa_rethrow", (uintptr_t)&__cxa_rethrow },
  { "__cxa_pure_virtual", (uintptr_t)&__cxa_pure_virtual },
  { "__gxx_personality_v0", (uintptr_t)&__gxx_personality_v0 },
  { "_ZSt9terminatev", (uintptr_t)&_ZSt9terminatev },
  { "_ZNSt9exceptionD2Ev", (uintptr_t)&_ZNSt9exceptionD2Ev },
  { "_ZTISt9exception", (uintptr_t)&_ZTISt9exception },
  { "_ZTIi", (uintptr_t)&_ZTIi },
  { "_ZTIj", (uintptr_t)&_ZTIj },
  { "_ZTIf", (uintptr_t)&_ZTIf },
  { "_ZTIb", (uintptr_t)&_ZTIb },
  { "_ZTVN10__cxxabiv116__enum_type_infoE", (uintptr_t)&_ZTVN10__cxxabiv116__enum_type_infoE },
  { "_ZTVN10__cxxabiv117__class_type_infoE", (uintptr_t)&_ZTVN10__cxxabiv117__class_type_infoE },
  { "_ZTVN10__cxxabiv120__si_class_type_infoE", (uintptr_t)&_ZTVN10__cxxabiv120__si_class_type_infoE },
  { "_ZTVN10__cxxabiv121__vmi_class_type_infoE", (uintptr_t)&_ZTVN10__cxxabiv121__vmi_class_type_infoE },

  // --- libfmodex.so support ---------------------------------------------
  // extra libc/math/pthread/dl symbols libfmodex itself imports, plus the
  // dlopen/dlsym hooks that route its OpenSL ES output to opensl.c.
  { "dlopen", (uintptr_t)&dlopen_fake },
  { "dlsym", (uintptr_t)&dlsym_fake },
  { "dlclose", (uintptr_t)&dlclose_fake },
  { "dlerror", (uintptr_t)&dlerror_fake },
  { "__android_log_write", (uintptr_t)&__android_log_write },
  { "__open_2", (uintptr_t)&__open_2 },
  { "utime", (uintptr_t)&utime_fake },
  { "sincos", (uintptr_t)&sincos },
  { "sincosf", (uintptr_t)&sincosf },
  // math (newlib libm)
  { "atan2", (uintptr_t)&atan2 },
  { "cos", (uintptr_t)&cos },
  { "exp", (uintptr_t)&exp },
  { "exp2f", (uintptr_t)&exp2f },
  { "expf", (uintptr_t)&expf },
  { "frexp", (uintptr_t)&frexp },
  { "ldexp", (uintptr_t)&ldexp },
  { "ldexpf", (uintptr_t)&ldexpf },
  { "log10f", (uintptr_t)&log10f },
  { "logf", (uintptr_t)&logf },
  { "pow", (uintptr_t)&pow },
  // libc (newlib)
  { "calloc", (uintptr_t)&calloc },
  { "realloc", (uintptr_t)&realloc },
  { "posix_memalign", (uintptr_t)&posix_memalign_fake },
  { "qsort", (uintptr_t)&qsort },
  { "puts", (uintptr_t)&puts },
  { "read", (uintptr_t)&read },
  { "stat", (uintptr_t)&stat_fake },
  { "fstat", (uintptr_t)&fstat_fake },
  { "gettimeofday", (uintptr_t)&gettimeofday },
  { "rename", (uintptr_t)&rename },
  { "unlink", (uintptr_t)&unlink },
  { "chmod", (uintptr_t)&chmod },
  { "chown", (uintptr_t)&chown_fake },
  { "strcat", (uintptr_t)&strcat },
  { "strcpy", (uintptr_t)&strcpy },
  { "strdup", (uintptr_t)&strdup },
  { "strncpy", (uintptr_t)&strncpy },
  { "strrchr", (uintptr_t)&strrchr },
  { "feof", (uintptr_t)&feof },
  { "ferror", (uintptr_t)&ferror_fake },
  { "fileno", (uintptr_t)&fileno_fake },
  { "fseeko", (uintptr_t)&fseeko },
  { "ftello", (uintptr_t)&ftello },
  { "vsnprintf", (uintptr_t)&vsnprintf },
  // pthread / semaphore (newlib)
  { "pthread_attr_destroy", (uintptr_t)&ret0 },
  { "pthread_attr_setstacksize", (uintptr_t)&ret0 },
  { "pthread_getspecific", (uintptr_t)&pthread_getspecific },
  { "pthread_key_create", (uintptr_t)&pthread_key_create },
  { "pthread_key_delete", (uintptr_t)&pthread_key_delete },
  { "pthread_once", (uintptr_t)&pthread_once_fake },
  { "pthread_setspecific", (uintptr_t)&pthread_setspecific },
  { "sem_init", (uintptr_t)&sem_init_fake },
  { "sem_destroy", (uintptr_t)&sem_destroy_fake },
  { "sem_post", (uintptr_t)&sem_post_fake },
  { "sem_wait", (uintptr_t)&sem_wait_fake },
};

size_t dynlib_numfunctions = sizeof(dynlib_functions) / sizeof(*dynlib_functions);

void update_imports(void) {
  // force trilinear texture filtering
  so_find_import(dynlib_functions, dynlib_numfunctions, "glTexParameteri")->func = (uintptr_t)glTexParameteriHook;
}
