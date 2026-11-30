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

// Diagnostics, from diag_stage in config.ini (0 = off). 1 to 6 stop the boot at one point
// and fill the screen with that point's colour, to show how far the IPL gets when the
// loader hands it 480p: 1 is handled by the loader, the rest here.
__attribute_data__ u32 diag_stage = 0;
#define DIAG_YELLOW  0xD210D292 // 2: the IPL has started (pre_main)
#define DIAG_GREEN   0x91369122 // 3: it has picked its video mode (get_tvmode, PAL IPLs)
#define DIAG_BLUE    0x29F0296E // 4: it is starting its threads (pre_thread_init)
#define DIAG_MAGENTA 0x6ACA6ADE // 5: it has reached the black hold (pre_menu_init)
#define DIAG_WHITE   0xEB80EB80 // 6: its main loop has run for a second (bs2tick)

// 22 to 26 stop the boot at the same kind of points, but freeze it as it is -- no colour,
// video and sound left exactly as they are -- to see at which point the TV loses the
// signal: 22 at pre_main, 23 at get_tvmode, 24 at pre_thread_init, 25 at pre_menu_init,
// 26 once the preboot hold has started.
static void diag_freeze(void) {
    u32 msr;
    asm volatile("mfmsr %0" : "=r"(msr));
    asm volatile("mtmsr %0" : : "r"(msr & ~0x8000) : "memory"); // interrupts off
    for (;;) {}
}

// 31 to 35 split the stretch between get_tvmode and pre_thread_init by what the IPL does:
//   31  freeze as it installs its VI interrupt handler (the end of VIInit)
//   32  freeze straight after its first write to the VI registers (keep_picture_on has
//       done its part by then)
//   33  freeze as it installs its audio interrupt handlers (AI / DSP, sound system start)
//   35  at its first write to the VI registers, show which groups it changed as eight
//       stripes (diag_stripes): DCR, VTR, horizontal timing, vertical blanking, burst
//       blanking, framebuffer, picture config + scaler, VI clock
// The VI ones need the VI handler wrapper, so they work while keep_picture_on is set.
#define DIAG_VI_GROUPS 8
static const u8 diag_vi_group_regs[] = {
    1, 1,  // group 0: DCR
    0, 1,  // group 1: VTR
    2, 4,  // group 2: horizontal timing, regs 2-5
    6, 4,  // group 3: vertical pre/post blanking, regs 6-9
    10, 4, // group 4: burst blanking, regs 10-13
    14, 8, // group 5: framebuffers, regs 14-21
    36, 2, // group 6: picture config and horizontal scaler, regs 36-37
    54, 1, // group 7: VI clock
};
__attribute_data__ static u32 diag_seen_vi_write = 0;

// 36: what changed in the VI between get_tvmode and the IPL installing its VI handler (the
// stretch where the TV loses the signal), shown half a second into the preboot hold (once
// the picture is stable again) as ten stripes (all red if nothing was recorded): the eight register groups above,
// then 9 = the IPL had already installed an audio interrupt handler by then, 10 = the VI
// is now interlaced (red = yes).
__attribute_data__ static u16 diag_tvmode_regs[32];
__attribute_data__ static u32 diag_tvmode_seen = 0;
__attribute_data__ static u32 diag_audio_handler_seen = 0;
__attribute_data__ static u32 diag_report_mask = 0;
__attribute_data__ static u32 diag_report_ready = 0;

static void diag_vi_snapshot(u16 *regs) {
    vu16 *vi = (vu16*)0xCC002000;
    for (u32 g = 0, k = 0; g < DIAG_VI_GROUPS; g++) {
        u32 first = diag_vi_group_regs[g * 2], count = diag_vi_group_regs[g * 2 + 1];
        for (u32 r = 0; r < count; r++) regs[k++] = vi[first + r];
    }
}

static u32 diag_vi_changed_groups(const u16 *before, const u16 *after) {
    u32 mask = 0;
    for (u32 g = 0, k = 0; g < DIAG_VI_GROUPS; g++) {
        u32 count = diag_vi_group_regs[g * 2 + 1];
        for (u32 r = 0; r < count; r++, k++) {
            if (before[k] != after[k]) mask |= 1u << g;
        }
    }
    return mask;
}

// KunaiGC: keep the picture on through the IPL's own video setup (set by the loader when
// it hands the IPL the 480p a KunaiGC's own loader started; see loader_keeps_running_video
// in the loader's main.c).
//
// The TV locked onto that 480p at power-on, and it loses the signal -- and then takes
// seconds to get its sound back -- whenever the console blanks the screen, because a
// blanked VI sends no picture at all. The IPL blanks from its first video setup until the
// first frame of the animation (the preboot hold only un-blanks after menu_init). So each
// time the IPL's VI interrupt handler has written the registers, Cubiboot checks whether
// they're blanked and, if so, switches a black picture back on in the same vertical
// blanking interval, before any field goes out blank (keepon_irq in video.c). The preboot
// hold then takes the picture over (keepon_take_over).
//
// To get in ahead of the IPL's first video setup, the IPL's __OSSetInterruptHandler is
// replaced (patch.s): when the IPL installs its VI handler, Cubiboot's wrapper goes in its
// place.
//
// ipl_480_lines: with force_progressive on a PAL IPL, use the full 480 lines instead of
// 448, the same size and position as the KunaiGC's own 480p, so GCVideo doesn't re-time
// its output (and the TV re-sync) when the IPL takes over.
__attribute_data__ u32 ipl_480_lines = 0;
__attribute_data__ u32 keep_picture_on = 0;
__attribute_data__ static u32 keep_picture_active = 1;

typedef void (*vi_irq_handler_t)(s16 interrupt, void *context);
#define OS_INTERRUPT_PI_VI 24
#define OS_INTERRUPT_HANDLER_TABLE ((vi_irq_handler_t*)0x80003040)
__attribute_data__ static vi_irq_handler_t ipl_vi_handler = NULL;

static void keep_picture_vi_handler(s16 interrupt, void *context) {
    u16 diag_before[32], diag_after[32]; // 25 registers in the groups
    bool diag_watch = (diag_stage == 32 || diag_stage == 35) && !diag_seen_vi_write;
    if (diag_watch) diag_vi_snapshot(diag_before);

    if (ipl_vi_handler != NULL) ipl_vi_handler(interrupt, context);

    if (diag_watch) {
        diag_vi_snapshot(diag_after);
        u32 changed = diag_vi_changed_groups(diag_before, diag_after);
        if (changed) {
            diag_seen_vi_write = 1;
            if (diag_stage == 35) diag_stripes(changed);
        }
    }

    if (keep_picture_on && keep_picture_active && rmode != NULL) {
        keepon_irq(rmode->viTVMode, rmode->viHeight);
    }

    if (diag_stage == 32 && diag_seen_vi_write) diag_freeze();
}

// For a boot that never reaches the preboot hold: give the IPL its own registers back.
static void keep_picture_stop(void) {
    if (!keep_picture_active) return;
    keep_picture_active = 0;
    keepon_release();
}

// VIInit writes the IPL's own vertical settings (VTR and the pre/post-blanking) straight
// to the VI before it installs its interrupt handler, and the TV loses the signal over
// it -- too early for keep_picture_vi_handler, and putting them back afterwards
// (keepon_undo_vertical) is too late. So before the IPL's main runs, find VIInit in the
// IPL's code and switch those writes off (nop). VIInit is found by what it must do: call
// __OSSetInterruptHandler with the VI interrupt (li r3,24 just before the bl); its start
// is the nearest mflr r0 before that, with no blr in between.
//
// Inside it, the stores to the VI are found by following which registers hold the VI's
// address: lis rX,0xCC00 (then 0x2000-based displacements), that plus 0x2000 (addi/ori,
// or a word loaded from the IPL's small data areas holding 0xCC002000), then small
// displacements. A register stops counting as soon as anything else could have written
// it (any other instruction naming it as a destination, or a call for the volatile ones).
// sth to VTR (0x0), PSB/PRB odd (0xC/0xE) and PSB/PRB even (0x10/0x12) are switched off.
// If anything doesn't match, nothing is changed.
//
// Returns what it found, for diag_stage 39: bit 0 the handler install, bit 1 VIInit's
// start, bits 2-6 which of VTR, PSB odd, PRB odd, PSB even, PRB even it switched off,
// bit 7 a register holding the VI's address, bit 8 other stores to the VI (left alone),
// bit 9 a store to the display configuration (DCR) among them.
extern void *(*__OSSetInterruptHandler)(s16 interrupt, void *handler);
__attribute_data__ static u32 keepon_viinit_report = 0;

static void keepon_patch_word(u32 *addr, u32 value) {
    *addr = value;
    asm volatile("dcbst 0,%0\n\tsync\n\ticbi 0,%0\n\tisync" : : "r"(addr) : "memory");
}

static u32 keepon_patch_viinit(void) {
    u32 report = 0;
    u32 target = (u32)__OSSetInterruptHandler;
    if (target < 0x81300000 || target >= 0x81400000) return 0;

    u32 *site = NULL;
    for (u32 *p = (u32*)0x81300020; p < (u32*)0x81400000 && site == NULL; p++) {
        u32 ins = *p;
        if ((ins & 0xfc000003) != 0x48000001) continue; // bl
        s32 off = ins & 0x03fffffc;
        if (off & 0x02000000) off |= 0xfc000000;
        if ((u32)p + off != target) continue;
        for (int k = 1; k <= 6; k++) {
            if (p[-k] == 0x38600018) { site = p; break; } // li r3, 24 (VI)
        }
    }
    if (site == NULL) return report;
    report |= 1u << 0;

    u32 *start = NULL;
    for (u32 *p = site - 1; p > site - 0x400; p--) {
        if (*p == 0x4e800020) break;                      // blr: ran into the function before
        if (*p == 0x7c0802a6) { start = p; break; }       // mflr r0
    }
    if (start == NULL) return report;
    report |= 1u << 1;

    u32 r2, r13;
    asm volatile("mr %0,2" : "=r"(r2));
    asm volatile("mr %0,13" : "=r"(r13));

    u32 hi = 0;   // registers holding 0xCC000000
    u32 base = 0; // registers holding 0xCC002000
    static const u16 vertical[5] = { 0x0, 0xc, 0xe, 0x10, 0x12 };
    for (u32 *p = start; p < site; p++) {
        u32 ins = *p;
        u32 op = ins >> 26;
        u32 rd = (ins >> 21) & 31, ra = (ins >> 16) & 31;
        u32 uimm = ins & 0xffff;
        s32 simm = (s16)uimm;

        if (op == 15 && ra == 0 && uimm == 0xcc00) { // lis rd, 0xCC00
            hi |= 1u << rd; base &= ~(1u << rd); report |= 1u << 7; continue;
        }
        if (op == 14 && ra != 0 && (hi & (1u << ra)) && uimm == 0x2000) { // addi rd, ra, 0x2000
            u32 was_hi = hi & (1u << ra);
            hi &= ~(1u << rd); base |= 1u << rd; if (rd != ra && was_hi) hi |= 1u << ra;
            report |= 1u << 7; continue;
        }
        if (op == 24 && (hi & (1u << rd)) && uimm == 0x2000) { // ori ra, rs(=rd field), 0x2000
            hi &= ~(1u << ra); base |= 1u << ra; report |= 1u << 7; continue;
        }
        if (op == 32 && (ra == 13 || ra == 2)) { // lwz rd, d(r13/r2): a pointer to the VI?
            u32 v = *(u32*)((ra == 13 ? r13 : r2) + simm);
            hi &= ~(1u << rd); base &= ~(1u << rd);
            if (v == 0xcc002000) { base |= 1u << rd; report |= 1u << 7; }
            else if (v == 0xcc000000) { hi |= 1u << rd; report |= 1u << 7; }
            continue;
        }
        if (op == 44 || op == 45) { // sth / sthu rd(=rs), d(ra)
            s32 reg = -1;
            if (base & (1u << ra)) reg = simm;
            else if (hi & (1u << ra)) reg = simm - 0x2000;
            if (reg >= 0 && reg < 0x80) {
                bool hit = false;
                for (int j = 0; j < 5; j++) {
                    if (reg == vertical[j] && op == 44) {
                        keepon_patch_word(p, 0x60000000); // nop
                        report |= 1u << (2 + j);
                        hit = true;
                    }
                }
                if (!hit) report |= 1u << 8;
                if (reg == 0x2) report |= 1u << 9;
            }
            if (op == 45) { hi &= ~(1u << ra); base &= ~(1u << ra); }
            continue;
        }

        // anything else that could write a register: forget it
        if (op == 18 && (ins & 1)) { hi &= ~0x1ff9u; base &= ~0x1ff9u; continue; } // bl: r0, r3-r12
        if (op == 31) { hi &= ~((1u << rd) | (1u << ra)); base &= ~((1u << rd) | (1u << ra)); continue; }
        if (op == 20 || op == 21 || op == 23 || (op >= 24 && op <= 29)) { // rotates, logical immediates: write ra
            hi &= ~(1u << ra); base &= ~(1u << ra); continue;
        }
        if (op == 33 || op == 35 || op == 37 || op == 39 || op == 41 || op == 43 || op == 45 || op == 47) {
            hi &= ~(1u << ra); base &= ~(1u << ra); // update forms write ra
        }
        if ((op >= 7 && op <= 15) || (op >= 32 && op <= 35) || (op >= 40 && op <= 43) || op == 46) {
            hi &= ~(1u << rd); base &= ~(1u << rd); // loads, arithmetic immediates write rd
        }
    }
    return report;
}

__attribute_used__ vi_irq_handler_t keep_picture_set_interrupt_handler(s16 interrupt, vi_irq_handler_t handler) {
    if (interrupt == 5 || interrupt == 7 || interrupt == 8) diag_audio_handler_seen = 1;
    if (diag_stage == 36 && interrupt == OS_INTERRUPT_PI_VI && diag_tvmode_seen && !diag_report_ready) {
        // note what changed now, show it once the preboot hold has a stable picture on
        u16 now[32];
        diag_vi_snapshot(now);
        u32 mask = diag_vi_changed_groups(diag_tvmode_regs, now);
        if (diag_audio_handler_seen) mask |= 1u << 8;
        if (!((*(vu16*)0xCC002002) & 0x0004)) mask |= 1u << 9; // NIN clear: interlaced
        diag_report_mask = mask;
        diag_report_ready = 1;
    }
    if (diag_stage == 31 && interrupt == OS_INTERRUPT_PI_VI) diag_freeze();
    if (diag_stage == 33 && (interrupt == 5 || interrupt == 7 || interrupt == 8)) diag_freeze(); // DSP_AI, DSP_DSP, AI_AI
    vi_irq_handler_t *table = OS_INTERRUPT_HANDLER_TABLE;
    vi_irq_handler_t old = table[interrupt];
    if (interrupt == OS_INTERRUPT_PI_VI && keep_picture_on && handler != NULL && handler != keep_picture_vi_handler) {
        // VIInit has just written its own vertical settings straight to the VI, which
        // makes the TV lose the signal: put them back before the VI uses them
        // (diag_stage 37 leaves this out, to compare)
        if (diag_stage != 37) keepon_undo_vertical();
        if (diag_stage == 38) diag_freeze(); // freeze straight after putting them back
        if (old == keep_picture_vi_handler) old = ipl_vi_handler;
        ipl_vi_handler = handler;
        table[interrupt] = keep_picture_vi_handler;
        return old;
    }
    if (old == keep_picture_vi_handler) old = ipl_vi_handler;
    table[interrupt] = handler;
    return old;
}
extern void (*Jac_PlaySe)(u32);                     // the IPL's sound effect player (reloc, see menu.c)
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
    if (diag_stage == 24) diag_freeze();
    if (diag_stage == 4) diag_halt(DIAG_BLUE);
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
    if (diag_stage == 25) diag_freeze();
    if (diag_stage == 5) diag_halt(DIAG_MAGENTA);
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
    // VI running is not enough on its own, though: the IPL keeps the screen blanked until
    // the first frame of the animation, and a blanked VI sends zero active lines -- no
    // picture at all -- so a GCVideo-based HDMI adapter has nothing to lock onto and the
    // TV only starts syncing once the animation is already playing. So after the first
    // couple of fields (letting the IPL's own video setup reach the hardware) the wait
    // shows a real, solid black picture in exactly the size and position the IPL will
    // use, and hands that picture straight over to the animation, so the TV never has
    // to re-sync in between. See preboot_signal_begin().
    const u32 fields_per_sec = rmode->viTVMode >> 2 == VI_NTSC ? 60 : 50;
    const u32 total_frames = ((u64)preboot_delay_ms * fields_per_sec) / 1000;
    //
    // Some TVs also keep their speakers muted on a cold start until they hear real sound,
    // then take a few seconds to unmute -- so the start of the animation's sound is lost
    // however long the hold is (silence doesn't wake them, and the IPL's sound system is
    // already running here, streaming silence). preboot_sound_ticks plays one of the
    // IPL's own UI sounds N times spread across the hold, through its own sound player,
    // so the TV has unmuted before the animation's sound starts.
    bool holding_picture = false;
    const u32 sound_effect = preboot_sound_effect ? preboot_sound_effect : 0x0b;
    u32 tick_interval = preboot_sound_ticks ? total_frames / preboot_sound_ticks : 0;
    if (tick_interval == 1) tick_interval = 2; // more ticks than fields: every other field
    for (u32 i = 0; i < total_frames; i++) {
        VIWaitForRetrace();
        if (i == 1) {
            keep_picture_active = 0;
            holding_picture = keepon_take_over(rmode->viTVMode, rmode->viHeight) ||
                              preboot_signal_begin(rmode->viTVMode, rmode->viHeight);
        }
        if (i == 30 && diag_stage == 26) diag_freeze();
        if (i == 30 && diag_stage == 36) diag_stripes_over_picture(diag_report_ready ? diag_report_mask : 0x3ff, 10);
        if (i == 30 && diag_stage == 39) diag_stripes_over_picture(keepon_viinit_report, 10);
        if (tick_interval && i % tick_interval == 1) {
            Jac_PlaySe(sound_effect);
        }
    }
    if (keep_picture_active) {
        // the hold was too short to take the picture over (preboot_delay_ms 0 or tiny)
        keep_picture_active = 0;
        holding_picture = keepon_take_over(rmode->viTVMode, rmode->viHeight);
    }
    if (holding_picture) {
        preboot_signal_end();
    }
}

__attribute_used__ void pre_main() {
    diag_save_good_video(); // the loader's video, for the diagnostic screens (cheap)
    if (keep_picture_on && diag_stage != 37) keepon_viinit_report = keepon_patch_viinit();
    if (diag_stage == 22) diag_freeze();
    if (diag_stage == 2) diag_halt(DIAG_YELLOW);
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
                // the full 480 lines, same size and position as the KunaiGC's own 480p,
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
    if (diag_stage == 36 && !diag_tvmode_seen) {
        diag_vi_snapshot(diag_tvmode_regs);
        diag_tvmode_seen = 1;
    }
    if (diag_stage == 23) diag_freeze();
    if (diag_stage == 3) diag_halt(DIAG_GREEN);
    return rmode->viTVMode;
}

__attribute_data__ int frame_count = 0;
__attribute_used__ u32 bs2tick() {
    extern u32 stock_disc_mode;

    frame_count++;
    if (frame_count == 1) keep_picture_stop(); // normally already done by the preboot hold
    if (diag_stage == 6 && frame_count >= 60) diag_halt(DIAG_WHITE);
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
    keep_picture_stop();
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
