/* PsyCross - the real time reads of the CD: movies (STR) and XA sound.

   The "drive" is a thread that reads a sector every 1/75 or 1/150 s (CdlModeSpeed), as the movies and the
   sound count on it. The sectors come from the CD image, or without one from the files of a folder that
   were copied from the CD with their raw sectors (RIFF CDXA: a header of 44 bytes, then 2352 bytes a
   sector; Windows copies the XA and STR files so). Each file found gets a place on a made up CD.

   The sound is read a little ahead, or any hiccup of the thread would be heard; it starts when the read
   comes to its first sector. The callback of CdReadyCallback is called on the thread, without any lock.

   NOTE: not there for Emscripten (no threads) and for images in memory (PsyX_CDFS_Init_Mem). */
#include "PsyX_CDStream.h"

#include "../PsyX_main.h"
#include "../iso9660.h"
#include "../audio/PsyX_SPUAL.h"

#include <stdio.h>
#include <string.h>

#define CDXA_HEADER_SIZE	44
#define CD_SECTORS_SECOND	75			/* at the normal speed */
#define CD_LAST_SECTOR		(99 * 60 * CD_SECTORS_SECOND)
#define CD_PREGAP			150

#define SUBMODE_AUDIO		0x04
#define SUBMODE_REALTIME	0x40
#define SUBHEADER_OFS		16			/* file, channel, submode, coding */
#define DATA_OFS			24
#define SIZE1_OFS			12			/* CdlModeSize1: 2340 bytes from here */

#define CODING_STEREO		0x01
#define CODING_HALFRATE		0x04
#define CODING_8BIT			0x10

#define XA_GROUPS			18			/* of 128 bytes in a sector */
#define XA_UNITS			8			/* of 28 samples in a group */
#define XA_UNIT_SAMPLES		28
#define XA_SECTOR_SAMPLES	(XA_GROUPS * XA_UNITS * XA_UNIT_SAMPLES)
#define XA_READ_AHEAD		32			/* sectors; a channel has one in 8 to 32 */

#define ST_MAX_SECTORS		256
#define ST_HEADER_BYTES		(HEADER_SIZE * 4)
#define ST_DATA_BYTES		(CD_SECTOR_SIZE - ST_HEADER_BYTES)
#define ST_VIDEO_ID			0x0160		/* StHEADER.id */

#define FOLDER_MAX_FILES	128

extern "C"
{
extern char g_cdImageBinaryFileName[2048];
extern int g_cdSectorSize;
extern int g_UseCDImage;
extern CdlCB g_readyCallback;
}

typedef struct
{
	char path[512];
	int start;				// first sector
	int sectors;
} FolderFile;

typedef struct
{
	FILE* fp;
	int file;				// of s_files, -1: the image
} SectorReader;

typedef enum
{
	ST_FILLING,
	ST_READY,
	ST_LOCKED				// given out by StGetNext, until StFreeRing
} StState;

typedef struct
{
	StHEADER header;		// of its first sector
	StState state;
	int first;				// place in the ring, in sectors
	int count;
	int received;
} StFrame;

static char s_cdFolder[64] = { 0 };		// with its slashes
static char s_pcFolder[256] = { 0 };
static FolderFile s_files[FOLDER_MAX_FILES];
static int s_numFiles = 0;

static int s_mode = 0;
static CdlFILTER s_filter = { 0 };
static int s_position = 0;
static volatile int s_reading = 0;		// also 0 when the read came to its end by itself

static SDL_mutex* s_ringMutex = NULL;
static u_char* s_ring = NULL;
static int s_ringSize = 0;				// in sectors
static StFrame s_frames[ST_MAX_SECTORS];	// a queue, in the order of the ring
static int s_firstFrame = 0;
static int s_numFrames = 0;
static u_int s_startFrame = 0;

u_int StCdIntrFlag = 0;

//--------------------------------------------------------------------------------
// the files of the folder

void PsyX_CDFS_Init_Folder(const char* cdFolder, const char* folder)
{
	size_t length;

	snprintf(s_cdFolder, sizeof(s_cdFolder), "%s", cdFolder);
	snprintf(s_pcFolder, sizeof(s_pcFolder) - 1, "%s", folder);

	length = strlen(s_pcFolder);

	if (length > 0 && s_pcFolder[length - 1] != '\\' && s_pcFolder[length - 1] != '/')
		strcat(s_pcFolder, "/");
}

CdlFILE* PsyX_CDStream_SearchFile(CdlFILE* fp, const char* name)
{
	const size_t folderLength = strlen(s_cdFolder);
	char path[sizeof(s_files[0].path)];
	char header[12];
	const char* baseName;
	FILE* file;
	char* c;
	long size;
	int start;
	int i;

	if (folderLength == 0 || SDL_strncasecmp(name, s_cdFolder, folderLength) != 0)
		return NULL;

	snprintf(path, sizeof(path), "%s%s", s_pcFolder, name + folderLength);

	for (c = path; *c; c++)
	{
		if (*c == '\\')
		{
			*c = '/';
		}
		else if (*c == ';')		// the version
		{
			*c = 0;
			break;
		}
	}

	for (i = 0; i < s_numFiles; i++)
	{
		if (!strcmp(s_files[i].path, path))
			break;
	}

	if (i == s_numFiles)
	{
		file = fopen(path, "rb");

		if (!file)
			return NULL;

		memset(header, 0, sizeof(header));
		fread(header, 1, sizeof(header), file);
		fseek(file, 0, SEEK_END);
		size = ftell(file);
		fclose(file);

		if (memcmp(header, "RIFF", 4) != 0 || memcmp(header + 8, "CDXA", 4) != 0)
			return NULL;

		start = i > 0 ? s_files[i - 1].start + s_files[i - 1].sectors + CD_PREGAP : CD_PREGAP;
		size = (size - CDXA_HEADER_SIZE) / CD_SECTOR_SIZE_MODE2;

		if (i == FOLDER_MAX_FILES || start + size >= CD_LAST_SECTOR)
		{
			eprinterr("no place on the CD for '%s'\n", path);
			return NULL;
		}

		strcpy(s_files[i].path, path);
		s_files[i].start = start;
		s_files[i].sectors = (int)size;
		s_numFiles++;
	}

	baseName = strrchr(name, '\\');
	snprintf(fp->name, sizeof(fp->name), "%s", baseName ? baseName + 1 : name);
	fp->size = s_files[i].sectors * CD_SECTOR_SIZE;
	CdIntToPos(s_files[i].start, &fp->pos);

	return fp;
}

//--------------------------------------------------------------------------------
// the ring of the frames

static int StRing_Lock()
{
	if (!s_ringMutex)
		return 0;

	SDL_LockMutex(s_ringMutex);
	return 1;
}

static void StRing_Unlock()
{
	SDL_UnlockMutex(s_ringMutex);
}

static StFrame* StRing_Frame(int index)
{
	return &s_frames[(s_firstFrame + index) % ST_MAX_SECTORS];
}

static u_char* StRing_Data(const StFrame* frame)
{
	return s_ring + frame->first * ST_DATA_BYTES;
}

// ring_size: in sectors
void StSetRing(u_long* ring_addr, u_long ring_size)
{
	if (!s_ringMutex)
		s_ringMutex = SDL_CreateMutex();

	StRing_Lock();
	s_ring = (u_char*)ring_addr;
	s_ringSize = ring_size > ST_MAX_SECTORS ? ST_MAX_SECTORS : (int)ring_size;
	s_numFrames = 0;
	StRing_Unlock();
}

void StClearRing(void)
{
	if (!StRing_Lock())
		return;

	s_numFrames = 0;
	StRing_Unlock();
}

void StUnSetRing(void)
{
	if (!StRing_Lock())
		return;

	s_ring = NULL;
	s_ringSize = 0;
	s_numFrames = 0;
	StRing_Unlock();
}

// NOTE: end_frame and the callbacks are not implemented; mode (1: 24 bit) makes no difference here
void StSetStream(u_long mode, u_long start_frame, u_long end_frame, void (*func1)(), void (*func2)())
{
	(void)mode;
	(void)end_frame;
	(void)func1;
	(void)func2;

	s_startFrame = (u_int)start_frame;
}

// 0: the next frame, 1: not there yet
u_long StGetNext(u_long** addr, u_long** header)
{
	u_long result = 1;
	int i;

	if (!StRing_Lock())
		return 1;

	for (i = 0; i < s_numFrames; i++)
	{
		StFrame* frame = StRing_Frame(i);

		if (frame->state == ST_LOCKED)
			continue;

		if (frame->state == ST_READY)
		{
			frame->state = ST_LOCKED;
			*addr = (u_long*)StRing_Data(frame);
			*header = (u_long*)&frame->header;
			result = 0;
		}

		break;
	}

	StRing_Unlock();

	return result;
}

// Frees the frame of StGetNext; 1: there is none at base
// NOTE: with several frames given out they are to be freed in their order
u_long StFreeRing(u_long* base)
{
	u_long result = 1;

	if (!StRing_Lock())
		return 1;

	if (s_numFrames > 0)
	{
		const StFrame* frame = StRing_Frame(0);

		if (frame->state == ST_LOCKED && (u_long*)StRing_Data(frame) == base)
		{
			s_firstFrame = (s_firstFrame + 1) % ST_MAX_SECTORS;
			s_numFrames--;
			result = 0;
		}
	}

	StRing_Unlock();

	return result;
}

// The interrupt of the CD on the PSX; here the thread fills the ring, and StCdIntrFlag stays 0
void StCdInterrupt(void)
{
}

//--------------------------------------------------------------------------------
// the drive

#ifndef __EMSCRIPTEN__

static SDL_Thread* s_thread = NULL;
static volatile SDL_threadID s_threadId = 0;
static volatile int s_stop = 0;
static int s_toRing = 0;				// the sectors go to the ring, not to the callback
static const u_char* s_callbackSector = NULL;

static int s_xaOld[2];					// the last two samples, left and right
static int s_xaOlder[2];

// Places a frame of count sectors, in one piece, behind the last one; NULL: the ring is full
static StFrame* StRing_AddFrame(int count)
{
	StFrame* frame;
	int first = 0;

	if (count <= 0 || count > s_ringSize || s_numFrames == ST_MAX_SECTORS)
		return NULL;

	if (s_numFrames > 0)
	{
		const int begin = StRing_Frame(0)->first;
		const StFrame* last = StRing_Frame(s_numFrames - 1);

		first = last->first + last->count;

		if (last->first >= begin)
		{
			// free: from first to the end, and from 0 to begin
			if (first + count > s_ringSize)
			{
				first = 0;

				if (count > begin)
					return NULL;
			}
		}
		else if (first + count > begin)
		{
			return NULL;
		}
	}

	frame = StRing_Frame(s_numFrames++);
	frame->state = ST_FILLING;
	frame->first = first;
	frame->count = count;
	frame->received = 0;

	return frame;
}

static void StRing_AddSector(const u_char* data)
{
	const StHEADER* header = (const StHEADER*)data;
	StFrame* frame;

	if (header->id != ST_VIDEO_ID || !StRing_Lock())
		return;

	frame = s_numFrames > 0 ? StRing_Frame(s_numFrames - 1) : NULL;

	if (frame && frame->state != ST_FILLING)
		frame = NULL;

	// a frame without its next sector is lost
	if (frame && (header->frameCount != frame->header.frameCount || header->secCount != frame->received))
	{
		s_numFrames--;
		frame = NULL;
	}

	// a frame that has no place is dropped, as by the PSX
	if (!frame && s_ring && header->secCount == 0 && header->frameCount >= s_startFrame)
	{
		frame = StRing_AddFrame(header->nSectors);

		if (frame)
			memcpy(&frame->header, header, sizeof(StHEADER));
	}

	if (frame)
	{
		memcpy(StRing_Data(frame) + frame->received * ST_DATA_BYTES, data + ST_HEADER_BYTES, ST_DATA_BYTES);

		if (++frame->received == frame->count)
			frame->state = ST_READY;
	}

	StRing_Unlock();
}

static void Reader_Close(SectorReader* reader)
{
	if (reader->fp)
		fclose(reader->fp);

	reader->fp = NULL;
}

// 0: no such sector
static int Reader_Read(SectorReader* reader, int sector, u_char* dest)
{
	const char* path = g_cdImageBinaryFileName;
	long offset;
	int file = -1;

	if (sector < 0)
		return 0;

	if (g_UseCDImage)
	{
		if (g_cdSectorSize != CD_SECTOR_SIZE_MODE2)
			return 0;

		offset = (long)sector * CD_SECTOR_SIZE_MODE2;
	}
	else
	{
		for (file = 0; file < s_numFiles; file++)
		{
			if (sector >= s_files[file].start && sector < s_files[file].start + s_files[file].sectors)
				break;
		}

		if (file == s_numFiles)
			return 0;

		path = s_files[file].path;
		offset = CDXA_HEADER_SIZE + (long)(sector - s_files[file].start) * CD_SECTOR_SIZE_MODE2;
	}

	if (!reader->fp || reader->file != file)
	{
		Reader_Close(reader);
		reader->fp = fopen(path, "rb");
		reader->file = file;

		if (!reader->fp)
			return 0;
	}

	if (ftell(reader->fp) != offset && fseek(reader->fp, offset, SEEK_SET) != 0)
		return 0;

	return fread(dest, CD_SECTOR_SIZE_MODE2, 1, reader->fp) == 1;
}

static int IsSoundSector(const u_char* sector)
{
	const int submode = sector[SUBHEADER_OFS + 2];

	return (submode & SUBMODE_AUDIO) && (submode & SUBMODE_REALTIME);
}

// XA ADPCM: units of 28 samples, the even ones left and the odd ones right in stereo
static void PlaySoundSector(const u_char* sector)
{
	static const int k0[4] = { 0, 60, 115, 98 };
	static const int k1[4] = { 0, 0, -52, -55 };
	const int coding = sector[SUBHEADER_OFS + 3];
	const int channels = (coding & CODING_STEREO) ? 2 : 1;
	short samples[XA_SECTOR_SAMPLES];

	// NOTE: 8 bit samples are not implemented
	if (coding & CODING_8BIT)
		return;

	for (int g = 0; g < XA_GROUPS; g++)
	{
		const u_char* group = sector + DATA_OFS + g * 128;

		for (int unit = 0; unit < XA_UNITS; unit++)
		{
			const int param = group[4 + unit];
			const int filter = (param >> 4) & 3;
			const int range = (param & 15) > 12 ? 9 : (param & 15);
			const int side = channels == 2 ? (unit & 1) : 0;
			short* out = samples + (g * XA_UNITS + (unit & ~(channels - 1))) * XA_UNIT_SAMPLES + side;

			for (int i = 0; i < XA_UNIT_SAMPLES; i++)
			{
				const int nibble = (group[16 + i * 4 + (unit >> 1)] >> ((unit & 1) * 4)) & 15;
				int value = (short)(nibble << 12) >> range;

				value += (s_xaOld[side] * k0[filter] + s_xaOlder[side] * k1[filter] + 32) >> 6;

				if (value > 32767)
					value = 32767;
				else if (value < -32768)
					value = -32768;

				s_xaOlder[side] = s_xaOld[side];
				s_xaOld[side] = value;
				out[i * channels] = (short)value;
			}
		}
	}

	PsyX_SPUAL_XA_Queue(samples, XA_SECTOR_SAMPLES / channels, channels, (coding & CODING_HALFRATE) ? 18900 : 37800);
}

static int DriveThread(void* data)
{
	static u_char result[8] = { 0 };

	const Uint64 frequency = SDL_GetPerformanceFrequency();
	const int speed = (s_mode & CdlModeSpeed) ? CD_SECTORS_SECOND * 2 : CD_SECTORS_SECOND;
	SectorReader dataReader = { NULL, -1 };
	SectorReader soundReader = { NULL, -1 };
	u_char sector[CD_SECTOR_SIZE_MODE2];
	int position = s_position;
	int soundPosition = position;
	int firstSound = -1;
	Uint64 start = SDL_GetPerformanceCounter();
	int count = 0;

	(void)data;

	s_threadId = SDL_ThreadID();
	memset(s_xaOld, 0, sizeof(s_xaOld));
	memset(s_xaOlder, 0, sizeof(s_xaOlder));

	while (!s_stop)
	{
		Uint64 due;
		Uint64 now;

		for (; soundPosition < position + XA_READ_AHEAD && !s_stop; soundPosition++)
		{
			if (!Reader_Read(&soundReader, soundPosition, sector))
				continue;

			if (!IsSoundSector(sector))
				continue;

			if ((s_mode & CdlModeSF) && (sector[SUBHEADER_OFS] != s_filter.file || sector[SUBHEADER_OFS + 1] != s_filter.chan))
				continue;

			PlaySoundSector(sector);

			if (firstSound == -1)
				firstSound = soundPosition;
		}

		if (firstSound != -1 && position >= firstSound)
			PsyX_SPUAL_XA_Play();

		// the sector comes when its time is over
		count++;
		due = start + count * frequency / speed;

		while ((now = SDL_GetPerformanceCounter()) < due && !s_stop)
			SDL_Delay(1);

		// far behind (the process was stopped): go on from here
		if (now > due + frequency / 2)
		{
			start = now;
			count = 0;
		}

		if (s_stop || !Reader_Read(&dataReader, position, sector))
			break;

		position++;

		// the sound sectors of other channels are not passed on either
		if (IsSoundSector(sector))
			continue;

		if (s_toRing)
		{
			StRing_AddSector(sector + DATA_OFS);
		}
		else
		{
			const CdlCB callback = g_readyCallback;

			if (callback)
			{
				s_callbackSector = sector;
				callback(CdlDataReady, result);
				s_callbackSector = NULL;
			}
		}
	}

	Reader_Close(&dataReader);
	Reader_Close(&soundReader);
	s_reading = 0;

	return 0;
}

void PsyX_CDStream_Stop(void)
{
	if (!s_thread)
		return;

	s_stop = 1;

	// a callback stops its own thread: it ends after the callback
	if (SDL_ThreadID() != s_threadId)
	{
		SDL_WaitThread(s_thread, NULL);
		s_thread = NULL;
		s_threadId = 0;
	}

	PsyX_SPUAL_XA_Stop();
}

// 0: there is no sector at the position
static int StartDrive(int toRing)
{
	SectorReader reader = { NULL, -1 };
	u_char sector[CD_SECTOR_SIZE_MODE2];
	int found;

	if (s_thread && SDL_ThreadID() == s_threadId)
	{
		eprinterr("a read can't be started from CdReadyCallback\n");
		return 0;
	}

	PsyX_CDStream_Stop();

	found = Reader_Read(&reader, s_position, sector);
	Reader_Close(&reader);

	if (!found)
		return 0;

	s_stop = 0;
	s_toRing = toRing;
	s_reading = 1;
	s_thread = SDL_CreateThread(DriveThread, "CDStream", NULL);

	if (!s_thread)
	{
		eprinterr("SDL_CreateThread failed: %s\n", SDL_GetError());
		s_reading = 0;
		return 0;
	}

	return 1;
}

static int IsDriveActive()
{
	return s_thread != NULL;
}

int PsyX_CDStream_GetSector(void* madr, int size)
{
	int offset = DATA_OFS;

	if (!s_thread || SDL_ThreadID() != s_threadId || !s_callbackSector)
		return 0;

	if (s_mode & CdlModeSize1)
		offset = SIZE1_OFS;

	size *= 4;

	if (size > CD_SECTOR_SIZE_MODE2 - offset)
		size = CD_SECTOR_SIZE_MODE2 - offset;

	memcpy(madr, s_callbackSector + offset, size);
	return 1;
}

#else

static int StartDrive(int toRing)
{
	return 0;
}

static int IsDriveActive()
{
	return 0;
}

void PsyX_CDStream_Stop(void)
{
}

int PsyX_CDStream_GetSector(void* madr, int size)
{
	return 0;
}

#endif // __EMSCRIPTEN__

void PsyX_CDStream_Reset(void)
{
	PsyX_CDStream_Stop();
	s_mode = 0;
}

int PsyX_CDStream_Command(u_char com, const u_char* param)
{
	// without an image the commands are only for the stream
	const int onlyStream = !g_UseCDImage && s_cdFolder[0] != 0;
	const int active = IsDriveActive();

	switch (com)
	{
	case CdlSetloc:
	case CdlSeekL:
		if (param)
			s_position = CdPosToInt((CdlLOC*)param);

		return onlyStream || com == CdlSeekL;
	case CdlSetmode:
		if (param)
			s_mode = *param;

		return onlyStream;
	case CdlSetfilter:
		if (param)
			s_filter = *(const CdlFILTER*)param;

		return onlyStream;
	case CdlReadN:
	case CdlReadS:
		if ((s_mode & CdlModeRT) == 0)
			return 0;

		if (param)
			s_position = CdPosToInt((CdlLOC*)param);

		return StartDrive(0);
	case CdlPause:
	case CdlStop:
		PsyX_CDStream_Stop();
		return onlyStream || active;
	}

	return 0;
}

// NOTE: CdlStatRead only for the real time reads
int CdStatus(void)
{
	return s_reading ? (CdlStatStandby | CdlStatRead) : CdlStatStandby;
}

// NOTE: only for CdlModeStream; CdRead reads the other data
int CdRead2(int mode)
{
	if ((mode & CdlModeStream) == 0)
	{
		eprinterr("CdRead2 without CdlModeStream is not implemented\n");
		return 0;
	}

	s_mode = mode & 0xFF;
	return StartDrive(1);
}
