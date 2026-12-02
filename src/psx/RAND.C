#include "psx/rand.h"

/* The PSX BIOS rand (A(2Fh)): x = x * 0x41C64E6D + 0x3039, the result is bits 16-30. */
#define PSX_RAND_MUL	0x41C64E6Du
#define PSX_RAND_ADD	0x3039u
#define PSX_RAND_SHIFT	16
#define PSX_RAND_MAX	0x7FFF

// NOTE: guess - the BIOS seed before the first srand.
static unsigned int g_randSeed = 0;

int psx_rand(void)
{
	g_randSeed = g_randSeed * PSX_RAND_MUL + PSX_RAND_ADD;
	return (g_randSeed >> PSX_RAND_SHIFT) & PSX_RAND_MAX;
}

void psx_srand(unsigned int seed)
{
	g_randSeed = seed;
}
