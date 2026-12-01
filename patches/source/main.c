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

// 48: half a second into the hold, show as hex what the picture-keeping did and the VI at
// a few points (keepon_diag_report in video.c). 49: leave the picture alone in the hold --
// no takeover, no un-blanking -- so the IPL switches its own picture on for the animation.
// 50: as 49, with the IPL drawing the KunaiGC's full 480 lines (ipl_480_lines, set by the
// loader). 51: the normal preboot hold, with the IPL drawing 480 lines. 52 / 53: as 50, with
// the loader starting the console's audio early (silence / faint noise). 54-56: as 50, with
// the loader playing soft blips early (see the loader's main.c). 57: the blips carry on into
// the IPL. 58: as 57 with the normal hold, and a report on the audio hardware (below).
// 59: sound from the loader all the way to the intro (see the loader's main.c and
// pre_menu_init).
static bool diag_hold_left_alone(void) {
    return diag_stage == 49 || diag_stage == 50 || (diag_stage >= 52 && diag_stage <= 57) || diag_stage == 59;
}

// diag_stage 58: the console's audio hardware at points through the IPL's start-up, shown as
// hex half a second into the hold. Row 0: marker, which slots were filled (bit n = slot n).
// Then 4 words a slot: DSP control << 16 | audio DMA control (bit 15 = on, low bits = length
// in 32-byte blocks), audio DMA blocks left << 16 | the same a millisecond later (different =
// the DMA is playing), the audio interface control register, audio DMA address. Slots: 0
// pre_main, 1 get_tvmode, 2-4 the IPL installing its audio interrupt handlers (5, 7, 8),
// 5 pre_thread_init, 6 pre_menu_init, 7 after menu_init, 8 the hold starting, 9 hold field
// 1, 10 hold field 30.
#define DIAG_AUDIO_SLOTS 11
__attribute_data__ static u32 diag_audio[4 + DIAG_AUDIO_SLOTS * 4] = {0};

static void diag_audio_snap(u32 slot) {
    if (diag_stage != 58 || slot >= DIAG_AUDIO_SLOTS) return;
    vu16 *dsp = (vu16*)0xCC005000;
    vu32 *ai = (vu32*)0xCC006C00;
    u32 *w = &diag_audio[4 + slot * 4];
    u16 left0 = dsp[29];
    u32 t0, t;
    asm volatile("mftb %0" : "=r"(t0));
    do { asm volatile("mftb %0" : "=r"(t)); } while (t - t0 < 40500); // ~1 ms
    u16 left1 = dsp[29];
    w[0] = ((u32)dsp[5] << 16) | dsp[27];
    w[1] = ((u32)left0 << 16) | left1;
    w[2] = ai[0];
    w[3] = ((u32)dsp[24] << 16) | dsp[25];
    diag_audio[1] |= 1u << slot;
}
//
// 22 to 30 stop the boot at the same kind of points, but freeze it as it is -- no colour,
// video and sound left exactly as they are -- to see at which point the TV loses the
// signal: 22 at pre_main, 23 at get_tvmode, 24 at pre_thread_init, 25 at pre_menu_init,
// 27 straight after the IPL's menu_init, 28 just before the preboot hold, 29 in the hold
// just before the picture is taken over (keepon_take_over), 30 straight after that, 26 half
// a second into the hold.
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

// diag_stage 41: a log of what the IPL changes in the VI. Event 0 is everything that
// changed between pre_main and the IPL installing its VI handler (the end of VIInit);
// events 1-8 are the first eight runs of its VI interrupt handler that changed anything.
// Each change is two words: (event << 24) | (register << 16) | old value, then the new
// value. Shown as hex during the preboot hold: row 1 is the number of changes logged, the
// number of events, the guard report, and 0x41414141; then two changes per row.
#define DIAG_LOG_MAX 32
__attribute_data__ static u16 diag_log_regs[64];
__attribute_data__ static u32 diag_log[2 * DIAG_LOG_MAX + 4];
__attribute_data__ static u32 diag_log_n = 0;
__attribute_data__ static u32 diag_log_events = 0;

static void diag_log_snapshot(u16 *regs) {
    vu16 *vi = (vu16*)0xCC002000;
    for (u32 r = 0; r < 59; r++) regs[r] = vi[r];
}

static void diag_log_diff(u32 event, const u16 *before, const u16 *after) {
    for (u32 r = 0; r < 59; r++) {
        if (r == 22 || r == 23 || (r >= 24 && r <= 35) || r == 55) continue; // counters, interrupt status, latches
        if (before[r] == after[r] || diag_log_n >= DIAG_LOG_MAX) continue;
        diag_log[4 + diag_log_n * 2] = (event << 24) | (r << 16) | before[r];
        diag_log[4 + diag_log_n * 2 + 1] = after[r];
        diag_log_n++;
    }
}

static void keep_picture_vi_handler(s16 interrupt, void *context) {
    u16 diag_before[32], diag_after[32]; // 25 registers in the groups
    bool diag_watch = (diag_stage == 32 || diag_stage == 35) && !diag_seen_vi_write;
    if (diag_watch) diag_vi_snapshot(diag_before);

    u16 log_before[64], log_after[64];
    bool log_watch = diag_stage == 41 && diag_log_events < 9;
    if (log_watch) diag_log_snapshot(log_before);

    if (ipl_vi_handler != NULL) ipl_vi_handler(interrupt, context);

    if (log_watch) {
        diag_log_snapshot(log_after);
        bool any = false;
        for (u32 r = 0; r < 59 && !any; r++) {
            if (r == 22 || r == 23 || (r >= 24 && r <= 35) || r == 55) continue;
            if (log_before[r] != log_after[r]) any = true;
        }
        if (any) {
            diag_log_events++;
            diag_log_diff(diag_log_events, log_before, log_after);
        }
    }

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

// KunaiGC: the IPL resets the VI. Right after asking for its video mode (the call
// get_tvmode replaces on PAL IPLs), it hands that mode to the SDK's low-level __VIInit,
// which notes the TV format at 0x800000CC, resets the VI (sthu of 2 to the DCR, a count
// to 1000, then 0) and sets it up again in that mode, blanked. (Read off a PAL 1.0 IPL:
// main calls it at 0x81300524, __VIInit is at 0x81368fcc.) The VI
// briefly stops, and the TV loses the signal -- even though, on a KunaiGC with
// force_progressive, the VI is already running in exactly that mode. (Seen as: between
// get_tvmode and the IPL installing its VI handler, only VTR and the pre/post-blanking
// change -- what a reset into the same mode leaves different.)
//
// So before the IPL's main runs, that call is pointed at keepon_low_viinit_guard instead,
// which skips the reset when the VI is already running in the requested mode, and calls
// the IPL's own __VIInit otherwise. The call is found as the first bl after the call to
// get_tvmode, and only taken if its target looks like __VIInit: early on it stores 2 (the
// reset bit) to the VI's display configuration register. If anything doesn't match,
// nothing is changed.
//
// keepon_guard_report, for diag_stage 39: bit 0 found the call to get_tvmode, bit 1 found
// the bl after it, bit 2 its target looks like __VIInit, bit 3 the bl was redirected,
// bit 4 the guard ran and skipped the reset, bit 5 the guard ran and called __VIInit
// (the VI wasn't in that mode), bit 6 a register holding a VI register's address was
// found in the target.
__attribute_data__ static u32 keepon_guard_report = 0;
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
static bool keepon_looks_like_viinit(u32 *fn, u32 *report) {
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
            if ((known & (1u << rd)) && (val[rd] & 0xffffff00) == 0xcc002000) *report |= 1u << 6;
            continue;
        }
        if (op == 24 || op == 25) { // ori / oris ra, rs(=rd field), uimm
            if (known & (1u << rd)) {
                val[ra] = val[rd] | (op == 25 ? (uimm << 16) : uimm);
                known |= 1u << ra;
                if ((val[ra] & 0xffffff00) == 0xcc002000) *report |= 1u << 6;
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
    if (same && keep_picture_on && diag_stage != 37) {
        keepon_guard_report |= 1u << 4;
        // the one thing __VIInit does besides programming the VI: note the TV format
        // (0x800000CC, which VIInit and VIConfigure read later)
        *(vu32*)0x800000cc = mode >> 2;
        return; // already running in exactly this mode: no reset
    }
    keepon_guard_report |= 1u << 5;
    ipl_low_viinit(mode);
}

// diag_stage 40: the code around the call to get_tvmode and at the start of the function
// called after it, shown as hex during the preboot hold. Row 1: the call's address, the
// next call's target, the report bits, 0. Rows 2-5: 16 words from 4 before the call to
// get_tvmode. Rows 6-17: the first 48 words of the target.
__attribute_data__ static u32 diag_code[68];

static void keepon_install_viinit_guard(void) {
    u32 *call = NULL;
    for (u32 *p = (u32*)0x81300000; p < (u32*)0x81302000; p++) {
        if (keepon_bl_target(p) == (u32*)get_tvmode) { call = p; break; }
    }
    if (call == NULL) return;
    keepon_guard_report |= 1u << 0;
    diag_code[0] = (u32)call;
    for (u32 i = 0; i < 16; i++) diag_code[4 + i] = call[(s32)i - 4];

    u32 *next = NULL;
    for (u32 *p = call + 1; p < call + 12; p++) {
        if (keepon_bl_target(p) != NULL) { next = p; break; }
        if (*p == 0x4e800020) break;
    }
    if (next == NULL) return;
    keepon_guard_report |= 1u << 1;

    u32 *target = keepon_bl_target(next);
    diag_code[1] = (u32)target;
    if ((u32)target < 0x81300000 || (u32)target >= 0x81400000) return;
    for (u32 i = 0; i < 48; i++) diag_code[20 + i] = target[i];
    if (!keepon_looks_like_viinit(target, &keepon_guard_report)) return;
    keepon_guard_report |= 1u << 2;

    ipl_low_viinit = (void (*)(u32))target;
    keepon_patch_word(next, keepon_make_bl(next, keepon_low_viinit_guard));
    keepon_guard_report |= 1u << 3;
}

__attribute_used__ vi_irq_handler_t keep_picture_set_interrupt_handler(s16 interrupt, vi_irq_handler_t handler) {
    if (interrupt == 5 || interrupt == 7 || interrupt == 8) diag_audio_handler_seen = 1;
    if (interrupt == 5) diag_audio_snap(2);
    if (interrupt == 7) diag_audio_snap(3);
    if (interrupt == 8) diag_audio_snap(4);
    if (diag_stage == 41 && interrupt == OS_INTERRUPT_PI_VI && diag_log_events == 0) {
        u16 now[64];
        diag_log_snapshot(now);
        diag_log_diff(0, diag_log_regs, now);
    }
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
    diag_audio_snap(5);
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
    diag_audio_snap(6);
    // diag_stage 59: the loader's blips run out about here; play the IPL's own sound so
    // there's no gap while the menu is set up (the hold's ticks follow)
    if (diag_stage == 59) Jac_PlaySe(preboot_sound_effect ? preboot_sound_effect : 0x0b);
    if (diag_stage == 25) diag_freeze();
    if (diag_stage == 5) diag_halt(DIAG_MAGENTA);
    menu_init(unk);
    diag_audio_snap(7);
    if (diag_stage == 27) diag_freeze(); // straight after the IPL's menu_init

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
    bool diag48_took = false, diag48_began = false;
    static u32 diag48_words[64];
    const u32 sound_effect = preboot_sound_effect ? preboot_sound_effect : 0x0b;
    u32 tick_interval = preboot_sound_ticks ? total_frames / preboot_sound_ticks : 0;
    if (tick_interval == 1) tick_interval = 2; // more ticks than fields: every other field
    diag_audio_snap(8);
    if (diag_stage == 28) diag_freeze(); // just before the preboot hold starts
    for (u32 i = 0; i < total_frames; i++) {
        VIWaitForRetrace();
        if (i == 1) {
            diag_audio_snap(9);
            if (diag_stage == 29) diag_freeze(); // in the hold, just before the picture is taken over
            // 45: stop straight after the framebuffer is cleared; 46: take over without
            // clearing it; 47: stop inside the takeover before it does anything
            keepon_diag = diag_stage == 45 ? 1 : diag_stage == 46 ? 2 : diag_stage == 47 ? 3 : 0;
            if (diag_stage == 48) keepon_diag_snap(4);
            if (!diag_hold_left_alone()) {
                keep_picture_active = 0;
                diag48_took = keepon_take_over(rmode->viTVMode, rmode->viHeight);
                diag48_began = !diag48_took && preboot_signal_begin(rmode->viTVMode, rmode->viHeight);
                holding_picture = diag48_took || diag48_began;
            }
            if (diag_stage == 48) keepon_diag_snap(5);
            if (diag_stage == 30 || diag_stage == 46) diag_freeze(); // straight after
        }
        if (i == 30 && diag_stage == 48) {
            keepon_diag_snap(6);
            keepon_diag_report(diag48_words, rmode->viTVMode, rmode->viHeight, diag48_took, diag48_began, holding_picture);
            diag_hex_screen(diag48_words, 64);
        }
        if (i == 30 && diag_stage == 26) diag_freeze();
        if (i == 30 && diag_stage == 58) {
            diag_audio_snap(10);
            diag_audio[0] = 0x58585858;
            diag_hex_screen(diag_audio, 4 + DIAG_AUDIO_SLOTS * 4);
        }
        if (i == 30 && diag_stage == 36) diag_stripes_over_picture(diag_report_ready ? diag_report_mask : 0x3ff, 10);
        if (i == 30 && diag_stage == 39) diag_stripes_over_picture(keepon_guard_report, 10);
        if (i == 30 && diag_stage == 41) {
            diag_log[0] = diag_log_n;
            diag_log[1] = diag_log_events;
            diag_log[2] = keepon_guard_report;
            diag_log[3] = 0x41414141;
            diag_hex_screen(diag_log, 4 + diag_log_n * 2);
        }
        if (i == 30 && diag_stage == 40) {
            diag_code[2] = keepon_guard_report;
            diag_hex_screen(diag_code, 68);
        }
        if (tick_interval && i % tick_interval == 1) {
            Jac_PlaySe(sound_effect);
        }
    }
    if (keep_picture_active && !diag_hold_left_alone()) {
        // the hold was too short to take the picture over (preboot_delay_ms 0 or tiny)
        keep_picture_active = 0;
        holding_picture = keepon_take_over(rmode->viTVMode, rmode->viHeight);
    }
    if (holding_picture) {
        preboot_signal_end();
    }
}

__attribute_used__ void pre_main() {
    diag_audio_snap(0);
    diag_save_good_video(); // the loader's video, for the diagnostic screens (cheap)
    if (diag_stage == 41) diag_log_snapshot(diag_log_regs);
    if (keep_picture_on) keepon_install_viinit_guard(); // diag_stage 37: installed, but always resets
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
    diag_audio_snap(1);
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
