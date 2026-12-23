#include <string.h>

#include "gw_malloc.h"
#include "ws_mem.h"

uint8_t *IRAM;

void ws_mem_init(void)
{
    static int ready;

    if (ready)
        return;
    ready = 1;

    dtc_init();
    IRAM = dtc_calloc(1, WS_IRAM_SIZE);
}
