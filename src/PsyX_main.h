#ifndef EMULATOR_SETUP_H
#define EMULATOR_SETUP_H

#include "platform.h"

//Disc image filename to load for disc image builds
#define DISC_CUE_FILENAME "IMAGE.CUE"

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

extern unsigned int g_swapTime;
extern int g_vmode;
extern int g_activeKeyboardControllers;

extern int PsyX_Sys_GetVBlankCount();
extern int PsyX_Sys_SetVMode(int mode);

extern void PsyX_ShowScreen24(int x, int y, int w, int h);	// shows a 24 bit display, w 0: black
extern void PsyX_MDEC_Update(void);	// LibPress.c: completes the MDEC transfers and calls their callbacks

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

#endif