#include "PsyX_SPUReverb.h"

#include "psx/types.h"
#include "psx/libspu.h"

#include <math.h>
#include <string.h>
#include <stdlib.h>

// The registers of the reverb unit, 0x1F801DC0 - 0x1F801DFE. d: distances, m: addresses in the work area,
// both in units of 8 bytes; v: volumes, 0x8000 is -1. SAME, DIFF: the reflections off the wall of the same
// and of the opposite side; COMB: the early echo; APF: the all pass filters (the late reverb)
typedef struct
{
	u_short dAPF1, dAPF2;
	short vIIR;
	short vCOMB1, vCOMB2, vCOMB3, vCOMB4;
	short vWALL;
	short vAPF1, vAPF2;
	u_short mLSAME, mRSAME;
	u_short mLCOMB1, mRCOMB1;
	u_short mLCOMB2, mRCOMB2;
	u_short dLSAME, dRSAME;
	u_short mLDIFF, mRDIFF;
	u_short mLCOMB3, mRCOMB3;
	u_short mLCOMB4, mRCOMB4;
	u_short dLDIFF, dRDIFF;
	u_short mLAPF1, mRAPF1;
	u_short mLAPF2, mRAPF2;
	short vLIN, vRIN;
} SPUReverbRegs;

#define NUM_REVERB_REGS			32
#define REVERB_RATE_DIVIDER		2		// the unit runs at 22050 Hz
#define REVERB_ADDR_SAMPLES		4		// 16 bit samples in a unit of the addresses

// the start of the work area (it ends with the SPU memory), in units of 8 bytes
static const u_short s_reverbWorkAreas[SPU_REV_MODE_MAX] =
{
	0xFFFE, 0xFB28, 0xFC18, 0xF6F8, 0xF204, 0xEA44, 0xE128, 0xCFF8, 0xCFF8, 0xF880
};

// what libspu sets for the modes, in the order of SPUReverbRegs
static const u_short s_reverbModes[SPU_REV_MODE_MAX][NUM_REVERB_REGS] =
{
	// SPU_REV_MODE_OFF
	{ 0 },
	// SPU_REV_MODE_ROOM
	{
		0x007D, 0x005B, 0x6D80, 0x54B8, 0xBED0, 0x0000, 0x0000, 0xBA80, 0x5800, 0x5300, 0x04D6, 0x0333, 0x03F0, 0x0227, 0x0374, 0x01EF,
		0x0334, 0x01B5, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x01B4, 0x0136, 0x00B8, 0x005C, 0x8000, 0x8000
	},
	// SPU_REV_MODE_STUDIO_A
	{
		0x0033, 0x0025, 0x70F0, 0x4FA8, 0xBCE0, 0x4410, 0xC0F0, 0x9C00, 0x5280, 0x4EC0, 0x03E4, 0x031B, 0x03A4, 0x02AF, 0x0372, 0x0266,
		0x031C, 0x025D, 0x025C, 0x018E, 0x022F, 0x0135, 0x01D2, 0x00B7, 0x018F, 0x00B5, 0x00B4, 0x0080, 0x004C, 0x0026, 0x8000, 0x8000
	},
	// SPU_REV_MODE_STUDIO_B
	{
		0x00B1, 0x007F, 0x70F0, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0xB4C0, 0x5280, 0x4EC0, 0x0904, 0x076B, 0x0824, 0x065F, 0x07A2, 0x0616,
		0x076C, 0x05ED, 0x05EC, 0x042E, 0x050F, 0x0305, 0x0462, 0x02B7, 0x042F, 0x0265, 0x0264, 0x01B2, 0x0100, 0x0080, 0x8000, 0x8000
	},
	// SPU_REV_MODE_STUDIO_C
	{
		0x00E3, 0x00A9, 0x6F60, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0xA680, 0x5680, 0x52C0, 0x0DFB, 0x0B58, 0x0D09, 0x0A3C, 0x0BD9, 0x0973,
		0x0B59, 0x08DA, 0x08D9, 0x05E9, 0x07EC, 0x04B0, 0x06EF, 0x03D2, 0x05EA, 0x031D, 0x031C, 0x0238, 0x0154, 0x00AA, 0x8000, 0x8000
	},
	// SPU_REV_MODE_HALL
	{
		0x01A5, 0x0139, 0x6000, 0x5000, 0x4C00, 0xB800, 0xBC00, 0xC000, 0x6000, 0x5C00, 0x15BA, 0x11BB, 0x14C2, 0x10BD, 0x11BC, 0x0DC1,
		0x11C0, 0x0DC3, 0x0DC0, 0x09C1, 0x0BC4, 0x07C1, 0x0A00, 0x06CD, 0x09C2, 0x05C1, 0x05C0, 0x041A, 0x0274, 0x013A, 0x8000, 0x8000
	},
	// SPU_REV_MODE_SPACE
	{
		0x033D, 0x0231, 0x7E00, 0x5000, 0xB400, 0xB000, 0x4C00, 0xB000, 0x6000, 0x5400, 0x1ED6, 0x1A31, 0x1D14, 0x183B, 0x1BC2, 0x16B2,
		0x1A32, 0x15EF, 0x15EE, 0x1055, 0x1334, 0x0F2D, 0x11F6, 0x0C5D, 0x1056, 0x0AE1, 0x0AE0, 0x07A2, 0x0464, 0x0232, 0x8000, 0x8000
	},
	// SPU_REV_MODE_ECHO
	{
		0x0001, 0x0001, 0x7FFF, 0x7FFF, 0x0000, 0x0000, 0x0000, 0x8100, 0x0000, 0x0000, 0x1FFF, 0x0FFF, 0x1005, 0x0005, 0x0000, 0x0000,
		0x1005, 0x0005, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x1004, 0x1002, 0x0004, 0x0002, 0x8000, 0x8000
	},
	// SPU_REV_MODE_DELAY
	{
		0x0001, 0x0001, 0x7FFF, 0x7FFF, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x1FFF, 0x0FFF, 0x1005, 0x0005, 0x0000, 0x0000,
		0x1005, 0x0005, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x1004, 0x1002, 0x0004, 0x0002, 0x8000, 0x8000
	},
	// SPU_REV_MODE_PIPE
	{
		0x0017, 0x0013, 0x70F0, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0x8500, 0x5F80, 0x54C0, 0x0371, 0x02AF, 0x02E5, 0x01DF, 0x02B0, 0x01D7,
		0x0358, 0x026A, 0x01D6, 0x011E, 0x012D, 0x00B1, 0x011F, 0x0059, 0x01A0, 0x00E3, 0x0058, 0x0040, 0x0028, 0x0014, 0x8000, 0x8000
	},
};

// the low pass filter before and after the unit, for the change of the rate
#define FIR_SIZE	39

static const short s_resampleFilter[FIR_SIZE] =
{
	-0x0001, 0x0000, 0x0002, 0x0000, -0x000A, 0x0000, 0x0023, 0x0000, -0x0067, 0x0000,
	0x010A, 0x0000, -0x0268, 0x0000, 0x0534, 0x0000, -0x0B90, 0x0000, 0x2806, 0x4000,
	0x2806, 0x0000, -0x0B90, 0x0000, 0x0534, 0x0000, -0x0268, 0x0000, 0x010A, 0x0000,
	-0x0067, 0x0000, 0x0023, 0x0000, -0x000A, 0x0000, 0x0002, 0x0000, -0x0001
};

#define UNIT_RESPONSE_MAX	((SPU_REVERB_RESPONSE_MAX - FIR_SIZE * 2) / REVERB_RATE_DIVIDER)

// where the response ends: what is left of it is below this part of the peak (-60 dB)
#define RESPONSE_END_LEVEL	0.001f

// a response longer than the buffer (ECHO) fades out
#define RESPONSE_FADE		(UNIT_RESPONSE_MAX / 8)

// a ring, the addresses move with each step
typedef struct
{
	float* samples;
	int size;
	int pos;
} ReverbWorkArea;

static float& WorkSample(ReverbWorkArea& area, int addr, int offset = 0)
{
	int idx = (area.pos + addr * REVERB_ADDR_SAMPLES + offset) % area.size;

	if (idx < 0)
		idx += area.size;

	return area.samples[idx];
}

static float Volume(short value)
{
	return (float)value / 32768.0f;
}

// a reflection: what comes in and the echo at dist, through a low pass filter
static void Reflect(ReverbWorkArea& area, const SPUReverbRegs& regs, float in, int addr, int dist)
{
	const float last = WorkSample(area, addr, -1);
	const float echo = WorkSample(area, dist) * Volume(regs.vWALL);

	WorkSample(area, addr) = (in + echo - last) * Volume(regs.vIIR) + last;
}

static float AllPass(ReverbWorkArea& area, float in, int addr, int dist, short vol)
{
	const float delayed = WorkSample(area, addr - dist);
	const float out = in - delayed * Volume(vol);

	WorkSample(area, addr) = out;

	return out * Volume(vol) + delayed;
}

static void StepReverb(ReverbWorkArea& area, const SPUReverbRegs& regs, float in, float* left, float* right)
{
	const float inLeft = in * Volume(regs.vLIN);
	const float inRight = in * Volume(regs.vRIN);

	Reflect(area, regs, inLeft, regs.mLSAME, regs.dLSAME);
	Reflect(area, regs, inRight, regs.mRSAME, regs.dRSAME);
	Reflect(area, regs, inLeft, regs.mLDIFF, regs.dRDIFF);
	Reflect(area, regs, inRight, regs.mRDIFF, regs.dLDIFF);

	*left = WorkSample(area, regs.mLCOMB1) * Volume(regs.vCOMB1) + WorkSample(area, regs.mLCOMB2) * Volume(regs.vCOMB2) +
			WorkSample(area, regs.mLCOMB3) * Volume(regs.vCOMB3) + WorkSample(area, regs.mLCOMB4) * Volume(regs.vCOMB4);
	*right = WorkSample(area, regs.mRCOMB1) * Volume(regs.vCOMB1) + WorkSample(area, regs.mRCOMB2) * Volume(regs.vCOMB2) +
			WorkSample(area, regs.mRCOMB3) * Volume(regs.vCOMB3) + WorkSample(area, regs.mRCOMB4) * Volume(regs.vCOMB4);

	*left = AllPass(area, *left, regs.mLAPF1, regs.dAPF1, regs.vAPF1);
	*right = AllPass(area, *right, regs.mRAPF1, regs.dAPF1, regs.vAPF1);
	*left = AllPass(area, *left, regs.mLAPF2, regs.dAPF2, regs.vAPF2);
	*right = AllPass(area, *right, regs.mRAPF2, regs.dAPF2, regs.vAPF2);

	area.pos = (area.pos + 1) % area.size;
}

static void GetReverbRegs(SPUReverbRegs* regs, int mode, int delay, int feedback)
{
	memcpy(regs, s_reverbModes[mode], sizeof(SPUReverbRegs));

	if (mode != SPU_REV_MODE_ECHO && mode != SPU_REV_MODE_DELAY)
		return;

	// as SpuSetReverbModeParam of libspu
	const int dist = (delay << 12) / SPU_REVERB_PARAM_MAX;

	regs->mLSAME = (delay << 13) / SPU_REVERB_PARAM_MAX - regs->dAPF1;
	regs->mRSAME = dist - regs->dAPF2;
	regs->dLSAME = regs->dRSAME + dist;
	regs->mLCOMB1 = regs->mRCOMB1 + dist;
	regs->mRAPF1 = regs->mRAPF2 + dist;
	regs->mLAPF1 = regs->mLAPF2 + dist;
	regs->vWALL = (short)(0x8100 * feedback / SPU_REVERB_PARAM_MAX);
}

// The response of the unit at its own rate, returns the length
static int GetUnitResponse(int mode, const SPUReverbRegs& regs, float* out)
{
	ReverbWorkArea area;
	float peak = 0.0f;
	int length = 0;

	area.size = (0x10000 - s_reverbWorkAreas[mode]) * REVERB_ADDR_SAMPLES;
	area.pos = 0;
	area.samples = (float*)calloc(area.size, sizeof(float));

	if (!area.samples)
		return 0;

	for (int i = 0; i < UNIT_RESPONSE_MAX; i++)
	{
		StepReverb(area, regs, i == 0 ? 1.0f : 0.0f, &out[i * 2], &out[i * 2 + 1]);

		peak = fmaxf(peak, fmaxf(fabsf(out[i * 2]), fabsf(out[i * 2 + 1])));
	}

	free(area.samples);

	for (int i = 0; i < UNIT_RESPONSE_MAX; i++)
	{
		if (fmaxf(fabsf(out[i * 2]), fabsf(out[i * 2 + 1])) > peak * RESPONSE_END_LEVEL)
			length = i + 1;
	}

	if (length > UNIT_RESPONSE_MAX - RESPONSE_FADE)
	{
		length = UNIT_RESPONSE_MAX;

		for (int i = 0; i < RESPONSE_FADE; i++)
		{
			const float fade = (float)i / (float)RESPONSE_FADE;

			out[(length - 1 - i) * 2] *= fade;
			out[(length - 1 - i) * 2 + 1] *= fade;
		}
	}

	return length;
}

int PsyX_SPUReverb_GetResponse(int mode, int delay, int feedback, float* out)
{
	SPUReverbRegs regs;
	float filter[FIR_SIZE * 2 - 1];
	float* unit;
	int length;

	if (mode <= SPU_REV_MODE_OFF || mode >= SPU_REV_MODE_MAX)
		return 0;

	unit = (float*)malloc(UNIT_RESPONSE_MAX * 2 * sizeof(float));

	if (!unit)
		return 0;

	GetReverbRegs(&regs, mode, delay, feedback);
	length = GetUnitResponse(mode, regs, unit);

	// the filter goes over the sound twice, down to the rate of the unit and back
	memset(filter, 0, sizeof(filter));

	for (int i = 0; i < FIR_SIZE; i++)
	{
		for (int j = 0; j < FIR_SIZE; j++)
			filter[i + j] += Volume(s_resampleFilter[i]) * Volume(s_resampleFilter[j]);
	}

	const int frames = length > 0 ? (length - 1) * REVERB_RATE_DIVIDER + FIR_SIZE * 2 - 1 : 0;

	memset(out, 0, frames * 2 * sizeof(float));

	for (int i = 0; i < length; i++)
	{
		for (int j = 0; j < FIR_SIZE * 2 - 1; j++)
		{
			out[(i * REVERB_RATE_DIVIDER + j) * 2] += unit[i * 2] * filter[j];
			out[(i * REVERB_RATE_DIVIDER + j) * 2 + 1] += unit[i * 2 + 1] * filter[j];
		}
	}

	free(unit);

	return frames;
}
