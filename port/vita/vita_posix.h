/* The Vita layer's own interface: what window_vita.cpp, pads_vita.cpp,
   paths_vita.cpp, glad_vita.cpp and the PLATFORM_VITA guards in the shared
   Linux units (osw_linux.cpp, win32.cpp) share. The game's units never see
   this header. */
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- folders (paths_vita.cpp) ---- */
/* The one folder everything lives in: the user's PC 1.0 data files as they
   are (models/, data/, audio/, text/, anim/, movies/), plus user/ (saves,
   sa.ini) and cache/ made by the port, and log.txt. 14 chars, so the game's
   fixed path buffers (CFileMgr 128, save names 100) hold it with room. */
#define VITA_DATA_DIR "ux0:data/gtasa-pc"
#define VITA_USER_DIR "ux0:data/gtasa-pc/user"
#define VITA_CACHE_DIR "ux0:data/gtasa-pc/cache"
#define VITA_LOG_PATH "ux0:data/gtasa-pc/log.txt"

/* ---- the virtual working directory (vita_posix.cpp) ---- */
/* The Vita has no cwd and newlib's chdir/getcwd have no symbols, but the
   game works relative to its folder (CFileMgr::Initialise takes getcwd as
   its root, SetDir chdirs around). The port keeps the cwd itself, starting
   at VITA_DATA_DIR; win32.cpp's ResolvePath resolves relative game paths
   against it and matches each component without case, as on Linux. */
const char *VitaVirtualCwd();
void VitaSetVirtualCwd(const char *path);

/* ---- log (vita_posix.cpp) ---- */
/* Makes VITA_DATA_DIR/user/cache, opens VITA_LOG_PATH (truncated) and sends
   stdout and stderr there, line buffered: everything the port and the game
   print (the Linux port prints its diagnostics and failures on stderr) is
   kept for the user to send back. Called first in main. Safe to call twice. */
void VitaLogInit();
/* where the log actually opened (primary or a fallback), for messages */
const char *VitaLogPathUsed();
/* A line to the log (and stderr), with a millisecond timestamp since start.
   For the Vita layer's own milestones: boot stages, GL, pads, failures. */
void VitaLog(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* Section 66: start the async log writer (called once from main,
   after the first main line; everything before it was synchronous).
   On thread-creation failure the synchronous log stays. */
void VitaLogAsyncStart();
/* Boot-in-progress marker (vita_posix.cpp): written at GS_INIT_ONCE
   with the boot's effective menu style, updated to ":ready" when
   the frontend is ready, cleared after the first frontend frame.
   Read returns -1 (none), 0/1 (PC/PS2 boot died before the frontend
   was ready: fallback territory) or 2/3 (PC/PS2 reached the menu:
   keep the saved preference, whatever happened later). */
int VitaBootMarkerRead();
void VitaBootMarkerWrite(int menuStylePS2);
void VitaBootMarkerFrontendReady(int menuStylePS2);
void VitaBootMarkerClear();

/* ---- early screen (window_vita.cpp) ---- */
/* vitaGL up at 960x544 and one dark frame shown, before the data folder is
   even checked: the user sees the port started, and a later failure paints
   its own colour (VitaFatalScreen) instead of a black screen with no sign.
   PortWindowCreateGLContext is idempotent with this. */
bool VitaEarlyScreen();
/* Paint a solid ABGR colour straight to the display framebuffer, no
   vitaGL/shader: boot signal and fatal screen when GL never came up. */
void VitaBootPaint(unsigned int abgr);
/* Section 65: free the ~2MB boot framebuffer once vitaGL owns the display. */
void VitaBootPaintFree(void);
/* A solid colour held until Cross/Start is pressed (or 60 s pass), for a
   start that can't go on (no data files, renderer failed). The reason is in
   the log; there is no font here yet. Colours: dark red = data, purple =
   renderer, by the callers' choice. */
void VitaFatalScreen(float r, float g, float b, const char *what);

#ifdef __cplusplus
}
#endif
