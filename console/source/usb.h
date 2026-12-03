// SPDX-License-Identifier: MIT
// USB transport for MTP on usb:ds: one interface (class 6/1/1, "MTP") with
// a bulk IN, a bulk OUT and an interrupt IN endpoint.
#pragma once
#include <switch.h>

#define MTP_USB_VID 0x057E
#define MTP_USB_PID 0x201D

Result usbMtpInit(void);
void   usbMtpExit(void);
bool   usbMtpConfigured(void);
/// Raw UsbState (0 detached ... 5 configured, 6 suspended), or -1.
int    usbMtpState(void);
/// Max packet size of the bulk endpoints for the current link speed.
u32    usbMtpPacketSize(void);
const char* usbMtpSpeedName(void);

/// Called every 250 ms while a transfer waits for the host; returning true
/// cancels the transfer.
void   usbMtpSetWaitHook(bool (*hook)(void));

/// Bulk OUT (host -> console). `buf` must be 0x1000-aligned.
Result usbMtpReadPost(void* buf, u32 size, u32* urb);
/// Non-blocking check: true when the posted read finished (then *rc/*got are set).
bool   usbMtpReadPoll(u32 urb, u64 timeout_ns, Result* rc, u32* got);
Result usbMtpReadWait(u32 urb, u32* got);
Result usbMtpRead(void* buf, u32 size, u32* got);
void   usbMtpReadCancel(void);
/// Consume the zero-length packet a host sends after a data phase whose
/// length is a multiple of the packet size (gives up after `timeoutNs`).
void   usbMtpReadZlp(u64 timeoutNs);

/// Bulk IN (console -> host). `buf` must be 0x1000-aligned.
Result usbMtpWritePost(void* buf, u32 size, u32* urb);
Result usbMtpWriteWait(u32 urb, u32* got);
Result usbMtpWrite(void* buf, u32 size);
/// Finish a data phase whose length is a multiple of the packet size.
Result usbMtpWriteZlp(void);
/// Post `buf` as the last chunk of a data phase, sending a zero-length packet
/// after it when the phase's total length is a multiple of the packet size.
Result usbMtpWriteLast(void* buf, u32 size, bool needZlp);
