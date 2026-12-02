#ifndef LIBPRESS_H
#define LIBPRESS_H

#include "types.h"

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

/* MDEC (libpress) API. NOTE: the VLC table and the vlc2/callback entries are
   from the PsyQ 4.7 libpress.h; this build provides stubs (see src/psx/LibPress.c). */
typedef	u_short DECDCTTAB[34816];

extern void DecDCTReset(int mode);
extern int DecDCTBufSize(u_int* bs);
extern void DecDCTvlc(u_int* bs, u_int*buf);
extern int DecDCTvlc2(u_long* bs, u_long* buf, DECDCTTAB table);
extern void DecDCTvlcBuild(u_short* table);
extern void DecDCTin(u_int* buf, int mode);
extern void DecDCTout(u_int* buf, int size);
extern int DecDCTinSync( int mode) ;
extern int DecDCToutSync( int mode) ;
extern int DecDCTinCallback(void (*func)());
extern int DecDCToutCallback(void (*func)());

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

	
#endif
