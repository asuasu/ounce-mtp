// SPDX-License-Identifier: MIT
// Console output that is also appended to sdmc:/switch/ounce-mtp/ounce-mtp.log
// (progress lines, which start with '\r', go to the screen only). The previous
// run's log is kept as ounce-mtp.log.1.
#pragma once
#include <switch.h>

void logOpen(void);
void logClose(void);
// True when something was printed since the last call: the screen needs a redraw.
bool logTakeDirty(void);
void logPrintf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
/// Log errno and what the FS service reports for a path whose stdio operation
/// failed. Read-only: it never retries the operation.
void logFsDiag(const char* what, const char* sdPath, const char* sdPath2);
