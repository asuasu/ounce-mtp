// SPDX-License-Identifier: MIT
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "usb.h"
#include "log.h"

static UsbDsInterface* g_intf;
static UsbDsEndpoint* g_epIn;
static UsbDsEndpoint* g_epOut;
static UsbDsEndpoint* g_epIntr;
static bool g_up;
static bool (*g_waitHook)(void);
static u8* g_zlpBuf;
static bool g_zltWorks = true;

#define TRY(x) do { rc = (x); if (R_FAILED(rc)) { logPrintf("usb: %s failed: 0x%x\n", #x, rc); return rc; } } while (0)

static Result appendAll(UsbDeviceSpeed speed, const struct usb_interface_descriptor* intf,
                        const struct usb_endpoint_descriptor* eps, int numEps,
                        const struct usb_ss_endpoint_companion_descriptor* comp) {
    Result rc;
    TRY(usbDsInterface_AppendConfigurationData(g_intf, speed, intf, USB_DT_INTERFACE_SIZE));
    for (int i = 0; i < numEps; i++) {
        TRY(usbDsInterface_AppendConfigurationData(g_intf, speed, &eps[i], USB_DT_ENDPOINT_SIZE));
        if (comp) TRY(usbDsInterface_AppendConfigurationData(g_intf, speed, &comp[i], USB_DT_SS_ENDPOINT_COMPANION_SIZE));
    }
    return 0;
}

static Result initInner(void) {
    Result rc;
    TRY(usbDsInitialize());

    static const u16 langs[1] = { 0x0409 };
    u8 iManufacturer, iProduct, iSerial, iInterface;
    TRY(usbDsAddUsbLanguageStringDescriptor(NULL, langs, 1));
    TRY(usbDsAddUsbStringDescriptor(&iManufacturer, "Nintendo"));
    TRY(usbDsAddUsbStringDescriptor(&iProduct, "Nintendo Switch 2"));
    TRY(usbDsAddUsbStringDescriptor(&iSerial, "ounce-mtp"));
    TRY(usbDsAddUsbStringDescriptor(&iInterface, "MTP"));

    struct usb_device_descriptor dev = {
        .bLength = USB_DT_DEVICE_SIZE,
        .bDescriptorType = USB_DT_DEVICE,
        // A SuperSpeed-capable device reports 0x0210 at full and high speed,
        // so hosts read the BOS and can tell the user it would run faster
        // on a USB 3 link.
        .bcdUSB = 0x0210,
        .bMaxPacketSize0 = 0x40,
        .idVendor = MTP_USB_VID,
        .idProduct = MTP_USB_PID,
        .bcdDevice = 0x0100,
        .iManufacturer = iManufacturer,
        .iProduct = iProduct,
        .iSerialNumber = iSerial,
        .bNumConfigurations = 1,
    };
    TRY(usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_Full, &dev));
    TRY(usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_High, &dev));
    dev.bcdUSB = 0x0300;
    dev.bMaxPacketSize0 = 0x09;
    TRY(usbDsSetUsbDeviceDescriptor(UsbDeviceSpeed_Super, &dev));

    static const u8 bos[0x16] = {
        0x05, USB_DT_BOS, 0x16, 0x00, 0x02,
        0x07, USB_DT_DEVICE_CAPABILITY, 0x02, 0x02, 0x00, 0x00, 0x00,
        0x0A, USB_DT_DEVICE_CAPABILITY, 0x03, 0x00, 0x0E, 0x00, 0x03, 0x00, 0x00, 0x00,
    };
    TRY(usbDsSetBinaryObjectStore(bos, sizeof(bos)));

    TRY(usbDsRegisterInterface(&g_intf));
    u8 num = g_intf->interface_index;

    struct usb_interface_descriptor intf = {
        .bLength = USB_DT_INTERFACE_SIZE,
        .bDescriptorType = USB_DT_INTERFACE,
        .bInterfaceNumber = num,
        .bNumEndpoints = 3,
        .bInterfaceClass = USB_CLASS_IMAGE,   // still image (PTP/MTP)
        .bInterfaceSubClass = 0x01,
        .bInterfaceProtocol = 0x01,
        .iInterface = iInterface,
    };
    u8 addrIn = USB_ENDPOINT_IN | (num + 1);
    u8 addrOut = USB_ENDPOINT_OUT | (num + 1);
    u8 addrIntr = USB_ENDPOINT_IN | (num + 2);
    struct usb_endpoint_descriptor eps[3] = {
        { USB_DT_ENDPOINT_SIZE, USB_DT_ENDPOINT, addrIn,   USB_TRANSFER_TYPE_BULK,      0x40, 0 },
        { USB_DT_ENDPOINT_SIZE, USB_DT_ENDPOINT, addrOut,  USB_TRANSFER_TYPE_BULK,      0x40, 0 },
        { USB_DT_ENDPOINT_SIZE, USB_DT_ENDPOINT, addrIntr, USB_TRANSFER_TYPE_INTERRUPT, 0x1C, 6 },
    };
    TRY(appendAll(UsbDeviceSpeed_Full, &intf, eps, 3, NULL));
    eps[0].wMaxPacketSize = eps[1].wMaxPacketSize = 0x200;
    TRY(appendAll(UsbDeviceSpeed_High, &intf, eps, 3, NULL));
    eps[0].wMaxPacketSize = eps[1].wMaxPacketSize = 0x400;
    struct usb_ss_endpoint_companion_descriptor comp[3] = {
        { sizeof(comp[0]), USB_DT_SS_ENDPOINT_COMPANION, 0x0F, 0, 0 },
        { sizeof(comp[0]), USB_DT_SS_ENDPOINT_COMPANION, 0x0F, 0, 0 },
        { sizeof(comp[0]), USB_DT_SS_ENDPOINT_COMPANION, 0x00, 0, 0x1C },
    };
    TRY(appendAll(UsbDeviceSpeed_Super, &intf, eps, 3, comp));

    TRY(usbDsInterface_RegisterEndpoint(g_intf, &g_epIn, addrIn));
    TRY(usbDsInterface_RegisterEndpoint(g_intf, &g_epOut, addrOut));
    TRY(usbDsInterface_RegisterEndpoint(g_intf, &g_epIntr, addrIntr));
    TRY(usbDsInterface_EnableInterface(g_intf));

    // Chunks of one data phase are posted separately: the controller must not
    // end each of them with a zero-length packet.
    rc = usbDsEndpoint_SetZlt(g_epIn, false);
    if (R_FAILED(rc)) { logPrintf("usb: SetZlt not available (0x%x)\n", rc); g_zltWorks = false; }

    TRY(usbDsEnable());
    return 0;
}

Result usbMtpInit(void) {
    if (!g_zlpBuf) g_zlpBuf = aligned_alloc(0x1000, 0x1000);
    if (!g_zlpBuf) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    Result rc = initInner();
    if (R_FAILED(rc)) { usbDsExit(); g_intf = NULL; g_epIn = g_epOut = g_epIntr = NULL; return rc; }
    g_up = true;
    return 0;
}

void usbMtpExit(void) {
    if (!g_up) return;
    usbDsExit(); // closes the interface and endpoints
    g_intf = NULL;
    g_epIn = g_epOut = g_epIntr = NULL;
    g_up = false;
}

int usbMtpState(void) {
    UsbState st = UsbState_Detached;
    if (!g_up || R_FAILED(usbDsGetState(&st))) return -1;
    return (int)st;
}

bool usbMtpConfigured(void) {
    UsbState st = UsbState_Detached;
    return g_up && R_SUCCEEDED(usbDsGetState(&st)) && st == UsbState_Configured;
}

static UsbDeviceSpeed speed(void) {
    UsbDeviceSpeed s = UsbDeviceSpeed_High;
    if (R_FAILED(usbDsGetSpeed(&s))) s = UsbDeviceSpeed_High;
    return s;
}

u32 usbMtpPacketSize(void) {
    switch (speed()) {
    case UsbDeviceSpeed_Super: return 0x400;
    case UsbDeviceSpeed_Full:  return 0x40;
    default:                   return 0x200;
    }
}

const char* usbMtpSpeedName(void) {
    switch (speed()) {
    case UsbDeviceSpeed_Super: return "SuperSpeed (USB 3)";
    case UsbDeviceSpeed_Full:  return "Full Speed (USB 1.1)";
    case UsbDeviceSpeed_High:  return "High Speed (USB 2)";
    default:                   return "unknown speed";
    }
}

void usbMtpSetWaitHook(bool (*hook)(void)) { g_waitHook = hook; }

static bool isTimeout(Result rc) {
    return R_MODULE(rc) == Module_Kernel && R_DESCRIPTION(rc) == KernelError_TimedOut;
}

static bool isNotFound(Result rc) {
    return rc == MAKERESULT(Module_Libnx, LibnxError_NotFound);
}

// The completion event is shared by every transfer on the endpoint, so it
// can fire for an older (e.g. cancelled) one. NotFound means "not ours yet".
static Result report(UsbDsEndpoint* ep, u32 urb, u32* got) {
    UsbDsReportData rep;
    eventClear(&ep->CompletionEvent);
    Result rc = usbDsEndpoint_GetReportData(ep, &rep);
    if (R_FAILED(rc)) return rc;
    u32 n = 0;
    rc = usbDsParseReportData(&rep, urb, NULL, &n);
    if (got) *got = n;
    return rc;
}

// Cancel what is posted on `ep` and swallow the completion it produces.
static void cancelEp(UsbDsEndpoint* ep) {
    usbDsEndpoint_Cancel(ep);
    if (R_SUCCEEDED(eventWait(&ep->CompletionEvent, 500000000ull))) eventClear(&ep->CompletionEvent);
}

// Data phases have no time limit: a host may stop reading or sending for a
// long time (Windows pauses downloads while it writes to its own disk), and
// Android's MTP server waits too. A wait ends when the transfer completes,
// the host goes away (no longer configured), or the wait hook cancels it.
#define XFER_TIMEOUT_NS UINT64_MAX

static Result waitEp(UsbDsEndpoint* ep, u32 urb, u32* got, u64 timeoutNs) {
    u64 start = armTicksToNs(armGetSystemTick());
    for (;;) {
        Result rc = eventWait(&ep->CompletionEvent, 250000000ull);
        if (R_SUCCEEDED(rc)) {
            rc = report(ep, urb, got);
            if (!isNotFound(rc)) return rc;
            continue;
        }
        if (!isTimeout(rc)) return rc;
        bool late = timeoutNs != UINT64_MAX && armTicksToNs(armGetSystemTick()) - start > timeoutNs;
        bool gone = !usbMtpConfigured();
        bool cancel = !late && !gone && g_waitHook && g_waitHook();
        if (late || gone || cancel) {
            if (gone) logPrintf("\nusb: client went away during a transfer\n");
            if (cancel) logPrintf("\nusb: transfer cancelled on the console\n");
            cancelEp(ep);
            return MAKERESULT(Module_Kernel, late ? KernelError_TimedOut : KernelError_Cancelled);
        }
    }
}

static Result post(UsbDsEndpoint* ep, void* buf, u32 size, u32* urb) {
    if (!g_up) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    return usbDsEndpoint_PostBufferAsync(ep, buf, size, urb);
}

Result usbMtpReadPost(void* buf, u32 size, u32* urb) { return post(g_epOut, buf, size, urb); }
Result usbMtpReadWait(u32 urb, u32* got) { return waitEp(g_epOut, urb, got, XFER_TIMEOUT_NS); }

bool usbMtpReadPoll(u32 urb, u64 timeout_ns, Result* rc, u32* got) {
    Result r = eventWait(&g_epOut->CompletionEvent, timeout_ns);
    if (isTimeout(r)) return false;
    if (R_FAILED(r)) { *rc = r; return true; }
    r = report(g_epOut, urb, got);
    if (isNotFound(r)) return false;
    *rc = r;
    return true;
}

Result usbMtpRead(void* buf, u32 size, u32* got) {
    u32 urb;
    Result rc = usbMtpReadPost(buf, size, &urb);
    if (R_SUCCEEDED(rc)) rc = usbMtpReadWait(urb, got);
    return rc;
}

void usbMtpReadCancel(void) { if (g_epOut) cancelEp(g_epOut); }

void usbMtpReadZlp(u64 timeoutNs) {
    u32 urb, got = 0;
    if (R_FAILED(usbMtpReadPost(g_zlpBuf, usbMtpPacketSize(), &urb))) return;
    if (R_FAILED(waitEp(g_epOut, urb, &got, timeoutNs)) )
        logPrintf("usb: no zero-length packet from host\n");
    else if (got)
        logPrintf("usb: expected a zero-length packet, got %u bytes\n", got);
}

Result usbMtpWritePost(void* buf, u32 size, u32* urb) { return post(g_epIn, buf, size, urb); }
Result usbMtpWriteWait(u32 urb, u32* got) { return waitEp(g_epIn, urb, got, XFER_TIMEOUT_NS); }

Result usbMtpWrite(void* buf, u32 size) {
    u32 urb, got = 0;
    Result rc = usbMtpWritePost(buf, size, &urb);
    if (R_SUCCEEDED(rc)) rc = usbMtpWriteWait(urb, &got);
    if (R_SUCCEEDED(rc) && got != size) rc = MAKERESULT(Module_Libnx, LibnxError_IoError);
    return rc;
}

Result usbMtpWriteZlp(void) {
    return usbMtpWrite(g_zlpBuf, 0);
}

Result usbMtpWriteLast(void* buf, u32 size, bool needZlp) {
    if (!needZlp) return usbMtpWrite(buf, size);
    if (g_zltWorks && size > 0) {
        // Let the controller append the zero-length packet to this transfer.
        Result rc = usbDsEndpoint_SetZlt(g_epIn, true);
        if (R_SUCCEEDED(rc)) {
            rc = usbMtpWrite(buf, size);
            Result rc2 = usbDsEndpoint_SetZlt(g_epIn, false);
            return R_FAILED(rc) ? rc : rc2;
        }
        g_zltWorks = false;
    }
    Result rc = size ? usbMtpWrite(buf, size) : 0;
    if (R_SUCCEEDED(rc)) rc = usbMtpWriteZlp();
    return rc;
}
