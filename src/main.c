/*
 * WonderSwan / WonderSwan Color (oswan) — standalone Retro-Go SD dynamic core.
 *
 * Entry (run_dynamic_core):
 *   void app_main(uint8_t load_state, uint8_t start_paused, int8_t save_slot)
 *
 * Hot CPU / PPU / APU .text lives in ITCM (oswan_core.ld).
 * IRAM + IO use DTCM (ws_mem.c); MemDummy and cart SRAM stay in RAM_EMU.
 */

#include <odroid_system.h>

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "gw_lcd.h"
#include "gw_buttons.h"
#include "rom_manager.h"
#include "common.h"
#include "gw_malloc.h"
#include "rg_storage.h"
#include "odroid_overlay.h"
#include "appid.h"
#include "bilinear.h"
#include "odroid_settings.h"
#include "main.h"

#ifndef HOST_BUILD
#include "gw_core_bridge.h"
#else
#include "host_compat.h"
#endif

#include "ws_mem.h"

/* oswan entry points — forward-declared to avoid pulling WS.h into the front-end. */
void WsInit(void);
void WsReset(void);
uint32_t WsRun(void);
extern uint16_t FrameBuffer[240 * 144];
int ws_create_from_flash(const uint8_t *data, uint32_t size);

#define WS_SND_RNGSIZE (8 * 512)
extern int16_t sndbuffer[2][WS_SND_RNGSIZE];
extern int32_t rBuf, wBuf;
extern int ws_render_enabled;

extern uint32_t WsSaveStateToFile(FILE *fp);
extern uint32_t WsLoadStateFromFile(FILE *fp);

char gameName[512];

void graphics_paint(void) { }

void Sound_APU_Start(void) { }
void Sound_APU_End(void)   { }
void Sound_APUClose(void)  { }
void Pause_Sound(void)     { }

#define WIDTH       320
#define WS_WIDTH    (224)
#define WS_HEIGHT   (144)
#define WS_STRIDE   (240)
#define WS_XOFF     (8)
#define WS_FPS      (75)

#define WS_SAMPLE_RATE         (44100)
#define WS_AUDIO_BUFFER_LENGTH (WS_SAMPLE_RATE / WS_FPS)

static odroid_video_frame_t video_frame = {WS_WIDTH, WS_HEIGHT, WS_STRIDE * 2, 2, 0xFF, -1, NULL, NULL, 0, {}};

uint32_t WsInputGetState(void)
{
    odroid_gamepad_state_t joystick;
    odroid_input_read_gamepad(&joystick);
    uint32_t s = 0;
    if (joystick.values[ODROID_INPUT_UP])     s |= 0x0010;
    if (joystick.values[ODROID_INPUT_RIGHT])  s |= 0x0020;
    if (joystick.values[ODROID_INPUT_DOWN])   s |= 0x0040;
    if (joystick.values[ODROID_INPUT_LEFT])   s |= 0x0080;
    if (joystick.values[ODROID_INPUT_A])      s |= 0x0400;
    if (joystick.values[ODROID_INPUT_B])      s |= 0x0800;
    if (joystick.values[ODROID_INPUT_START] ||
        joystick.values[ODROID_INPUT_X])      s |= 0x0200;
    if (joystick.values[ODROID_INPUT_SELECT] ||
        joystick.values[ODROID_INPUT_Y])      s |= 0x0100;
    return s;
}

static void blit_emulator(void);

static bool SaveState(const char *savePathName)
{
    FILE *file = fopen(savePathName, "wb");
    if (file == NULL)
        return false;
    uint32_t err = WsSaveStateToFile(file);
    fclose(file);
    return err == 0;
}

static bool LoadState(const char *savePathName)
{
    FILE *file = fopen(savePathName, "rb");
    if (file == NULL)
        return false;
    uint32_t err = WsLoadStateFromFile(file);
    fclose(file);
    if (err == 0)
        lcd_clear_active_buffer();
    return err == 0;
}

static void *Screenshot(void)
{
    lcd_wait_for_vblank();
    lcd_clear_active_buffer();
    blit_emulator();
    return lcd_get_active_buffer();
}

void ws_pcm_submit(void)
{
    int16_t *dst = audio_get_active_buffer();
    uint16_t dst_len = audio_get_buffer_length();
    if (common_emu_sound_loop_is_muted()) {
        return;
    }
    int32_t factor = common_emu_sound_get_volume();
    int32_t avail = wBuf - rBuf;
    if (avail < 0) avail += WS_SND_RNGSIZE;
    if (avail < 1) {
        for (int i = 0; i < dst_len; i++) dst[i] = 0;
        return;
    }
    uint32_t step = ((uint32_t)avail << 16) / dst_len;
    if (step == 0) step = 1;
    uint32_t pos = 0;
    for (int i = 0; i < dst_len; i++) {
        uint32_t whole = pos >> 16;
        uint32_t frac  = pos & 0xFFFF;
        int32_t i0 = rBuf + (int32_t)whole;
        if (i0 >= WS_SND_RNGSIZE) i0 -= WS_SND_RNGSIZE;
        int32_t i1 = i0 + 1;
        if (i1 >= WS_SND_RNGSIZE) i1 -= WS_SND_RNGSIZE;
        int32_t s0 = (sndbuffer[0][i0] + sndbuffer[1][i0]) >> 1;
        int32_t s1 = (sndbuffer[0][i1] + sndbuffer[1][i1]) >> 1;
        int32_t s  = s0 + (((s1 - s0) * (int32_t)frac) >> 16);
        dst[i] = (int16_t)((s * factor) >> 8);
        pos += step;
    }
    rBuf += avail;
    if (rBuf >= WS_SND_RNGSIZE) rBuf -= WS_SND_RNGSIZE;
}

#ifndef HOST_BUILD
__attribute__((optimize("unroll-loops")))
#endif
static inline void screen_blit_nn(int32_t dest_width, int32_t dest_height)
{
    int w1 = WS_WIDTH;
    int h1 = WS_HEIGHT;
    int w2 = dest_width;
    int h2 = dest_height;

    int x_ratio = (int)((w1 << 16) / w2) + 1;
    int y_ratio = (int)((h1 << 16) / h2) + 1;
    int hpad = (320 - dest_width) / 2;
    int wpad = (240 - dest_height) / 2;

    uint16_t *dest = lcd_get_active_buffer();

    for (int i = 0; i < h2; i++) {
        int y2 = (i * y_ratio) >> 16;
        const uint16_t *src = &FrameBuffer[(y2 * WS_STRIDE) + WS_XOFF];
        uint16_t *drow = &dest[((i + wpad) * WIDTH) + hpad];
        for (int j = 0; j < w2; j++) {
            drow[j] = src[(j * x_ratio) >> 16];
        }
    }
}

/* Native 224×144 centred — no scaling math. */
static void screen_blit_native(void)
{
    int hpad = (320 - WS_WIDTH) / 2;
    int wpad = (240 - WS_HEIGHT) / 2;
    uint16_t *dest = lcd_get_active_buffer();

    for (int y = 0; y < WS_HEIGHT; y++) {
        const uint16_t *src = &FrameBuffer[(y * WS_STRIDE) + WS_XOFF];
        uint16_t *drow = &dest[((y + wpad) * WIDTH) + hpad];
        memcpy(drow, src, WS_WIDTH * sizeof(uint16_t));
    }
}

static void blit_emulator(void)
{
    lcd_sleep_while_swap_pending();

    odroid_display_scaling_t scaling = odroid_display_get_scaling_mode();

    switch (scaling) {
    case ODROID_DISPLAY_SCALING_OFF:
        lcd_clear_active_buffer();
        screen_blit_native();
        break;
    case ODROID_DISPLAY_SCALING_FIT: {
        int fit_h = (WS_HEIGHT * 320 + WS_WIDTH / 2) / WS_WIDTH;
        lcd_clear_active_buffer();
        screen_blit_nn(320, fit_h);
        break;
    }
    case ODROID_DISPLAY_SCALING_FULL:
    case ODROID_DISPLAY_SCALING_CUSTOM:
    default:
        screen_blit_nn(320, 240);
        break;
    }
}

static void blit(void)
{
    blit_emulator();
    common_ingame_overlay();
}

static size_t ws_getromdata(unsigned char **data)
{
    uint32_t size = 0;
    /* B cancels "Caching game…" and hot-boots the launcher.
     * Bridge falls back to the non-cancellable slot on old firmware. */
    const unsigned char *src = odroid_overlay_cache_file_in_flash_cancellable(
        ACTIVE_FILE->path, &size, false);
    if (src == NULL || size == 0) {
        *data = NULL;
        return 0;
    }
    *data = (unsigned char *)src;
    return size;
}

void app_main(uint8_t load_state, uint8_t start_paused, int8_t save_slot)
{
    uint32_t rom_length = 0;
    unsigned char *rom_ptr = NULL;
    odroid_gamepad_state_t joystick;
    odroid_dialog_choice_t options[] = {
        ODROID_DIALOG_CHOICE_LAST
    };

    if (start_paused) {
        common_emu_state.pause_after_frames = 2;
        odroid_audio_mute(true);
    } else {
        common_emu_state.pause_after_frames = 0;
    }
    common_emu_state.frame_time_10us = (uint16_t)(100000 / WS_FPS + 0.5f);
    lcd_set_refresh_rate(WS_FPS);

    video_frame.buffer = FrameBuffer;

    /* Honour the user's OC setting (firmware common_emu_auto_oc(0) floor). */
    SystemClock_Config(odroid_settings_cpu_oc_level_get());

    ws_mem_init();
    if (IRAM == NULL) {
        printf("ws: DTCM IRAM alloc failed\n");
        return;
    }

    odroid_system_init(APPID_CORE, WS_SAMPLE_RATE);
    odroid_system_emu_init(&LoadState, &SaveState, &Screenshot, NULL, NULL, NULL, NULL);

    if (odroid_display_get_scaling_mode() == ODROID_DISPLAY_SCALING_OFF)
        odroid_display_set_scaling_mode(ODROID_DISPLAY_SCALING_FIT);

    audio_start_playing(WS_AUDIO_BUFFER_LENGTH);

    WsInit();

    rom_length = ws_getromdata(&rom_ptr);
    if (rom_ptr == NULL || rom_length == 0) {
        printf("ws: ROM cache failed or cancelled\n");
        return;
    }
    ws_create_from_flash(rom_ptr, (uint32_t)rom_length);
    WsReset();

    if (load_state) {
        odroid_system_emu_load_state(save_slot);
    } else {
        lcd_clear_buffers();
    }

    while (1)
    {
        wdog_refresh();

        bool drawFrame = common_emu_frame_loop();

        static int ws_skipped_run = 0;
        if (drawFrame) {
            ws_skipped_run = 0;
        } else if (++ws_skipped_run >= 6) {
            drawFrame = true;
            ws_skipped_run = 0;
        }

        odroid_input_read_gamepad(&joystick);
        common_emu_input_loop(&joystick, options, &blit);
        common_emu_input_loop_handle_turbo(&joystick);

        ws_render_enabled = drawFrame;
        WsRun();

        if (drawFrame) {
            blit();
            lcd_swap();
        }

        ws_pcm_submit();

        if (odroid_system_get_app()->speedupEnabled == SPEEDUP_1x) {
            static uint32_t ws_last_dma = 0;
            if (ws_last_dma == 0) ws_last_dma = dma_counter;
            while (dma_counter == ws_last_dma)
                cpumon_sleep();
            ws_last_dma = dma_counter;
        }
    }
}
