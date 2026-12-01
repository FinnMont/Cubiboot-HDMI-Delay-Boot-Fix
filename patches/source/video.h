#include <gctypes.h>
#include <ogc/video_types.h>

void ogc__VIInit(u32 vimode);

// Live black picture during preboot_delay_ms (see video.c). Call begin after the
// IPL's video setup has reached the hardware (a retrace or two in), and end once the
// wait is over; end is only needed when begin returned true.
bool preboot_signal_begin(u32 vimode, u16 dispSizeY);
void preboot_signal_end(void);

// KunaiGC: keep the loader's 480p through the IPL's start-up (see keep_picture_on in
// main.c). Save from pre_main; undo as the IPL installs its VI interrupt handler.
void keepon_save_loader_video(void);
bool keepon_undo_vertical(void);
