#include "../PsyX_main.h"

#include "psx/libspu.h"
#include "psx/libetc.h"
#include "psx/libmath.h"
#include "PsyX_SPUAL.h"
#include "PsyX_SPUReverb.h"

#include <string.h>
#include <stdlib.h>
#include <assert.h>
#include <AL/al.h>
#include <AL/alc.h>
#include <AL/alext.h>

#ifndef __EMSCRIPTEN__
#include <AL/efx.h>
#endif

// TODO: implement ADSR

static const char* getALCErrorString(int err)
{
	switch (err)
	{
	case ALC_NO_ERROR:
		return "AL_NO_ERROR";
	case ALC_INVALID_DEVICE:
		return "ALC_INVALID_DEVICE";
	case ALC_INVALID_CONTEXT:
		return "ALC_INVALID_CONTEXT";
	case ALC_INVALID_ENUM:
		return "ALC_INVALID_ENUM";
	case ALC_INVALID_VALUE:
		return "ALC_INVALID_VALUE";
	case ALC_OUT_OF_MEMORY:
		return "ALC_OUT_OF_MEMORY";
	default:
		return "AL_UNKNOWN";
	}
}

static const char* getALErrorString(int err)
{
	switch (err)
	{
	case AL_NO_ERROR:
		return "AL_NO_ERROR";
	case AL_INVALID_NAME:
		return "AL_INVALID_NAME";
	case AL_INVALID_ENUM:
		return "AL_INVALID_ENUM";
	case AL_INVALID_VALUE:
		return "AL_INVALID_VALUE";
	case AL_INVALID_OPERATION:
		return "AL_INVALID_OPERATION";
	case AL_OUT_OF_MEMORY:
		return "AL_OUT_OF_MEMORY";
	default:
		return "AL_UNKNOWN";
	}
}

#define SPU_REALMEMSIZE			(512 * 1024)
#define SPU_MEMSIZE				(2048*1024)		// SPU_REALMEMSIZE

typedef struct
{
	u_char samplemem[SPU_MEMSIZE];
	u_char* writeptr;
} SPUMemory;

static SPUMemory s_SpuMemory;
static SDL_mutex* g_SpuMutex = NULL;
static int g_spuInit = 0;
static int s_spuMallocVal = 0;

typedef struct
{
	SpuVoiceAttr attr;	// .voice is Id of this channel

	ALuint alBuffer;
	ALuint alSource;
	ushort sampledirty;
	ushort reverb;
} SPUALVoice;

const int s_spuVoiceCount = 24;

SPUALVoice	g_SpuVoices[s_spuVoiceCount];
ALCdevice*	g_ALCdevice = NULL;
ALCcontext* g_ALCcontext = NULL;
int			g_SPUMuted = 0;
ALuint		g_ALEffectSlot = 0;
ALuint		g_nAlReverbEffect = 0;
int			g_enableSPUReverb = 0;
int			g_ALEffectsSupported = 0;

#ifndef __EMSCRIPTEN__

LPALGENEFFECTS alGenEffects = NULL;
LPALDELETEEFFECTS alDeleteEffects = NULL;
LPALEFFECTI alEffecti = NULL;
LPALEFFECTF alEffectf = NULL;
LPALGENAUXILIARYEFFECTSLOTS alGenAuxiliaryEffectSlots = NULL;
LPALDELETEAUXILIARYEFFECTSLOTS alDeleteAuxiliaryEffectSlots = NULL;
LPALAUXILIARYEFFECTSLOTI alAuxiliaryEffectSloti = NULL;
LPALAUXILIARYEFFECTSLOTF alAuxiliaryEffectSlotf = NULL;

#endif // __EMSCRIPTEN__

#define XA_NUM_BUFFERS		16
#define XA_MAX_VOLUME		0x7FFF

static ALuint	s_xaSource = AL_NONE;
static ALuint	s_xaBuffers[XA_NUM_BUFFERS];
static ALuint	s_xaFreeBuffers[XA_NUM_BUFFERS];
static int		s_xaNumFree = 0;
static float	s_xaGain = 0.0f;

// as libspu after SpuInit: no reverb until the game sets a mode and the depth
static SpuReverbAttr	s_reverbAttr = { 0, SPU_REV_MODE_OFF, { 0, 0 }, 0, 0 };

#ifndef __EMSCRIPTEN__

// The reverb is a convolution with the response of the SPU (PsyX_SPUReverb.cpp) if OpenAL has it
// (OpenAL Soft 1.21 and later), else a reverb of OpenAL, the same one for all modes
static int		s_reverbConvolution = 0;
static ALuint	s_reverbBuffer = AL_NONE;		// the response

// How loud OpenAL plays a voice of the full volume in the centre, where PsyX_SPUAL_SetVoiceAttr places it, on
// each side; the SPU plays it with 1. The reverb gets the same, to be as loud next to the voice as on the SPU.
// NOTE: measured with OpenAL Soft 1.23.1, stereo output without HRTF
#define VOICE_CENTRE_GAIN	0.5956f

static void SetVoiceReverbSend(SPUALVoice* voice)
{
	if (voice->alSource == AL_NONE)
		return;

	alSource3i(voice->alSource, AL_AUXILIARY_SEND_FILTER, voice->reverb ? g_ALEffectSlot : AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL);
}

static void UpdateReverbDepth()
{
	// NOTE: the slot has one volume for both sides, the mean; the sign (the phase) is lost
	const float depth = (float)(abs(s_reverbAttr.depth.left) + abs(s_reverbAttr.depth.right)) * 0.5f / 32768.0f;

	if (g_ALEffectsSupported && s_reverbConvolution)
		alAuxiliaryEffectSlotf(g_ALEffectSlot, AL_EFFECTSLOT_GAIN, depth);
}

// Puts the response of the mode to the slot
static void UpdateReverbMode()
{
	float* response;
	int frames;

	if (!g_ALEffectsSupported || !s_reverbConvolution)
		return;

	response = (float*)malloc(SPU_REVERB_RESPONSE_MAX * 2 * sizeof(float));

	if (!response)
		return;

	frames = PsyX_SPUReverb_GetResponse(s_reverbAttr.mode, s_reverbAttr.delay, s_reverbAttr.feedback, response);

	if (frames == 0)	// the mode is off
	{
		frames = 1;
		response[0] = response[1] = 0.0f;
	}

	for (int i = 0; i < frames * 2; i++)
		response[i] *= VOICE_CENTRE_GAIN;

	// the buffer of a slot in use can't be changed: a new slot
	for (int i = 0; i < s_spuVoiceCount; i++)
		alSource3i(g_SpuVoices[i].alSource, AL_AUXILIARY_SEND_FILTER, AL_EFFECTSLOT_NULL, 0, AL_FILTER_NULL);

	alDeleteAuxiliaryEffectSlots(1, &g_ALEffectSlot);
	alGenAuxiliaryEffectSlots(1, &g_ALEffectSlot);

	alBufferData(s_reverbBuffer, AL_FORMAT_STEREO_FLOAT32, response, frames * 2 * sizeof(float), SPU_REVERB_RESPONSE_RATE);
	free(response);

	alAuxiliaryEffectSloti(g_ALEffectSlot, AL_BUFFER, s_reverbBuffer);

	if (g_enableSPUReverb)
		alAuxiliaryEffectSloti(g_ALEffectSlot, AL_EFFECTSLOT_EFFECT, g_nAlReverbEffect);

	for (int i = 0; i < s_spuVoiceCount; i++)
		SetVoiceReverbSend(&g_SpuVoices[i]);

	UpdateReverbDepth();
}

static int InitConvolutionReverb()
{
	ALenum type;

	if (alIsExtensionPresent("AL_SOFTX_convolution_reverb"))
		type = alGetEnumValue("AL_EFFECT_CONVOLUTION_REVERB_SOFT");
	else if (alIsExtensionPresent("AL_SOFTX_convolution_effect"))	// its name since OpenAL Soft 1.24
		type = alGetEnumValue("AL_EFFECT_CONVOLUTION_SOFT");
	else
		return 0;

	if (type == 0 || type == -1 || !alIsExtensionPresent("AL_EXT_FLOAT32"))
		return 0;

	alGetError();
	alEffecti(g_nAlReverbEffect, AL_EFFECT_TYPE, type);

	if (alGetError() != AL_NO_ERROR)
		return 0;

	alGenBuffers(1, &s_reverbBuffer);

	return 1;
}

#endif // __EMSCRIPTEN__

static void InitOpenAlEffects()
{
	g_ALEffectsSupported = 0;
#ifndef __EMSCRIPTEN__
	if (!alcIsExtensionPresent(g_ALCdevice, ALC_EXT_EFX_NAME))
	{
		eprintf("PSX SPU effects are NOT supported!\n");
		return;
	}

	alGenEffects = (LPALGENEFFECTS)alGetProcAddress("alGenEffects");
	alDeleteEffects = (LPALDELETEEFFECTS)alGetProcAddress("alDeleteEffects");
	alEffecti = (LPALEFFECTI)alGetProcAddress("alEffecti");
	alEffectf = (LPALEFFECTF)alGetProcAddress("alEffectf");
	alGenAuxiliaryEffectSlots = (LPALGENAUXILIARYEFFECTSLOTS)alGetProcAddress("alGenAuxiliaryEffectSlots");
	alDeleteAuxiliaryEffectSlots = (LPALDELETEAUXILIARYEFFECTSLOTS)alGetProcAddress("alDeleteAuxiliaryEffectSlots");
	alAuxiliaryEffectSloti = (LPALAUXILIARYEFFECTSLOTI)alGetProcAddress("alAuxiliaryEffectSloti");
	alAuxiliaryEffectSlotf = (LPALAUXILIARYEFFECTSLOTF)alGetProcAddress("alAuxiliaryEffectSlotf");

	int max_sends = 0;
	alcGetIntegerv(g_ALCdevice, ALC_MAX_AUXILIARY_SENDS, 1, &max_sends);

	// make reverb effect slot
	alGenAuxiliaryEffectSlots(1, &g_ALEffectSlot);

	// make reverb effect
	alGenEffects(1, &g_nAlReverbEffect);

	g_ALEffectsSupported = 1;
	s_reverbConvolution = InitConvolutionReverb();

	if (s_reverbConvolution)
	{
		UpdateReverbMode();

		eprintf("PSX SPU effects are supported and initialized (SPU reverb)\n");
		return;
	}

	alEffecti(g_nAlReverbEffect, AL_EFFECT_TYPE, AL_EFFECT_REVERB);

	// setup defaults of effect
	alEffectf(g_nAlReverbEffect, AL_REVERB_GAIN, 0.45f);
	alEffectf(g_nAlReverbEffect, AL_REVERB_GAINHF, 0.25f);
	alEffectf(g_nAlReverbEffect, AL_REVERB_DECAY_TIME, 2.0f);
	alEffectf(g_nAlReverbEffect, AL_REVERB_DECAY_HFRATIO, 0.9f);
	alEffectf(g_nAlReverbEffect, AL_REVERB_REFLECTIONS_DELAY, 0.08f);
	alEffectf(g_nAlReverbEffect, AL_REVERB_REFLECTIONS_GAIN, 0.2f);
	alEffectf(g_nAlReverbEffect, AL_REVERB_DIFFUSION, 0.9f);
	alEffectf(g_nAlReverbEffect, AL_REVERB_DENSITY, 0.1f);
	alEffectf(g_nAlReverbEffect, AL_REVERB_AIR_ABSORPTION_GAINHF, 0.1f);

	eprintf("PSX SPU effects are supported and initialized\n");

	alAuxiliaryEffectSloti(g_ALEffectSlot, AL_EFFECTSLOT_EFFECT, g_nAlReverbEffect);
#endif // __EMSCRIPTEN__
}

int PsyX_SPUAL_InitSound()
{
	if (!g_SpuMutex)
		g_SpuMutex = SDL_CreateMutex();

	if (!g_spuInit)
		memset(&s_SpuMemory, 0, sizeof(s_SpuMemory));

	g_spuInit = 1;

	int numDevices, alErr, i;
	const char* devices;
	const char* devStrptr;

	// out_channel_formats snd_outputchannels
	static int al_context_params[] =
	{
		ALC_FREQUENCY, 44100,
#ifndef __EMSCRIPTEN__
		ALC_MAX_AUXILIARY_SENDS, 2,
#endif
		0
	};

	if (g_ALCdevice)
		return 1;

	numDevices = 0;

	// Init openAL
	// check devices list

	devStrptr = alcGetString(NULL, ALC_DEVICE_SPECIFIER);
	devices = devStrptr;

	// go through device list (each device terminated with a single NULL, list terminated with double NULL)
	while ((*devStrptr) != '\0')
	{
		eprintinfo("found sound device: %s\n", devStrptr);
		devStrptr += strlen(devStrptr) + 1;
		numDevices++;
	}

	if(numDevices == 0)
		return 0;
	
	g_ALCdevice = alcOpenDevice(NULL);

	alErr = AL_NO_ERROR;

	if (!g_ALCdevice)
	{
		alErr = alcGetError(NULL);
		eprinterr("alcOpenDevice: NULL DEVICE error: %s\n", getALCErrorString(alErr));
		return 0;
	}

#ifndef __EMSCRIPTEN__
	g_ALCcontext = alcCreateContext(g_ALCdevice, al_context_params);
#else
	g_ALCcontext = alcCreateContext(g_ALCdevice, NULL);
#endif

	alErr = alcGetError(g_ALCdevice);
	if (alErr != AL_NO_ERROR)
	{
		eprinterr("alcCreateContext error: %s\n", getALCErrorString(alErr));
		return 0;
	}

	alcMakeContextCurrent(g_ALCcontext);

	alErr = alcGetError(g_ALCdevice);
	if (alErr != AL_NO_ERROR)
	{
		eprinterr("alcMakeContextCurrent error: %s\n", getALCErrorString(alErr));
		return 0;
	}

	// Setup defaults
	alListenerf(AL_GAIN, 1.0f);
	alDistanceModel(AL_NONE);

	// create channels
	for (i = 0; i < s_spuVoiceCount; i++)
	{
		SPUALVoice* voice = &g_SpuVoices[i];
		memset(voice, 0, sizeof(SPUALVoice));

		alGenSources(1, &voice->alSource);
		alGenBuffers(1, &voice->alBuffer);
#ifdef AL_SOFT_source_resampler
		alSourcei(voice->alSource, AL_SOURCE_RESAMPLER_SOFT, 2);	// Use cubic resampler
#endif
		alSourcei(voice->alSource, AL_SOURCE_RELATIVE, AL_TRUE);
	}

	// the sound of the CD
	alGenSources(1, &s_xaSource);
	alGenBuffers(XA_NUM_BUFFERS, s_xaBuffers);
	memcpy(s_xaFreeBuffers, s_xaBuffers, sizeof(s_xaBuffers));
	s_xaNumFree = XA_NUM_BUFFERS;
	alSourcei(s_xaSource, AL_SOURCE_RELATIVE, AL_TRUE);
	alSourcef(s_xaSource, AL_GAIN, s_xaGain);

	InitOpenAlEffects();

	return 1;
}

void PsyX_SPUAL_ShutdownSound()
{
	g_spuInit = 0;

#ifndef __EMSCRIPTEN__
	if (!g_ALCcontext)
		return;

	// the CD thread may be playing
	SDL_LockMutex(g_SpuMutex);

	alDeleteSources(1, &s_xaSource);
	alDeleteBuffers(XA_NUM_BUFFERS, s_xaBuffers);
	s_xaSource = AL_NONE;

	for (int i = 0; i < s_spuVoiceCount; i++)
	{
		SPUALVoice* voice = &g_SpuVoices[i];
		alDeleteSources(1, &voice->alSource);
		alDeleteBuffers(1, &voice->alBuffer);
	}

	if (g_ALEffectsSupported)
	{
		alDeleteAuxiliaryEffectSlots(1, &g_ALEffectSlot);
		alDeleteEffects(1, &g_nAlReverbEffect);
		g_ALEffectsSupported = AL_NONE;

		if (s_reverbConvolution)
			alDeleteBuffers(1, &s_reverbBuffer);

		s_reverbConvolution = 0;
	}

	alcDestroyContext(g_ALCcontext);
	alcCloseDevice(g_ALCdevice);

	g_ALCcontext = NULL;
	g_ALCdevice = NULL;

	SDL_UnlockMutex(g_SpuMutex);
#endif // __EMSCRIPTEN__
}

//--------------------------------------------------------------------------------
// The sound of the CD. The thread of PsyX_CDStream.cpp calls these, without sound they do nothing.

static void XA_FreePlayedBuffers()
{
	ALint count = 0;

	alGetSourcei(s_xaSource, AL_BUFFERS_PROCESSED, &count);

	while (count-- > 0)
		alSourceUnqueueBuffers(s_xaSource, 1, &s_xaFreeBuffers[s_xaNumFree++]);
}

void PsyX_SPUAL_XA_Queue(const short* samples, int count, int channels, int rate)
{
	if (!g_spuInit)
		return;

	SDL_LockMutex(g_SpuMutex);

	if (s_xaSource != AL_NONE)
	{
		ALint state;

		XA_FreePlayedBuffers();

		// in a stopped source also the new buffers would count as played
		alGetSourcei(s_xaSource, AL_SOURCE_STATE, &state);

		if (state == AL_STOPPED)
			alSourceRewind(s_xaSource);

		if (s_xaNumFree > 0)
		{
			const ALuint buffer = s_xaFreeBuffers[--s_xaNumFree];

			alBufferData(buffer, channels == 2 ? AL_FORMAT_STEREO16 : AL_FORMAT_MONO16, samples, count * channels * sizeof(short), rate);
			alSourceQueueBuffers(s_xaSource, 1, &buffer);
		}
	}

	SDL_UnlockMutex(g_SpuMutex);
}

void PsyX_SPUAL_XA_Play()
{
	if (!g_spuInit)
		return;

	SDL_LockMutex(g_SpuMutex);

	if (s_xaSource != AL_NONE)
	{
		ALint state;
		ALint queued;

		alGetSourcei(s_xaSource, AL_SOURCE_STATE, &state);
		alGetSourcei(s_xaSource, AL_BUFFERS_QUEUED, &queued);

		if (state == AL_INITIAL && queued > 0)
			alSourcePlay(s_xaSource);
	}

	SDL_UnlockMutex(g_SpuMutex);
}

void PsyX_SPUAL_XA_Stop()
{
	if (!g_spuInit)
		return;

	SDL_LockMutex(g_SpuMutex);

	if (s_xaSource != AL_NONE)
	{
		alSourceStop(s_xaSource);
		alSourcei(s_xaSource, AL_BUFFER, AL_NONE);		// takes all of them out
		alSourceRewind(s_xaSource);
		memcpy(s_xaFreeBuffers, s_xaBuffers, sizeof(s_xaBuffers));
		s_xaNumFree = XA_NUM_BUFFERS;
	}

	SDL_UnlockMutex(g_SpuMutex);
}

// NOTE: OpenAL has one volume for a stereo source, the mean of the two
void PsyX_SPUAL_XA_SetVolume(short left, short right)
{
	s_xaGain = (float)(left + right) * 0.5f / (float)XA_MAX_VOLUME;

	if (s_xaGain < 0.0f)
		s_xaGain = 0.0f;

	if (!g_spuInit)
		return;

	SDL_LockMutex(g_SpuMutex);

	if (s_xaSource != AL_NONE)
		alSourcef(s_xaSource, AL_GAIN, s_xaGain);

	SDL_UnlockMutex(g_SpuMutex);
}

//--------------------------------------------------------------------------------

int PsyX_SPUAL_Alloc(int size)
{
	int addr = s_spuMallocVal;
	s_spuMallocVal += size;

	if (s_spuMallocVal > SPU_MEMSIZE)
		return -1;

	return addr;
}

int PsyX_SPUAL_InitAlloc(int num, char* top)
{
	s_spuMallocVal = 0;
	return 0;
}

void PsyX_SPUAL_Free(u_int addr)
{
	s_spuMallocVal = 0;
}

u_int PsyX_SPUAL_SetTransferStartAddr(u_int addr)
{
	s_SpuMemory.writeptr = s_SpuMemory.samplemem + addr;

	if (addr > SPU_MEMSIZE)
		return 0;

	if (addr < 0x1010)
		return 0;

	return 1;
}

u_int PsyX_SPUAL_Write(u_char* addr, u_int size)
{
	//if (0x7EFF0 < size)
	//	size = 0x7EFF0;

	volatile int wptr_ofs = s_SpuMemory.writeptr - s_SpuMemory.samplemem;

	if (wptr_ofs + size > SPU_REALMEMSIZE)
	{
		eprintf("SPU WARNING: SpuWrite exceeded SPU_REALMEMSIZE by %d bytes!\n", wptr_ofs + size - SPU_REALMEMSIZE);
	}
	assert(size > 0 && wptr_ofs + size < SPU_MEMSIZE);

	// simply copy to the writeptr
	memcpy(s_SpuMemory.writeptr, addr, size);

#if 0 // BANK TEST
	{
		static short waveBuffer[SPU_MEMSIZE];

		ALuint alSource;
		ALuint alBuffer;

		alGenSources(1, &alSource);
		alGenBuffers(1, &alBuffer);

		int loopStart = 0, loopLen = 0;
		int count = decodeSound(addr, size, waveBuffer, &loopStart, &loopLen);

		// update AL buffer
		alBufferData(alBuffer, AL_FORMAT_MONO16, waveBuffer, count * sizeof(short), 11000);

		// set the buffer
		alSourcei(alSource, AL_BUFFER, alBuffer);
		alSourcef(alSource, AL_GAIN, 1.0f);// TODO: panning
		alSourcef(alSource, AL_PITCH, 1);

		alSourcePlay(alSource);
		int status;
		do
		{
			alGetSourcei(alSource, AL_SOURCE_STATE, &status);
		} while (status == AL_PLAYING);

		alSourceStop(alSource);

		alDeleteSources(1, &alSource);
		alDeleteBuffers(1, &alBuffer);
	}
#endif

	return size;
}

u_int PsyX_SPUAL_Read(u_char* addr, u_int size)
{
	volatile int rptr_ofs = s_SpuMemory.writeptr - s_SpuMemory.samplemem;

	if (rptr_ofs + size > SPU_REALMEMSIZE)
	{
		eprintf("SPU WARNING: SpuRead exceeded SPU_REALMEMSIZE by %d bytes!\n", rptr_ofs + size - SPU_REALMEMSIZE);
	}
	assert(size > 0 && rptr_ofs + size < SPU_MEMSIZE);

	// simply copy to the writeptr
	memcpy(addr, s_SpuMemory.writeptr, size);

	return size;
}

// PSX ADPCM coefficients
static const float K0[5] = { 0, 0.9375, 1.796875, 1.53125, 1.90625 };
static const float K1[5] = { 0, 0, -0.8125, -0.859375, -0.9375 };

// PSX ADPCM decoding routine - decodes a single sample
static short vagToPcm(u_char soundParameter, int soundData, float* vagPrev1, float* vagPrev2)
{
	int resultInt = 0;

	float dTmp1 = 0.0;
	float dTmp2 = 0.0;
	float dTmp3 = 0.0;

	if (soundData > 7)
		soundData -= 16;

	dTmp1 = (float)soundData * pow(2, (float)(12 - (soundParameter & 0x0F)));

	dTmp2 = (*vagPrev1) * K0[(soundParameter >> 4) & 0x0F];
	dTmp3 = (*vagPrev2) * K1[(soundParameter >> 4) & 0x0F];

	(*vagPrev2) = (*vagPrev1);
	(*vagPrev1) = dTmp1 + dTmp2 + dTmp3;

	resultInt = (int)round((*vagPrev1));

	if (resultInt > 32767)
		resultInt = 32767;

	if (resultInt < -32768)
		resultInt = -32768;

	return (short)resultInt;
}

typedef enum 
{
	LoopEnd = 1 << 0,		// Jump to repeat address after this block
							// 1 - Copy repeatAddress to currentAddress AFTER this block
							//     set ENDX (TODO: Immediately or after this block?)
							// 0 - Nothing

	Repeat = 1 << 1,		// Takes an effect only with LoopEnd bit set.
							// 1 - Loop normally
							// 0 - Loop and force Release

	LoopStart = 1 << 2,		// Mark current address as the beginning of repeat
							// 1 - Load currentAddress to repeatAddress
							// 0 - Nothing
} ADPCM_FLAGS;


// Main decoding routine - Takes PSX ADPCM formatted audio data and converts it to PCM. It also extracts the looping information if used.
static int decodeSound(u_char* iData, int soundSize, short* oData, int* loopStart, int* loopLength, int breakOnEnd /*= 0*/)
{
	u_char sp;
	u_char flag;
	int sd = 0;
	float vagPrev1 = 0.0;
	float vagPrev2 = 0.0;
	int k = 0;

	int loopStrt = 0, loopEnd = 0;
	int breakOn = -1;

	for (int i = 0; i < soundSize; i++)
	{
		if (i % 16 == 0)
		{
			sp = iData[i];
			flag = iData[i+1];
			i += 2;
		}

		sd = (int)iData[i] & 0xF;
		oData[k++] = vagToPcm(sp, sd, &vagPrev1, &vagPrev2);

		sd = ((int)iData[i] >> 4) & 0xF;
		oData[k++] = vagToPcm(sp, sd, &vagPrev1, &vagPrev2);

		if (breakOnEnd && k == breakOn)
			return k;

		if (breakOn == -1)
		{
			// flags parsed
			if (flag & LoopStart)
			{
				loopStrt = k + 26; // FIXME: is that correct?
			}

			if (flag & LoopEnd)
			{
				loopEnd = k + 26;

				if (flag & Repeat)
				{
					*loopStart = loopStrt;
					*loopLength = loopEnd - loopStrt;
				}

				if (breakOnEnd)
					breakOn = k + 26;
			}
		}
	}

	return soundSize;
}

static void UpdateVoiceSample(SPUALVoice* voice)
{
	static short waveBuffer[SPU_REALMEMSIZE];
	int loopStart, loopLen, count;
	ALuint alSource, alBuffer;

	//if (!voice->sampledirty)
	//	return;

	voice->sampledirty = 0;

	alSource = voice->alSource;
	alBuffer = voice->alBuffer;

	if (alSource == AL_NONE)
		return;

	loopStart = 0;
	loopLen = 0;

	count = decodeSound(s_SpuMemory.samplemem + voice->attr.addr, SPU_MEMSIZE - voice->attr.addr, waveBuffer, &loopStart, &loopLen, 1);

	if (count == 0)
		return;

#if 0	// sample test
	{
		ALuint aalSource;
		ALuint aalBuffer;

		alGenSources(1, &aalSource);
		alGenBuffers(1, &aalBuffer);

		// update AL buffer
		alBufferData(aalBuffer, AL_FORMAT_MONO16, waveBuffer, count * sizeof(short), 11000);

		// set the buffer
		alSourcei(aalSource, AL_BUFFER, aalBuffer);
		alSourcef(aalSource, AL_GAIN, 1.0f);// TODO: panning
		alSourcef(aalSource, AL_PITCH, 1);

		alSourcePlay(aalSource);
		int status;
		do
		{
			alGetSourcei(aalSource, AL_SOURCE_STATE, &status);
		} while (status == AL_PLAYING);

		alSourceStop(aalSource);

		alDeleteSources(1, &aalSource);
		alDeleteBuffers(1, &aalBuffer);
	}
#endif

	alSourcei(alSource, AL_BUFFER, 0);
	alBufferData(alBuffer, AL_FORMAT_MONO16, waveBuffer, count * sizeof(short), 44100);

	if (loopLen > 0)
	{
		loopStart += voice->attr.loop_addr - voice->attr.addr;

		if (loopStart - 54 > 0 && loopStart + loopLen <= count)
		{
			int sampleOffs[] = { loopStart, loopStart + loopLen };
			alBufferiv(alBuffer, AL_LOOP_POINTS_SOFT, sampleOffs);
		}

		alSourcei(alSource, AL_LOOPING, AL_TRUE);
	}
	else
	{
		//int sampleOffs[] = { 0, 0 };
		//alBufferiv(alBuffer, AL_LOOP_POINTS_SOFT, sampleOffs);
		alSourcei(alSource, AL_LOOPING, AL_FALSE);
	}

	// set the buffer
	alSourcei(alSource, AL_BUFFER, alBuffer);
}

int PsyX_SPUAL_SetMute(int on_off)
{
	int old_state = g_SPUMuted;
	g_SPUMuted = on_off;
	return old_state;
}

void PsyX_SPUAL_GetVoiceVolume(int vNum, short* volL, short* volR)
{
	if (volL)
		*volL = g_SpuVoices[vNum].attr.volume.left;

	if (volR)
		*volR = g_SpuVoices[vNum].attr.volume.right;
}

void PsyX_SPUAL_GetVoicePitch(int vNum, u_short* pitch)
{
	*pitch = g_SpuVoices[vNum].attr.pitch;
}

void PsyX_SPUAL_SetVoiceAttr(SpuVoiceAttr* psxAttrib)
{
	if (!g_spuInit)
		return;

	const float STEREO_FACTOR = 3.0f;
	
	SDL_LockMutex(g_SpuMutex);

	for (int i = 0; i < s_spuVoiceCount; i++)
	{
		if ((psxAttrib->voice & SPU_VOICECH(i)) == 0)
			continue;

		SPUALVoice* voice = &g_SpuVoices[i];
		ALuint alSource = voice->alSource;

		if (alSource == AL_NONE)
			continue;
		
		// update sample
		if ((psxAttrib->mask & SPU_VOICE_WDSA) || (psxAttrib->mask & SPU_VOICE_LSAX))
		{
			if (psxAttrib->mask & SPU_VOICE_WDSA)
			{
				if (voice->attr.addr != psxAttrib->addr)
					voice->sampledirty++;

				voice->attr.addr = psxAttrib->addr;
			}
			
			if (psxAttrib->mask & SPU_VOICE_LSAX)
			{
				if(voice->attr.loop_addr != psxAttrib->loop_addr)
					voice->sampledirty++;

				voice->attr.loop_addr = psxAttrib->loop_addr;
			}			
		}

		// update volume
		if ((psxAttrib->mask & SPU_VOICE_VOLL) || (psxAttrib->mask & SPU_VOICE_VOLR))
		{
			if (psxAttrib->mask & SPU_VOICE_VOLL)
				voice->attr.volume.left = psxAttrib->volume.left;

			if (psxAttrib->mask & SPU_VOICE_VOLR)
				voice->attr.volume.right = psxAttrib->volume.right;

			float left_gain = (float)(voice->attr.volume.left) / (float)(16384);
			float right_gain = (float)(voice->attr.volume.right) / (float)(16384);

			if(left_gain > 1.0f)
				left_gain = 1.0f;

			if(right_gain > 1.0f)
				right_gain = 1.0f;

			float pan = (acosf(left_gain) + asinf(right_gain)) / ((float)(M_PI)); // average angle in [0,1]
			pan = 2.0f * pan - 1.0f; // convert to [-1, 1]
			pan = pan * 0.5f; // 0.5 = sin(30') for a +/- 30 degree arc
			alSource3f(alSource, AL_POSITION, pan * STEREO_FACTOR, 0, -sqrtf(1.0f - pan * pan));
			alSourcef(alSource, AL_GAIN, (left_gain+right_gain)*0.5f);
		}

		// update pitch
		if (psxAttrib->mask & SPU_VOICE_PITCH)
		{
			ALint state;
			alGetSourcei(alSource, AL_SOURCE_STATE, &state);

			if (psxAttrib->pitch == 0 && state == AL_PLAYING)
				alSourcePause(alSource);
			else if (voice->attr.pitch == 0 && state == AL_PAUSED)
				alSourcePlay(alSource);

			voice->attr.pitch = psxAttrib->pitch;

			const float pitch = (float)(voice->attr.pitch) / 4096.0f;
			alSourcef(alSource, AL_PITCH, pitch);
		}
		
		// TODO: ADSR and other stuff
	}
	SDL_UnlockMutex(g_SpuMutex);
}

void PsyX_SPUAL_SetKey(int on_off, u_int voice_bit)
{
	if (!g_spuInit)
		return;

	SDL_LockMutex(g_SpuMutex);
	for (int i = 0; i < s_spuVoiceCount; i++)
	{
		if ((voice_bit & SPU_VOICECH(i)) == 0)
			continue;

		SPUALVoice* voice = &g_SpuVoices[i];
		ALuint alSource = voice->alSource;

		if (alSource == AL_NONE)
			continue;

		if (on_off && !g_SPUMuted)
		{
			alSourceStop(alSource);
			UpdateVoiceSample(voice);

			alSourcePlay(alSource);
		}
		else
		{
			alSourceStop(alSource);
		}
	}
	SDL_UnlockMutex(g_SpuMutex);
}

int PsyX_SPUAL_GetKeyStatus(u_int voice_bit)
{
	int state = AL_STOPPED;
	SDL_LockMutex(g_SpuMutex);

	for (int i = 0; i < s_spuVoiceCount; i++)
	{
		if (voice_bit != SPU_VOICECH(i))
			continue;

		SPUALVoice* voice = &g_SpuVoices[i];
		ALuint alSource = voice->alSource;

		if (alSource == AL_NONE)
			break; // SpuOff?

		alGetSourcei(alSource, AL_SOURCE_STATE, &state);
		break;
	}

	SDL_UnlockMutex(g_SpuMutex);

	return (state == AL_PLAYING);	// simple as this?
}

void PsyX_SPUAL_GetAllKeysStatus(char* status)
{
	SDL_LockMutex(g_SpuMutex);
	for (int i = 0; i < s_spuVoiceCount; i++)
	{
		SPUALVoice* voice = &g_SpuVoices[i];
		ALuint alSource = voice->alSource;
		if (alSource == AL_NONE)
		{
			status[i] = 0; // SpuOff?
			continue;
		}

		int state;
		alGetSourcei(alSource, AL_SOURCE_STATE, &state);
		status[i] = (state == AL_PLAYING);
	}
	SDL_UnlockMutex(g_SpuMutex);
}

int PsyX_SPUAL_SetReverb(int on_off)
{
	int old_state = g_enableSPUReverb;
	g_enableSPUReverb = on_off;

	if (!g_spuInit)
		return old_state;
#ifndef __EMSCRIPTEN__
	// switch if needed
	if (g_ALEffectsSupported && old_state != g_enableSPUReverb)
		alAuxiliaryEffectSloti(g_ALEffectSlot, AL_EFFECTSLOT_EFFECT, g_enableSPUReverb ? g_nAlReverbEffect : AL_EFFECT_NULL);
#endif // __EMSCRIPTEN__
	return old_state;
}

int PsyX_SPUAL_GetReverbState()
{
	return g_enableSPUReverb;
}

void PsyX_SPUAL_SetReverbDepth(const SpuReverbAttr* attr)
{
	if (attr->mask == 0 || (attr->mask & SPU_REV_DEPTHL))
		s_reverbAttr.depth.left = attr->depth.left;

	if (attr->mask == 0 || (attr->mask & SPU_REV_DEPTHR))
		s_reverbAttr.depth.right = attr->depth.right;

	if (!g_spuInit)
		return;

#ifndef __EMSCRIPTEN__
	SDL_LockMutex(g_SpuMutex);
	UpdateReverbDepth();
	SDL_UnlockMutex(g_SpuMutex);
#endif // __EMSCRIPTEN__
}

// As libspu: a new mode sets the depth to 0, whatever the mask says of the depth
int PsyX_SPUAL_SetReverbModeParam(const SpuReverbAttr* attr)
{
	const SpuReverbAttr old = s_reverbAttr;
	const int all = attr->mask == 0;
	const int setMode = all || (attr->mask & SPU_REV_MODE);

	if (setMode)
	{
		const int mode = attr->mode & ~SPU_REV_MODE_CLEAR_WA;

		if (mode < SPU_REV_MODE_OFF || mode >= SPU_REV_MODE_MAX)
			return SPU_ERROR;

		s_reverbAttr.mode = mode;
		s_reverbAttr.delay = mode == SPU_REV_MODE_ECHO || mode == SPU_REV_MODE_DELAY ? SPU_REVERB_PARAM_MAX : 0;
		s_reverbAttr.feedback = mode == SPU_REV_MODE_ECHO ? SPU_REVERB_PARAM_MAX : 0;
		s_reverbAttr.depth.left = 0;
		s_reverbAttr.depth.right = 0;
	}

	if (s_reverbAttr.mode == SPU_REV_MODE_ECHO || s_reverbAttr.mode == SPU_REV_MODE_DELAY)
	{
		if (all || (attr->mask & SPU_REV_DELAYTIME))
			s_reverbAttr.delay = attr->delay;

		if (all || (attr->mask & SPU_REV_FEEDBACK))
			s_reverbAttr.feedback = attr->feedback;
	}

	if (!setMode)
		PsyX_SPUAL_SetReverbDepth(attr);

	if (!g_spuInit)
		return SPU_SUCCESS;

#ifndef __EMSCRIPTEN__
	SDL_LockMutex(g_SpuMutex);

	if (s_reverbAttr.mode != old.mode || s_reverbAttr.delay != old.delay || s_reverbAttr.feedback != old.feedback)
		UpdateReverbMode();
	else
		UpdateReverbDepth();

	SDL_UnlockMutex(g_SpuMutex);
#endif // __EMSCRIPTEN__

	return SPU_SUCCESS;
}

void PsyX_SPUAL_GetReverbModeParam(SpuReverbAttr* attr)
{
	attr->mode = s_reverbAttr.mode;
	attr->depth = s_reverbAttr.depth;
	attr->delay = s_reverbAttr.delay;
	attr->feedback = s_reverbAttr.feedback;
}

u_int PsyX_SPUAL_SetReverbVoice(int on_off, u_int voice_bit)
{
	if (!g_spuInit)
		return 0;

	if (!g_ALEffectsSupported)
		return 0;

	SDL_LockMutex(g_SpuMutex);

	for (int i = 0; i < s_spuVoiceCount; i++)
	{
		if ((voice_bit & SPU_VOICECH(i)) == 0)
			continue;

		SPUALVoice* voice = &g_SpuVoices[i];
		ALuint alSource = voice->alSource;
		if (alSource == AL_NONE)
			continue;

		voice->reverb = on_off > 0;
#ifndef __EMSCRIPTEN__
		SetVoiceReverbSend(voice);
#endif // __EMSCRIPTEN__
	}

	SDL_UnlockMutex(g_SpuMutex);

	return 0;
}

u_int PsyX_SPUAL_GetReverbVoice()
{
	u_int bits = 0;
	for (int i = 0; i < s_spuVoiceCount; i++)
	{
		SPUALVoice* voice = &g_SpuVoices[i];
		if (voice->reverb)
			bits |= SPU_KEYCH(i);
	}
	return bits;
}