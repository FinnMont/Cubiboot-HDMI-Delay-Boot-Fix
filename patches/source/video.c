#include <gctypes.h>
#include <ogc/gx_struct.h>
#include <ogc/video_types.h>

static vu16* const _viReg = (u16*)0xCC002000;

static const struct _timing {
	u8 equ;
	u16 acv;
	u16 prbOdd,prbEven;
	u16 psbOdd,psbEven;
	u8 bs1,bs2,bs3,bs4;
	u16 be1,be2,be3,be4;
	u16 nhlines,hlw;
	u8 hsy,hcs,hce,hbe640;
	u16 hbs640;
	u8 hbeCCIR656;
	u16 hbsCCIR656;
} video_timing[] = {
	{
		0x06,0x00F0,
		0x0018,0x0019,0x0003,0x0002,
		0x0C,0x0D,0x0C,0x0D,
		0x0208,0x0207,0x0208,0x0207,
		0x020D,0x01AD,
		0x40,0x47,0x69,0xA2,
		0x0175,
		0x7A,0x019C
	},
	{
		0x06,0x00F0,
		0x0018,0x0018,0x0004,0x0004,
		0x0C,0x0C,0x0C,0x0C,
		0x0208,0x0208,0x0208,0x0208,
		0x020E,0x01AD,
		0x40,0x47,0x69,0xA2,
		0x0175,
		0x7A,0x019C
	},
	{
		0x05,0x0120,
		0x0021,0x0022,0x0001,0x0000,
		0x0D,0x0C,0x0B,0x0A,
		0x026B,0x026A,0x0269,0x026C,
		0x0271,0x01B0,
		0x40,0x4B,0x6A,0xAC,
		0x017C,
		0x85,0x01A4
	},
	{
		0x05,0x0120,
		0x0021,0x0021,0x0000,0x0000,
		0x0D,0x0B,0x0D,0x0B,
		0x026B,0x026D,0x026B,0x026D,
		0x0270,0x01B0,
		0x40,0x4B,0x6A,0xAC,
		0x017C,
		0x85,0x01A4
	},
	{
		0x06,0x00F0,
		0x0018,0x0019,0x0003,0x0002,
		0x10,0x0F,0x0E,0x0D,
		0x0206,0x0205,0x0204,0x0207,
		0x020D,0x01AD,
		0x40,0x4E,0x70,0xA2,
		0x0175,
		0x7A,0x019C
	},
	{
		0x06,0x00F0,
		0x0018,0x0018,0x0004,0x0004,
		0x10,0x0E,0x10,0x0E,
		0x0206,0x0208,0x0206,0x0208,
		0x020E,0x01AD,
		0x40,0x4E,0x70,0xA2,
		0x0175,
		0x7A,0x019C
	},
	{
		0x0C,0x01E0,
		0x0030,0x0030,0x0006,0x0006,
		0x18,0x18,0x18,0x18,
		0x040E,0x040E,0x040E,0x040E,
		0x041A,0x01AD,
		0x40,0x47,0x69,0xA2,
		0x0175,
		0x7A,0x019C
	},
	{
		0x0C,0x01E0,
		0x002C,0x002C,0x000A,0x000A,
		0x18,0x18,0x18,0x18,
		0x040E,0x040E,0x040E,0x040E,
		0x041A,0x01AD,
		0x40,0x47,0x69,0xA8,
		0x017B,
		0x7A,0x019C
	},
	{
		0x0A,0x0240,
		0x0044,0x0044,0x0000,0x0000,
		0x14,0x14,0x14,0x14,
		0x04D8,0x04D8,0x04D8,0x04D8,
		0x04E2,0x01B0,
		0x40,0x4B,0x6A,0xAC,
		0x017C,
		0x85,0x01A4
	}
};

static const struct _timing* __gettiming(u32 vimode)
{
	switch(vimode) {
		case VI_TVMODE_NTSC_INT:
		case VI_TVMODE_EURGB60_INT:
			return &video_timing[0];
			break;
		case VI_TVMODE_NTSC_DS:
		case VI_TVMODE_EURGB60_DS:
			return &video_timing[1];
			break;
		case VI_TVMODE_PAL_INT:
		case VI_TVMODE_DEBUG_PAL_INT:
			return &video_timing[2];
			break;
		case VI_TVMODE_PAL_DS:
		case VI_TVMODE_DEBUG_PAL_DS:
			return &video_timing[3];
			break;
		case VI_TVMODE_MPAL_INT:
			return &video_timing[4];
			break;
		case VI_TVMODE_MPAL_DS:
			return &video_timing[5];
			break;
		case VI_TVMODE_NTSC_PROG:
		case VI_TVMODE_MPAL_PROG:
		case VI_TVMODE_EURGB60_PROG:
			return &video_timing[6];
			break;
		case VI_TVMODE_NTSC_3D:
			return &video_timing[7];
			break;
		case VI_TVMODE_PAL_PROG:
			return &video_timing[8];
			break;
		default:
			break;
	}
	return NULL;
}

void ogc__VIInit(u32 vimode) {
	vu32 cnt;
	u32 vi_mode,interlace,progressive;
	const struct _timing *cur_timing = NULL;

	vi_mode = ((vimode>>2)&0x07);
	interlace = (vimode&0x01);
	progressive = (vimode&0x02);

	cur_timing = __gettiming(vimode);

	//reset the interface
	_viReg[1] = 0x02;
	cnt = 0;
	while(cnt<1000) cnt++;
	_viReg[1] = 0x00;

	// now begin to setup the interface
	_viReg[2] = ((cur_timing->hcs<<8)|cur_timing->hce);		//set HCS & HCE
	_viReg[3] = cur_timing->hlw;							//set Half Line Width

	_viReg[4] = (cur_timing->hbs640<<1);					//set HBS640
	_viReg[5] = ((cur_timing->hbe640<<7)|cur_timing->hsy);	//set HBE640 & HSY

	_viReg[0] = cur_timing->equ;

	_viReg[6] = (cur_timing->psbOdd+2);							//set PSB odd field
	_viReg[7] = (cur_timing->prbOdd+((cur_timing->acv<<1)-2));	//set PRB odd field

	_viReg[8] = (cur_timing->psbEven+2);						//set PSB even field
	_viReg[9] = (cur_timing->prbEven+((cur_timing->acv<<1)-2));	//set PRB even field

	_viReg[10] = ((cur_timing->be3<<5)|cur_timing->bs3);		//set BE3 & BS3
	_viReg[11] = ((cur_timing->be1<<5)|cur_timing->bs1);		//set BE1 & BS1

	_viReg[12] = ((cur_timing->be4<<5)|cur_timing->bs4);		//set BE4 & BS4
	_viReg[13] = ((cur_timing->be2<<5)|cur_timing->bs2);		//set BE2 & BS2

	_viReg[24] = (0x1000|((cur_timing->nhlines/2)+1));
	_viReg[25] = (cur_timing->hlw+1);

	_viReg[26] = 0x1001;		//set DI1
	_viReg[27] = 0x0001;		//set DI1
	_viReg[36] = 0x2828;		//set HSR

	if(vi_mode<VI_PAL && vi_mode>=VI_DEBUG_PAL) vi_mode = VI_NTSC;
	if(progressive){
		_viReg[1] = ((vi_mode<<8)|0x0005);		//set MODE & INT & enable
		_viReg[54] = 0x0001;
	} else {
		_viReg[1] = ((vi_mode<<8)|(interlace<<2)|0x0001);
		_viReg[54] = 0x0000;
	}
}

// ---------------------------------------------------------------------------------
// Live black picture during preboot_delay_ms
//
// The IPL keeps the screen blanked (VISetBlack) until the first frame of the boot
// animation. Blanking programs zero active lines into VTR and moves them into the
// pre/post-blanking counts, so the digital AV port carries no picture at all and a
// GCVideo-based HDMI adapter has no mode to lock onto. The adapter and TV then only
// start syncing once the animation is already playing, and the start of it is lost --
// which is exactly what preboot_delay_ms is meant to prevent.
//
// So for the length of the delay we un-blank the VI ourselves, in the exact picture
// size and position the IPL will un-blank to when the animation starts. That part
// matters: GCVideo times its output from where the console's picture starts and how
// tall it is, so if our picture and the IPL's differ even by a line, the TV loses the
// signal and re-syncs just as the animation begins. The size and position come
// straight from the registers the IPL programmed, by undoing its blanking: Nintendo's
// SDK moves all but one of the active lines into pre-blanking and the last one into
// post-blanking; current libogc2 splits them evenly. Both are recognised.
//
// The black itself comes one of two ways:
//  - Handover (normal case): the IPL's own framebuffer is cleared to black and the VI
//    keeps scanning it. preboot_signal_end() then touches nothing at all -- the
//    picture stays on, already in the IPL's size and position, and when the IPL
//    un-blanks for the animation it writes the very values that are already there.
//    The signal never changes from the start of the hold into the animation.
//  - Fallback, if the framebuffer the VI points at isn't plainly the IPL's (outside
//    MEM1, or in memory Cubiboot uses): scan one line of black from our own memory
//    (stride 0, so every line reads the same 2 KiB), and at the end put every register
//    back exactly as the IPL left it.
//
// Timing registers are only ever written in the first few lines of a field, before
// its picture starts, so no field is half old values and half new.
//
// This all runs inside pre_menu_init, while the IPL's own main loop is waiting on us,
// so nothing else programs the VI in between. Register layout and the blanking
// arithmetic follow libogc's video.c (__setVerticalRegs, __setFbbRegs, __setPicConfig).
// ---------------------------------------------------------------------------------

#define VI_YUV_BLACK 0x10801080 // Y=16 Cb=128 Y=16 Cr=128

#define VIREG_VTR      0  // (active lines << 4) | equ
#define VIREG_DCR      1
#define VIREG_PSB_ODD  6
#define VIREG_PRB_ODD  7
#define VIREG_PSB_EVEN 8
#define VIREG_PRB_EVEN 9
#define VIREG_TFBL_HI  14 // (POFF << 12) | (XOF << 8) | address[23:16]
#define VIREG_TFBL_LO  15
#define VIREG_BFBL_HI  18
#define VIREG_BFBL_LO  19
#define VIREG_VCT      22 // line of the frame the VI is on now, counting from 1
#define VIREG_PICCONF  36 // (words per line << 8) | stride

static const u8 preboot_regs[] = {
	VIREG_VTR, VIREG_PSB_ODD, VIREG_PRB_ODD, VIREG_PSB_EVEN, VIREG_PRB_EVEN,
	VIREG_TFBL_HI, VIREG_TFBL_LO, VIREG_BFBL_HI, VIREG_BFBL_LO, VIREG_PICCONF,
};
#define PREBOOT_NREGS (sizeof(preboot_regs) / sizeof(preboot_regs[0]))

static u32 preboot_black_line[512] __attribute__((aligned(32))); // 2 KiB: up to 64 words per line
static u16 preboot_saved[PREBOOT_NREGS];
static bool preboot_active = false;
static bool preboot_handover = false;
static const struct _timing *preboot_timing = NULL;

static void preboot_flush_dcache(void *ptr, u32 len) {
	u32 addr = (u32)ptr & ~31;
	u32 end = (u32)ptr + len;
	for (; addr < end; addr += 32) {
		asm volatile("dcbf 0,%0" : : "r"(addr) : "memory");
	}
	asm volatile("sync" : : : "memory");
}

static inline u32 preboot_irq_disable(void) {
	u32 msr;
	asm volatile("mfmsr %0" : "=r"(msr));
	asm volatile("mtmsr %0" : : "r"(msr & ~0x8000) : "memory"); // clear EE
	return msr;
}

static inline void preboot_irq_restore(u32 msr) {
	asm volatile("mtmsr %0" : : "r"(msr) : "memory");
}

// Is the VI in the first few lines of a field -- vertical sync and equalisation, well
// before the picture? The line counter runs over the whole frame from 1; an interlaced
// frame's second field starts halfway through (nhlines counts half-lines per field), on
// a line it shares with the end of the first, which is skipped. A progressive frame is
// one field, so its "halfway" line is past the end and never matches.
static bool preboot_in_field_start(void) {
	const u16 window = 6; // lines; the picture never starts before ~20 lines in
	const u16 second = (preboot_timing->nhlines / 2) + 1;
	u16 line = _viReg[VIREG_VCT] & 0x7ff;
	return (line >= 1 && line < 1 + window) || (line > second && line < second + window);
}

// Busy-waits for the start of a field, so registers written next apply to the whole of
// it, and returns with interrupts off so nothing can delay those writes past it (hand
// *msr to preboot_irq_restore afterwards). Returns false, interrupts untouched, after
// roughly two fields without catching one.
static bool preboot_wait_field_start(u32 *msr) {
	for (u32 n = 0; n < 400000; n++) {
		if (!preboot_in_field_start()) continue;
		*msr = preboot_irq_disable();
		if (preboot_in_field_start()) return true;
		preboot_irq_restore(*msr);
	}
	return false;
}

static u32 preboot_fb_phys(u16 hi, u16 lo, bool poff) {
	u32 addr = ((u32)(hi & 0xff) << 16) | lo;
	return poff ? (addr << 5) : addr;
}

// The memory the VI scans for both fields with the IPL's framebuffer settings, if it is
// plainly RAM the IPL owns: inside MEM1, above the OS globals, and clear of Cubiboot's
// own memory (its low-memory block, and the patches plus the loader's framebuffer from
// 0x81600000 up).
static bool preboot_ipl_fb_region(u32 lines, u32 *start, u32 *len) {
	bool poff = (preboot_saved[5] >> 12) & 1;
	u32 top = preboot_fb_phys(preboot_saved[5], preboot_saved[6], poff);
	u32 bottom = preboot_fb_phys(preboot_saved[7], preboot_saved[8], poff);
	u32 wpl = (preboot_saved[9] >> 8) & 0x7f;
	u32 stride = preboot_saved[9] & 0xff;
	if (wpl == 0 || stride < wpl) return false;

	// one field: (lines - 1) strides plus the last line, plus a word for the XOF shift
	u32 field_bytes = stride * 32 * (lines - 1) + wpl * 32 + 32;
	u32 lo = (top < bottom ? top : bottom) & ~31;
	u32 hi = ((top > bottom ? top : bottom) + field_bytes + 31) & ~31;
	if (hi <= lo || hi - lo > 0x200000) return false; // no framebuffer is over 2 MiB

	if (lo < 0x00004000 || hi > 0x01600000) return false;
	if (lo < 0x00500000 && hi > 0x00100000) return false;

	*start = lo;
	*len = hi - lo;
	return true;
}

// Returns true when it changed the VI, in which case preboot_signal_end() must be
// called before the IPL draws anything. On anything unexpected it changes nothing
// and returns false, which leaves the delay working exactly as it did before.
bool preboot_signal_begin(u32 vimode, u16 dispSizeY) {
	preboot_active = false;
	preboot_handover = false;

	preboot_timing = __gettiming(vimode);
	const struct _timing *tm = preboot_timing;
	if (tm == NULL) return false;

	// The VI has to be running and out of reset (the delay loop relies on it anyway).
	u16 dcr = _viReg[VIREG_DCR];
	if (!(dcr & 0x0001) || (dcr & 0x0002)) return false;

	for (u32 i = 0; i < PREBOOT_NREGS; i++) {
		preboot_saved[i] = _viReg[preboot_regs[i]];
	}

	// Only act on exactly what we expect to find: the IPL's mode, blanked.
	u16 vtr = preboot_saved[0];
	if ((vtr & 0x0f) != tm->equ) return false;  // VI not in the IPL's mode (yet)
	if ((vtr >> 4) != 0) return false;           // already showing a picture

	u32 nonInter = vimode & 0x03;
	bool progressive = (nonInter == VI_PROGRESSIVE || nonInter == VI_3D);
	s32 lines = progressive ? dispSizeY : dispSizeY / 2; // active lines per field
	if (lines < 2 || lines > tm->acv) return false;

	// Undo the IPL's blanking to get the pre/post-blanking of its picture. Values are
	// checked against the mode's own minimums, which the wrong split fails.
	s32 min_prb = tm->prbOdd < tm->prbEven ? tm->prbOdd : tm->prbEven;
	s32 min_psb = tm->psbOdd < tm->psbEven ? tm->psbOdd : tm->psbEven;
	s32 psb_odd, prb_odd, psb_even, prb_even;
	bool found = false;
	for (u32 split = 0; split < 2 && !found; split++) {
		s32 to_prb = split == 0 ? 2 * lines - 2 : lines; // SDK, then libogc2
		s32 to_psb = split == 0 ? 2 : lines;
		psb_odd = (s32)preboot_saved[1] - to_psb;
		prb_odd = (s32)preboot_saved[2] - to_prb;
		psb_even = (s32)preboot_saved[3] - to_psb;
		prb_even = (s32)preboot_saved[4] - to_prb;
		found = prb_odd >= min_prb && prb_even >= min_prb && prb_odd <= 0x3ff && prb_even <= 0x3ff &&
			psb_odd >= min_psb && psb_even >= min_psb && psb_odd <= 0x3ff && psb_even <= 0x3ff;
	}
	if (!found) return false;

	u32 fb_start = 0, fb_len = 0;
	u16 picconf = preboot_saved[9];
	u32 fb = 0;
	u16 poff = 0;
	preboot_handover = preboot_ipl_fb_region(lines, &fb_start, &fb_len);
	if (preboot_handover) {
		// The IPL hasn't drawn anything yet; it renders its first frame over this.
		u32 *p = (u32*)(fb_start | 0x80000000);
		for (u32 i = 0; i < fb_len / 4; i++) {
			p[i] = VI_YUV_BLACK;
		}
		preboot_flush_dcache(p, fb_len);
	} else {
		// Same words per line as the IPL, stride 0: every line scans the same black line.
		u32 wpl = (picconf >> 8) & 0x7f;
		if (wpl == 0 || wpl * 32 > sizeof(preboot_black_line)) return false;

		for (u32 i = 0; i < sizeof(preboot_black_line) / sizeof(u32); i++) {
			preboot_black_line[i] = VI_YUV_BLACK;
		}
		preboot_flush_dcache(preboot_black_line, sizeof(preboot_black_line));

		fb = (u32)preboot_black_line & 0x3fffffff; // physical address
		if (fb >= 0x01000000) {
			fb >>= 5;
			poff = 1;
		}
	}

	u32 msr;
	if (!preboot_wait_field_start(&msr)) {
		preboot_handover = false;
		return false;
	}

	if (!preboot_handover) {
		// Point the scanout at the black line first, then give the fields their
		// active lines, so no field ever shows anything else.
		_viReg[VIREG_TFBL_HI] = (poff << 12) | ((fb >> 16) & 0xff);
		_viReg[VIREG_TFBL_LO] = fb & 0xffff;
		_viReg[VIREG_BFBL_HI] = (fb >> 16) & 0xff;
		_viReg[VIREG_BFBL_LO] = fb & 0xffff;
		_viReg[VIREG_PICCONF] = picconf & 0xff00;
	}

	_viReg[VIREG_PSB_ODD] = (u16)psb_odd;
	_viReg[VIREG_PRB_ODD] = (u16)prb_odd;
	_viReg[VIREG_PSB_EVEN] = (u16)psb_even;
	_viReg[VIREG_PRB_EVEN] = (u16)prb_even;
	_viReg[VIREG_VTR] = (u16)((lines << 4) | tm->equ);
	preboot_irq_restore(msr);

	preboot_active = true;
	return true;
}

void preboot_signal_end(void) {
	if (!preboot_active) return;
	preboot_active = false;

	// Handover: leave the picture on. It already has the IPL's size, position and
	// framebuffer, so the IPL un-blanking for the animation changes nothing on the wire.
	if (preboot_handover) return;

	// Fallback: blank first, then put the IPL's framebuffer and stride back. If the
	// field start can't be caught, write anyway -- the IPL still has to get its
	// registers back.
	u32 msr;
	bool irq_off = preboot_wait_field_start(&msr);
	_viReg[VIREG_VTR] = preboot_saved[0];
	_viReg[VIREG_PSB_ODD] = preboot_saved[1];
	_viReg[VIREG_PRB_ODD] = preboot_saved[2];
	_viReg[VIREG_PSB_EVEN] = preboot_saved[3];
	_viReg[VIREG_PRB_EVEN] = preboot_saved[4];

	_viReg[VIREG_TFBL_HI] = preboot_saved[5];
	_viReg[VIREG_TFBL_LO] = preboot_saved[6];
	_viReg[VIREG_BFBL_HI] = preboot_saved[7];
	_viReg[VIREG_BFBL_LO] = preboot_saved[8];
	_viReg[VIREG_PICCONF] = preboot_saved[9];
	if (irq_off) preboot_irq_restore(msr);
}

// ---------------------------------------------------------------------------------
// Keeping the picture on through the IPL's own video setup (KunaiGC)
//
// keepon_irq() runs from Cubiboot's wrapper around the IPL's VI interrupt handler
// (keep_picture_on in main.c), right after the IPL's handler has written its registers,
// so still inside the vertical blanking. If the IPL has blanked the screen, the picture
// goes straight back on: the same size and position as the IPL's own (undoing its
// blanking, as preboot_signal_begin does), scanning one black line from Cubiboot's own
// memory (stride 0). The IPL's framebuffer is never touched here: while the IPL is still
// setting up it may be using that memory for something else. Whatever the IPL writes
// next (blanking again, another framebuffer) is noted as the IPL's, and the black picture
// put back.
//
// When the preboot hold starts, keepon_take_over() passes the picture on to it: the
// IPL's framebuffer is cleared to black and the VI pointed back at it, without blanking in
// between -- the hold's normal handover, so the IPL carries the picture on into the
// animation. If that framebuffer isn't plainly the IPL's, the hold keeps scanning the
// black line instead and preboot_signal_end() gives the IPL its registers back.
// keepon_release() gives them back straight away, for a boot that never reaches the hold.
//
// The hold code above is left exactly as it was; the un-blanking arithmetic is repeated
// here rather than shared.
// ---------------------------------------------------------------------------------

static u16 diag_good_regs[64];
static bool keepon_holding = false;
static bool keepon_line_ready = false;
static u16 keepon_ipl[PREBOOT_NREGS];  // the IPL's own values, as it last wrote them
static u16 keepon_ours[PREBOOT_NREGS]; // what Cubiboot wrote over them

static s32 keepon_lines(const struct _timing *tm, u32 vimode, u16 dispSizeY) {
	u32 nonInter = vimode & 0x03;
	bool progressive = (nonInter == VI_PROGRESSIVE || nonInter == VI_3D);
	s32 lines = progressive ? dispSizeY : dispSizeY / 2; // active lines per field
	if (lines < 2 || lines > tm->acv) return -1;
	return lines;
}

// VTR and the pre/post-blanking that switch a blanked picture of `lines` lines back on
// (same arithmetic as preboot_begin). Out: VTR, PSB odd, PRB odd, PSB even, PRB even.
static bool keepon_unblanked(const struct _timing *tm, s32 lines, const u16 *blanked, u16 *out) {
	s32 min_prb = tm->prbOdd < tm->prbEven ? tm->prbOdd : tm->prbEven;
	s32 min_psb = tm->psbOdd < tm->psbEven ? tm->psbOdd : tm->psbEven;
	for (u32 split = 0; split < 2; split++) {
		s32 to_prb = split == 0 ? 2 * lines - 2 : lines; // SDK, then libogc2
		s32 to_psb = split == 0 ? 2 : lines;
		s32 psb_odd = (s32)blanked[1] - to_psb;
		s32 prb_odd = (s32)blanked[2] - to_prb;
		s32 psb_even = (s32)blanked[3] - to_psb;
		s32 prb_even = (s32)blanked[4] - to_prb;
		if (prb_odd >= min_prb && prb_even >= min_prb && prb_odd <= 0x3ff && prb_even <= 0x3ff &&
			psb_odd >= min_psb && psb_even >= min_psb && psb_odd <= 0x3ff && psb_even <= 0x3ff) {
			out[0] = (u16)((lines << 4) | tm->equ);
			out[1] = (u16)psb_odd;
			out[2] = (u16)prb_odd;
			out[3] = (u16)psb_even;
			out[4] = (u16)prb_even;
			return true;
		}
	}
	return false;
}

static void keepon_write_ipl_regs(void) {
	for (u32 i = PREBOOT_NREGS; i-- > 0;) { // framebuffer first, VTR last
		_viReg[preboot_regs[i]] = keepon_ipl[i];
	}
}

// diag_stage 48: what keepon_irq did, and the VI at a few points (keepon_diag_report)
static u32 keepon_stat_calls = 0, keepon_stat_applied = 0, keepon_stat_reasons = 0, keepon_stat_last = 0;
#define KEEPON_SETS 7
#define KEEPON_SET_REGS 16
static const u8 keepon_set_regs[KEEPON_SET_REGS] = { 0, 1, 6, 7, 8, 9, 14, 15, 18, 19, 36, 54, 37, 56, 2, 3 };
static u16 keepon_sets[KEEPON_SETS][KEEPON_SET_REGS];
static u32 keepon_first_seen = 0;

static void keepon_set_from(u32 set, const u16 *regs, const u8 *which, u32 n) {
	for (u32 k = 0; k < KEEPON_SET_REGS; k++) {
		keepon_sets[set][k] = 0;
		for (u32 j = 0; j < n; j++) {
			if ((which ? which[j] : j) == keepon_set_regs[k]) keepon_sets[set][k] = regs[j];
		}
	}
}

void keepon_diag_snap(u32 set) {
	if (set >= KEEPON_SETS) return;
	for (u32 k = 0; k < KEEPON_SET_REGS; k++) keepon_sets[set][k] = _viReg[keepon_set_regs[k]];
}

#define KEEPON_OUT(n) do { keepon_stat_reasons |= 1u << (n); keepon_stat_last = (n); return; } while (0)

void keepon_irq(u32 vimode, u16 dispSizeY) {
	keepon_stat_calls++;
	const struct _timing *tm = __gettiming(vimode);
	if (tm == NULL) KEEPON_OUT(1);
	u16 dcr = _viReg[VIREG_DCR];
	if (!(dcr & 0x0001) || (dcr & 0x0002)) KEEPON_OUT(2);

	u16 cur[PREBOOT_NREGS];
	for (u32 i = 0; i < PREBOOT_NREGS; i++) cur[i] = _viReg[preboot_regs[i]];

	if (keepon_holding) {
		bool changed = false;
		for (u32 i = 0; i < PREBOOT_NREGS; i++) {
			if (cur[i] != keepon_ours[i]) {
				keepon_ipl[i] = cur[i];
				changed = true;
			}
		}
		if (!changed) KEEPON_OUT(4);
		if ((keepon_ipl[0] >> 4) != 0) {
			// The IPL has switched its own picture on: give it its registers back.
			keepon_write_ipl_regs();
			keepon_holding = false;
			KEEPON_OUT(5);
		}
	} else {
		if ((cur[0] >> 4) != 0) KEEPON_OUT(3); // picture on, nothing to do
		for (u32 i = 0; i < PREBOOT_NREGS; i++) keepon_ipl[i] = cur[i];
		if (!keepon_first_seen) {
			keepon_first_seen = 1;
			keepon_diag_snap(1); // the IPL's first blanked picture, as it wrote it
		}
	}

	// Only act on exactly what we expect: the IPL's mode, blanked.
	if ((keepon_ipl[0] & 0x0f) != tm->equ) KEEPON_OUT(6);
	s32 lines = keepon_lines(tm, vimode, dispSizeY);
	if (lines < 0) KEEPON_OUT(7);
	u16 timing[5];
	if (!keepon_unblanked(tm, lines, keepon_ipl, timing)) KEEPON_OUT(8);
	u32 wpl = (keepon_ipl[9] >> 8) & 0x7f;
	if (wpl == 0 || wpl * 32 > sizeof(preboot_black_line)) KEEPON_OUT(9);

	if (!keepon_line_ready) {
		for (u32 i = 0; i < sizeof(preboot_black_line) / sizeof(u32); i++) {
			preboot_black_line[i] = VI_YUV_BLACK;
		}
		preboot_flush_dcache(preboot_black_line, sizeof(preboot_black_line));
		keepon_line_ready = true;
	}
	u32 fb = (u32)preboot_black_line & 0x3fffffff; // physical address
	u16 poff = 0;
	if (fb >= 0x01000000) {
		fb >>= 5;
		poff = 1;
	}

	for (u32 i = 0; i < 5; i++) keepon_ours[i] = timing[i];
	keepon_ours[5] = (poff << 12) | ((fb >> 16) & 0xff);
	keepon_ours[6] = fb & 0xffff;
	keepon_ours[7] = (fb >> 16) & 0xff;
	keepon_ours[8] = fb & 0xffff;
	keepon_ours[9] = keepon_ipl[9] & 0xff00; // the IPL's words per line, stride 0

	for (u32 i = PREBOOT_NREGS; i-- > 0;) { // framebuffer first, VTR last
		_viReg[preboot_regs[i]] = keepon_ours[i];
	}
	keepon_stat_applied++;
	keepon_stat_reasons |= 1u << (keepon_holding ? 11 : 10);
	keepon_stat_last = keepon_holding ? 11 : 10;
	keepon_holding = true;
}

// Diagnostics: 1 = stop for good straight after clearing the IPL's framebuffer (before
// pointing the VI at it), 2 = point the VI at it without clearing it first, 3 = stop for
// good straight away, before either (records whether the picture was being held).
u32 keepon_diag = 0;
u32 keepon_diag_was_holding = 0;

static void keepon_diag_stop(void) {
	preboot_irq_disable();
	for (;;) {}
}

bool keepon_take_over(u32 vimode, u16 dispSizeY) {
	keepon_diag_was_holding = keepon_holding;
	if (keepon_diag == 3) keepon_diag_stop();
	if (!keepon_holding) return false;
	keepon_holding = false;

	preboot_timing = __gettiming(vimode);
	s32 lines = preboot_timing ? keepon_lines(preboot_timing, vimode, dispSizeY) : -1;
	if (lines < 0) {
		keepon_write_ipl_regs();
		return false;
	}

	for (u32 i = 0; i < PREBOOT_NREGS; i++) preboot_saved[i] = keepon_ipl[i];
	u32 fb_start = 0, fb_len = 0;
	preboot_handover = preboot_ipl_fb_region(lines, &fb_start, &fb_len);
	preboot_active = true;
	if (!preboot_handover) return true; // black line stays; preboot_signal_end() restores

	// The IPL hasn't drawn anything yet; it renders its first frame over this.
	if (keepon_diag != 2) {
		u32 *p = (u32*)(fb_start | 0x80000000);
		for (u32 i = 0; i < fb_len / 4; i++) {
			p[i] = VI_YUV_BLACK;
		}
		preboot_flush_dcache(p, fb_len);
	}
	if (keepon_diag == 1) keepon_diag_stop();

	u32 msr;
	bool irq_off = preboot_wait_field_start(&msr);
	_viReg[VIREG_TFBL_HI] = keepon_ipl[5];
	_viReg[VIREG_TFBL_LO] = keepon_ipl[6];
	_viReg[VIREG_BFBL_HI] = keepon_ipl[7];
	_viReg[VIREG_BFBL_LO] = keepon_ipl[8];
	_viReg[VIREG_PICCONF] = keepon_ipl[9];
	if (irq_off) preboot_irq_restore(msr);
	return true;
}

// diag_stage 48: 64 words for diag_hex_screen. Row 0: marker, keepon_irq calls << 16 |
// times it put the picture on, the reasons it returned (bit n = reason n), last reason <<
// 24 | was holding at the takeover << 16 | takeover result << 8 | preboot_signal_begin
// result. Row 1: the IPL's video mode, its height << 16 | lines per field, the mode's equ <<
// 16 | active lines, preboot_handover << 24 | preboot_active << 16 | keepon_holding << 8 |
// holding_picture. Then seven sets of 2 rows (registers in pairs, see keepon_set_regs):
// the loader's (pre_main), the IPL's first blanked write, the IPL's latest, Cubiboot's,
// the VI just before the takeover, just after, and half a second into the hold.
void keepon_diag_report(u32 *w, u32 vimode, u16 dispSizeY, u32 took_over, u32 began, u32 holding_picture) {
	const struct _timing *tm = __gettiming(vimode);
	s32 lines = tm ? keepon_lines(tm, vimode, dispSizeY) : -1;
	w[0] = 0x48484848;
	w[1] = (keepon_stat_calls << 16) | (keepon_stat_applied & 0xffff);
	w[2] = keepon_stat_reasons;
	w[3] = (keepon_stat_last << 24) | ((keepon_diag_was_holding & 0xff) << 16) | ((took_over & 0xff) << 8) | (began & 0xff);
	w[4] = vimode;
	w[5] = ((u32)dispSizeY << 16) | ((u32)lines & 0xffff);
	w[6] = tm ? (((u32)tm->equ << 16) | tm->acv) : 0xdeaddead;
	w[7] = ((u32)preboot_handover << 24) | ((u32)preboot_active << 16) | ((u32)keepon_holding << 8) | (holding_picture & 0xff);
	keepon_set_from(0, diag_good_regs, NULL, 59);
	keepon_set_from(2, keepon_ipl, preboot_regs, PREBOOT_NREGS);
	keepon_set_from(3, keepon_ours, preboot_regs, PREBOOT_NREGS);
	for (u32 set = 0; set < KEEPON_SETS; set++) {
		for (u32 k = 0; k < KEEPON_SET_REGS / 2; k++) {
			w[8 + set * 8 + k] = ((u32)keepon_sets[set][k * 2] << 16) | keepon_sets[set][k * 2 + 1];
		}
	}
}

void keepon_release(void) {
	if (!keepon_holding) return;
	keepon_holding = false;
	u32 msr = preboot_irq_disable();
	keepon_write_ipl_regs();
	preboot_irq_restore(msr);
}

// ---------------------------------------------------------------------------------
// Diagnostics: stop here and fill the screen with one colour
//
// For finding how far the IPL gets when it is handed 480p (see diag_stage in main.c).
// Whatever state the VI is in, this puts it back into a known 480p, scans one line of
// the colour for every line (stride 0), and then stops the console for good:
// interrupts off, audio DMA off, an endless loop. The screen keeps showing the colour
// until the console is switched off. The video mode is the loader's, as saved when the
// IPL started (diag_save_good_video), so the TV is known to show it.
// ---------------------------------------------------------------------------------

// In Cubiboot's own low-memory block (below 16 MiB, so the framebuffer registers take a
// plain address).
static u32 diag_line[512] __attribute__((aligned(32), section(".data_lowmem"))); // 2 KiB

// The VI exactly as the loader left it, saved as the IPL starts (diag_save_good_video,
// from pre_main): a 480p picture the TV is known to show. The diagnostic screens go back to
// that rather than setting the VI up from scratch.
static bool diag_good_saved = false;

void diag_save_good_video(void) {
	for (u32 i = 0; i < 59; i++) diag_good_regs[i] = _viReg[i];
	diag_good_saved = true;
}

// KunaiGC: VIInit writes the IPL's own vertical settings (VTR and the pre/post-blanking)
// straight to the VI, before the IPL's VI interrupt handler -- and with it Cubiboot's
// wrapper (keepon_irq) -- is installed, and the TV loses the signal over it. This puts
// those registers back to what the VI had as the IPL started (saved by
// diag_save_good_video from pre_main: the loader's 480p picture, which the TV has locked
// onto), straight away, from the moment VIInit installs its handler. Only acts if the
// saved picture was on and the registers have changed.
bool keepon_undo_vertical(void) {
	if (!diag_good_saved || (diag_good_regs[VIREG_VTR] >> 4) == 0) return false;
	static const u8 vertical[] = { VIREG_PSB_ODD, VIREG_PRB_ODD, VIREG_PSB_EVEN, VIREG_PRB_EVEN, VIREG_VTR };
	bool changed = false;
	for (u32 i = 0; i < sizeof(vertical); i++) {
		if (_viReg[vertical[i]] != diag_good_regs[vertical[i]]) changed = true;
	}
	if (!changed) return false;
	u32 msr = preboot_irq_disable();
	for (u32 i = 0; i < sizeof(vertical); i++) _viReg[vertical[i]] = diag_good_regs[vertical[i]];
	preboot_irq_restore(msr);
	return true;
}

// Show diag_line on every line (stride 0). No reset: the saved timing is written back only
// where it differs from what the VI has now, then the framebuffer and picture registers,
// and the display configuration and clock last.
static void diag_show_line(void) {
	u32 fb = (u32)diag_line & 0x3fffffff; // physical, below 16 MiB
	if (!diag_good_saved) {
		// nothing saved (shouldn't happen): keep whatever timing is running
		for (u32 i = 0; i < 59; i++) diag_good_regs[i] = _viReg[i];
		diag_good_regs[VIREG_PICCONF] = (u16)(40 << 8);
	}

	static const u8 timing[] = { 2, 3, 4, 5, 10, 11, 12, 13, 37, 56, 57, 58 };
	for (u32 i = 0; i < sizeof(timing); i++) {
		u8 r = timing[i];
		if (_viReg[r] != diag_good_regs[r]) _viReg[r] = diag_good_regs[r];
	}

	_viReg[VIREG_TFBL_HI] = (u16)((fb >> 16) & 0xff);
	_viReg[VIREG_TFBL_LO] = (u16)(fb & 0xffff);
	_viReg[VIREG_BFBL_HI] = (u16)((fb >> 16) & 0xff);
	_viReg[VIREG_BFBL_LO] = (u16)(fb & 0xffff);
	_viReg[VIREG_PICCONF] = (u16)(diag_good_regs[VIREG_PICCONF] & 0xff00); // same words per line, stride 0

	_viReg[VIREG_PSB_ODD] = diag_good_regs[VIREG_PSB_ODD];
	_viReg[VIREG_PRB_ODD] = diag_good_regs[VIREG_PRB_ODD];
	_viReg[VIREG_PSB_EVEN] = diag_good_regs[VIREG_PSB_EVEN];
	_viReg[VIREG_PRB_EVEN] = diag_good_regs[VIREG_PRB_EVEN];
	if (diag_good_saved && (diag_good_regs[VIREG_VTR] >> 4) != 0) {
		_viReg[VIREG_VTR] = diag_good_regs[VIREG_VTR];
	}

	if (_viReg[VIREG_DCR] != diag_good_regs[VIREG_DCR]) _viReg[VIREG_DCR] = diag_good_regs[VIREG_DCR];
	if (_viReg[54] != diag_good_regs[54]) _viReg[54] = diag_good_regs[54];
}

void diag_halt(u32 yuv_color) {
	preboot_irq_disable();
	*(vu16*)0xCC005036 &= 0x7fff; // audio DMA off, so whatever was playing doesn't loop

	for (u32 i = 0; i < sizeof(diag_line) / sizeof(diag_line[0]); i++) diag_line[i] = yuv_color;
	preboot_flush_dcache(diag_line, sizeof(diag_line));
	diag_show_line();
	for (;;) {}
}

// Diagnostics: eight vertical stripes, left to right one per group of VI registers, red if
// the IPL's first write to the VI changed that group, green if not (see diag_stage 35 in
// main.c). Same plain 480p and stop as diag_halt().
void diag_stripes_n(u32 changed_mask, u32 count);

void diag_stripes(u32 changed_mask) {
	diag_stripes_n(changed_mask, 8);
}

// Same with `count` stripes (up to 10) across the screen.
void diag_stripes_n(u32 changed_mask, u32 count) {
	preboot_irq_disable();
	*(vu16*)0xCC005036 &= 0x7fff;

	if (count < 1) count = 1;
	if (count > 10) count = 10;
	const u32 words = 320 / count; // 320 words = 640 pixels
	const u32 red = 0x515A51F0, green = 0x91369122, black = VI_YUV_BLACK;
	for (u32 w = 0; w < sizeof(diag_line) / sizeof(diag_line[0]); w++) {
		u32 stripe = w / words;
		u32 within = w % words;
		if (stripe >= count || within >= words - 4) diag_line[w] = black; // gap between stripes
		else diag_line[w] = (changed_mask & (1u << stripe)) ? red : green;
	}
	preboot_flush_dcache(diag_line, sizeof(diag_line));
	diag_show_line();
	for (;;) {}
}

// Diagnostics: show the stripes over a picture that is already on and stable (the preboot
// hold's), by pointing the VI at a line of stripes, stride 0, keeping the IPL's own timing.
// Then stop for good. Returns only if the picture isn't on.
void diag_stripes_over_picture(u32 changed_mask, u32 count) {
	u32 msr = preboot_irq_disable();
	if ((_viReg[VIREG_VTR] >> 4) == 0) { // blanked: nothing to show the stripes in
		preboot_irq_restore(msr);
		return;
	}
	*(vu16*)0xCC005036 &= 0x7fff;

	if (count < 1) count = 1;
	if (count > 10) count = 10;
	u32 wpl = (_viReg[VIREG_PICCONF] >> 8) & 0x7f; // the IPL's words (32 bytes) per line
	if (wpl == 0 || wpl * 8 > sizeof(diag_line) / sizeof(diag_line[0])) wpl = 40;
	u32 line_words = wpl * 8; // u32 words, two pixels each
	const u32 words = line_words / count;
	const u32 red = 0x515A51F0, green = 0x91369122, black = VI_YUV_BLACK;
	for (u32 w = 0; w < sizeof(diag_line) / sizeof(diag_line[0]); w++) {
		u32 stripe = w / words;
		u32 within = w % words;
		if (w >= line_words || stripe >= count || within + 3 >= words) diag_line[w] = black;
		else diag_line[w] = (changed_mask & (1u << stripe)) ? red : green;
	}
	preboot_flush_dcache(diag_line, sizeof(diag_line));

	u32 fb = (u32)diag_line & 0x3fffffff; // physical, below 16 MiB
	u16 picconf = _viReg[VIREG_PICCONF];
	_viReg[VIREG_TFBL_HI] = (u16)((_viReg[VIREG_TFBL_HI] & 0x0f00) | ((fb >> 16) & 0xff)); // keep XOF, no POFF
	_viReg[VIREG_TFBL_LO] = (u16)(fb & 0xffff);
	_viReg[VIREG_BFBL_HI] = (u16)((fb >> 16) & 0xff);
	_viReg[VIREG_BFBL_LO] = (u16)(fb & 0xffff);
	_viReg[VIREG_PICCONF] = (u16)(picconf & 0xff00); // stride 0

	for (;;) {}
}

// Diagnostics: print up to 68 words as hex, four to a row, into the framebuffer the VI is
// showing (the preboot hold's, already black and on screen), then stop for good. A 3x5
// font drawn at 4x: each digit 12x20 pixels.
static const u16 diag_font[16] = { // 3x5, rows top to bottom, 3 bits each (MSB left)
	0x7b6f, 0x2c97, 0x73e7, 0x73cf, 0x5bc9, 0x79cf, 0x79ef, 0x7249,
	0x7bef, 0x7bcf, 0x7bed, 0x6bae, 0x7927, 0x6b6e, 0x79e7, 0x79e4,
};

void diag_hex_screen(const u32 *words, u32 count) {
	preboot_irq_disable();
	*(vu16*)0xCC005036 &= 0x7fff;

	u16 tfbl_hi = _viReg[VIREG_TFBL_HI], tfbl_lo = _viReg[VIREG_TFBL_LO];
	u32 fb = ((u32)(tfbl_hi & 0xff) << 16) | tfbl_lo;
	if ((tfbl_hi >> 12) & 1) fb <<= 5;
	u32 stride = (_viReg[VIREG_PICCONF] & 0xff) * 32; // bytes per line
	u32 width = ((_viReg[VIREG_PICCONF] >> 8) & 0x7f) * 16; // pixels per line
	if (stride == 0 || width < 576 || fb < 0x4000 || fb >= 0x01800000) {
		for (;;) {}
	}
	u32 lines = 440;
	u32 *base = (u32*)(fb | 0x80000000);
	const u32 white = 0xEB80EB80, black = VI_YUV_BLACK;

	for (u32 y = 0; y < lines; y++) {
		u32 *row = (u32*)((u32)base + y * stride);
		for (u32 x = 0; x < width / 2; x++) row[x] = black;
	}

	if (count > 68) count = 68;
	for (u32 i = 0; i < count; i++) {
		u32 col = i % 4, line = i / 4;
		u32 x0 = 8 + col * 144;  // pixels
		u32 y0 = 8 + line * 25;
		for (u32 d = 0; d < 8; d++) {
			u32 nib = (words[i] >> (28 - d * 4)) & 0xf;
			u16 glyph = diag_font[nib];
			for (u32 gy = 0; gy < 5; gy++) {
				for (u32 gx = 0; gx < 3; gx++) {
					if (!((glyph >> ((4 - gy) * 3 + (2 - gx))) & 1)) continue;
					for (u32 py = 0; py < 4; py++) {
						u32 *row = (u32*)((u32)base + (y0 + gy * 4 + py) * stride);
						u32 px = x0 + d * 16 + gx * 4; // even, 4 wide: two words
						row[px / 2] = white;
						row[px / 2 + 1] = white;
					}
				}
			}
		}
	}
	preboot_flush_dcache(base, lines * stride);
	for (;;) {}
}
