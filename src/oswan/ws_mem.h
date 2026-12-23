#ifndef WS_MEM_H_
#define WS_MEM_H_

#include <stdint.h>

#define WS_IRAM_SIZE 0x10000u

/* IRAM (64 KiB guest WRAM/VRAM) lives in DTCM for zero-wait PPU/CPU access.
 * IO stays a small BSS array in RAM_EMU — making it a pointer hurt WriteIO. */
extern uint8_t *IRAM;

void ws_mem_init(void);

#endif
