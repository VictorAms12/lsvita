/* The window layer on the Vita (platform.h), in place of window_sdl2.cpp /
   window_null.cpp: three modes the player picks in Options > Display >
   Screen > Resolution (640x368 low; 720x408 medium, God of War Collection's render size on
   the Vita and the default; the native 960x544), vitaGL as the GL ES 2.0 context,
   present is vglSwapBuffers with no blit (the renderer's back buffer is the
   screen itself: rwmbr_gl.cpp only blits when glBlitFramebuffer exists, and
   glad_vita.cpp keeps the ES 3.0 flags off, so frames draw straight to the
   default framebuffer and swap). MSAA is vitaGL's (vglInitExtended), not a
   multisample renderbuffer. No keyboard, no mouse, no focus events: the
   pad (pads_vita.cpp) is the input, and the PS button is the system's.
   GTASA_VITA_SCEGXM variant: no vitaGL at all -- the rq/gxm backend owns
   the display (GxmWindowInit/GxmWindowSwap below), the saved resolution
   and logs are the same, and screenshot/readback is a declared failure
   in this first build. */

#include "../linux/platform/platform.h"
#include "vita_posix.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/ctrl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#if !defined(GTASA_VITA_SCEGXM)
#include <vitaGL.h>
#include <vitashark.h>

/* glad_vita.cpp: fills gtasa_gl from vglGetProcAddress, ES 2.0 flags only */
bool PortLoadGL(void *(*getProcAddress)(const char *), bool desktop);
#else
/* the rq/gxm backend owns the display in this variant (C++ linkage,
   defined in port/linux/renderer/RWMBR/SDK/rq/gxm/): init at the saved
   render size, present one frame honouring vsync */
bool GxmWindowInit(int width, int height);
void GxmWindowSwap(bool vsync);
#endif

/* The heap the game, its pools and the streaming budget live in. The Vita
   gives homebrew roughly 330-380 MB; vitaGL's pools and the framebuffers
   come out of what is left. Section 77: 192 -> 160 MB. Logs to section
   75 peaked at 95-102 MB heap used with streaming pinned at its 80 MB
   budget and userFree ~9 MB, so 32 MB of reserved-but-unused heap moves
   to vitaGL's pools / the user pool, and the streaming budget rises
   80 -> 96 MB inside the smaller heap (streaming.cpp). Still ~42 MB of
   margin over the measured peak plus the extra streaming; if a heavy
   scene exhausts it, revert to section 76 (192/80). */
extern "C" int _newlib_heap_size_user = 160 * 1024 * 1024;
/* the main thread's stack (the SDK crt0 reads it where supported): the
   game's script and loading recursion wants more than the default */
extern "C" unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;

namespace {
/* the three render sizes, all near the panel's 960:544 aspect:
   640x368 low, 720x408 medium (God of War Collection's render size,
   Digital Foundry's Vita face-off) and the default, 960x544 native.
   The old 840x476 choice migrates to medium. The choice persists as
   sa.ini's [Display] Resolution and is read here, before vitaGL
   starts, so the framebuffer itself is that size and the display
   upscales it; changing it in the menu therefore applies at the
   next start (Frontend_PC.cpp saves it without resizing live). */
const struct { int width; int height; } vitaModes[] = {{640, 368}, {720, 408}, {960, 544}};
int vitaWidth = 720;
int vitaHeight = 408;
bool vitaModeRead;

void ReadSavedMode()
{
    if (vitaModeRead)
        return;
    vitaModeRead = true;
    static const char *paths[] = {"ux0:data/gtasa-pc/user/sa.ini", "ux0:data/gtasa-pc/user/sa.ini.new"};
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++)
    {
        FILE *file = fopen(paths[i], "r");
        if (!file)
            continue;
        char line[256];
        while (fgets(line, sizeof(line), file))
        {
            int width, height, depth;
            if (sscanf(line, "Resolution=%dx%dx%d", &width, &height, &depth) == 3)
            {
                for (unsigned m = 0; m < sizeof(vitaModes) / sizeof(vitaModes[0]); m++)
                    if (vitaModes[m].width == width && vitaModes[m].height == height)
                    {
                        vitaWidth = width;
                        vitaHeight = height;
                    }
                VitaLog("window: sa.ini Resolution=%dx%dx%d -> render %dx%d", width, height, depth,
                        vitaWidth, vitaHeight);
                fclose(file);
                return;
            }
        }
        fclose(file);
    }
    VitaLog("window: no saved Resolution, render %dx%d (medium default)", vitaWidth, vitaHeight);
}

bool glReady;
bool glFailed;
char lastError[256] = "";
int framesShown;

#if !defined(GTASA_VITA_SCEGXM)
void ClearAndSwap(float r, float g, float b)
{
    glViewport(0, 0, vitaWidth, vitaHeight);
    glClearColor(r, g, b, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    vglSwapBuffers(GL_FALSE);
}
#endif
}  // namespace

bool PortWindowCreateGLContext()
{
    if (glReady)
        return true;
    if (glFailed)
        return false;
    /* libshacccg.suprx is the runtime Cg compiler vitaGL/vitaShaRK load
       from ur0: -- the same two paths the proven Android loader checks.
       Log presence/size before init so a Vita3K run without the file
       (the emulator does not ship it; on the real console the user
       already has it for the loader) is distinguishable from a code
       failure. We never bundle the proprietary file. */
    static const char *shacccgPaths[] = {
        "ur0:/data/libshacccg.suprx",
        "ur0:/data/external/libshacccg.suprx",
    };
    bool shacccgFound = false;
    for (unsigned i = 0; i < sizeof(shacccgPaths) / sizeof(shacccgPaths[0]); i++) {
        SceIoStat st;
        int rc = sceIoGetstat(shacccgPaths[i], &st);
        VitaLog("window: libshacccg check %s rc=%d size=%lld",
                shacccgPaths[i], rc, rc >= 0 ? (long long)st.st_size : -1LL);
        if (rc >= 0)
            shacccgFound = true;
    }
    ReadSavedMode();
#if defined(GTASA_VITA_SCEGXM)
    /* sceGxm branch: no vitaGL, no glad. The backend brings up
       sceGxm + the display at the saved render size; libshacccg is
       still required (gxm_shader.cpp compiles through vitaShaRK) */
    VitaLog("scegxm: window init starting (GxmWindowInit %dx%d, libshacccg %s)",
            vitaWidth, vitaHeight, shacccgFound ? "present" : "NOT FOUND");
    if (!GxmWindowInit(vitaWidth, vitaHeight)) {
        snprintf(lastError, sizeof(lastError), "scegxm: GxmWindowInit failed at %dx%d",
                 vitaWidth, vitaHeight);
        VitaLog("scegxm: %s", lastError);
        glFailed = true;
        return false;
    }
    glReady = true;
    VitaLog("scegxm: window up, %dx%d (sceGxm backend, no vitaGL)", vitaWidth, vitaHeight);
    return true;
#else
    VitaLog("window: vitaGL init starting (vglInitExtended %dx%d MSAA 2x, libshacccg %s)",
            vitaWidth, vitaHeight, shacccgFound ? "present" : "NOT FOUND");
    vglUseTripleBuffering(GL_TRUE);
    /* Same pre-init the proven loader does: runtime shader compiler and
       garbage collector must be set up BEFORE vglInitExtended. These
       options are also the shader cache's (glad_vita.cpp compiles cache
       misses through vitaShaRK itself, with the Cg length in the IN/OUT
       size argument, and hashes the options into the cache key):
       change them in both places. Do NOT shark_init here: vitaGL starts
       the compiler lazily on its first glCompileShader, and the cache
       owns its own start/reset (NOTES.md 22). */
    vglSetupRuntimeShaderCompiler(SHARK_OPT_UNSAFE, SHARK_ENABLE, SHARK_ENABLE, SHARK_ENABLE);
    vglSetupGarbageCollector(127, 0x20000);
    /* legacy pool 0, 960x544, 16 MB RAM threshold before vitaGL spills to
       slower memory, MSAA 2x (NOTES.md: 2x first, 4x only if GPU spare).
       vitaGL 2021 vglInitExtended does NOT return success: it returns
       res_fallback (source/vgl.c), true only when it fell back to a
       lower resolution. 0 means full 960x544 -- reading it as a boolean
       success inverted the result and killed every boot (Vita3K log
       2026-12-20: init actually succeeded, we reported failure). */
    GLboolean resFallback = vglInitExtended(0, vitaWidth, vitaHeight, 0x1000000, SCE_GXM_MULTISAMPLE_2X);
    VitaLog("window: vglInitExtended returned res_fallback=%d (0=full %dx%d, 1=low-res fallback)",
            (int)resFallback, vitaWidth, vitaHeight);
    glReady = true;
    VitaLog("window: vitaGL up, %dx%d MSAA 2x, GL_VERSION=%s GL_RENDERER=%s", vitaWidth, vitaHeight,
            glGetString(GL_VERSION) ? (const char *)glGetString(GL_VERSION) : "?",
            glGetString(GL_RENDERER) ? (const char *)glGetString(GL_RENDERER) : "?");
    if (!PortLoadGL(vglGetProcAddress, false)) {
        snprintf(lastError, sizeof(lastError), "glad table did not load as ES 2.0 from vitaGL");
        VitaLog("window: %s", lastError);
        glFailed = true;
        return false;
    }
    return true;
#endif
}

extern "C" bool VitaEarlyScreen()
{
    VitaLogInit();
    if (!PortWindowCreateGLContext())
        return false;
#if defined(GTASA_VITA_SCEGXM)
    /* no GL clear in this variant: the backend's first present is the
       early screen; the raw boot paint can go either way */
    VitaBootPaintFree(); /* the sceGxm backend owns the display now */
    VitaLog("scegxm: early screen (backend up, first present is the renderer's)");
#else
    /* dark blue-grey: "the port started" before any game file is read */
    ClearAndSwap(0.05f, 0.10f, 0.16f);
    VitaBootPaintFree(); /* vitaGL owns the display now (section 65) */
    VitaLog("window: early screen shown");
#endif
    return true;
}

extern "C" void VitaFatalScreen(float r, float g, float b, const char *what)
{
    VitaLog("fatal: %s (see %s); Cross/Start to exit", what, VitaLogPathUsed());
    if (!glReady) {
        /* No GL: paint the fatal colour straight to the raw display
           framebuffer (same path as the magenta/cyan boot signal), so
           the user sees a solid colour instead of black/glitch. */
        unsigned int abgr = 0xFF000000u
            | ((unsigned int)(b * 255.0f) << 16)
            | ((unsigned int)(g * 255.0f) << 8)
            | (unsigned int)(r * 255.0f);
        VitaLog("fatal: vitaGL never came up, painting raw framebuffer abgr=%08x", abgr);
        VitaBootPaint(abgr);
    } else {
#if defined(GTASA_VITA_SCEGXM)
        /* the backend owns the display: no GL clear, and painting the
           raw framebuffer would fight sceGxm's scanout -- the last
           frame stays up, the log carries the fatal */
        VitaLog("scegxm: fatal with the backend up, no clear painted (see log)");
#else
        ClearAndSwap(r, g, b);
#endif
    }
    /* hold the colour until the user has seen it: Cross or Start, 60 s max */
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    for (int waited = 0; waited < 60 * 20; waited++) {
        SceCtrlData pad;
        memset(&pad, 0, sizeof(pad));
        sceCtrlPeekBufferPositive(0, &pad, 1);
        if (pad.buttons & (SCE_CTRL_CROSS | SCE_CTRL_START))
            break;
        sceKernelDelayThread(50 * 1000);
    }
}

bool PortWindowInitialise()
{
    VitaLogInit();
    return true;
}

void PortWindowShutdown()
{
    VitaLog("window: shutdown after %d frames shown", framesShown);
}

int PortWindowGetVideoModes(PortVideoMode *modes, int maxModes)
{
    int count = 0;
    for (unsigned i = 0; i < sizeof(vitaModes) / sizeof(vitaModes[0]) && count < maxModes; i++)
    {
        modes[count].width = vitaModes[i].width;
        modes[count].height = vitaModes[i].height;
        modes[count].depth = 32;
        modes[count].fullScreen = true;
        modes[count].refreshRate = 60;
        count++;
    }
    return count;
}

bool PortWindowGetDesktopSize(int *width, int *height)
{
    *width = 960;
    *height = 544;
    return true;
}

void *PortWindowCreate(const char *title, int, int, bool)
{
    static int window;
    ReadSavedMode();
    VitaLog("window: create \"%s\" (%dx%d)", title ? title : "", vitaWidth, vitaHeight);
    return &window;
}

void PortWindowSetVideoMode(const PortVideoMode &mode)
{
    /* vitaGL's framebuffer is sized once, at init, from sa.ini: a
       different mode here is the saved choice for the next start,
       not a live resize (the menu saves it the same way) */
    if (mode.width == vitaWidth && mode.height == vitaHeight)
        VitaLog("window: video mode %dx%dx%d (current)", mode.width, mode.height, mode.depth);
    else
        VitaLog("window: video mode %dx%dx%d saved, applies at next start (rendering %dx%d now)",
                mode.width, mode.height, mode.depth, vitaWidth, vitaHeight);
}

void PortWindowShow() {}
void PortWindowDestroy() {}
void PortWindowSetTitle(const char *) {}

/* no window events: the pad is polled by the game through DirectInput's
   layer (dinput_pads.cpp), focus is always ours */
bool PortWindowPollEvent(PortEvent *) { return false; }
void PortWindowKeepAlive(const char *) {}
void PortWindowWarpMouse(int, int) {}
void PortWindowShowCursor(bool) {}

void PortWindowGetMouseState(PortMouseState *state)
{
    /* no mouse yet: the menus are driven with the pad (PS2 layout). If a
       menu turns out to need the pointer, the right stick + Cross in the
       menus (PortWindowHoldMouse false) is the place to add it. */
    state->dx = state->dy = state->wheel = 0;
    for (int i = 0; i < 8; i++)
        state->buttons[i] = 0;
}

void PortWindowSetRelativeMouse(bool) {}
void PortWindowHoldMouse(bool) {}
bool PortWindowIsShiftDown(bool) { return false; }
PortKeyboardLayout PortWindowKeyboardLayout() { return PORT_LAYOUT_UNKNOWN; }

void PortWindowSwap(bool vsync)
{
    if (!glReady)
        return;
#if defined(GTASA_VITA_SCEGXM)
    /* screenshot/readback has no sceGxm path in this first build:
       consume the request and declare the failure in the log */
    if (VitaComfortScreenshotDue())
        VitaLog("scegxm: screenshot nao suportado nesta build (sem readback sceGxm ainda)");
    GxmWindowSwap(vsync);
#else
    /* screenshot (comfort pack 2): capture this frame before it is
       presented. vitaGL's glReadPixels memcpy's the display surface
       with no GPU sync and the MSAA resolve only lands at
       glFlush/vglSwapBuffers (glad_vita.cpp's readback note), so
       flush+finish first, exactly as the synced readback does, then
       read and hand the pixels to the PNG thread. This hitches this
       one frame; the encode/write happen off this thread */
    if (VitaComfortScreenshotDue()) {
        unsigned long long startedUs = sceKernelGetProcessTimeWide();
        unsigned char *pixels =
            (unsigned char *)malloc((size_t)vitaWidth * (size_t)vitaHeight * 4);
        if (pixels) {
            glFlush();
            glFinish();
            glReadPixels(0, 0, vitaWidth, vitaHeight, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            VitaLog("comfort: screenshot captura %dx%d em %llums (trava de um quadro)",
                    vitaWidth, vitaHeight,
                    (sceKernelGetProcessTimeWide() - startedUs) / 1000ull);
            VitaComfortScreenshotSubmit(pixels, vitaWidth, vitaHeight);
        } else {
            VitaLog("comfort: screenshot sem memoria para capturar");
        }
    }
    vglWaitVblankStart(vsync ? GL_TRUE : GL_FALSE);
    vglSwapBuffers(GL_FALSE);
#endif
    framesShown++;
    /* instrumentation: frame counter + swap-to-swap time (cutscene
       pacing/stalls) and a heartbeat claim from the render thread, so
       a main thread stuck in script/streaming still leaves beats
       showing frames advancing (or not) */
    VitaTraceAdd(VT_FRAME, 1);
    {
        static unsigned long long lastSwapUs;
        unsigned long long nowUs = sceKernelGetProcessTimeWide();
        if (lastSwapUs) {
            VitaTraceFrameTime((int)((nowUs - lastSwapUs) / 1000ull));
            VitaComfortFrameTimeUs((unsigned int)(nowUs - lastSwapUs));
#if defined(GTASA_VITA_BENCHMARK)
            /* benchmark variant: exact swap-to-swap microseconds,
               recorded only during a measured scene */
            VitaBenchFrameTimeUs((unsigned int)(nowUs - lastSwapUs));
#endif
        }
        lastSwapUs = nowUs;
    }
    VitaHeartbeat("swap");
    /* early frames individually: frame 1 is the title splash, the next few
       are the frontend's first draws -- a boot that stops on the cover
       screen now shows whether any frontend frame was ever presented */
    if (framesShown <= 3 || framesShown == 10 || framesShown == 60 || framesShown % 1800 == 0)
        VitaLog("window: frame %d shown", framesShown);
}

int PortWindowRefreshRate() { return 60; }

/* vitaGL's context is the process's one context, not per-thread: making it
   current is a no-op. The render queue's thread does all the GL after the
   renderer opens (rwmbr_os.cpp); the main thread only drew the early
   screen. If vitaGL/GXM turns out not to tolerate the thread change, this
   is where that will show (first frame), and the fix is to create the
   context on the queue thread or run the queue inline. */
void PortWindowGLMakeCurrent(bool) {}

void PortWindowGetDrawableSize(int *width, int *height)
{
    ReadSavedMode();
    *width = vitaWidth;
    *height = vitaHeight;
}

#if defined(GTASA_VITA_SCEGXM)
/* no GL in this variant: every lookup is a declared NULL (logged once,
   so a caller probing symbol by symbol does not flood the log) */
void *PortWindowGLGetProcAddress(const char *name)
{
    static bool logged;
    if (!logged) {
        logged = true;
        VitaLog("scegxm: PortWindowGLGetProcAddress(\"%s\") -> NULL (sem GL nesta build)",
                name ? name : "");
    }
    return NULL;
}
#else
void *PortWindowGLGetProcAddress(const char *name) { return vglGetProcAddress(name); }
#endif

bool PortWindowVulkanInstanceExtensions(unsigned *, const char **) { return false; }
bool PortWindowCreateVulkanSurface(void *, void *) { return false; }
const char *PortWindowVulkanDeviceExtension() { return NULL; }
const void *PortWindowVulkanSwapchainNext() { return NULL; }

int PortWindowRenderCheck()
{
    VitaLogInit();
    if (!PortWindowCreateGLContext())
        return 1;
#if defined(GTASA_VITA_SCEGXM)
    GxmWindowSwap(false);
    VitaLog("scegxm: render check: backend up, one present issued");
#else
    ClearAndSwap(0.0f, 0.4f, 0.2f);
    VitaLog("render check: one frame shown");
#endif
    return 0;
}
int PortWindowVulkanRenderCheck() { return 1; }
int PortWindowMetalRenderCheck() { return 1; }

void PortWindowMessageBox(bool error, const char *title, const char *text)
{
    VitaLog("message box (%s) %s: %s", error ? "error" : "warning", title ? title : "", text ? text : "");
    if (error)
        VitaFatalScreen(0.35f, 0.05f, 0.30f, title ? title : "error");
}

int PortWindowAsk(const char *title, const char *text, const char *const *, int)
{
    VitaLog("message box (ask) %s: %s", title ? title : "", text ? text : "");
    return -1;
}

bool PortWindowIsHeadless() { return false; }
void PortWindowSetDisplay(int) {}
int PortWindowGetNumDisplays() { return 1; }
void PortWindowGetDisplayName(int, char *name, unsigned size) { snprintf(name, size, "PS Vita"); }
void PortWindowUseVulkan(bool) {}
void PortWindowUseMetal(bool) {}
void *PortWindowMetalLayer() { return NULL; }
const char *PortWindowLastError() { return lastError; }

/* one display, one mode, one renderer: nothing to choose (osw_linux.cpp
   already skips the dialog with a single renderer; this is the backstop) */
bool PortWindowSelectionDialog(PortSelectionDialog *) { return true; }
bool PortWindowStartWindowRequested() { return false; }
