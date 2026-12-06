/* PsyCross LibPress - MDEC stubs.
   NOTE: placeholder implementation: the real MDEC (VLC + IDCT + DMA) is not
   implemented yet. The stubs keep the Driver 1 credits code running with
   zeroed decode buffers; graphics of the decoded photos will be blank.
   Signatures come from include/psx/libpress.h (PsyQ 4.7 API). */
#include <string.h>
#include "psx/libpress.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*DecDCTCallback)(void);

static DecDCTCallback s_in_callback = 0;
static DecDCTCallback s_out_callback = 0;

void DecDCTReset(int mode)
{
	(void)mode;
	s_in_callback = 0;
	s_out_callback = 0;
}

int DecDCTBufSize(u_int *bs)
{
	(void)bs;
	return 0;
}

void DecDCTvlc(u_int *bs, u_int *buf)
{
	(void)bs;
	(void)buf;
}

int DecDCTvlc2(u_long *bs, u_long *buf, DECDCTTAB table)
{
	(void)bs;
	(void)buf;
	(void)table;
	return 0;
}

void DecDCTvlcBuild(u_short *table)
{
	if (table)
		memset(table, 0, sizeof(DECDCTTAB));
}

void DecDCTin(u_int *buf, int mode)
{
	(void)buf;
	(void)mode;
	if (s_in_callback)
		s_in_callback();
}

void DecDCTout(u_int *buf, int size)
{
	/* size is in 32-bit words; clear conservatively, then complete the DMA
	   synchronously so the game's out-callback chain keeps running. */
	if (buf && size > 0 && size < 0x10000)
		memset(buf, 0, (size_t)size * 4);
	if (s_out_callback)
		s_out_callback();
}

int DecDCTinSync(int mode)
{
	(void)mode;
	return 0;
}

int DecDCToutSync(int mode)
{
	(void)mode;
	return 0;
}

int DecDCTinCallback(void (*func)())
{
	s_in_callback = (DecDCTCallback)func;
	return 0;
}

int DecDCToutCallback(void (*func)())
{
	s_out_callback = (DecDCTCallback)func;
	return 0;
}

#ifdef __cplusplus
}
#endif
