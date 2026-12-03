// SPDX-License-Identifier: MIT
// ounce-mtp: expose the Switch 2's SD card to a computer over USB as an MTP
// device (like an Android phone).
#include <stdio.h>
#include <switch.h>
#include "log.h"

#include "mtp.h"
#include "usb.h"

#define APP_TITLE   "ounce-mtp 0.0.2: SD card over USB (MTP)"
#define HEADER_ROWS 4

//---------------------------------------------------------------------------
// Screen: a fixed header (title, status, controls) above the scrolling log.
//---------------------------------------------------------------------------
static PrintConsole* g_con;
static char g_status[96] = "starting";
static PadState g_pad;
static bool g_restartRequested;

// Runs while a transfer waits for the client: Y cancels the transfer and
// restarts USB, so the client sees a disconnect instead of a hung transfer.
static bool waitHook(void) {
    padUpdate(&g_pad);
    consoleUpdate(NULL);
    if (padGetButtonsDown(&g_pad) & HidNpadButton_Y) g_restartRequested = true;
    return g_restartRequested;
}

static void headerLine(int row, const char* text) {
    int width = g_con->consoleWidth - 1;   // a full row would wrap and scroll
    printf("\x1b[%d;1H%-*.*s", row, width, width, text);
}

// Console windows are 1-based: the header is rows 1..HEADER_ROWS, the log
// window starts right below it.
static void logWindow(void) {
    consoleSetWindow(g_con, 1, HEADER_ROWS + 1, g_con->consoleWidth, g_con->consoleHeight - HEADER_ROWS);
}

static void drawHeader(void) {
    fflush(stdout);
    int cx = g_con->cursorX, cy = g_con->cursorY;
    consoleSetWindow(g_con, 1, 1, g_con->consoleWidth, HEADER_ROWS);
    char rule[256];
    int width = g_con->consoleWidth - 1;
    if (width > (int)sizeof(rule) - 1) width = sizeof(rule) - 1;
    for (int i = 0; i < width; i++) rule[i] = '=';
    rule[width] = 0;
    headerLine(1, APP_TITLE);
    headerLine(2, g_status);
    headerLine(3, "+ exit (when idle)   Y restart USB / cancel a transfer   Nintendo folder hidden");
    headerLine(4, rule);
    fflush(stdout);
    logWindow();
    g_con->cursorX = cx;
    g_con->cursorY = cy;
}

static void setStatus(const char* s) {
    snprintf(g_status, sizeof(g_status), "%s", s);
    drawHeader();
}

int main(int argc, char** argv) {
    (void)argc; (void)argv;
    g_con = consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&g_pad);
    usbMtpSetWaitHook(waitHook);
    logOpen();

    logWindow();
    drawHeader();
    logPrintf("%s\n", APP_TITLE);   // the log file gets it too
    consoleUpdate(NULL);

    bool ok = mtpInit();
    Result rc = ok ? usbMtpInit() : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    if (R_FAILED(rc)) {
        logPrintf("USB setup failed: 0x%x\n", rc);
        setStatus("USB setup failed. Press + to exit.");
        while (appletMainLoop()) {
            padUpdate(&g_pad);
            if (padGetButtonsDown(&g_pad) & HidNpadButton_Plus) break;
            consoleUpdate(NULL);
        }
        mtpExit();
        consoleExit(NULL);
        return 0;
    }
    logPrintf("USB ready (%04x:%04x)\n", MTP_USB_VID, MTP_USB_PID);
    setStatus("Waiting for an MTP client: connect the console over USB.");
    consoleUpdate(NULL);

    bool wasConfigured = false;
    bool posted = false;
    u32 urb = 0;
    u8* cmd = mtpCommandBuffer();
    int lastState = -2;

    while (appletMainLoop()) {
        padUpdate(&g_pad);
        u64 down = padGetButtonsDown(&g_pad);
        if (down & HidNpadButton_Plus) break;

        // A cable pulled out (state Detached) leaves usb:ds unable to
        // enumerate on the next plug-in, so register the device again.
        // Resets by the host (libmtp does one on every close) go through
        // other states and need nothing.
        int state = usbMtpState();
        bool restart = (down & HidNpadButton_Y) != 0 || g_restartRequested;
        g_restartRequested = false;
        if (state != lastState) {
            logPrintf("usb state %d -> %d\n", lastState, state);
            if (state == UsbState_Detached && lastState >= 0) restart = true;
            lastState = state;
        }
        if (restart) {
            logPrintf("restarting USB\n");
            posted = false;
            mtpReset();
            usbMtpExit();
            Result urc = usbMtpInit();
            if (R_FAILED(urc)) {
                logPrintf("USB setup failed: 0x%x\n", urc);
                setStatus("USB setup failed. Press Y to retry.");
            } else {
                setStatus("Waiting for an MTP client: connect the console over USB.");
            }
            wasConfigured = false;
            lastState = usbMtpState();
            consoleUpdate(NULL);
            continue;
        }

        bool configured = usbMtpConfigured();
        if (configured != wasConfigured) {
            char s[96];
            if (configured) {
                logPrintf("client connected, %s\n", usbMtpSpeedName());
                snprintf(s, sizeof(s), "Client connected, %s.", usbMtpSpeedName());
            } else {
                logPrintf("client disconnected\n");
                snprintf(s, sizeof(s), "Waiting for an MTP client: connect the console over USB.");
            }
            setStatus(s);
            wasConfigured = configured;
            if (!configured) {
                if (posted) usbMtpReadCancel();
                posted = false;
                mtpReset();
            }
        }
        if (!configured) {
            consoleUpdate(NULL);
            svcSleepThread(50000000ull);
            continue;
        }

        if (!posted) {
            // One packet: a command container always fits in one.
            if (R_FAILED(usbMtpReadPost(cmd, usbMtpPacketSize(), &urb))) {
                svcSleepThread(50000000ull);
                continue;
            }
            posted = true;
        }

        Result rrc = 0;
        u32 got = 0;
        if (!usbMtpReadPoll(urb, 50000000ull, &rrc, &got)) {
            consoleUpdate(NULL);
            continue;
        }
        posted = false;
        if (R_FAILED(rrc)) continue;

        if (!mtpHandle(cmd, got)) {
            logPrintf("transfer failed, waiting for the client\n");
            mtpReset();
        }
        consoleUpdate(NULL);
    }

    usbMtpExit();
    mtpExit();
    logClose();
    consoleExit(NULL);
    return 0;
}
