// SPDX-License-Identifier: MIT
// ounce-mtp: expose the Switch 2's SD card to a computer over USB as an MTP
// device (like an Android phone).
#include <stdio.h>
#include <switch.h>
#include "log.h"

#include "mtp.h"
#include "usb.h"

int main(int argc, char** argv) {
    (void)argc; (void)argv;
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    logOpen();

    logPrintf("ounce-mtp 0.2: SD card over USB (MTP)\n");
    logPrintf("Connect an MTP client over USB. Press + to exit.\n");
    logPrintf("The Nintendo folder is hidden.\n\n");
    consoleUpdate(NULL);

    bool ok = mtpInit();
    Result rc = ok ? usbMtpInit() : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    if (R_FAILED(rc)) {
        logPrintf("USB setup failed: 0x%x. Press + to exit.\n", rc);
        while (appletMainLoop()) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
            consoleUpdate(NULL);
        }
        mtpExit();
        consoleExit(NULL);
        return 0;
    }
    logPrintf("USB ready (%04x:%04x)\n", MTP_USB_VID, MTP_USB_PID);
    consoleUpdate(NULL);

    bool wasConfigured = false;
    bool posted = false;
    u32 urb = 0;
    u8* cmd = mtpCommandBuffer();
    int lastState = -2;
    logPrintf("Press Y to restart USB if the client does not see the console.\n");

    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 down = padGetButtonsDown(&pad);
        if (down & HidNpadButton_Plus) break;

        // A cable pulled out (state Detached) leaves usb:ds unable to
        // enumerate on the next plug-in, so register the device again.
        // Resets by the host (libmtp does one on every close) go through
        // other states and need nothing.
        int state = usbMtpState();
        bool restart = (down & HidNpadButton_Y) != 0;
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
            if (R_FAILED(urc)) logPrintf("USB setup failed: 0x%x\n", urc);
            wasConfigured = false;
            lastState = usbMtpState();
            consoleUpdate(NULL);
            continue;
        }

        bool configured = usbMtpConfigured();
        if (configured != wasConfigured) {
            if (configured) logPrintf("client connected, %s\n", usbMtpSpeedName());
            else logPrintf("client disconnected\n");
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
