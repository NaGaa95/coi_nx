/* main.c -- Castle of Illusion (Switch port) entry point
 *
 * Loads libViewer_GP.so (NDK NativeActivity engine), drives the Android
 * lifecycle + input while the engine renders on its own thread.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "saltynx.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <math.h>
#include <sys/stat.h>
#include <switch.h>

#include "config.h"
#include "util.h"
#include "error.h"
#include "so_util.h"
#include "imports.h"
#include "android_host.h"
#include "jni_fake.h"
#include "trace.h"
#include "nx2_platform.h"

static void *heap_so_base = NULL;
static size_t heap_so_limit = 0;

so_module game_mod; // libViewer_GP.so
so_module fmod_mod;  // libfmodex.so

// loading-screen flag (set by GAMELIB hooks); gates the CPU boost. Starts 1
// since boot is a load. volatile: written on engine thread, read on input thread.
volatile int g_is_loading = 1;

static size_t g_mem_total_mb = 0, g_mem_newlib_mb = 0, g_mem_so_mb = 0;

// bionic TLS for the main thread: engine reads its stack-guard cookie from
// TPIDR_EL0+40, which the Switch leaves unset.
static uint8_t main_fake_tls[0x100];

// Engine hooks, patched in before so_finalize via the trace trampoline:
// android_getCpuFeatures reports the Tegra X1 feature set (FMOD's NEON gate
// probes /proc/cpuinfo, absent here); loading-screen bracket flips g_is_loading.

static unsigned long fmod_cpufeatures_override(void) {
  return 0xff; // FP|ASIMD|EVTSTRM|AES|PMULL|SHA1|SHA2|CRC32
}

static void *(*orig_activate_ls)(const void *guid);
static void *activate_ls_wrapper(const void *guid) {
  g_is_loading = 1;
  return orig_activate_ls ? orig_activate_ls(guid) : NULL;
}
static void *(*orig_onloaded)(void *app);
static void *onloaded_wrapper(void *app) {
  void *r = orig_onloaded ? orig_onloaded(app) : NULL;
  g_is_loading = 0;
  return r;
}
static void *(*orig_onloadfailed)(void *app);
static void *onloadfailed_wrapper(void *app) {
  void *r = orig_onloadfailed ? orig_onloadfailed(app) : NULL;
  g_is_loading = 0;
  return r;
}

// Rumble: the engine drives oz::Input::SetControllerRumble -> the virtual
// AndroidInput::SetPlatformRumble(idx, ampLow, ampHigh) -- a no-op stub on
// Android. Hook it and actuate via libnx HID vibration; the engine owns the
// timing (it calls again with 0,0 to stop).
static HidVibrationDeviceHandle rumble_dev[2][2];
static int rumble_ready = 0;
static void platform_rumble(void *self, int idx, float low, float high) {
  (void)self; (void)idx;
  if (!rumble_ready) {
    hidInitializeVibrationDevices(rumble_dev[0], 2, HidNpadIdType_Handheld,
                                  HidNpadStyleTag_NpadHandheld);
    hidInitializeVibrationDevices(rumble_dev[1], 2, HidNpadIdType_No1,
                                  HidNpadStyleTag_NpadJoyDual | HidNpadStyleTag_NpadFullKey);
    rumble_ready = 1;
  }
  if (low  < 0.0f) low  = 0.0f; else if (low  > 1.0f) low  = 1.0f;
  if (high < 0.0f) high = 0.0f; else if (high > 1.0f) high = 1.0f;
  HidVibrationValue v = { .amp_low = low, .freq_low = 160.0f,
                          .amp_high = high, .freq_high = 320.0f };
  HidVibrationValue vals[2] = { v, v };
  hidSendVibrationValues(rumble_dev[0], vals, 2);
  hidSendVibrationValues(rumble_dev[1], vals, 2);
}

// The game's physical-controller path turns a MotionEvent into four keyboard
// bits and therefore limits movement to eight directions.  Keep the latest
// Switch stick vector packed into one atomic word so the player-input query can
// use it without changing the menu input path.
typedef union {
  struct { float x, y; } axis;
  uint64_t bits;
} PackedStickAxes;

static uint64_t stick_axes_bits;

static void set_stick_axes(float x, float y) {
  PackedStickAxes v = { .axis = { x, y } };
  __atomic_store_n(&stick_axes_bits, v.bits, __ATOMIC_RELEASE);
}

static void get_stick_axes(float *x, float *y) {
  PackedStickAxes v;
  v.bits = __atomic_load_n(&stick_axes_bits, __ATOMIC_ACQUIRE);
  *x = v.axis.x;
  *y = v.axis.y;
}

typedef float (*GetFilterDataFn)(void *self, unsigned filter, unsigned controller);
static GetFilterDataFn orig_get_filter_data;
static uintptr_t player_input_update_rx;

static float get_filter_data_wrapper(void *self, unsigned filter, unsigned controller) {
  const uintptr_t caller = (uintptr_t)__builtin_return_address(0);
  const float original = orig_get_filter_data(self, filter, controller);

  // ViewerApp registers filters 19/20 twice: once for the digital keyboard
  // directions and once for the virtual d-pad X/Y axes.  Override only the two
  // calls made while PlayerInputManager builds Mickey's movement vector.  Menu
  // and UI queries continue through the untouched engine path.
  float x, y;
  if (filter == 19 && caller == player_input_update_rx + 0x84) {
    get_stick_axes(&x, &y);
    return x;
  }
  if (filter == 20 && caller == player_input_update_rx + 0xb0) {
    get_stick_axes(&x, &y);
    return -y; // Android/virtual-d-pad Y points down.
  }
  return original;
}

#define HOOK(sym, wrap) trace_hook_raw(so_find_addr(&game_mod, sym), so_find_addr_rx(&game_mod, sym), wrap)
#define HOOK_FMOD(sym, wrap) trace_hook_raw(so_find_addr(&fmod_mod, sym), so_find_addr_rx(&fmod_mod, sym), wrap)

static void install_traces(void) {
  trace_init();
  orig_activate_ls  = (void *)HOOK("_ZN2oz7GAMELIB21ActivateLoadingScreenERKNS_4GUIDE", activate_ls_wrapper);
  orig_onloaded     = (void *)HOOK("_ZN2oz7GAMELIB13OnLevelLoadedEPNS_3AppE", onloaded_wrapper);
  orig_onloadfailed = (void *)HOOK("_ZN2oz7GAMELIB17OnLevelLoadFailedEPNS_3AppE", onloadfailed_wrapper);
  (void)HOOK("_ZN2oz12AndroidInput17SetPlatformRumbleEiff", platform_rumble);
  player_input_update_rx = so_find_addr_rx(&game_mod,
      "_ZN2oz18PlayerInputManager6UpdateEfRKNS_7Vector3Ei");
  orig_get_filter_data = (void *)HOOK("_ZN2oz5Input13GetFilterDataEjj",
                                      get_filter_data_wrapper);
  (void)HOOK_FMOD("android_getCpuFeatures", fmod_cpufeatures_override);

  if (config.unlock_fps) {
    // App::Update sleeps to a ~1/30s frame-time target (float 0x3d072b02, built
    // by `movk w8,#0x3d07,lsl#16`). Drop the exponent one notch to #0x3c87 at
    // both the compare and sleep-amount sites -> ~1/60s target -> 60 fps.
    const uintptr_t up = so_find_addr(&game_mod, "_ZN2oz3App6UpdateEv");
    uint32_t *m1 = (uint32_t *)(up + 0x298);
    uint32_t *m2 = (uint32_t *)(up + 0x2b8);
    if (*m1 == 0x72a7a0e8) *m1 = 0x72a790e8; // movk w8,#0x3c87,lsl#16
    if (*m2 == 0x72a7a0e8) *m2 = 0x72a790e8;
  }
}
#undef HOOK
#undef HOOK_FMOD

// heap split: keep the newlib heap (malloc + mesa GPU bos) separate from the
// .so load region (mapped engine segments).
void __libnx_initheap(void) {
  void *addr;
  size_t size = 0, fake_heap_size = 0;
  size_t mem_available = 0, mem_used = 0;

  if (envHasHeapOverride()) {
    addr = envGetHeapOverrideAddr();
    size = envGetHeapOverrideSize();
  } else {
    svcGetInfo(&mem_available, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    if (mem_available > mem_used + 0x200000)
      size = (mem_available - mem_used - 0x200000) & ~0x1FFFFF;
    if (size == 0)
      size = 0x2000000 * 16;
    Result rc = svcSetHeapSize(&addr, size);
    if (R_FAILED(rc))
      diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
  }

  extern char *fake_heap_start;
  extern char *fake_heap_end;
  size_t so_region = (size_t)MEMORY_SO_MB * 1024 * 1024;
  if (so_region > size / 4)
    so_region = size / 4;
  fake_heap_size  = size - so_region;
  fake_heap_start = (char *)addr;
  fake_heap_end   = (char *)addr + fake_heap_size;

  heap_so_base = (char *)addr + fake_heap_size;
  heap_so_base = (void *)ALIGN_MEM((uintptr_t)heap_so_base, 0x1000);
  heap_so_limit = (char *)addr + size - (char *)heap_so_base;

  g_mem_total_mb  = size >> 20;
  g_mem_newlib_mb = fake_heap_size >> 20;
  g_mem_so_mb     = so_region >> 20;
}

static void check_data(void) {
  const char *files[] = { SO_NAME, FMOD_SO_NAME };
  struct stat st;
  for (unsigned i = 0; i < sizeof(files) / sizeof(*files); ++i) {
    if (stat(files[i], &st) < 0)
      fatal_error("Could not find\n%s.\nCheck your data files in the game folder.", files[i]);
  }
  if (!find_obb())
    fatal_error("Could not find the game data.\nPut the .obb file in the game folder.");
}

static void check_syscalls(void) {
#ifdef __SWITCH2__
  if (!nx2CanMapCode())
    fatal_error("Code mapping is unavailable.\nStart kaiHEN's Homebrew Menu by holding R while launching a game.");
#else
  if (!envIsSyscallHinted(0x77))
    fatal_error("svcMapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x78))
    fatal_error("svcUnmapProcessCodeMemory is unavailable.");
  if (!envIsSyscallHinted(0x73))
    fatal_error("svcSetProcessMemoryPermission is unavailable.");
  if (envGetOwnProcessHandle() == INVALID_HANDLE)
    fatal_error("Own process handle is unavailable.");
#endif
}

static void set_screen_size(int w, int h) {
#ifdef __SWITCH2__
  if (w <= 0 || h <= 0 || w > NX2_MAX_WIDTH || h > NX2_MAX_HEIGHT) {
    nx2ModeSize(&screen_width, &screen_height);
#else
  if (w <= 0 || h <= 0 || w > 1920 || h > 1080) {
    if (appletGetOperationMode() == AppletOperationMode_Console) {
      screen_width = 1920; screen_height = 1080;
    } else {
      screen_width = 1280; screen_height = 720;
    }
#endif
  } else {
    screen_width = w; screen_height = h;
  }
  debugPrintf("screen mode: %dx%d\n", screen_width, screen_height);
}

// Android gamepad key codes (NDK android/keycodes.h) for the face/system
// buttons. Directions go through the analog AXIS_X/Y stick (see update_gamepad),
// not the keycode path -- the engine's d-pad keycodes (19-22) are rotated.
#define AKEYCODE_BACK         4   // engine pause/back (in-level -> pause menu)
#define AKEYCODE_MENU         82  // engine MENU
#define AKEYCODE_BUTTON_A     96  // -> eng 1  (jump / confirm)
#define AKEYCODE_BUTTON_B     97  // -> eng 33 (action / throw)
#define AKEYCODE_BUTTON_Y     100 // -> eng 34 (action)
#define AKEYCODE_K85          85  // -> eng 32 (action)

typedef struct { u64 hid; int keycode; } PadKeyMap;

// Face buttons, selected by config.xbox_layout. Xbox swaps A/B and X/Y.
static const PadKeyMap pad_face_nintendo[] = {
  { HidNpadButton_A, AKEYCODE_BUTTON_A },  // A (right)  -> jump/confirm (eng 1)
  { HidNpadButton_B, AKEYCODE_BUTTON_B },  // B (bottom) -> action (eng 33)
  { HidNpadButton_X, AKEYCODE_BUTTON_Y },  // X (top)    -> action (eng 34)
  { HidNpadButton_Y, AKEYCODE_K85 },       // Y (left)   -> action (eng 32)
};
static const PadKeyMap pad_face_xbox[] = {
  { HidNpadButton_B, AKEYCODE_BUTTON_A },  // B (bottom) -> jump/confirm (eng 1)
  { HidNpadButton_A, AKEYCODE_BUTTON_B },  // A (right)  -> action (eng 33)
  { HidNpadButton_Y, AKEYCODE_BUTTON_Y },  // Y (left)   -> action (eng 34)
  { HidNpadButton_X, AKEYCODE_K85 },       // X (top)    -> action (eng 32)
};
static const PadKeyMap pad_keys[] = {
  { HidNpadButton_Plus,  AKEYCODE_BACK },  // Start  -> pause menu (BACK)
  { HidNpadButton_Minus, AKEYCODE_MENU },  // Select -> MENU
  // directions (d-pad + stick) are sent as analog axes in update_gamepad()
};

static PadState pad;
static u64 pad_prev = 0;
static unsigned stick_neutral_samples = 0;
static int stick_ready = 0;
static int stick_force_neutral = 0;
static int pad_connected = 0;

#define STICK_DEADZONE 0.15f
#define MENU_STICK_THRESHOLD 0.24f
#define STICK_NEUTRAL_SAMPLES 8

static void send_key(int keycode, int down, int source) {
  AInputEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = AINPUT_EVENT_TYPE_KEY;
  ev.source = source;
  ev.key_action = down ? AKEY_EVENT_ACTION_DOWN : AKEY_EVENT_ACTION_UP;
  ev.key_code = keycode;
  android_host_post_input(&ev);
}

static void send_pad_keys(const PadKeyMap *map, unsigned n, u64 down, u64 changed) {
  for (unsigned i = 0; i < n; i++) {
    if (!(changed & map[i].hid))
      continue;
    send_key(map[i].keycode, (down & map[i].hid) != 0, AINPUT_SOURCE_GAMEPAD);
  }
}

static void update_gamepad(void) {
  padUpdate(&pad);
  const u64 down = padGetButtons(&pad);
  const int connected = padIsConnected(&pad);

  // The lifecycle thread creates the Android queue asynchronously.  Do not
  // latch a transient first HID sample before the engine can receive the
  // matching release event.
  if (!android_host_input_ready() || !connected) {
    set_stick_axes(0.0f, 0.0f);
    pad_prev = 0;
    stick_neutral_samples = 0;
    stick_ready = 0;
    stick_force_neutral = 1;
    pad_connected = connected;
    return;
  }

  // Start calibration when Player 1/handheld actually becomes available, not
  // while padUpdate is still returning an empty pre-connection state.
  if (!pad_connected) {
    pad_connected = 1;
    pad_prev = 0;
    stick_neutral_samples = 0;
    stick_ready = 0;
    stick_force_neutral = 1;
  }

  const u64 changed = down ^ pad_prev;

  send_pad_keys(config.xbox_layout ? pad_face_xbox : pad_face_nintendo, 4, down, changed);
  send_pad_keys(pad_keys, sizeof(pad_keys) / sizeof(*pad_keys), down, changed);

  // Preserve the complete radial stick vector for gameplay.  The inner
  // deadzone is removed and the remaining range is rescaled to 0..1, so there
  // is no jump in magnitude at its edge and every angle remains available.
  float ax = 0.0f, ay = 0.0f;
  const float dpx = (float)((down & HidNpadButton_Right) != 0)
                  - (float)((down & HidNpadButton_Left)  != 0);
  const float dpy = (float)((down & HidNpadButton_Down)  != 0)
                  - (float)((down & HidNpadButton_Up)    != 0);
  const int dpad_active = dpx != 0.0f || dpy != 0.0f;
  if (dpad_active) {                                 // d-pad takes priority
    const float k = (dpx != 0.0f && dpy != 0.0f) ? 0.70710678f : 1.0f;
    ax = dpx * k;
    ay = dpy * k;
  } else {
    const float scale = 1.0f / 32767.0f;
    const HidAnalogStickState ls = padGetStickPos(&pad, 0);
    const float lx =  (float)ls.x * scale;
    const float ly = -(float)ls.y * scale;          // Android AXIS_Y points down
    const float magnitude = sqrtf(lx * lx + ly * ly);
    if (magnitude > STICK_DEADZONE) {
      const float clamped = fminf(magnitude, 1.0f);
      const float output = (clamped - STICK_DEADZONE) / (1.0f - STICK_DEADZONE);
      ax = (lx / magnitude) * output;
      ay = (ly / magnitude) * output;
    }
  }

  // Some controllers report one stale/non-centred sample when HID first
  // becomes available.  Arm stick input only after a short run of neutral
  // samples; this takes about 16 ms at the port's 500 Hz input polling rate.
  if (!stick_ready) {
    if (!dpad_active && ax == 0.0f && ay == 0.0f) {
      if (++stick_neutral_samples >= STICK_NEUTRAL_SAMPLES)
        stick_ready = 1;
    } else {
      stick_neutral_samples = 0;
    }
    if (!stick_ready)
      ax = ay = 0.0f;
  }
  set_stick_axes(ax, ay);

  // The engine still needs digital directions while a menu is active.  Feed
  // its existing MotionEvent handler a stable canonical vector.  Keep the
  // original, larger threshold for this digital path so stick drift cannot
  // scroll menus; gameplay uses the smaller continuous deadzone above.
  float cx = 0.0f, cy = 0.0f;
  if (dpad_active || ax * ax + ay * ay > MENU_STICK_THRESHOLD * MENU_STICK_THRESHOLD) {
    const float abs_x = fabsf(ax), abs_y = fabsf(ay);
    const float sx = ax < 0.0f ? -1.0f : 1.0f;
    const float sy = ay < 0.0f ? -1.0f : 1.0f;
    if      (abs_y < abs_x * 0.5f) { cx = sx;            cy = 0.0f; }
    else if (abs_x < abs_y * 0.5f) { cx = 0.0f;          cy = sy; }
    else                           { cx = sx * 0.70710678f; cy = sy * 0.70710678f; }
  }

  // Re-send only when the menu direction changes (per-frame would spin menus).
  static float pcx = 0.0f, pcy = 0.0f;
  if (stick_force_neutral || cx != pcx || cy != pcy) {
    pcx = cx; pcy = cy;
    AInputEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = AINPUT_EVENT_TYPE_MOTION;
    ev.source = AINPUT_SOURCE_JOYSTICK;
    ev.motion_action = AMOTION_EVENT_ACTION_MOVE;
    ev.pointer_count = 1;
    ev.x[0] = cx;   // AXIS_X (getX)
    ev.y[0] = cy;   // AXIS_Y (getY)
    android_host_post_input(&ev);
    stick_force_neutral = 0;
  }

  pad_prev = down;
}

// touch (handheld): translate panel fingers into TOUCHSCREEN motion events
#define MAX_TOUCH 8
typedef struct { int active; u32 fid; float x, y; } TouchSlot;
static TouchSlot touch_prev[MAX_TOUCH];

static void post_touch(int action, int slot) {
  AInputEvent ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = AINPUT_EVENT_TYPE_MOTION;
  ev.source = AINPUT_SOURCE_TOUCHSCREEN;
  ev.motion_action = action;
  // report all active pointers
  int n = 0;
  for (int i = 0; i < MAX_TOUCH; i++) {
    if (touch_prev[i].active) {
      ev.pointer_id[n] = i;
      ev.x[n] = touch_prev[i].x;
      ev.y[n] = touch_prev[i].y;
      n++;
    }
  }
  if (action != AMOTION_EVENT_ACTION_UP && n == 0) {
    ev.pointer_count = 1; // the just-removed pointer for an UP
  } else {
    ev.pointer_count = n ? n : 1;
  }
  (void)slot;
  android_host_post_input(&ev);
}

static void update_touch(void) {
  HidTouchScreenState st = {0};
  if (!hidGetTouchScreenStates(&st, 1))
    return;
  const float sx = (float)screen_width / 1280.0f;
  const float sy = (float)screen_height / 720.0f;
  int seen[MAX_TOUCH] = {0};

  for (int i = 0; i < st.count && i < MAX_TOUCH; i++) {
    const HidTouchState *t = &st.touches[i];
    int slot = -1;
    for (int s = 0; s < MAX_TOUCH; s++)
      if (touch_prev[s].active && touch_prev[s].fid == t->finger_id) { slot = s; break; }
    int is_new = 0;
    if (slot < 0) {
      for (int s = 0; s < MAX_TOUCH; s++)
        if (!touch_prev[s].active) { slot = s; break; }
      if (slot < 0) continue;
      touch_prev[slot].active = 1;
      touch_prev[slot].fid = t->finger_id;
      is_new = 1;
    }
    const float nx = (float)t->x * sx;
    const float ny = (float)t->y * sy;
    // only emit a MOVE when the finger actually travels (avoids flooding)
    const int moved = fabsf(nx - touch_prev[slot].x) > 2.0f ||
                      fabsf(ny - touch_prev[slot].y) > 2.0f;
    touch_prev[slot].x = nx;
    touch_prev[slot].y = ny;
    seen[slot] = 1;
    if (is_new)
      post_touch(AMOTION_EVENT_ACTION_DOWN, slot);
    else if (moved)
      post_touch(AMOTION_EVENT_ACTION_MOVE, slot);
  }
  for (int s = 0; s < MAX_TOUCH; s++) {
    if (touch_prev[s].active && !seen[s]) {
      post_touch(AMOTION_EVENT_ACTION_UP, s);
      touch_prev[s].active = 0;
    }
  }
}

// fake ANativeActivity
static ANativeActivity g_activity;
static ANativeActivityCallbacks g_callbacks; // zeroed; populated by the glue
static AAssetManager *g_asset_mgr = (AAssetManager *)1;
static ANativeWindow *g_window;

// bionic TLS for the lifecycle helper thread (stack-guard cookie at TPIDR_EL0+40)
static uint8_t lifecycle_fake_tls[0x100];

// Run the glue's lifecycle callbacks off the main thread: they block until the
// engine's loop thread acks each command, so main() stays free to pump input.
static void *lifecycle_thread(void *arg) {
  (void)arg;
  memset(lifecycle_fake_tls, 0, sizeof(lifecycle_fake_tls));
  armSetTlsRw(lifecycle_fake_tls);

  g_window = android_host_get_window();
  if (g_callbacks.onStart) g_callbacks.onStart(&g_activity);
  if (g_callbacks.onResume) g_callbacks.onResume(&g_activity);
  debugPrintf("onNativeWindowCreated\n");
  if (g_callbacks.onNativeWindowCreated) g_callbacks.onNativeWindowCreated(&g_activity, g_window);
  if (g_callbacks.onWindowFocusChanged) g_callbacks.onWindowFocusChanged(&g_activity, 1);
  debugPrintf("onInputQueueCreated\n");
  android_host_create_input_queue(&g_activity);
  debugPrintf("lifecycle thread done\n");
  return NULL;
}

int main(void) {
  saltynx_start();
  atexit(saltynx_stop);
  cpu_boost(1);

#ifdef DEBUG_LOG
  // truncate the log at the start of each run
  FILE *lf = fopen(LOG_NAME, "w");
  if (lf) fclose(lf);
#endif
  debugPrintf("=== coi_nx boot ===\n");

  read_config(CONFIG_NAME);
  write_config(CONFIG_NAME);
  debugPrintf("config read; checking syscalls + data\n");

  check_syscalls();
  check_data();
  set_screen_size(config.screen_width, config.screen_height);

  debugPrintf("mem: total=%zu MB | newlib=%zu MB | .so region=%zu MB\n",
              g_mem_total_mb, g_mem_newlib_mb, g_mem_so_mb);

  // Load libfmodex first so libViewer's FMOD::* imports cross-resolve to it,
  // then place libViewer after it. Both resolved before either is finalized
  // (finalize makes a module's symbols unreadable).
  if (so_load(&fmod_mod, FMOD_SO_NAME, heap_so_base, heap_so_limit) < 0)
    fatal_error("Could not load\n%s.", FMOD_SO_NAME);
  so_relocate(&fmod_mod);
  so_resolve(&fmod_mod, dynlib_functions, dynlib_numfunctions, 1);
  size_t fmod_used = ALIGN_MEM(fmod_mod.load_size, 0x200000);

  if (so_load(&game_mod, SO_NAME, (char *)heap_so_base + fmod_used,
              heap_so_limit - fmod_used) < 0)
    fatal_error("Could not load\n%s.", SO_NAME);

  update_imports();
  so_relocate(&game_mod);
  so_resolve(&game_mod, dynlib_functions, dynlib_numfunctions, 1);

  // Resolve entry points before so_finalize remaps load_base as code memory
  // (after which .dynsym/.dynstr are inaccessible); the addresses stay callable.
  int (*JNI_OnLoad)(void *vm, void *reserved) =
      (void *)so_try_find_addr_rx(&game_mod, "JNI_OnLoad");
  void (*ANativeActivity_onCreate)(ANativeActivity *, void *, size_t) =
      (void *)so_find_addr_rx(&game_mod, "ANativeActivity_onCreate");

  // install the main-thread bionic TLS before any engine code runs
  memset(main_fake_tls, 0, sizeof(main_fake_tls));
  armSetTlsRw(main_fake_tls);

  install_traces(); // must be before so_finalize

  so_finalize(&fmod_mod);
  so_flush_caches(&fmod_mod);
  so_execute_init_array(&fmod_mod);
  so_free_temp(&fmod_mod);

  so_finalize(&game_mod);
  trace_finalize(); // map the trampoline buffer as executable
  so_flush_caches(&game_mod);
  debugPrintf("so_finalize OK; running init_array\n");
  so_execute_init_array(&game_mod);
  so_free_temp(&game_mod);
  debugPrintf("init_array OK\n");

  android_host_init();
  jni_init();

  // JNI_OnLoad caches the JavaVM + ViewerActivity class; run it before onCreate
  // as the Java runtime would.
  if (JNI_OnLoad) {
    debugPrintf("calling JNI_OnLoad\n");
    JNI_OnLoad(fake_vm, NULL);
  }

  // build the fake activity; data lives in the game folder (cwd)
  memset(&g_activity, 0, sizeof(g_activity));
  memset(&g_callbacks, 0, sizeof(g_callbacks));
  g_activity.callbacks = &g_callbacks;
  g_activity.vm = fake_vm;
  g_activity.env = fake_env;
  g_activity.clazz = jni_make_string("ViewerActivity");
  g_activity.internalDataPath = ".";
  g_activity.externalDataPath = ".";
  g_activity.obbPath = find_obb();
  g_activity.sdkVersion = 30;
  g_activity.assetManager = g_asset_mgr;

  debugPrintf("calling ANativeActivity_onCreate\n");
  ANativeActivity_onCreate(&g_activity, NULL, 0);

  // pad/touch setup
  padConfigureInput(1, HidNpadStyleSet_NpadStandard);
  padInitializeDefault(&pad);
  hidInitializeTouchScreen();

  // drive the Android lifecycle on a helper thread
  pthread_t lc_thread;
  pthread_create(&lc_thread, NULL, lifecycle_thread, NULL);

  debugPrintf("entering main input loop\n");
  // CPU boost (FastLoad) gated on g_is_loading, so it engages only during loads
  int boost_on = 1;
  while (appletMainLoop() && !android_host_finish_requested) {
    update_gamepad();
    update_touch();
    const int want = g_is_loading;
    if (want != boost_on) { cpu_boost(want); boost_on = want; }
    svcSleepThread(2 * 1000 * 1000); // ~2ms (≈500Hz input polling)
  }

  debugPrintf("shutting down\n");
  if (g_callbacks.onWindowFocusChanged) g_callbacks.onWindowFocusChanged(&g_activity, 0);
  if (g_callbacks.onPause) g_callbacks.onPause(&g_activity);
  if (g_callbacks.onNativeWindowDestroyed && g_window) g_callbacks.onNativeWindowDestroyed(&g_activity, g_window);
  if (g_callbacks.onStop) g_callbacks.onStop(&g_activity);

  extern void NX_NORETURN __libnx_exit(int rc);
  __libnx_exit(0);
  return 0;
}
