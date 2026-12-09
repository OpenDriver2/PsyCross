#ifndef PSYX_SPUREVERB_H
#define PSYX_SPUREVERB_H

/* The reverb unit of the SPU as an impulse response: it is linear (but for the rounding and clipping to
   16 bits), so a convolution with the response sounds as the SPU does. */

#define SPU_REVERB_RESPONSE_RATE		44100
#define SPU_REVERB_RESPONSE_MAX			(SPU_REVERB_RESPONSE_RATE * 4)	/* frames */

#define SPU_REVERB_PARAM_MAX			127		/* delay and feedback of SpuReverbAttr */

/* The response of a mode (SPU_REV_MODE_*) to one full scale sample in both channels, with the full depth.
   delay, feedback: as SpuReverbAttr, for the modes that have them (ECHO, DELAY).
   out: stereo, SPU_REVERB_RESPONSE_MAX frames. Returns the number of frames, 0: the mode is silent */
extern int PsyX_SPUReverb_GetResponse(int mode, int delay, int feedback, float* out);

#endif // PSYX_SPUREVERB_H
