#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>

#include <ogcsys.h>
#include <gccore.h>
#include <unistd.h>

#include <asndlib.h>
#include <ogc/lwp_threads.h>
#include <ogc/lwp_watchdog.h>

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <malloc.h>

#include "crc32.h"

#include "ipl.h"
#include "patches_elf.h"
#include "elf.h"

#include "boot/sidestep.h"
#include "sd.h"

#include "print.h"
#include "helpers.h"
#include "halt.h"

#include "state.h"
#include "settings.h"

#include "config.h"
#include "gcm.h"
#include "bnr.h"

#include "flippy_sync.h"
#include "sram.h"

#include "emu/tweaks.h"

#define DEFAULT_FIFO_SIZE (256 * 1024)

#define STUB_ADDR 0x80001800

#define BS2_BASE_ADDR 0x81300000
static void (*bs2entry)(void) = (void(*)(void))BS2_BASE_ADDR;

static char stringBuffer[255];
ATTRIBUTE_ALIGN(32) u8 current_dol_buf[750 * 1024];
u32 current_dol_len;

extern const void _start;
extern const void _edata;
extern const void _end;

void *xfb;
GXRModeObj *rmode;

// KunaiGC: the chip's own loader leaves the console in 480p with a picture on, and the TV
// has locked onto it by the time cubiboot starts. A TV / HDMI adapter loses the signal not
// only when the mode changes but also when the console blanks (no active lines at all, so
// GCVideo sends no picture), so the loader keeps that exact mode with a black picture on,
// and hands it to the IPL as it is. (Handing the IPL 480p this way works -- tested on a
// PAL 1.0 console with a KunaiGC.)
bool loader_keeps_running_video = false;
GXRModeObj *loader_handoff_mode;   // the interlaced mode the IPL is handed (ipl.c may change it)

static GXRModeObj *progressive_mode_for(u32 tvmode) {
    switch (tvmode) {
        case VI_NTSC:     return &TVNtsc480Prog;
        case VI_EURGB60:  return &TVEurgb60Hz480Prog;
        case VI_MPAL:     return &TVMpal480Prog;
        default:          return NULL; // PAL 576p: not something a chip's loader leaves
    }
}

// Same steps as the loader's own setup below, in the handoff mode.
static void loader_switch_to_handoff_mode(void) {
    rmode = loader_handoff_mode;
    VIDEO_Configure(rmode);
    VIDEO_SetNextFramebuffer(xfb);
    VIDEO_ClearFrameBuffer(rmode, xfb, COLOR_BLACK);
    VIDEO_SetBlack(TRUE);
    VIDEO_Flush();
    VIDEO_WaitVSync();
    VIDEO_WaitVSync();
    // make sure the switch has reached the hardware before the IPL takes over
    for (int i = 0; i < 10 && VIDEO_GetScanMode() != (rmode->viTVMode & 0x03); i++)
        VIDEO_WaitVSync();
    if ((rmode->viTVMode & 0x03) == VI_INTERLACE) {
        while (VIDEO_GetNextField())
            VIDEO_WaitVSync();
    }
}

// diag_stage 52-56: start the console's audio as soon as the settings are read, so a TV
// that keeps its speakers muted on a cold start (until it hears real sound, then takes a
// few seconds to unmute) has unmuted before the intro. 52 plays silence, 53 extremely faint
// noise (one step either side of zero), 54 / 55 / 56 a short soft blip (20 ms of 1 kHz)
// every quarter of a second at -20 / -40 / -60 dB. Stopped again just before the IPL
// starts (the IPL then starts its own sound system).
static u16 early_audio_buf[16000] ATTRIBUTE_ALIGN(32); // 250 ms of 32 kHz stereo, 16-bit
static bool early_audio_on = false;

static void early_audio_requeue(void) {
    AUDIO_InitDMA(MEM_VIRTUAL_TO_PHYSICAL(early_audio_buf), sizeof(early_audio_buf));
}

// amplitude 0: noise (or silence if !noise); otherwise blips at that peak level
static void early_audio_start(bool noise, s32 amplitude) {
    const u32 frames = sizeof(early_audio_buf) / 4;
    const u32 blip = 640, ramp = 64; // 20 ms, faded in and out over 2 ms
    const float c = 0.98078528f;      // cos(2 pi * 1000 / 32000)
    float y1 = 0.0f, y0 = 0.19509032f; // sin(0), sin(w)
    u32 seed = 0x2545f491;
    for (u32 i = 0; i < frames; i++) {
        s32 v = 0;
        if (amplitude) {
            if (i < blip) {
                float env = 1.0f;
                if (i < ramp) env = (float)i / ramp;
                else if (i >= blip - ramp) env = (float)(blip - i) / ramp;
                v = (s32)(y1 * amplitude * env);
                float y2 = 2.0f * c * y0 - y1;
                y1 = y0;
                y0 = y2;
            }
        } else if (noise) {
            seed = seed * 1664525 + 1013904223;
            v = (seed >> 31) ? 1 : -1;
        }
        early_audio_buf[i * 2] = (u16)(s16)v;
        early_audio_buf[i * 2 + 1] = (u16)(s16)v;
    }
    DCFlushRange(early_audio_buf, sizeof(early_audio_buf));
    AUDIO_Init(NULL);
    AUDIO_SetDSPSampleRate(AI_SAMPLERATE_32KHZ); // what the IPL's sound system uses
    AUDIO_RegisterDMACallback(early_audio_requeue);
    early_audio_requeue();
    AUDIO_StartDMA();
    early_audio_on = true;
}

// diag_stage 57 / 58: the same -20 dB blips, but kept playing into the IPL instead of being
// stopped at the handover: the buffer goes in the top of MRAM, above the loader's
// framebuffer (the IPL keeps below 0x81600000), and the audio DMA, which libOGC's shutdown
// stops, is started again just before the IPL runs. The DMA repeats the last buffer it was
// given by itself, so the blips carry on until the IPL stops them or its sound system takes
// the DMA over.
static u16 *early_audio_carry_buf = NULL;

static void early_audio_start_carried(void) {
    u32 start = ((u32)MEM_K1_TO_K0(xfb) + VIDEO_GetFrameBufferSize(rmode) + 31) & ~31;
    if (start + sizeof(early_audio_buf) > 0x81700000) {
        early_audio_start(false, 3277); // no room: an ordinary early start instead
        return;
    }
    early_audio_start(false, 3277);
    AUDIO_StopDMA();
    AUDIO_RegisterDMACallback(NULL);
    memcpy((void*)start, early_audio_buf, sizeof(early_audio_buf));
    DCFlushRange((void*)start, sizeof(early_audio_buf));
    early_audio_carry_buf = (u16*)start;
    AUDIO_InitDMA(MEM_VIRTUAL_TO_PHYSICAL(start), sizeof(early_audio_buf));
    AUDIO_StartDMA();
    early_audio_on = false; // not stopped at the handover
}

static u32 early_audio_carry_len = sizeof(early_audio_buf);

static void early_audio_rearm_carried(void) {
    if (early_audio_carry_buf == NULL) return;
    AUDIO_InitDMA(MEM_VIRTUAL_TO_PHYSICAL(early_audio_carry_buf), early_audio_carry_len);
    AUDIO_StartDMA();
}

// diag_stage 59: as 57, but one long buffer (up to 0.8 s, all the room there is under
// 0x81700000) with a blip every 200 ms. The IPL's sound system queues its own buffer when it
// starts, but the one playing runs to its end first -- so the blips carry on through the
// IPL's start-up, close to the menu setup, where the patches take over with the IPL's own
// sounds (see diag_stage 59 in the patches' main.c).
static void early_audio_start_continuous(void) {
    u32 start = ((u32)MEM_K1_TO_K0(xfb) + VIDEO_GetFrameBufferSize(rmode) + 31) & ~31;
    u32 room = 0x81700000 > start ? (0x81700000 - start) & ~31 : 0;
    const u32 period = 6400 * 4; // 200 ms of 32 kHz stereo, 16-bit
    u32 len = room < 4 * period ? room - room % period : 4 * period;
    if (len < period) {
        early_audio_start_carried(); // no room: the 250 ms buffer instead
        return;
    }
    early_audio_start(false, 3277); // the blip, in early_audio_buf's first 20 ms
    AUDIO_StopDMA();
    AUDIO_RegisterDMACallback(NULL);
    u16 *buf = (u16*)start;
    memset(buf, 0, len);
    for (u32 off = 0; off < len; off += period) {
        memcpy((u8*)buf + off, early_audio_buf, 640 * 4);
    }
    DCFlushRange(buf, len);
    early_audio_carry_buf = buf;
    early_audio_carry_len = len;
    AUDIO_InitDMA(MEM_VIRTUAL_TO_PHYSICAL(buf), len);
    AUDIO_StartDMA();
    early_audio_on = false; // not stopped at the handover
}

static void early_audio_stop(void) {
    if (!early_audio_on) return;
    AUDIO_StopDMA();
    AUDIO_RegisterDMACallback(NULL);
    early_audio_on = false;
}

// this will be used during system init
void *__attribute__((used)) __myArena1Hi = (void*)BS2_BASE_ADDR;

int main(int argc, char **argv) {
    u64 startts, endts;

    startts = ticks_to_millisecs(gettime());


    Elf32_Ehdr* ehdr;
    Elf32_Shdr* shdr;
    unsigned char* image;

    void *addr = (void*)patches_elf;
    ehdr = (Elf32_Ehdr *)addr;

    // get section string table
    Elf32_Shdr* shstr = &((Elf32_Shdr *)(addr + ehdr->e_shoff))[ehdr->e_shstrndx];
    char* stringdata = (char*)(addr + shstr->sh_offset);

    // get symbol string table
    Elf32_Shdr* symshdr = SHN_UNDEF;
    char* symstringdata = SHN_UNDEF;
    for (int i = 0; i < ehdr->e_shnum; ++i) {
        shdr = (Elf32_Shdr *)(addr + ehdr->e_shoff + (i * sizeof(Elf32_Shdr)));
        if (shdr->sh_type == SHT_SYMTAB) {
            symshdr = shdr;
        }
        if (shdr->sh_type == SHT_STRTAB && strcmp(stringdata + shdr->sh_name, ".strtab") == 0) {
            symstringdata = (char*)(addr + shdr->sh_offset);
        }
    }

    // get symbols
    Elf32_Sym* syment = (Elf32_Sym*) (addr + symshdr->sh_offset);

#ifdef VIDEO_ENABLE
    // Is the video already running? A PicoBoot-style chip starts the loader with it off; a
    // KunaiGC's own loader has already switched it on, in 480p.
    bool video_was_running = (*(vu16*)0xCC002002) & 1;
	VIDEO_Init();
    // rmode = VIDEO_GetPreferredMode(NULL);
    // rmode = &TVNtsc480IntDf;
    u32 tvmode = VIDEO_GetCurrentTvMode();
    switch (tvmode) {
        case VI_NTSC:
            rmode = &TVNtsc480IntDf;
            break;
        case VI_PAL:
            rmode = &TVPal528IntDf; // libogc uses TVPal576IntDfScale
            break;
        case VI_MPAL:
            rmode = &TVMpal480IntDf;
            break;
        case VI_EURGB60:
            rmode = &TVEurgb60Hz480IntDf;
            break;
    }
    loader_handoff_mode = rmode;
    if (video_was_running && VIDEO_GetScanMode() == VI_PROGRESSIVE) {
        GXRModeObj *running_mode = progressive_mode_for(tvmode);
        if (running_mode != NULL) {
            rmode = running_mode;
            loader_keeps_running_video = true;
        }
    }
    xfb = MEM_K0_TO_K1(ROUND_UP_1K(get_symbol_value(symshdr, syment, symstringdata, "_patches_end"))); // above patches, below stack
#ifdef CONSOLE_ENABLE
	console_init(xfb,20,20,rmode->fbWidth,rmode->xfbHeight,rmode->fbWidth*VI_DISPLAY_PIX_SZ);
#endif
	VIDEO_Configure(rmode);
	VIDEO_SetNextFramebuffer(xfb);
    VIDEO_ClearFrameBuffer(rmode, xfb, COLOR_BLACK);
	// The loader shows nothing: a blanked screen, or, when it keeps a KunaiGC's 480p (see
	// loader_keeps_running_video), a black picture, so the TV keeps the signal it already
	// has. Error and crash screens switch the picture on themselves (see halt.c).
	VIDEO_SetBlack(!loader_keeps_running_video);
	VIDEO_Flush();
	VIDEO_WaitVSync();
    if ((rmode->viTVMode & 0x03) != VI_INTERLACE) {
        VIDEO_WaitVSync();
    }
    else {
        while (VIDEO_GetNextField())
            VIDEO_WaitVSync();
    }

#endif

#ifdef DOLPHIN_PRINT_ENABLE
    InitializeUART();
#endif

#ifdef GECKO_PRINT_ENABLE
    // enable printf
    CON_EnableGecko(EXI_CHANNEL_1, FALSE);
#endif

#ifdef VIDEO_ENABLE
    iprintf("XFB = %08x [max=%x]\n", (u32)xfb, VIDEO_GetFrameBufferSize(rmode));
    // free(backing_framebuffer); // free the backing framebuffer, we don't need it anymore
#endif

    ipl_metadata_t *metadata = (void*)0x81500000 - sizeof(ipl_metadata_t);
    iprintf("EARLY Metadata:\n");
    iprintf("\tMagic: %x\n", metadata->magic);
    iprintf("\tRevision: %x\n", metadata->revision);
    iprintf("\tBlob checksum: %x\n", metadata->blob_checksum);
    iprintf("\tCode size: %x\n", metadata->code_size);
    iprintf("\tCode checksum: %x\n", metadata->code_checksum);

    // setup passthrough arg
    u32 force_passthrough = 0;
    if (argc > 1 && strcmp(argv[1], "passthrough") == 0) {
        force_passthrough = 1;
    }

    if (*(u32*)STUB_ADDR == 0x50415353) {
        force_passthrough = 1;
    }

    iprintf("force_passthrough = %d\n", force_passthrough);

    // setup settings
    iprintf("Loading settings\n");
    load_settings();
    switch (settings.diag_stage) {
        case 52: early_audio_start(false, 0); break;
        case 53: early_audio_start(true, 0); break;
        case 54: early_audio_start(false, 3277); break; // -20 dB
        case 55: early_audio_start(false, 328); break;  // -40 dB
        case 56: early_audio_start(false, 33); break;   // -60 dB
        case 57:
        case 58: early_audio_start_carried(); break;
        case 59: early_audio_start_continuous(); break;
    }

    // config.ini is read off whichever device actually carries it. Now that we know
    // what the user asked for, settle which volume the rest of the boot -- IPL dump
    // included -- and the menu will read from.
    emu_apply_device_order(settings.device_order);

    // fix sram
    set_sram_swiss(true);
    create_swiss_config();

//// fun stuff

    // load ipl
    bool is_running_dolphin = is_dolphin();
    load_ipl(is_running_dolphin);

    // disable progressive on unsupported IPLs
    if (current_bios->version == IPL_NTSC_10) {
        settings.progressive_enabled = FALSE;
    }

//// elf world pt2

    // setup local vars
    char *patch_prefix = ".patch.";
    uint32_t patch_prefix_len = strlen(patch_prefix);
    char patch_region_suffix[128];
    sprintf(patch_region_suffix, "%s_func", current_bios->patch_suffix);

    char *reloc_prefix = ".reloc";
    u32 reloc_start = 0;
    u32 reloc_end = 0;
    char *reloc_region = current_bios->reloc_prefix;

    // Patch each appropriate section
    for (int i = 0; i < ehdr->e_shnum; ++i) {
        shdr = (Elf32_Shdr *)(addr + ehdr->e_shoff + (i * sizeof(Elf32_Shdr)));

        const char *sh_name = stringdata + shdr->sh_name;
        if ((!(shdr->sh_flags & SHF_ALLOC) && strncmp(patch_prefix, sh_name, patch_prefix_len) != 0) || shdr->sh_addr == 0 || shdr->sh_size == 0) {
            iprintf("Skipping ALLOC %s!!\n", stringdata + shdr->sh_name);
            continue;
        }

        shdr->sh_addr &= 0x3FFFFFFF;
        shdr->sh_addr |= 0x80000000;
        // shdr->sh_size &= 0xfffffffc;

        if (shdr->sh_type == SHT_NOBITS && strncmp(patch_prefix, stringdata + shdr->sh_name, patch_prefix_len) != 0) {
            iprintf("Skipping NOBITS %s @ %08x!!\n", stringdata + shdr->sh_name, shdr->sh_addr);
            // TODO: this area may overlap heap (like with .data_lowmem)
            // if (shdr->sh_addr > (u32)&_end) memset((void*)shdr->sh_addr, 0, shdr->sh_size);
        } else {
            // check if this is a patch section
            uint32_t sh_size = 0;
            if (strncmp(patch_prefix, sh_name, patch_prefix_len) == 0) {
                // check if this patch is for the current IPL
                if (!ensdwith(sh_name, patch_region_suffix)) {
                    // iprintf("SKIP PATCH %s != %s\n", sh_name, patch_region_suffix);
                    continue;
                }

                // create symbol name for section size
                uint32_t sh_name_len = strlen(sh_name);
 
                strcpy(stringBuffer, sh_name);
                stringBuffer[sh_name_len - 5] = '\x00';
                strcat(&stringBuffer[0], "_size");
                char* current_symname = stringBuffer + patch_prefix_len;

                // find symbol by name
                for (int i = 0; i < (symshdr->sh_size / sizeof(Elf32_Sym)); ++i) {
                    if (syment[i].st_name == SHN_UNDEF) {
                        continue;
                    }

                    char *symname = symstringdata + syment[i].st_name;
                    if (strcmp(symname, current_symname) == 0) {
                        sh_size = syment[i].st_value;
                    }
                }
            } else if (strcmp(reloc_prefix, sh_name) == 0) {
                reloc_start = shdr->sh_addr;
                reloc_end = shdr->sh_addr + shdr->sh_size;
            }

            // set section size from header if it is not provided as a symbol
            if (sh_size == 0) sh_size = shdr->sh_size;

            image = (unsigned char*)addr + shdr->sh_offset;
#ifdef PRINT_PATCHES
            iprintf("patching ptr=%x size=%04x orig=%08x val=%08x [%s]\n", shdr->sh_addr, sh_size, *(u32*)shdr->sh_addr, *(u32*)image, sh_name);
#endif
            memcpy((void*)shdr->sh_addr, (const void*)image, sh_size);
        }
    }

    bool failed_patching = false;

    // Copy symbol relocations by region
    iprintf(".reloc section [0x%08x - 0x%08x]\n", reloc_start, reloc_end);
    for (int i = 0; i < (symshdr->sh_size / sizeof(Elf32_Sym)); ++i) {
        if (syment[i].st_name == SHN_UNDEF) {
            continue;
        }

        char *current_symname = symstringdata + syment[i].st_name;
        if (syment[i].st_value >= reloc_start && syment[i].st_value < reloc_end) {
            sprintf(stringBuffer, "%s_%s", reloc_region, current_symname);
            // iprintf("reloc: Looking for symbol named %s\n", stringBuffer);
            u32 val = get_symbol_value(symshdr, syment, symstringdata, stringBuffer);
            
            // if (strcmp(current_symname, "OSReport") == 0) {
            //     iprintf("OVERRIDE OSReport with iprintf\n");
            //     val = (u32)&iprintf;
            // }

            if (val != 0) {
#ifdef PRINT_RELOCS
                iprintf("Found reloc %s = %x, val = %08x\n", current_symname, syment[i].st_value, val);
#endif
                *(u32*)syment[i].st_value = val;
            } else {
                iprintf("ERROR broken reloc %s = %x\n", current_symname, syment[i].st_value);
                failed_patching = true;
            }
        }
    }

    if (failed_patching) {
        prog_halt("Failed BIOS Patching relocation\n");
    }

    // Copy settings into place
    set_patch_value(symshdr, syment, symstringdata, "start_passthrough_game", force_passthrough);
    set_patch_value(symshdr, syment, symstringdata, "cube_color", settings.cube_color);
    set_patch_value(symshdr, syment, symstringdata, "force_progressive", settings.progressive_enabled);
    set_patch_value(symshdr, syment, symstringdata, "force_widescreen", settings.force_widescreen);

    set_patch_value(symshdr, syment, symstringdata, "theme_color", settings.theme_color);
    set_patch_value(symshdr, syment, symstringdata, "menu_cube_color", settings.menu_cube_color);
    set_patch_value(symshdr, syment, symstringdata, "menu_box_color", settings.menu_box_color);
    set_patch_value(symshdr, syment, symstringdata, "menu_start_color", settings.menu_start_color);

    set_patch_value(symshdr, syment, symstringdata, "swiss_on_dvd_boot", settings.swiss_on_dvd_boot);

    set_patch_value(symshdr, syment, symstringdata, "disable_mcp_select", settings.disable_mcp_select);
    set_patch_value(symshdr, syment, symstringdata, "remember_last_game", settings.remember_last_game);
    set_patch_value(symshdr, syment, symstringdata, "show_watermark", settings.show_watermark);

    set_patch_value(symshdr, syment, symstringdata, "preboot_delay_ms", settings.preboot_delay_ms);
    set_patch_value(symshdr, syment, symstringdata, "postboot_delay_ms", settings.postboot_delay_ms);
    set_patch_value(symshdr, syment, symstringdata, "preboot_sound_ticks", settings.preboot_sound_ticks);
    set_patch_value(symshdr, syment, symstringdata, "preboot_sound_effect", settings.preboot_sound_effect);
    set_patch_value(symshdr, syment, symstringdata, "diag_stage", settings.diag_stage);
    // KunaiGC: keep the picture on through the IPL's own video setup too (see
    // keep_picture_on in the patches' main.c). Giving the IPL the KunaiGC's 480 lines
    // (ipl_480_lines) hangs it, so that is only there for diag_stage 11. diag_stage 7
    // leaves both out.
    u32 diag = settings.diag_stage;
    set_patch_value(symshdr, syment, symstringdata, "keep_picture_on", loader_keeps_running_video && diag != 7 && diag != 11);
    set_patch_value(symshdr, syment, symstringdata, "ipl_480_lines", loader_keeps_running_video && (diag == 11 || (diag >= 50 && diag <= 59)));

    set_patch_value(symshdr, syment, symstringdata, "text_scroll_enabled", settings.text_scroll_enabled);
    set_patch_value(symshdr, syment, symstringdata, "text_scroll_delay_s", settings.text_scroll_delay_s);
    set_patch_value(symshdr, syment, symstringdata, "title_scroll_step_frames", settings.big_titles_scroll_speed);

    set_patch_value(symshdr, syment, symstringdata, "menu_grid_type", settings.menu_grid_type);

    // Copy custom boot logo path into the patch (raw RGBA8 352x40, see games.c)
    void *cube_logo_ptr = (void*)get_symbol_value(symshdr, syment, symstringdata, "cube_logo_path");
    if (cube_logo_ptr != NULL && settings.cube_logo != NULL) {
        iprintf("Copying cube_logo_path: %p\n", cube_logo_ptr);
        strcpy(cube_logo_ptr, settings.cube_logo);
    }

    // Copy default folder string into the patch
    void *default_folder_ptr = (void*)get_symbol_value(symshdr, syment, symstringdata, "default_folder");
    if (default_folder_ptr != NULL && settings.default_folder != NULL) {
        iprintf("Copying default_folder: %p\n", default_folder_ptr);
        strcpy(default_folder_ptr, settings.default_folder);
    }

    // Copy other variables
    set_patch_value(symshdr, syment, symstringdata, "is_running_dolphin", is_running_dolphin);

    extern int emu_sd_device;
    set_patch_value(symshdr, syment, symstringdata, "emu_sd_device", emu_sd_device);

    // unmount_current_device();

#ifdef VIDEO_ENABLE
    // Diagnostics (diag_stage in config.ini, 0 = off): find out how far the IPL gets when
    // it is handed the 480p the loader is keeping.
    //   1     stop here, before the IPL starts, with the screen red (checks that the
    //         colour screens show up at all)
    //   2-6   the IPL stops at a later point with that point's colour (see diag_stage in
    //         the patches' main.c)
    //   7     neither keep the picture on inside the IPL nor give it 480 lines
    //   11    give the IPL 480 lines (hangs it), and don't keep the picture on
    //   22-30 freeze the IPL at a given point without touching video or sound (see the
    //         patches' main.c)
    //   31-35 freeze it / report on what it does between get_tvmode and pre_thread_init
    //   36    report what VIInit changes, shown during the preboot hold
    //   37    leave out putting VIInit's vertical settings straight back, to compare
    //   37    also lets the IPL reset the VI even when it's already in the right mode
    //   38    freeze straight after putting them back
    //   39    report on the guard around the IPL's VI reset, during the preboot hold
    //   40    show the IPL's code around that call as hex, during the preboot hold
    //   41    log what the IPL changes in the VI as it starts up, as hex during the hold
    //   45-47 split the preboot hold's takeover of the picture (see the patches' main.c)
    //   48    report, as hex, what the picture-keeping did and the VI at a few points
    //   49    leave the picture alone in the preboot hold (the IPL switches it on itself)
    //   50    as 49, with the IPL drawing the KunaiGC's full 480 lines (ipl_480_lines)
    //   51    the normal preboot hold, with the IPL drawing 480 lines
    //   52    as 50, with the loader starting the console's audio early (silence)
    //   53    as 50, with the loader starting the console's audio early (faint noise)
    //   54-56 as 50, with the loader playing a soft blip every 250 ms at -20 / -40 / -60 dB
    //   57    as 54, with the blips carrying on into the IPL (not stopped at the handover)
    //   58    as 57 with the normal hold, reporting the audio hardware through the IPL's start
    //   59    sound all the way from the loader to the intro: blips every 200 ms carried into
    //         the IPL, then the IPL's own tick before its menu setup, then the hold's ticks
    //   8     switch to the interlaced mode before the IPL starts, as the keep480p build
    //         did, to compare
    if (settings.diag_stage == 1) {
        VIDEO_SetNextFramebuffer(xfb);
        VIDEO_ClearFrameBuffer(rmode, xfb, COLOR_RED);
        VIDEO_SetBlack(FALSE);
        VIDEO_Flush();
        for (;;) VIDEO_WaitVSync();
    }
    if (loader_keeps_running_video && settings.diag_stage == 8) {
        loader_switch_to_handoff_mode();
    }
    VIDEO_WaitVSync();
#endif

    iprintf("Patches applied\n");

    /*** Shutdown libOGC ***/
    GX_AbortFrame();
    early_audio_stop();
    ASND_End();
    u32 bi2Addr = *(volatile u32*)0x800000F4;
    u32 osctxphys = *(volatile u32*)0x800000C0;
    u32 osctxvirt = *(volatile u32*)0x800000D4;
    SYS_ResetSystem(SYS_SHUTDOWN, 0, 0);
    *(volatile u32*)0x800000F4 = bi2Addr;
    *(volatile u32*)0x800000C0 = osctxphys;
    *(volatile u32*)0x800000D4 = osctxvirt;
    early_audio_rearm_carried(); // diag_stage 57 / 58

    /*** Shutdown all threads and exit to this method ***/
    iprintf("IPL BOOTING\n");

    iprintf("DONE\n");

    endts = ticks_to_millisecs(gettime());

    u64 runtime = endts - startts;
    iprintf("Runtime = %llu\n", runtime);

    __lwp_thread_stopmultitasking(bs2entry);

    __builtin_unreachable();
}
