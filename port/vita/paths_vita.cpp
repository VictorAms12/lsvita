/* The port's folders on the Vita (platform.h), in place of paths.cpp:
   everything is fixed under ux0:data/gtasa-pc (vita_posix.h). The user copies
   their PC 1.0 data files there as they are; the port makes user/ (saves,
   sa.ini, Gallery, User Tracks) and cache/ beside them, and keeps log.txt
   at the top. No folder choice, no remembered folder, no long-path alias:
   "ux0:data/gtasa-pc" is 17 chars, inside every buffer the game keeps paths
   in, and ResolvePath (win32.cpp) matches the files' case against the
   game's spellings, so the copy needs no renaming. */
#include "../linux/platform/platform.h"
#include "vita_posix.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <string>

/* the compat header's renames: this file works on real paths */
#undef fopen
#undef chdir
#undef mkdir
#undef getcwd

const char *PortUserDirectory() { return VITA_USER_DIR; }
const char *PortCacheDirectory() { return VITA_CACHE_DIR; }
const char *PortGameUserDirectory() { return VITA_USER_DIR; }
const char *PortStartDirectory() { return VITA_DATA_DIR; }

std::string PortStartPath(const char *name)
{
    if (strchr(name, ':'))
        return name;
    return std::string(VITA_DATA_DIR) + "/" + name;
}

bool PortSelectDataDirectory(int *argc, char **argv)
{
    (void)argc;
    (void)argv;
    VitaLogInit();
    VitaSetVirtualCwd(VITA_DATA_DIR);
    /* the two files paths.cpp checks on Linux, resolved without case */
    const char *needed[] = {"models\\gta3.img", "data\\gta.dat"};
    bool ok = true;
    for (int i = 0; i < 2; i++) {
        std::string found = ResolvePath(needed[i]);
        bool there = access(found.c_str(), R_OK) == 0;
        VitaLog("data: %s -> %s (%s)", needed[i], found.c_str(), there ? "ok" : "MISSING");
        ok = ok && there;
    }
    if (!ok) {
        VitaLog("data: %s is not the game's folder. Copy the PC 1.0 data files there "
                "(models/, data/, audio/, text/, anim/, movies/ as they are) and start again.",
                VITA_DATA_DIR);
        return false;
    }
    VitaLog("data: %s ok, user %s, cache %s", VITA_DATA_DIR, VITA_USER_DIR, VITA_CACHE_DIR);
    return true;
}

/* CFileMgr::Initialise's root: the virtual cwd (win32.cpp's gtasa_chdir
   moves it, ResolvePath resolves against it) */
extern "C" char *gtasa_getcwd(char *buffer, size_t size)
{
    const char *cwd = VitaVirtualCwd();
    if (!buffer || strlen(cwd) + 1 > size)
        return NULL;
    memcpy(buffer, cwd, strlen(cwd) + 1);
    return buffer;
}
