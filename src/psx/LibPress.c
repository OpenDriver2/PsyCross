/* PsyCross LibPress - the MDEC (movie decoder) in software.

   DecDCTvlc2 unpacks a bitstream of version 2 or 3 into the run / level halfwords of the MDEC; DecDCTin hands
   them over, DecDCTout takes the next pixels. The run / level data is, as on the PSX:
     a word: its size in words | 0x3800 << 16 (the MDEC command, DecDCTin sets its mode bits);
     for each block: quantisation scale << 10 | DC, then run << 10 | level (10 bits, signed), 0xFE00.
   A macroblock is the 8 x 8 blocks Cr, Cb, Y top left, top right, bottom left, bottom right, and comes out
   as 16 x 16 pixels line by line.

   The transfers are not done by DecDCTout itself: as with the DMA of the PSX the callback comes later, from
   PsyX_MDEC_Update (VSync, PsyX_EndScene) or DecDCToutSync, always on the thread of the game.

   NOTE: DecDCTvlc always unpacks the whole frame, whatever DecDCTvlcSize says. */
#include <math.h>
#include <string.h>

#include "psx/libpress.h"

#include "../PsyX_main.h"
#include "PsyX/PsyX_public.h"

#define MDEC_MAGIC			0x3800
#define MDEC_CMD_16BIT		0x08000000	/* 0: 24 bit pixels */
#define MDEC_CMD_STP		0x02000000	/* bit 15 set in the 16 bit pixels */
#define MDEC_END_OF_BLOCK	0xFE00
#define MDEC_END_OF_FRAME	0x1FF		/* in place of a DC, version 2 */
#define MDEC_END_OF_FRAME3	0x3FF		/* in place of the first DC of a macroblock, version 3 */
#define MDEC_DC_SIZES		9			/* a DC difference of version 3 has 0..8 bits */
#define MDEC_BLOCK			64			/* coefficients of a block */
#define MDEC_VLC_BITS		16			/* the longest code, without its sign */
#define MDEC_PI				3.14159265358979

typedef struct
{
	u_char length;
	u_char code;
	u_char run;
	u_char level;
} MDEC_CODE;

typedef struct
{
	const u_short* data;	/* the next halfword */
	u_int value;			/* the next bits, from the high one */
	int count;				/* valid bits in value */
} MDEC_BITS;

typedef void (*MDEC_CALLBACK)(void);

/* the run / level codes of MPEG-1 (ISO 11172-2, table B.14) without the sign bit, the end of block (10)
   and the escape (000001) */
static const MDEC_CODE s_codes[111] =
{
	{ 2, 0x03, 0, 1 }, { 3, 0x03, 1, 1 }, { 4, 0x04, 0, 2 }, { 4, 0x05, 2, 1 },
	{ 5, 0x05, 0, 3 }, { 5, 0x07, 3, 1 }, { 5, 0x06, 4, 1 }, { 6, 0x06, 1, 2 },
	{ 6, 0x07, 5, 1 }, { 6, 0x05, 6, 1 }, { 6, 0x04, 7, 1 }, { 7, 0x06, 0, 4 },
	{ 7, 0x04, 2, 2 }, { 7, 0x07, 8, 1 }, { 7, 0x05, 9, 1 }, { 8, 0x26, 0, 5 },
	{ 8, 0x21, 0, 6 }, { 8, 0x25, 1, 3 }, { 8, 0x24, 3, 2 }, { 8, 0x27, 10, 1 },
	{ 8, 0x23, 11, 1 }, { 8, 0x22, 12, 1 }, { 8, 0x20, 13, 1 }, { 10, 0x0A, 0, 7 },
	{ 10, 0x0C, 1, 4 }, { 10, 0x0B, 2, 3 }, { 10, 0x0F, 4, 2 }, { 10, 0x09, 5, 2 },
	{ 10, 0x0E, 14, 1 }, { 10, 0x0D, 15, 1 }, { 10, 0x08, 16, 1 }, { 12, 0x1D, 0, 8 },
	{ 12, 0x18, 0, 9 }, { 12, 0x13, 0, 10 }, { 12, 0x10, 0, 11 }, { 12, 0x1B, 1, 5 },
	{ 12, 0x14, 2, 4 }, { 12, 0x1C, 3, 3 }, { 12, 0x12, 4, 3 }, { 12, 0x1E, 6, 2 },
	{ 12, 0x15, 7, 2 }, { 12, 0x11, 8, 2 }, { 12, 0x1F, 17, 1 }, { 12, 0x1A, 18, 1 },
	{ 12, 0x19, 19, 1 }, { 12, 0x17, 20, 1 }, { 12, 0x16, 21, 1 }, { 13, 0x1A, 0, 12 },
	{ 13, 0x19, 0, 13 }, { 13, 0x18, 0, 14 }, { 13, 0x17, 0, 15 }, { 13, 0x16, 1, 6 },
	{ 13, 0x15, 1, 7 }, { 13, 0x14, 2, 5 }, { 13, 0x13, 3, 4 }, { 13, 0x12, 5, 3 },
	{ 13, 0x11, 9, 2 }, { 13, 0x10, 10, 2 }, { 13, 0x1F, 22, 1 }, { 13, 0x1E, 23, 1 },
	{ 13, 0x1D, 24, 1 }, { 13, 0x1C, 25, 1 }, { 13, 0x1B, 26, 1 }, { 14, 0x1F, 0, 16 },
	{ 14, 0x1E, 0, 17 }, { 14, 0x1D, 0, 18 }, { 14, 0x1C, 0, 19 }, { 14, 0x1B, 0, 20 },
	{ 14, 0x1A, 0, 21 }, { 14, 0x19, 0, 22 }, { 14, 0x18, 0, 23 }, { 14, 0x17, 0, 24 },
	{ 14, 0x16, 0, 25 }, { 14, 0x15, 0, 26 }, { 14, 0x14, 0, 27 }, { 14, 0x13, 0, 28 },
	{ 14, 0x12, 0, 29 }, { 14, 0x11, 0, 30 }, { 14, 0x10, 0, 31 }, { 15, 0x18, 0, 32 },
	{ 15, 0x17, 0, 33 }, { 15, 0x16, 0, 34 }, { 15, 0x15, 0, 35 }, { 15, 0x14, 0, 36 },
	{ 15, 0x13, 0, 37 }, { 15, 0x12, 0, 38 }, { 15, 0x11, 0, 39 }, { 15, 0x10, 0, 40 },
	{ 15, 0x1F, 1, 8 }, { 15, 0x1E, 1, 9 }, { 15, 0x1D, 1, 10 }, { 15, 0x1C, 1, 11 },
	{ 15, 0x1B, 1, 12 }, { 15, 0x1A, 1, 13 }, { 15, 0x19, 1, 14 }, { 16, 0x13, 1, 15 },
	{ 16, 0x12, 1, 16 }, { 16, 0x11, 1, 17 }, { 16, 0x10, 1, 18 }, { 16, 0x14, 6, 3 },
	{ 16, 0x1A, 11, 2 }, { 16, 0x19, 12, 2 }, { 16, 0x18, 13, 2 }, { 16, 0x17, 14, 2 },
	{ 16, 0x16, 15, 2 }, { 16, 0x15, 16, 2 }, { 16, 0x1F, 27, 1 }, { 16, 0x1E, 28, 1 },
	{ 16, 0x1D, 29, 1 }, { 16, 0x1C, 30, 1 }, { 16, 0x1B, 31, 1 },
};

/* version 3: the codes before a DC difference, by its size in bits; [0] for Cr and Cb, [1] for Y
   (ISO 11172-2, tables B.5b and B.5a) */
static const struct { u_char length; u_char code; } s_dcCodes[2][MDEC_DC_SIZES] =
{
	{ { 2, 0x00 }, { 2, 0x01 }, { 2, 0x02 }, { 3, 0x06 }, { 4, 0x0E }, { 5, 0x1E }, { 6, 0x3E }, { 7, 0x7E }, { 8, 0xFE } },
	{ { 3, 0x04 }, { 2, 0x00 }, { 2, 0x01 }, { 3, 0x05 }, { 3, 0x06 }, { 4, 0x0E }, { 5, 0x1E }, { 6, 0x3E }, { 7, 0x7E } },
};

/* the default quantisation matrix of the MDEC, by the place of the coefficient */
static const u_char s_quant[MDEC_BLOCK] =
{
	2, 16, 19, 22, 26, 27, 29, 34,
	16, 16, 22, 24, 27, 29, 34, 37,
	19, 22, 26, 27, 29, 34, 34, 38,
	22, 22, 26, 27, 29, 34, 37, 40,
	22, 26, 27, 29, 32, 35, 40, 48,
	26, 27, 29, 32, 35, 40, 48, 58,
	26, 27, 29, 34, 38, 46, 56, 69,
	27, 29, 35, 38, 46, 56, 69, 83,
};

/* the place of each coefficient of the stream */
static const u_char s_zigzag[MDEC_BLOCK] =
{
	0, 1, 8, 16, 9, 2, 3, 10,
	17, 24, 32, 25, 18, 11, 4, 5,
	12, 19, 26, 33, 40, 48, 41, 34,
	27, 20, 13, 6, 7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36,
	29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46,
	53, 60, 61, 54, 47, 55, 62, 63,
};

static MDEC_CODE s_lookup[1 << MDEC_VLC_BITS];	/* by the next 16 bits; length 0: no code */
static float s_cos[8][8];						/* [sample][coefficient] */
static int s_tablesReady = 0;

static const u_short* s_in = NULL;				/* the run / level data left */
static const u_short* s_inEnd = NULL;
static u_int s_command = 0;
static int s_inBusy = 0;						/* DecDCTin not completed yet */

static u_char* s_out = NULL;					/* the DecDCTout not done yet, NULL: none */
static int s_outSize = 0;						/* in bytes */

static u_char s_pixels[16 * 16 * 3];			/* the macroblock being read */
static int s_pixelsSize = 0;
static int s_pixelsPos = 0;

static int s_updating = 0;
static MDEC_CALLBACK s_inCallback = NULL;
static MDEC_CALLBACK s_outCallback = NULL;

static void MDEC_InitTables(void)
{
	int i, j;

	if (s_tablesReady)
		return;

	for (i = 0; i < (int)(sizeof(s_codes) / sizeof(s_codes[0])); i++)
	{
		const MDEC_CODE* code = &s_codes[i];
		const int first = code->code << (MDEC_VLC_BITS - code->length);

		for (j = 0; j < 1 << (MDEC_VLC_BITS - code->length); j++)
			s_lookup[first + j] = *code;
	}

	for (i = 0; i < 8; i++)
	{
		for (j = 0; j < 8; j++)
			s_cos[i][j] = (float)(j == 0 ? sqrt(0.125) : 0.5 * cos((2 * i + 1) * j * MDEC_PI / 16.0));
	}

	s_tablesReady = 1;
}

/* the next count bits (16 at most), not taken */
static int MDEC_PeekBits(MDEC_BITS* bits, int count)
{
	if (bits->count < count)
	{
		bits->value |= (u_int)*bits->data++ << (16 - bits->count);
		bits->count += 16;
	}

	return (int)(bits->value >> (32 - count));
}

static int MDEC_GetBits(MDEC_BITS* bits, int count)
{
	const int value = MDEC_PeekBits(bits, count);

	bits->value <<= count;
	bits->count -= count;

	return value;
}

/* version 3: adds the next difference to the DC of the last block of the colour; 0: no such code */
static int MDEC_AddDCDifference(MDEC_BITS* bits, int luma, int* dc)
{
	int size;

	for (size = 0; size < MDEC_DC_SIZES; size++)
	{
		const int length = s_dcCodes[luma][size].length;

		if (MDEC_PeekBits(bits, length) != s_dcCodes[luma][size].code)
			continue;

		MDEC_GetBits(bits, length);

		if (size > 0)
		{
			int value = MDEC_GetBits(bits, size);

			/* the lower half are the negative ones */
			if (value < 1 << (size - 1))
				value -= (1 << size) - 1;

			*dc += value * 4;
		}

		return 1;
	}

	return 0;
}

static int MDEC_Signed10(int value)
{
	value &= 0x3FF;
	return value >= 512 ? value - 1024 : value;
}

/* the inverse cosine transform, along the lines and then the columns */
static void MDEC_InverseDCT(const float* in, float* out)
{
	float temp[MDEC_BLOCK];
	int x, y, i;

	for (y = 0; y < 8; y++)
	{
		for (x = 0; x < 8; x++)
		{
			float sum = 0.0f;

			for (i = 0; i < 8; i++)
				sum += s_cos[x][i] * in[y * 8 + i];

			temp[y * 8 + x] = sum;
		}
	}

	for (y = 0; y < 8; y++)
	{
		for (x = 0; x < 8; x++)
		{
			float sum = 0.0f;

			for (i = 0; i < 8; i++)
				sum += s_cos[y][i] * temp[i * 8 + x];

			out[y * 8 + x] = sum;
		}
	}
}

/* skips the padding between the blocks; 0: no data left */
static int MDEC_HasInput(void)
{
	while (s_in < s_inEnd && *s_in == MDEC_END_OF_BLOCK)
		s_in++;

	return s_in < s_inEnd;
}

/* the 64 samples of the next block, zeros without data */
static void MDEC_DecodeBlock(float* out)
{
	float block[MDEC_BLOCK];
	int scale;
	int i;

	memset(block, 0, sizeof(block));

	if (MDEC_HasInput())
	{
		scale = *s_in >> 10;
		block[0] = (float)(MDEC_Signed10(*s_in) * s_quant[0]);
		s_in++;

		/* 0xFE00 has the run 63, so it ends the block like any run past it */
		for (i = 0; s_in < s_inEnd; )
		{
			const int word = *s_in++;
			int place;

			i += (word >> 10) + 1;

			if (i >= MDEC_BLOCK)
				break;

			place = s_zigzag[i];
			block[place] = (float)(MDEC_Signed10(word) * s_quant[place] * scale) / 8.0f;
		}
	}

	MDEC_InverseDCT(block, out);
}

static int MDEC_Colour8(float value)
{
	if (value <= 0.0f)
		return 0;

	return value >= 255.0f ? 255 : (int)(value + 0.5f);
}

static int MDEC_Colour5(float value)
{
	int colour;

	if (value <= 0.0f)
		return 0;

	colour = (int)(value + 4.0f) >> 3;

	return colour > 31 ? 31 : colour;
}

/* the next macroblock to s_pixels */
static void MDEC_DecodeMacroblock(void)
{
	float block[6][MDEC_BLOCK];
	u_char* out = s_pixels;
	int x, y, i;

	for (i = 0; i < 6; i++)
		MDEC_DecodeBlock(block[i]);

	for (y = 0; y < 16; y++)
	{
		for (x = 0; x < 16; x++)
		{
			const float luma = block[2 + (y >> 3) * 2 + (x >> 3)][(y & 7) * 8 + (x & 7)] + 128.0f;
			const float cr = block[0][(y >> 1) * 8 + (x >> 1)];
			const float cb = block[1][(y >> 1) * 8 + (x >> 1)];
			const float r = luma + 1.402f * cr;
			const float g = luma - 0.3437f * cb - 0.7143f * cr;
			const float b = luma + 1.772f * cb;

			if (s_command & MDEC_CMD_16BIT)
			{
				int colour = MDEC_Colour5(r) | (MDEC_Colour5(g) << 5) | (MDEC_Colour5(b) << 10);

				if (s_command & MDEC_CMD_STP)
					colour |= 0x8000;

				*out++ = (u_char)colour;
				*out++ = (u_char)(colour >> 8);
			}
			else
			{
				*out++ = (u_char)MDEC_Colour8(r);
				*out++ = (u_char)MDEC_Colour8(g);
				*out++ = (u_char)MDEC_Colour8(b);
			}
		}
	}

	s_pixelsSize = (int)(out - s_pixels);
	s_pixelsPos = 0;
}

/* does the transfers asked for, with those their callbacks ask for */
void PsyX_MDEC_Update(void)
{
	if (s_updating)		/* called by a callback */
		return;

	s_updating = 1;

	/* an output without data waits for DecDCTin */
	while (s_out && (s_pixelsPos < s_pixelsSize || MDEC_HasInput()))
	{
		while (s_outSize > 0)
		{
			int size;

			if (s_pixelsPos == s_pixelsSize)
				MDEC_DecodeMacroblock();

			size = s_pixelsSize - s_pixelsPos;

			if (size > s_outSize)
				size = s_outSize;

			memcpy(s_out, s_pixels + s_pixelsPos, size);
			s_pixelsPos += size;
			s_out += size;
			s_outSize -= size;
		}

		s_out = NULL;

		if (s_outCallback)
			s_outCallback();
	}

	if (s_inBusy && !MDEC_HasInput())
	{
		s_inBusy = 0;

		if (s_inCallback)
			s_inCallback();
	}

	s_updating = 0;
}

void DecDCTReset(int mode)
{
	s_in = s_inEnd = NULL;
	s_inBusy = 0;
	s_out = NULL;
	s_outSize = 0;
	s_pixelsSize = 0;
	s_pixelsPos = 0;

	if (mode == 0)
	{
		s_inCallback = NULL;
		s_outCallback = NULL;
	}
}

/* the size of the run / level data in words, without the first one */
int DecDCTBufSize(u_long* bs)
{
	return *(u_short*)bs;
}

/* size: the most words DecDCTvlc unpacks in one call, 0: all */
int DecDCTvlcSize(int size)
{
	static int s_vlcSize = 0;
	const int old = s_vlcSize;

	s_vlcSize = size;
	return old;
}

int DecDCTvlc(u_long* bs, u_long* buf)
{
	return DecDCTvlc2(bs, buf, NULL);
}

/* NOTE: the table of DecDCTvlcBuild is not used. Returns 0: all of the stream is unpacked. */
int DecDCTvlc2(u_long* bs, u_long* buf, DECDCTTAB table)
{
	const u_short* header = (const u_short*)bs;
	u_short* out = (u_short*)buf;
	u_short* end;
	MDEC_BITS bits;
	int scale;
	int lastDC[3] = { 0, 0, 0 };	/* version 3: of Cr, Cb and Y */
	int block = 0;					/* of the macroblock */

	(void)table;

	MDEC_InitTables();

	*(u_int*)buf = *(const u_int*)bs;
	out += 2;
	end = out + header[0] * 2;

	if (header[1] != MDEC_MAGIC || (header[3] != 2 && header[3] != 3))
	{
		eprinterr("unsupported bitstream (id %x, version %d)\n", header[1], header[3]);
	}
	else
	{
		scale = header[2] << 10;
		bits.data = header + 4;
		bits.value = 0;
		bits.count = 0;

		while (out < end)
		{
			int dc;

			if (header[3] == 2)
			{
				dc = MDEC_GetBits(&bits, 10);

				if (dc == MDEC_END_OF_FRAME)
					break;
			}
			else
			{
				const int colour = block < 2 ? block : 2;

				if (block == 0 && MDEC_PeekBits(&bits, 10) == MDEC_END_OF_FRAME3)
					break;

				if (!MDEC_AddDCDifference(&bits, colour == 2, &lastDC[colour]))
				{
					eprinterr("bad DC code in the bitstream\n");
					break;
				}

				dc = lastDC[colour] & 0x3FF;
				block = (block + 1) % 6;
			}

			*out++ = (u_short)(scale | dc);

			while (out < end)
			{
				const MDEC_CODE* code;
				int level;

				if (MDEC_PeekBits(&bits, 2) == 2)		/* the end of the block */
				{
					MDEC_GetBits(&bits, 2);
					*out++ = MDEC_END_OF_BLOCK;
					break;
				}

				if (MDEC_PeekBits(&bits, 6) == 1)		/* the escape: the run and the level as they are */
				{
					MDEC_GetBits(&bits, 6);
					*out++ = (u_short)MDEC_GetBits(&bits, 16);
					continue;
				}

				code = &s_lookup[MDEC_PeekBits(&bits, MDEC_VLC_BITS)];

				if (code->length == 0)
				{
					eprinterr("bad code in the bitstream\n");
					end = out;
					break;
				}

				MDEC_GetBits(&bits, code->length);
				level = MDEC_GetBits(&bits, 1) ? -code->level : code->level;
				*out++ = (u_short)((code->run << 10) | (level & 0x3FF));
			}
		}
	}

	/* the rest is padding, also after a bad stream */
	end = (u_short*)buf + 2 + *(u_short*)buf * 2;

	while (out < end)
		*out++ = MDEC_END_OF_BLOCK;

	return 0;
}

/* NOTE: DecDCTvlc2 has its own table, this one stays empty */
void DecDCTvlcBuild(u_short* table)
{
	(void)table;
}

/* mode bit 0: 24 bit pixels, bit 1: bit 15 set in the 16 bit ones */
void DecDCTin(u_long* buf, int mode)
{
	u_int* command = (u_int*)buf;

	MDEC_InitTables();
	PsyX_MDEC_Update();		/* what still needs the last data */

	if (mode & 1)
		*command &= ~MDEC_CMD_16BIT;
	else
		*command |= MDEC_CMD_16BIT;

	if (mode & 2)
		*command |= MDEC_CMD_STP;
	else
		*command &= ~MDEC_CMD_STP;

	s_command = *command;
	s_in = (const u_short*)(command + 1);
	s_inEnd = s_in + (s_command & 0xFFFF) * 2;
	s_inBusy = 1;
	s_pixelsSize = 0;
	s_pixelsPos = 0;
}

/* size: in 32 bit words */
void DecDCTout(u_long* buf, int size)
{
	PsyX_MDEC_Update();		/* the last one */

	s_out = (u_char*)buf;
	s_outSize = size * 4;
}

int DecDCTinSync(int mode)
{
	(void)mode;

	PsyX_MDEC_Update();
	return 0;
}

int DecDCToutSync(int mode)
{
	(void)mode;

	PsyX_MDEC_Update();
	return 0;
}

int DecDCTinCallback(void (*func)())
{
	const int old = (int)(size_t)s_inCallback;

	s_inCallback = (MDEC_CALLBACK)func;
	return old;
}

int DecDCToutCallback(void (*func)())
{
	const int old = (int)(size_t)s_outCallback;

	s_outCallback = (MDEC_CALLBACK)func;
	return old;
}
