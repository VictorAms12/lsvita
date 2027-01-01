/* The pad on the Vita (pads.h), in place of pads_sdl2.cpp: sceCtrl plus the
   touch panels, shaped as the PlayStation 2 pad on a USB adapter that PC's
   default bindings and menu button names are written for (pads_sdl2.cpp's
   controllerButtons order, buttons numbered from 0):
     0 circle  1 cross  2 square  3 triangle  4 L2  5 R2  6 L1  7 R1
     8 select  9 L3  10 R3  11 start  12-15 d-pad up/right/down/left
   The Vita's own L/R triggers are L1/R1 (sceCtrlPeekBufferPositiveExt2
   reports them so, and a DS3/DS4 on a PSTV reports its real L1/R1/L2/R2/
   L3/R3). What the Vita lacks comes from touch, as in the Android loader
   port the user already knows: the back panel's left/right halves are
   L2/R2, the front panel's bottom corners are L3/R3.
   Axes: left stick X/Y, right stick Z/Rz (the pair CapturePad reads). */
#include "../linux/platform/platform.h"
#include "vita_posix.h"

#include <stdio.h>
#include <string.h>

#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/touch.h>

namespace {
bool started;
bool loggedFirst;
bool loggedFirstLeftStick;
bool loggedFirstRightStick;
unsigned long long lastStickLogUs;
int stickLogLines;
/* build 84 (Victor, 2026-12-28): in the Hydra the bottom-right front
   touch (where R3 used to retract the gear) toggles the thrust
   nozzles hover/forward, and L3 (bottom-left touch or a real L3)
   retracts/extends the gear. The nozzle is the game's own
   GetCarGunUpDown axis (right stick Y), driven full-scale for 2.5 s
   after each tap -- long enough to reach either end -- and only
   while actually in the Hydra, so camera behaviour elsewhere is
   untouched. Outside the Hydra the corners keep their old meaning. */
bool hydraNozzleHover;
bool prevCornerR3;
unsigned long long hydraNozzleUntilUs;

void Start()
{
    if (started)
        return;
    started = true;
    /* Both sampling modes, as SDL's Vita joystick does: the state is read
       with sceCtrlPeekBufferPositiveExt2 below (for L1/R1 and a real pad's
       L2/R2/L3/R3), and the Ext read only fills the analogue sticks when
       the *Ext* sampling mode is analogue too. With only
       sceCtrlSetSamplingMode set the Ext mode stays DIGITAL, so buttons
       and the d-pad worked (menu fine) while lx/ly/rx/ry stayed centred
       at 128 and CJ never walked. */
    int mode = sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    int modeExt = sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
    VitaLog("pads: sceCtrl + touch (back halves L2/R2, front bottom corners L3/R3); "
            "sampling ANALOG_WIDE set (prev mode=%d ext=%d), left stick = walk, right stick = camera",
            mode, modeExt);
}

/* sceCtrl's 0-255 (wide mode stretches past the usual range) to the
   -32768..32767 DirectInput axis.
   Dead zone 16 counts (~12% of travel) stops a resting stick drifting,
   then the remaining travel is mapped onto 0.31..1.0 of full scale, not
   0..1.0: CapturePad (osw_linux.cpp) discards any axis at or below 0.3
   of its range, so a plain linear map would eat the first ~30% of the
   push on top of this dead zone before CJ took a step (and a diagonal
   would need both axes past 30% at once). With the offset, the stick
   starts walking just past the dead zone at the game's own minimum
   (0.31 * PAD_STICK_RANGE ~ 40 of 128) and full deflection is still
   full scale, so menu/d-pad/button handling is untouched. */
int Axis(unsigned char raw, int floor = 10158, bool camera = false)
{
    /* comfort batch: dead zone and camera sensitivity are menu
       sliders now (defaults are the values this file shipped with:
       dead zone 16, sensitivity 100%) */
    const int deadZone = VitaComfortDeadZone();
    /* default floor 0.31 * 32767, just past CapturePad's 0.3 gate.
       The right stick passes a higher floor (see PortPadGetState):
       CPad::LookAroundLeftRight/UpDown only move the camera above
       100 of PAD_STICK_RANGE 128, so with the 0.31 floor the camera
       answered only past ~70% deflection and read as stopped. */
    int delta = (int)raw - 128; /* -128..127; up/left negative, as DI wants */
    int travel = delta < 0 ? -delta : delta;
    if (travel <= deadZone)
        return 0;
    int magnitude = floor + (travel - deadZone) * (32767 - floor) / (128 - deadZone);
    if (camera)
        magnitude = magnitude * VitaComfortCamSensitivity() / 100;
    if (magnitude > 32767)
        magnitude = 32767;
    return delta < 0 ? -magnitude : magnitude;
}

/* Input log, bounded: the first deflection of each stick, then while a
   stick is held deflected one line every 2 s, 30 lines at most, with the
   raw sceCtrl bytes beside the mapped axes -- enough to tell "the stick
   never leaves 128" (sampling mode) from "it moves but the game ignores
   it" (downstream) in a log the user sends back. */
void LogSticks(const SceCtrlData &ctrl, const PortPadState &state)
{
    bool left = state.axes[PORT_PAD_AXIS_X] != 0 || state.axes[PORT_PAD_AXIS_Y] != 0;
    bool right = state.axes[PORT_PAD_AXIS_Z] != 0 || state.axes[PORT_PAD_AXIS_RZ] != 0;
    if (left && !loggedFirstLeftStick) {
        loggedFirstLeftStick = true;
        VitaLog("pads: first left stick raw %d,%d -> axes %d,%d (walk)", ctrl.lx, ctrl.ly,
                state.axes[PORT_PAD_AXIS_X], state.axes[PORT_PAD_AXIS_Y]);
    }
    if (right && !loggedFirstRightStick) {
        loggedFirstRightStick = true;
        VitaLog("pads: first right stick raw %d,%d -> axes %d,%d (camera)", ctrl.rx, ctrl.ry,
                state.axes[PORT_PAD_AXIS_Z], state.axes[PORT_PAD_AXIS_RZ]);
    }
    if ((!left && !right) || stickLogLines >= 30)
        return;
    unsigned long long nowUs = sceKernelGetProcessTimeWide();
    if (lastStickLogUs && nowUs - lastStickLogUs < 2 * 1000 * 1000ull)
        return;
    lastStickLogUs = nowUs;
    stickLogLines++;
    VitaLog("pads: sticks raw L %d,%d R %d,%d -> axes L %d,%d R %d,%d buttons %#x (%d/30)", ctrl.lx, ctrl.ly,
            ctrl.rx, ctrl.ry, state.axes[PORT_PAD_AXIS_X], state.axes[PORT_PAD_AXIS_Y],
            state.axes[PORT_PAD_AXIS_Z], state.axes[PORT_PAD_AXIS_RZ], ctrl.buttons, stickLogLines);
}

/* a touch panel's reports in its own coordinates (front 1920x1088, back
   the same): left/right half, and the bottom corners */
void TouchZones(int port, bool *left, bool *right, bool *bottomLeft, bool *bottomRight,
                bool *topLeft = NULL, bool *topRight = NULL, bool smallZones = false)
{
    SceTouchData data;
    memset(&data, 0, sizeof(data));
    if (sceTouchPeek(port, &data, 1) < 0)
        return;
    for (int i = 0; i < data.reportNum && i < SCE_TOUCH_MAX_REPORT; i++) {
        int x = data.report[i].x, y = data.report[i].y;
        if (smallZones) {
            /* outer quarters only: a resting finger near the middle of
               the back panel no longer fires L2/R2 */
            if (x < 1920 / 4)
                *left = true;
            if (x > 1920 * 3 / 4)
                *right = true;
        } else if (x < 960)
            *left = true;
        else
            *right = true;
        if (y > 1088 * 3 / 4) {
            if (x < 1920 / 4)
                *bottomLeft = true;
            if (x > 1920 * 3 / 4)
                *bottomRight = true;
        }
        if (topLeft && y < 1088 / 4 && x < 1920 / 4)
            *topLeft = true;
        if (topRight && y < 1088 / 4 && x > 1920 * 3 / 4)
            *topRight = true;
    }
}
}  // namespace

int PortPadEnumerate()
{
    Start();
    return 1;
}

bool PortPadGetInfo(int pad, PortPadInfo *info)
{
    if (pad != 0)
        return false;
    Start();
    memset(info, 0, sizeof(*info));
    snprintf(info->name, sizeof(info->name), "PS Vita pad");
    info->axes = 1u << PORT_PAD_AXIS_X | 1u << PORT_PAD_AXIS_Y | 1u << PORT_PAD_AXIS_Z | 1u << PORT_PAD_AXIS_RZ;
    info->buttons = 16;
    info->povs = 0;
    info->gameController = true;
    return true;
}

bool PortPadGetState(int pad, PortPadState *state)
{
    memset(state, 0, sizeof(*state));
    state->pov = 0xffffffffu;
    if (pad != 0)
        return false;
    Start();
    SceCtrlData ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    if (sceCtrlPeekBufferPositiveExt2(0, &ctrl, 1) < 0)
        sceCtrlPeekBufferPositive(0, &ctrl, 1);
    state->axes[PORT_PAD_AXIS_X] = Axis(ctrl.lx);
    state->axes[PORT_PAD_AXIS_Y] = Axis(ctrl.ly);
    state->axes[PORT_PAD_AXIS_Z] = Axis(ctrl.rx, 26870, true); /* 0.82: camera from just past the dead zone */
    state->axes[PORT_PAD_AXIS_RZ] = Axis(ctrl.ry, 26870, true);

    /* comfort batch: where L2/R2 live on touch is a menu choice --
       back halves (as before), off, back outer quarters, or the
       front panel's top corners (Victor's ask: top-left L, top-right
       R). L3/R3 stay on the front bottom corners in every mode. */
    bool backLeft = false, backRight = false, unusedA = false, unusedB = false;
    bool frontLeft = false, frontRight = false, cornerL3 = false, cornerR3 = false;
    bool topLeft = false, topRight = false;
    int touchMode = VitaComfortTouchMode();
    if (touchMode == VITA_TOUCH_BACK || touchMode == VITA_TOUCH_BACK_SMALL)
        TouchZones(SCE_TOUCH_PORT_BACK, &backLeft, &backRight, &unusedA, &unusedB, NULL, NULL,
                   touchMode == VITA_TOUCH_BACK_SMALL);
    TouchZones(SCE_TOUCH_PORT_FRONT, &frontLeft, &frontRight, &cornerL3, &cornerR3, &topLeft, &topRight);
    /* menu touch (Victor, 2026-12-26): while the menu is open the
       front panel selects/confirms rows and scrolls lists, so it
       derives no buttons there -- tapping a row near a corner must
       not also fire L3/R3 (or front-top L2/R2). The suppression
       outlives the menu until a touch that began in it lifts, so
       confirming Resume cannot leak a corner press into gameplay.
       Gameplay with no menu touch held is exactly as before; the
       back panel and a real pad's own L2/R2/L3/R3 never suppress */
    if (VitaComfortFrontTouchSuppressed()) {
        cornerL3 = cornerR3 = false;
        topLeft = topRight = false;
    }
    if (touchMode == VITA_TOUCH_FRONT_TOP) {
        backLeft = topLeft;
        backRight = topRight;
    }
    const bool inHydra = VitaComfortPlayerInHydra() != 0;
    if (inHydra && cornerR3 && !prevCornerR3) {
        hydraNozzleHover = !hydraNozzleHover;
        hydraNozzleUntilUs = sceKernelGetProcessTimeWide() + 2500000ull;
        VitaLog("pads: hydra nozzle touch -> %s", hydraNozzleHover ? "hover" : "forward");
    }
    prevCornerR3 = cornerR3;
    if (inHydra && sceKernelGetProcessTimeWide() < hydraNozzleUntilUs)
        state->axes[PORT_PAD_AXIS_RZ] = hydraNozzleHover ? 32767 : -32767;
    (void)frontLeft;
    (void)frontRight;

    unsigned buttons = ctrl.buttons;
    const struct {
        int index;
        bool held;
    } map[] = {
        {0, (buttons & SCE_CTRL_CIRCLE) != 0},   {1, (buttons & SCE_CTRL_CROSS) != 0},
        {2, (buttons & SCE_CTRL_SQUARE) != 0},   {3, (buttons & SCE_CTRL_TRIANGLE) != 0},
        /* L2/R2: a real pad's triggers (Ext2's LTRIGGER/RTRIGGER), else the
           back touch halves */
        {4, (buttons & SCE_CTRL_L2) != 0 || backLeft},
        {5, (buttons & SCE_CTRL_R2) != 0 || backRight},
        {6, (buttons & SCE_CTRL_L1) != 0},       {7, (buttons & SCE_CTRL_R1) != 0},
        {8, (buttons & SCE_CTRL_SELECT) != 0},
        /* in the Hydra, L3 is the landing gear (the game's
           ShockButtonR) and the bottom-right touch is the nozzle
           toggle above; elsewhere the corners keep L3/R3 */
        {9, !inHydra && ((buttons & SCE_CTRL_L3) != 0 || cornerL3)},
        {10, inHydra ? ((buttons & SCE_CTRL_L3) != 0 || cornerL3)
                     : ((buttons & SCE_CTRL_R3) != 0 || cornerR3)},
        {11, (buttons & SCE_CTRL_START) != 0},   {12, (buttons & SCE_CTRL_UP) != 0},
        {13, (buttons & SCE_CTRL_RIGHT) != 0},   {14, (buttons & SCE_CTRL_DOWN) != 0},
        {15, (buttons & SCE_CTRL_LEFT) != 0},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (map[i].held)
            state->buttons[map[i].index] = 0x80;
    if (!loggedFirst && buttons) {
        loggedFirst = true;
        VitaLog("pads: first input, buttons %#x sticks %d,%d %d,%d", buttons, ctrl.lx, ctrl.ly, ctrl.rx, ctrl.ry);
    }
    LogSticks(ctrl, *state);
    return true;
}

void PortPadRumble(int, unsigned short, unsigned short, unsigned)
{
    /* the Vita has no motors; a DS4's are left alone for now */
}

bool PortPadsActive() { return true; }
bool PortPadsBackHeld() { return false; }

/* PlayStation glyphs for the prompts (#5634): the Vita's shapes are the
   PS family's; ps3's sheet is the one with Select/Start (not Share/Options)
   and it is the sheet embedded in the eboot (padbtns_vita_txd.h) */
int PortPadFamily(int pad) { return pad == 0 ? PORT_PAD_FAMILY_PS3 : PORT_PAD_FAMILY_NONE; }

int PortPadButtonOf(int pad, int button)
{
    if (pad != 0)
        return PORT_PAD_BUTTON_NONE;
    /* DirectInput number (the map above) to the button by its place */
    static const int buttons[] = {
        PORT_PAD_BUTTON_B,          /* 0 circle (right) */
        PORT_PAD_BUTTON_A,          /* 1 cross (bottom) */
        PORT_PAD_BUTTON_X,          /* 2 square (left) */
        PORT_PAD_BUTTON_Y,          /* 3 triangle (top) */
        PORT_PAD_BUTTON_LEFTTRIGGER,  PORT_PAD_BUTTON_RIGHTTRIGGER,
        PORT_PAD_BUTTON_LEFTSHOULDER, PORT_PAD_BUTTON_RIGHTSHOULDER,
        PORT_PAD_BUTTON_BACK,       PORT_PAD_BUTTON_LEFTSTICK,
        PORT_PAD_BUTTON_RIGHTSTICK, PORT_PAD_BUTTON_START,
        PORT_PAD_BUTTON_DPAD_UP,    PORT_PAD_BUTTON_DPAD_RIGHT,
        PORT_PAD_BUTTON_DPAD_DOWN,  PORT_PAD_BUTTON_DPAD_LEFT,
    };
    if (button < 0 || button >= (int)(sizeof(buttons) / sizeof(buttons[0])))
        return PORT_PAD_BUTTON_NONE;
    return buttons[button];
}
