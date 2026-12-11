// SPDX-License-Identifier: MIT
// MTP responder: parses commands from the host and answers them.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define MTP_CHUNK (1u << 20)   // largest dataset (object info, handle lists, ...)
#define MTP_XFER  (8u << 20)   // USB transfer size for file data (1 MiB: ~76 MiB/s up, 8 MiB: ~103)

bool mtpInit(void);
void mtpExit(void);
/// Forget the session after the host went away.
void mtpReset(void);
/// Show the games' saves (saves.h, scanned by the caller) instead of the SD
/// card, or back. Forgets every handle: restart USB so the client re-reads.
void mtpSetSavesMode(bool on);
/// Buffer for the next command container (page-aligned, 0x1000 bytes).
uint8_t* mtpCommandBuffer(void);
/// Handle one container received on bulk OUT. Returns false on a transport
/// error, after which USB should be reset.
bool mtpHandle(const uint8_t* data, uint32_t len);
