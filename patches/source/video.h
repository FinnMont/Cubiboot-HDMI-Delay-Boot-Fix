#include <gctypes.h>
#include <ogc/video_types.h>

void ogc__VIInit(u32 vimode);

// Live black picture during preboot_delay_ms (see video.c). Call begin after the
// IPL's video setup has reached the hardware (a retrace or two in), and end once the
// wait is over; end is only needed when begin returned true.
bool preboot_signal_begin(u32 vimode, u16 dispSizeY);
void preboot_signal_end(void);

// Keeping the picture on through the IPL's own video setup (see video.c): keepon_irq() from
// the VI interrupt wrapper, keepon_take_over() as the preboot hold starts (true: the hold
// has the picture, call preboot_signal_end() when it's over), keepon_release() if the
// hold never comes.
void keepon_irq(u32 vimode, u16 dispSizeY);
bool keepon_take_over(u32 vimode, u16 dispSizeY);
void keepon_release(void);


// Diagnostics (see diag_stage in main.c): set up plain 480p showing one colour, then
// stop the console for good.
void diag_halt(u32 yuv_color);
void diag_stripes(u32 changed_mask);
void diag_stripes_n(u32 changed_mask, u32 count);
void diag_save_good_video(void);
void diag_stripes_over_picture(u32 changed_mask, u32 count);
bool keepon_undo_vertical(void);
void diag_hex_screen(const u32 *words, u32 count);
extern u32 keepon_diag;
extern u32 keepon_diag_was_holding;
void keepon_diag_snap(u32 set);
void keepon_diag_report(u32 *w, u32 vimode, u16 dispSizeY, u32 took_over, u32 began, u32 holding_picture);
