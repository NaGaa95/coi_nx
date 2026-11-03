/* config.h -- global configuration and config file handling
 *
 * Castle of Illusion (Switch port).
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.  See the LICENSE file for details.
 */

#ifndef __CONFIG_H__
#define __CONFIG_H__

// MB reserved for the .so load region (libViewer_GP.so + libfmodex.so segments).
#define MEMORY_SO_MB 64

#define SO_NAME      "libViewer_GP.so"
#define FMOD_SO_NAME "libfmodex.so"
#define CONFIG_NAME  "config.txt"
#define LOG_NAME     "debug.log"

// Uncomment to write debug.log (per-line SD writes; slows boot). Disabled for release.
// #define DEBUG_LOG 1

// actual screen size in use right now
extern int screen_width;
extern int screen_height;

typedef struct {
  int screen_width;
  int screen_height;
  int show_fps;
  int unlock_fps;     // 1 = patch the engine frame limiter from 30 to 60 fps
  int xbox_layout;    // 0 = Nintendo face buttons (default), 1 = Xbox
  char language[8];   // "auto" = follow the Switch language, else "en"/"fr"/...
} Config;

extern Config config;

int read_config(const char *file);
int write_config(const char *file);

#endif
