#include <math.h>
#include <stddef.h>

#include "picolibc.h"
#include "structs.h"
#include "attr.h"
#include "util.h"
#include "os.h"

#include "usbgecko.h"
#include "state.h"
#include "time.h"

#include "reloc.h"
#include "menu.h"
#include "theme.h"

#include "dolphin_arq.h"
#include "flippy_sync.h"
#include "gc_dvd.h"
#include "games.h"
#include "prompt.h"
#include "emu/drive_probe.h"

#include "video.h"
#include "dol.h"
#include "boot.h"
#include "gameid.h"

#define CUBE_TEX_WIDTH 84
#define CUBE_TEX_HEIGHT 84

#define STATE_WAIT_LOAD  0x0f // delay after animation
#define STATE_START_GAME 0x10 // play full animation and start game
#define STATE_NO_DISC    0x12 // play full animation before menu
#define STATE_COVER_OPEN 0x13 // force direct to menu

// __attribute_data__ u32 prog_entrypoint;
// __attribute_data__ u32 prog_dst;
// __attribute_data__ u32 prog_src;
// __attribute_data__ u32 prog_len;

__attribute_data__ u32 cube_color = 0;
__attribute_data__ u32 start_passthrough_game = 0;

__attribute_data__ u8 *cube_text_tex = NULL; // set by gm_load_cube_logo (games.c)
__attribute_data__ char cube_logo_path[MAX_FILE_NAME] = {0};
__attribute_data__ char default_folder[MAX_FILE_NAME] = {0};
__attribute_data__ u32 remember_last_game = 0;
__attribute_data__ u32 force_progressive = 0;
__attribute_data__ u32 force_widescreen = 0;
// On by default: a physical disc boots through Swiss unless config.ini turns it off.
__attribute_data__ u32 swiss_on_dvd_boot = 1;

// used if we are switching to 60Hz on a PAL IPL
__attribute_data__ static int fix_pal_ntsc = 0;

// used for optional delays
__attribute_data__ u32 preboot_delay_ms = 0;
__attribute_data__ u32 postboot_delay_ms = 0;
__attribute_data__ u32 preboot_sound_ticks = 0;     // play a console UI sound N times during the hold, 0 = off
__attribute_data__ u32 preboot_sound_effect = 0x0b; // which one (IPL sound effect id), default the cursor tick
extern void (*Jac_PlaySe)(u32);                     // the IPL's sound effect player (reloc, see menu.c)

// KunaiGC: the chip's own loader hands Cubiboot a running 480p picture that the TV has
// already locked onto, and Cubiboot's loader keeps it (see loader_keeps_running_video in
// the loader's main.c), setting these two when it does:
// - keep_picture_on: the IPL keeps that video timing instead of resetting the VI to set up
//   its own (keepon_install_viinit_guard below), and the preboot hold leaves the IPL's
//   blanked screen as it is (a blanked VI keeps the same signal going, which the TV and an
//   HDMI adapter hold on to).
// - ipl_480_lines: the force_progressive PAL fix uses the full 480 lines instead of 448,
//   the same size as the KunaiGC's picture, so the HDMI adapter doesn't re-time its output
//   (a moment of black) when the animation starts.
// The TV then locks on once, at power-on, and keeps the signal into the animation.
__attribute_data__ u32 keep_picture_on = 0;
__attribute_data__ u32 ipl_480_lines = 0;

// skip_vi_reset: the IPL skips its video reset (keepon_install_viinit_guard below) when the
// VI is already running in the mode it asks for. Set on a KunaiGC (with keep_picture_on),
// and when the loader found an interlaced picture already running and force_progressive is
// off -- a console's own IPL starting Cubiboot like a disc (PicoLoader, a GC Loader) leaves
// one, the TV has locked onto it, and the IPL is about to ask for that same mode. Nothing
// else changes in that case: the hold and the rest of the IPL's video work as before.
__attribute_data__ u32 skip_vi_reset = 0;

// The IPL resets the VI. Right after asking for its video mode (the call
// get_tvmode replaces on PAL IPLs), it hands that mode to the SDK's low-level __VIInit,
// which notes the TV format at 0x800000CC, resets the VI (sthu of 2 to the DCR, a count
// to 1000, then 0) and sets it up again in that mode, blanked. (Read off a PAL 1.0 IPL:
// main calls it at 0x81300524, __VIInit is at 0x81368fcc.) The VI briefly stops, and the
// TV loses the signal -- even when the VI is already running in exactly that mode (see
// skip_vi_reset above).
//
// So before the IPL's main runs (on PAL IPLs: it needs the get_tvmode call), that call is
// pointed at keepon_low_viinit_guard instead, which skips the reset when the VI is already
// running in the requested mode, and calls the IPL's own __VIInit otherwise. The call is
// found as the first bl after the call to get_tvmode, and only taken if its target looks
// like __VIInit: early on it stores 2 (the reset bit) to the VI's display configuration
// register. If anything doesn't match, nothing is changed.
__attribute_data__ static void (*ipl_low_viinit)(u32 mode) = NULL;

static void keepon_patch_word(u32 *addr, u32 value) {
    *addr = value;
    asm volatile("dcbst 0,%0\n\tsync\n\ticbi 0,%0\n\tisync" : : "r"(addr) : "memory");
}

static u32 *keepon_bl_target(u32 *p) {
    u32 ins = *p;
    if ((ins & 0xfc000003) != 0x48000001) return NULL; // bl
    s32 off = ins & 0x03fffffc;
    if (off & 0x02000000) off |= 0xfc000000;
    return (u32*)((u32)p + off);
}

static u32 keepon_make_bl(u32 *from, void *to) {
    return 0x48000001 | (((u32)to - (u32)from) & 0x03fffffc);
}

// Does the code at fn store 2 to the VI's DCR (0xCC002002) within its first instructions?
// Follows the constant each register holds (lis / li / addi / addis / ori, or a word
// loaded from the IPL's small data areas), and forgets a register as soon as anything
// else could have written it.
static bool keepon_looks_like_viinit(u32 *fn) {
    u32 r2, r13;
    asm volatile("mr %0,2" : "=r"(r2));
    asm volatile("mr %0,13" : "=r"(r13));
    u32 known = 0;
    u32 val[32];
    for (u32 *p = fn; p < fn + 64; p++) {
        u32 ins = *p;
        u32 op = ins >> 26;
        u32 rd = (ins >> 21) & 31, ra = (ins >> 16) & 31;
        u32 uimm = ins & 0xffff;
        s32 simm = (s16)uimm;
        if (ins == 0x4e800020) break; // blr

        if (op == 14 || op == 15) { // addi / addis (li / lis with ra = 0)
            if (ra == 0 || (known & (1u << ra))) {
                u32 from = ra == 0 ? 0 : val[ra];
                val[rd] = from + (op == 15 ? (uimm << 16) : (u32)simm);
                known |= 1u << rd;
            } else {
                known &= ~(1u << rd);
            }
            continue;
        }
        if (op == 24 || op == 25) { // ori / oris ra, rs(=rd field), uimm
            if (known & (1u << rd)) {
                val[ra] = val[rd] | (op == 25 ? (uimm << 16) : uimm);
                known |= 1u << ra;
            } else {
                known &= ~(1u << ra);
            }
            continue;
        }
        if (op == 32 && (ra == 13 || ra == 2)) { // lwz rd, d(r13 / r2)
            val[rd] = *(u32*)((ra == 13 ? r13 : r2) + simm);
            known |= 1u << rd;
            continue;
        }
        if (op == 44 || op == 45) { // sth / sthu rs(=rd), d(ra)
            if ((known & (1u << ra)) && val[ra] + (u32)simm == 0xcc002002 &&
                (known & (1u << rd)) && val[rd] == 2) {
                return true;
            }
            if (op == 45 && (known & (1u << ra))) val[ra] += (u32)simm; // update form
            continue;
        }
        u32 w = 0; // registers this instruction may write
        if (op == 18 && (ins & 1)) w = 0x1ff9u;                              // bl
        else if (op == 31) w = (1u << rd) | (1u << ra);
        else if (op == 20 || op == 21 || op == 23 || (op >= 24 && op <= 29)) w = 1u << ra;
        else if ((op >= 7 && op <= 15) || (op >= 32 && op <= 35) || (op >= 40 && op <= 43) || op == 46) w = 1u << rd;
        if (op == 33 || op == 35 || op == 37 || op == 39 || op == 41 || op == 43 || op == 45 || op == 47) w |= 1u << ra;
        known &= ~w;
    }
    return false;
}

__attribute_used__ u32 get_tvmode(); // below

// Runs in place of the IPL's __VIInit(mode).
static void keepon_low_viinit_guard(u32 mode) {
    vu16 *vi = (vu16*)0xCC002000;
    u16 dcr = vi[1];
    u32 vi_mode = (mode >> 2) & 7;
    bool progressive = (mode & 2) != 0;
    bool non_interlaced = progressive || (mode & 1);
    u32 format = (vi_mode == VI_PAL || vi_mode == VI_MPAL) ? vi_mode : VI_NTSC; // as __VIInit sets it
    bool running = (dcr & 0x0001) && !(dcr & 0x0002);
    bool same = running && ((dcr >> 8) & 3) == format && (((dcr >> 2) & 1) != 0) == non_interlaced &&
                ((vi[54] & 1) != 0) == progressive;
    if (same && skip_vi_reset) {
        // the one thing __VIInit does besides programming the VI: note the TV format
        // (0x800000CC, which VIInit and VIConfigure read later)
        *(vu32*)0x800000cc = mode >> 2;
        return; // already running in exactly this mode: no reset
    }
    ipl_low_viinit(mode);
}

// Returns whether the guard is in place.
static bool keepon_install_viinit_guard(void) {
    u32 *call = NULL;
    for (u32 *p = (u32*)0x81300000; p < (u32*)0x81302000; p++) {
        if (keepon_bl_target(p) == (u32*)get_tvmode) { call = p; break; }
    }
    if (call == NULL) return false; // not a PAL IPL: no get_tvmode call to start from

    u32 *next = NULL;
    for (u32 *p = call + 1; p < call + 12; p++) {
        if (keepon_bl_target(p) != NULL) { next = p; break; }
        if (*p == 0x4e800020) break;
    }
    if (next == NULL) return false;

    u32 *target = keepon_bl_target(next);
    if ((u32)target < 0x81300000 || (u32)target >= 0x81400000) return false;
    if (!keepon_looks_like_viinit(target)) return false;

    ipl_low_viinit = (void (*)(u32))target;
    keepon_patch_word(next, keepon_make_bl(next, keepon_low_viinit_guard));
    return true;
}

// Every __OSSetInterruptHandler goes through here (patch.s). It does what the IPL's own
// does (swap the entry in the OS's handler table), and on a KunaiGC, as the IPL installs
// its VI handler, makes sure the VI's vertical settings are still the loader's
// (keepon_undo_vertical in video.c).
typedef void (*os_irq_handler_t)(s16 interrupt, void *context);
#define OS_INTERRUPT_PI_VI 24
#define OS_INTERRUPT_HANDLER_TABLE ((os_irq_handler_t*)0x80003040)

__attribute_used__ os_irq_handler_t keep_picture_set_interrupt_handler(s16 interrupt, os_irq_handler_t handler) {
    os_irq_handler_t *table = OS_INTERRUPT_HANDLER_TABLE;
    os_irq_handler_t old = table[interrupt];
    if (interrupt == OS_INTERRUPT_PI_VI && keep_picture_on && handler != NULL) {
        keepon_undo_vertical();
    }
    table[interrupt] = handler;
    return old;
}

__attribute_data__ u64 completed_time = 0;

// used to start game
__attribute_reloc__ u32 (*PADSync)();
__attribute_reloc__ void (*__OSStopAudioSystem)();
// __attribute_reloc__ void (*run)(register void* entry_point, register u32 clear_start, register u32 clear_size);

// for setup
__attribute_reloc__ void (*orig_thread_init)();
__attribute_reloc__ void (*menu_init)(int unk);
__attribute_reloc__ void (*main)();

__attribute_reloc__ model *bg_outer_model;
__attribute_reloc__ model *bg_inner_model;
__attribute_reloc__ model *gc_text_model;
__attribute_reloc__ model *logo_model;
__attribute_reloc__ model *cube_model;

// locals
__attribute_data__ static GXColorS10 color_cube;
__attribute_data__ static GXColorS10 color_cube_low;
__attribute_data__ static GXColorS10 color_bg_inner;
__attribute_data__ static GXColorS10 color_bg_outer_0;
__attribute_data__ static GXColorS10 color_bg_outer_1;

// These are technically separate floating-point constants, but they are laid out
// contiguously in this order in all IPL versions
typedef struct {
    struct {
        float aspect_ratio;
    } perspective;

    struct {
        float top;
        float bottom;
        float left;
        float right;
    } orthographic;
} projection_parameters_t;

__attribute_reloc__ projection_parameters_t *projection_parameters;

// start
__attribute_data__ gm_file_entry_t boot_entry;
__attribute_data__ gm_file_entry_t second_boot_entry;

__attribute_used__ void mod_cube_colors() {
    u32 logo_color = theme_get_boot_cube_color();
    if (logo_color == 0) {
        OSReport("Using default colors\n");
        return;
    }

    rgb_color target_color;
    target_color.color = (logo_color << 8) | 0xFF;

    // TODO: the HSL calculations do not render good results for darker inputs, I still need to tune SAT/LUM scaling
    // tough colors: 252850 A18594 763C28

    u32 target_hsl = GRRLIB_RGBToHSL(target_color.color);
    u32 target_hue = H(target_hsl);
    u32 target_sat = S(target_hsl);
    u32 target_lum = L(target_hsl);
    float sat_mult = (float)target_sat / 40.0; //* 1.5;
    if (sat_mult > 2.0) sat_mult = sat_mult * 0.5;
    if (sat_mult > 1.5) sat_mult = sat_mult * 0.5;
    // sat_mult = 0.35; // temp for light colors
    // sat_mult = 1.0;
    float lum_mult = (float)target_lum / 135.0; //* 0.75;
    if (lum_mult < 0.75) lum_mult = lum_mult * 1.5;
    OSReport("SAT MULT = %f\n", sat_mult);
    OSReport("LUM MULT = %f\n", lum_mult);
    OSReport("TARGET_HI: %02x%02x%02x = (%d, %d, %d)\n", target_color.parts.r, target_color.parts.g, target_color.parts.b, H(target_hsl), S(target_hsl), L(target_hsl));

    u8 low_hue = (u8)round((float)H(target_hsl) * 1.02857143);
    u8 low_sat = (u8)round((float)S(target_hsl) * 1.09482759);
    u8 low_lum = (u8)round((float)L(target_hsl) * 0.296296296);
    u32 low_hsl = HSLA(low_hue, low_sat, low_lum, A(target_hsl));
    rgb_color target_low;
    target_low.color = GRRLIB_HSLToRGB(low_hsl);
    OSReport("TARGET_LO: %02x%02x%02x = (%d, %d, %d)\n", target_low.parts.r, target_low.parts.g, target_low.parts.b, H(low_hsl), S(low_hsl), L(low_hsl));

    u8 bg_inner_hue = (u8)round((float)H(target_hsl) * 1.00574712);
    u8 bg_inner_sat = (u8)round((float)S(target_hsl) * 0.95867768);
    u8 bg_inner_lum = (u8)round((float)L(target_hsl) * 0.9);
    u32 bg_inner_hsl = HSLA(bg_inner_hue, bg_inner_sat, bg_inner_lum, bg_inner_model->data->mat[0].tev_color[0]->a);
    rgb_color bg_inner;
    bg_inner.color = GRRLIB_HSLToRGB(bg_inner_hsl);

    u8 bg_outer_hue_0 = (u8)round((float)H(target_hsl) * 1.02941176);
    u8 bg_outer_sat_0 = 0xFF;
    u8 bg_outer_lum_0 = (u8)round((float)L(target_hsl) * 1.31111111);
    u32 bg_outer_hsl_0 = HSLA(bg_outer_hue_0, bg_outer_sat_0, bg_outer_lum_0, bg_outer_model->data->mat[0].tev_color[0]->a);
    rgb_color bg_outer_0;
    bg_outer_0.color = GRRLIB_HSLToRGB(bg_outer_hsl_0);

    u8 bg_outer_hue_1 = (u8)round((float)H(target_hsl) * 1.07428571);
    u8 bg_outer_sat_1 = (u8)round((float)S(target_hsl) * 0.61206896);
    u8 bg_outer_lum_1 = (u8)round((float)L(target_hsl) * 0.92592592);
    u32 bg_outer_hsl_1 = HSLA(bg_outer_hue_1, bg_outer_sat_1, bg_outer_lum_1, bg_outer_model->data->mat[1].tev_color[0]->a);
    rgb_color bg_outer_1;
    bg_outer_1.color = GRRLIB_HSLToRGB(bg_outer_hsl_1);

    // logo

    DUMP_COLOR(logo_model->data->mat[1].tev_color[0]);
    DUMP_COLOR(logo_model->data->mat[1].tev_color[1]);
    DUMP_COLOR(logo_model->data->mat[2].tev_color[2]);

    tex_data *base = logo_model->data->tex->dat;
    for (int i = 0; i < 8; i++) {
        tex_data *p = base + i;
        if (p->width != 84) break; // early exit
        u16 wd = p->width;
        u16 ht = p->height;
        void *img_ptr = (void*)((u8*)base + p->offset + (i * 0x20));
        OSReport("FOUND TEX: %dx%d @ %p\n", wd, ht, img_ptr);

        // change hue of cube textures
        for (int y = 0; y < ht; y++) {
            for (int x = 0; x < wd; x++) {
                u32 color = GRRLIB_GetPixelFromtexImg(x, y, img_ptr, wd);

                // hsl
                {
                    u32 hsl = GRRLIB_RGBToHSL(color);
                    u32 sat = round((float)L(hsl) * sat_mult);
                    if (sat > 0xFF) sat = 0xFF;
                    u32 lum = round((float)L(hsl) * lum_mult);
                    if (lum > 0xFF) lum = 0xFF;
                    color = GRRLIB_HSLToRGB(HSLA(target_hue, (u8)sat, (u8)lum, A(hsl)));
                }

                GRRLIB_SetPixelTotexImg(x, y, img_ptr, wd, color);
            }
        }

        uint32_t buffer_size = (wd * ht) << 2;
        DCFlushRange(img_ptr, buffer_size);
    }

    // OSReport("Original Colors:\n");
    // color_cube
    // color_cube_low
    // color_bg_inner
    // color_bg_outer_0
    // color_bg_outer_1

    // DUMP_COLOR(cube_model->data->mat[0].tev_color[0]);
    // DUMP_COLOR(cube_model->data->mat[0].tev_color[1]);
    // DUMP_COLOR(logo_model->data->mat[0].tev_color[0]);
    // DUMP_COLOR(logo_model->data->mat[0].tev_color[1]);
    // DUMP_COLOR(logo_model->data->mat[1].tev_color[0]);
    // DUMP_COLOR(logo_model->data->mat[1].tev_color[1]);
    // DUMP_COLOR(logo_model->data->mat[2].tev_color[0]);
    // DUMP_COLOR(logo_model->data->mat[2].tev_color[1]);
    // DUMP_COLOR(bg_inner_model->data->mat[0].tev_color[0]);
    // DUMP_COLOR(bg_inner_model->data->mat[1].tev_color[0]);
    // DUMP_COLOR(bg_outer_model->data->mat[0].tev_color[0]);
    // DUMP_COLOR(bg_outer_model->data->mat[1].tev_color[0]);

    // while(1);


    // copy over colors
    copy_color(target_color, &cube_state->color);
    copy_color10(target_color, &color_cube);
    copy_color10(target_low, &color_cube_low);

    copy_color10(bg_inner, &color_bg_inner);
    copy_color10(bg_outer_0, &color_bg_outer_0);
    copy_color10(bg_outer_1, &color_bg_outer_1);

    cube_model->data->mat[0].tev_color[0] = &color_cube;
    cube_model->data->mat[0].tev_color[1] = &color_cube_low;

    logo_model->data->mat[0].tev_color[0] = &color_cube_low; // TODO: use different shades
    logo_model->data->mat[0].tev_color[1] = &color_cube_low; // TODO: <-
    logo_model->data->mat[1].tev_color[0] = &color_cube_low; // TODO: <-
    logo_model->data->mat[1].tev_color[1] = &color_cube_low; // TODO: <-
    logo_model->data->mat[2].tev_color[0] = &color_cube_low; // TODO: <-
    logo_model->data->mat[2].tev_color[1] = &color_cube_low; // TODO: <-

    bg_inner_model->data->mat[0].tev_color[0] = &color_bg_inner;
    bg_inner_model->data->mat[1].tev_color[0] = &color_bg_inner;

    bg_outer_model->data->mat[0].tev_color[0] = &color_bg_outer_0;
    bg_outer_model->data->mat[1].tev_color[0] = &color_bg_outer_1;

    return;
}

// The texture swap itself. cube_text_tex is filled by gm_load_cube_logo (games.c) on the
// enum thread; until then this is a no-op and the stock "GAMECUBE" text stays. Idempotent:
// the offset is recomputed from absolute addresses, so a second call writes the same values.
__attribute_used__ void mod_cube_text() {
        tex_data *gc_text_tex = gc_text_model->data->tex->dat;

        u16 wd = gc_text_tex->width;
        u16 ht = gc_text_tex->height;
        void *img_ptr = (void*)((u8*)gc_text_tex + gc_text_tex->offset);
        u32 img_size = wd * ht;

#ifndef DEBUG
        (void)img_ptr;
        (void)img_size;
#endif

        OSReport("CUBE TEXT TEX: %dx%d[%d] (type=%d) @ %p\n", wd, ht, img_size, gc_text_tex->format, img_ptr);
        OSReport("PTR = %08x\n", (u32)cube_text_tex);
        OSReport("ORIG_PTR_PARTS = %08x, %08x\n", (u32)gc_text_tex, gc_text_tex->offset);

        if (cube_text_tex != NULL) {
            s32 desired_offset = gc_text_tex->offset;
            if ((u32)gc_text_tex > (u32)cube_text_tex) {
                desired_offset = -1 * (s32)((u32)gc_text_tex - (u32)cube_text_tex);
            } else {
                desired_offset = (s32)((u32)cube_text_tex - (u32)gc_text_tex);
            }

            OSReport("DESIRED = %d\n", desired_offset);

            // change the texture format
            gc_text_tex->format = GX_TF_RGBA8;
            gc_text_tex->offset = desired_offset;
        }
}


__attribute_used__ void mod_cube_anim() {
    if (fix_pal_ntsc) {
        cube_state->cube_side_frames = 10;
        cube_state->cube_corner_frames = 16;
        cube_state->fall_anim_frames = 5;
        cube_state->fall_delay_frames = 16;
        cube_state->up_anim_frames = 18;
        cube_state->up_delay_frames = 7;
        cube_state->move_anim_frames = 10;
        cube_state->move_delay_frames = 20;
        cube_state->done_delay_frames = 40;
        cube_state->logo_hold_frames = 60;
        cube_state->logo_delay_frames = 5;
        cube_state->audio_cue_frames_b = 7;
        cube_state->audio_cue_frames_c = 6;
    }
}

// Resolve the configured default folder into a path the menu can open.
// Falls back to the SD root ("/") when unset or when the folder can't be opened.
__attribute_used__ char* resolve_default_folder() {
    if (default_folder[0] == '\0') {
        OSReport("No default folder set, opening root\n");
        return "/";
    }

    const char *path = default_folder;
    static char path_buf[MAX_FILE_NAME];
    if (default_folder[0] != '/') {
        snprintf(path_buf, sizeof(path_buf), "/%s", default_folder);
        path = path_buf;
    }

    if (dvd_custom_open(path, FILE_ENTRY_TYPE_DIR, 0) != 0) {
        OSReport("Could not open default folder: %s, opening root\n", path);
        return "/";
    }
    dvd_custom_close(dvd_custom_status()->fd);

    OSReport("Using default folder: %s\n", path);
    return (char*)path;
}

__attribute_used__ void pre_thread_init() {
    dolphin_ARAMInit();
    orig_thread_init();

    gm_init_heap();
    gm_init_thread();

    // Ask once, here, who is on the drive connector: the disc screen needs the answer, and
    // this is the last moment the drive interface is idle. On an ODE or a FlippyDrive the
    // enumeration thread below reads files over that same interface, so an inquiry raised
    // later could land in the middle of one of its transfers. The result is cached, so the
    // disc screen's check costs nothing and never touches the bus.
    drive_id_t drive = drive_probe();

    // A disc left spinning by the game we came back from would otherwise never stop. An
    // In-Game Reset through Swiss jumps back here without resetting the drive, and nothing
    // on the menu side sends it a command: the IPL's own disc machine is not run (see
    // bs2tick), and a game booted from the card goes through Swiss, which leaves the real
    // drive alone. Only entering the disc screen (its exit sends this same command) or
    // opening the lid stopped it.
    //
    // Only a stock optical drive gets it -- a GC Loader or a FlippyDrive on its file API
    // is left alone -- and never with a passthrough boot already pending, so that path is
    // exactly as before. Every disc boot starts from a stopped motor anyway: the disc
    // screen stops it on exit before START, and the boot paths reset the drive and wait
    // out the spin-up. On a drive that is already stopped this does nothing.
    if (drive == DRIVE_ID_UNKNOWN && !start_passthrough_game)
        dvd_stop_motor();

    // Correct the IPL's own bottom prompt bar. Ahead of menu_init on purpose: the IPL takes
    // its own copy of the label strings in there, so a rename applied later moved the labels
    // but left them reading Cancel and Menu Selection.
    prompt_bar_init();
    prompt_bar_layout();

    if (!start_passthrough_game) {
        // NULL = cold boot. The starting folder (last-played when remember_last_game is
        // on, else default_folder) is resolved on the enum thread, NOT here: this hook
        // runs too early for the memory card slot readers, whose first SD access fails
        // while the BIOS still owns EXI channels 0/1 -- see gm_thread_worker.
        gm_start_thread(NULL);
    }
}

__attribute_used__ void pre_menu_init(int unk) {
    menu_init(unk);

    // change default menu
    *prev_menu_id = MENU_GAMESELECT_TRANSITION_ID;
    *cur_menu_id = MENU_GAMESELECT_ID;

    custom_gameselect_init();

    mod_cube_colors();
    mod_cube_text();
    mod_cube_anim();

    // Delay before the boot animation, so a TV / GCVideo has time to lock onto the signal.
    // Waiting on retrace rather than the time base keeps VI running through the wait.
    //
    // VI running is not enough on its own, though, when the video only starts here: the
    // IPL keeps the screen blanked until the first frame of the animation, so a
    // GCVideo-based HDMI adapter has had no picture to lock onto yet and the TV would only
    // start syncing once the animation is already playing. So after the first couple of
    // fields (letting the IPL's own video setup reach the hardware) the wait shows a real,
    // solid black picture in exactly the size and position the IPL will use, and hands
    // that picture straight over to the animation, so the TV never has to re-sync in
    // between. See preboot_signal_begin().
    //
    // On a KunaiGC (keep_picture_on) the TV has been locked onto the same 480p since
    // power-on, and the blanked screen keeps that signal going, so the wait leaves the
    // picture alone: switching a black picture on would only be one more change for the
    // HDMI adapter.
    const u32 fields_per_sec = rmode->viTVMode >> 2 == VI_NTSC ? 60 : 50;
    const u32 total_frames = ((u64)preboot_delay_ms * fields_per_sec) / 1000;
    //
    // Some TVs also keep their speakers muted on a cold start until they hear real sound,
    // then take a few seconds to unmute -- so the start of the animation's sound is lost
    // however long the hold is (silence doesn't wake them, and the IPL's sound system is
    // already running here, streaming silence). preboot_sound_ticks plays one of the
    // IPL's own UI sounds N times spread across the hold, through its own sound player,
    // so the TV has unmuted before the animation's sound starts. (Measured on a Sony TV
    // behind a GCVideo HDMI adapter: sound in roughly the first 2 s after the TV locks
    // onto the picture is ignored, and from then on it unmutes about 2.5 s after it hears
    // sound -- so sound earlier than that buys nothing, and the animation's sound is only
    // complete if the animation starts about 4.5 s after the TV locked on.)
    bool holding_picture = false;
    const u32 sound_effect = preboot_sound_effect ? preboot_sound_effect : 0x0b;
    u32 tick_interval = preboot_sound_ticks ? total_frames / preboot_sound_ticks : 0;
    if (tick_interval == 1) tick_interval = 2; // more ticks than fields: every other field
    for (u32 i = 0; i < total_frames; i++) {
        VIWaitForRetrace();
        if (i == 1 && !keep_picture_on) {
            holding_picture = preboot_signal_begin(rmode->viTVMode, rmode->viHeight);
        }
        if (tick_interval && i % tick_interval == 1) {
            Jac_PlaySe(sound_effect);
        }
    }
    if (holding_picture) {
        preboot_signal_end();
    }
}

__attribute_used__ void pre_main() {
    if (keep_picture_on) {
        keepon_save_loader_video(); // the KunaiGC's 480p, as the loader left it
    }
    if (skip_vi_reset && !keepon_install_viinit_guard()) {
        // No guard (an NTSC IPL, or the call didn't look right): the IPL resets the video
        // as it always has, so there is no running picture left to keep. Everything goes
        // back to the normal path -- the hold switches its black picture on, and the
        // loader's settings are never put back.
        keep_picture_on = 0;
        ipl_480_lines = 0;
        skip_vi_reset = 0;
    }
    OSReport("RUNNING BEFORE MAIN\n");

    OSReport("efbHeight = %u\n", rmode->efbHeight);
    OSReport("xfbHeight = %u\n", rmode->xfbHeight);

    if (force_progressive) {
        OSReport("Patching video mode to Progressive Scan\n");
        fix_pal_ntsc = rmode->viTVMode >> 2 != VI_NTSC;
        if (fix_pal_ntsc) {
            rmode->fbWidth = 592;
            rmode->efbHeight = 226;
            rmode->xfbHeight = 448;
            rmode->viXOrigin = 40;
            rmode->viYOrigin = 16;
            rmode->viWidth = 640;
            rmode->viHeight = 448;
            if (ipl_480_lines) {
                // the full 480 lines, the same size and position as a KunaiGC's own 480p,
                // so GCVideo doesn't have to re-time its output when the IPL takes over
                rmode->efbHeight = 240;
                rmode->xfbHeight = 480;
                rmode->viYOrigin = 0;
                rmode->viHeight = 480;
            }
        }

        // sample points arranged in increasing Y order
        u8  sample_pattern[12][2] = {
            {6,6},{6,6},{6,6},  // pix 0, 3 sample points, 1/12 units, 4 bits each
            {6,6},{6,6},{6,6},  // pix 1
            {6,6},{6,6},{6,6},  // pix 2
            {6,6},{6,6},{6,6}   // pix 3
        };
        memcpy(&rmode->sample_pattern[0][0], &sample_pattern[0][0], (12*2));

        rmode->viTVMode = VI_TVMODE_NTSC_PROG;
        rmode->xfbMode = VI_XFBMODE_SF;
        // rmode->aa = FALSE; // breaks the IPL??
        // rmode->field_rendering = TRUE;

        rmode->vfilter[0] = 0;
        rmode->vfilter[1] = 0;
        rmode->vfilter[2] = 21;
        rmode->vfilter[3] = 22;
        rmode->vfilter[4] = 21;
        rmode->vfilter[5] = 0;
        rmode->vfilter[6] = 0;
    }

    if (force_widescreen) {
        // In all IPL versions, the default projection matrices use:
        // - a perspective aspect ratio of 1.3214285
        // - an orthographic screen size of (t: 224, b: -224, l: -296, r: 292)
        // (Note that the perspective and orthographic aspect ratios don't seem to match up,
        // and neither are actually 4:3)
        // Stretch these by the same ratio as 4:3 -> 16:9. The left/right values are the
        // originals times 4/3, floored to integers (floorf is unavailable here).
        projection_parameters->perspective.aspect_ratio = 1.3214285f * (4.0f / 3.0f);
        projection_parameters->orthographic.left = -395.0f;
        projection_parameters->orthographic.right = 389.0f;
    }

    main();

    __builtin_unreachable();
}

__attribute_used__ u32 get_tvmode() {
    return rmode->viTVMode;
}

__attribute_data__ int frame_count = 0;
__attribute_used__ u32 bs2tick() {
    extern u32 stock_disc_mode;

    frame_count++;
    if (!completed_time && cube_state->cube_anim_done) {
        OSReport("FINISHED (%d frames)\n", frame_count);
        completed_time = gettime();
    }

    // postboot_delay_ms is not handled here: this hook only runs while the IPL's own state
    // machine is driving, and by the time a game is picked from the menu the animation has
    // long since finished. The wait lives in bs2start() instead, where every boot path
    // converges.
    // While the disc screen is up, Cubiboot drives the read itself and reports the state
    // the screen renders from. The IPL's own machine is deliberately not run: its route to
    // a banner goes through the apploader, which loads the game over the memory Cubiboot
    // occupies and takes the console down mid-read.
    if (stock_disc_mode) {
        extern u32 stock_disc_tick(void);
        return stock_disc_tick();
    }

    if (start_passthrough_game) {
        return STATE_START_GAME;
    }

    // this helps the start menu show correctly
    if (*main_menu_id >= 3) {
        return STATE_START_GAME;
    }

#ifdef TEST_SKIP_ANIMATION
    return STATE_COVER_OPEN;
#endif

    // TODO: allow the user to decide if they want to logo to play
    return STATE_NO_DISC;
}

__attribute_used__ void bs2start() {
    OSReport("DONE\n");

    // Optional dwell before the game takes over, to recover the feeling of waiting for a
    // disc to spin up. The IPL's frame loop has already exited, so the last frame it drew
    // stays on screen for the whole wait. Placed here, ahead of the device and audio
    // teardown below, so it applies to every boot path: game, program and DVD passthrough.
    if (postboot_delay_ms) {
        u64 delay_start = gettime();
        while (diff_msec(delay_start, gettime()) < postboot_delay_ms);
    }

    // read boot info into lowmem
    struct dolphin_lowmem *lowmem = (struct dolphin_lowmem*)0x80000000;

    if (!start_passthrough_game || swiss_on_dvd_boot) {
        gm_deinit_thread();
    } else {
        dvd_custom_bypass_enter();
        udelay(10 * 1000);

        // Entering bypass resets the drive, so a disc that was spinning a moment ago is
        // spinning down again here. A single read lands inside that window and reports the
        // disc as unreadable, dropping a perfectly good boot into the loader stub below --
        // the same spin-up window the disc screen has to wait out before it can read a
        // banner. Retry rather than treating the first answer as final.
        int ret = 1;
        int err = 1;
        for (int i = 0; i < 8; i++) {
            ret = dvd_read_id();
            err = dvd_get_error();
            if (ret == 0 && err == 0) break;
            udelay(250 * 1000);
        }

        if (ret != 0 || err != 0) {
            custom_OSReport("Failed to read disc ID\n");
            dvd_custom_bypass_exit();
            udelay(10 * 1000);

            load_stub(); // exit to loader again
            u32 *sig = (u32*)0x80001804;
            if ((*sig++ == 0x53545542 || *sig++ == 0x53545542) && *sig == 0x48415858) {
                static void (*reload)(void) = (void(*)(void))0x80001800;
                run(reload);
            }
        }

        custom_OSReport("Game ID: %c%c%c%c\n", lowmem->b_disk_info.game_code[0], lowmem->b_disk_info.game_code[1], lowmem->b_disk_info.game_code[2], lowmem->b_disk_info.game_code[3]);
        dvd_audio_config(lowmem->b_disk_info.audio_streaming, lowmem->b_disk_info.stream_buffer_size);

        char diskName[64] = "DISC GAME\0";
        setup_gameid_commands(&lowmem->b_disk_info, diskName);
    }

    // no IPL code should be running after this point

    extern void tsd_set_native(bool native);
    tsd_set_native(true);

    while (!PADSync());
    OSDisableInterrupts();
    __OSStopAudioSystem();

    u32 start_addr = 0x80100000;
    u32 end_addr = 0x81600000;
    u32 len = end_addr - start_addr;

    // The sector cache keeps its pages inside the range about to be cleared, and its
    // bookkeeping would go on claiming those pages are valid -- so every read after this
    // point would be served zeros. That is not a subtle failure: the files read below are
    // the game and the apploader, so nothing would boot on any device. Disable it here,
    // where the wipe is, rather than trusting the magic it keeps alongside the pages to
    // catch it.
    extern void sector_cache_disable(void);
    sector_cache_disable();

    memset((void*)start_addr, 0, len); // cleanup
    DCFlushRange((void*)start_addr, len);
    ICInvalidateRange((void*)start_addr, len);

    // Passthrough mode
    if (start_passthrough_game) {
        chainload_boot_game(NULL, true);
    }

    char *boot_path = boot_entry.path;
    // An app entry already points at its default.dol, so it boots exactly like any other
    // homebrew program from here on.
    if (boot_entry.type == GM_FILE_TYPE_PROGRAM || boot_entry.type == GM_FILE_TYPE_APP) {
        custom_OSReport("Booting DOL\n");
        load_stub();

        chainload_swiss_game(boot_path, false); // use swiss as normal dol load is partially broken
        //dol_info_t info = load_dol_file(boot_path, false);
        //run(info.entrypoint);
    } else {
        custom_OSReport("Booting ISO\n");

        if (!swiss_on_dvd_boot || is_swiss_image(boot_path)) {
            // Swiss disc images always take the native apploader path (see chainload_boot_game),
            // even when swiss_on_dvd_boot is on -- routing them through Swiss resets to the IPL.
            custom_OSReport("Booting ISO (custom apploader)\n");
            chainload_boot_game(&boot_entry, false);
        } else {
            custom_OSReport("Booting ISO (swiss chainload)\n");
            chainload_swiss_game(boot_path, false);
        }
    }

    __builtin_unreachable();
}

void mega_trap(u32 r3, u32 r4, u32 r5, u32 r6) {
    u32 caller = (u32)__builtin_return_address(0);
    OSReport("[%08x] (r3=%08x r4=%08x r5=%08x, r6=%08x) You hit the mega trap dog\n", caller, r3, r4, r5, r6);
    while(1);
}

// unused
void _start() {}
