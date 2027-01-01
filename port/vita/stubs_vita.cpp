/* What the Linux port has and the Vita build leaves out, as no-ops with the
   same names (platform.h): the hang watchdog, the crash report and its
   notice, the start-up diagnostics, Discord Rich Presence, and the test
   pad's requests. Each is a desktop concern (signals, /proc, sockets to a
   Discord client); the Vita's equivalents are log.txt (vita_posix.cpp) and
   the system's own crash dumps. Nothing here may fail the game. */
#include "../linux/platform/platform.h"
#include "vita_posix.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* $GTASA_PORT_RATE's counters and PortNanoseconds are osw_linux.cpp's own */

/* ---- hang watchdog / crash report: log.txt is the report ---- */
void PortHangWatchdogStart(void (*)(char *, unsigned)) {}
void PortHangBeat() {}
void PortHangWaitForUser(bool) {}
void PortWaitNote(const char *, const void *) {}
void PortDescribeAddress(const void *address, char *text, unsigned size)
{
    snprintf(text, size, "%p", address);
}
void PortCrashReportInstall(void (*)(char *, unsigned)) {}
const char *PortBuildId() { return "vita"; }
bool PortHangWatchdogCrashReport(const PortCrash *, unsigned) { return false; }
void PortCrashReportSetWatchdogThread(int) {}
bool PortCrashNotice() { return false; }
int PortCrashReportsNewerThan(const char *, const char *, std::string *) { return 0; }

/* ---- test pad requests: none ---- */
bool PortTakeScreenshotRequest(char *, unsigned) { return false; }
int PortTakeTestModeRequest() { return -1; }
bool PortTakeTestSaveMenuRequest() { return false; }

/* ---- diagnostics: the line goes to the log ---- */
namespace {
char diagnosticsLine[512] = "";
char glLine[256] = "";
}

void PortDiagnosticsSetGL(bool software, const char *format, ...)
{
    char text[256];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    snprintf(glLine, sizeof(glLine), "%s%s", software ? "software " : "", text);
    VitaLog("diagnostics: GL %s", glLine);
}

const char *PortDiagnosticsSoftwareGL() { return NULL; }

void PortDiagnosticsPrintLine()
{
    snprintf(diagnosticsLine, sizeof(diagnosticsLine), "gtasa-vita: vitaGL 960x544, %s", glLine);
    VitaLog("diagnostics: %s", diagnosticsLine);
}

const char *PortDiagnosticsLine() { return diagnosticsLine; }

int PortDiagnose()
{
    VitaLogInit();
    VitaLog("diagnose: data %s user %s cache %s", VITA_DATA_DIR, VITA_USER_DIR, VITA_CACHE_DIR);
    return 0;
}

/* ---- Discord Rich Presence: no Discord on the Vita. The menu row stays
   (Frontend_PC.cpp), kept in sa.ini by settings.cpp's registry names, and
   does nothing. ---- */
typedef unsigned char bool8;
bool8 GetDiscordPresence()
{
    char value[8];
    return PortSettingsGetString("GTA:San Andreas", "DiscordPresence", value, sizeof(value)) && value[0] == '1';
}
void SetDiscordPresence(bool8 on) { PortSettingsSetString("GTA:San Andreas", "DiscordPresence", on ? "1" : "0"); }
void DiscordPresenceProcess() {}
void DiscordPresenceShutdown() {}
void DiscordPresenceMissionTitle(const char *) {}
