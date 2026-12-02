#include "../PsyX_main.h"
#include "psx/libmcrd.h"
#include <stdio.h>
#include <string.h>

// Memory cards as raw 128 KiB card images (the .mcr/.mcd format of emulators), one per port:
// "0.MCD" for the channels 0x00-0x03, "1.MCD" for 0x10-0x13 (PsyQ channel = port << 4 | slot).
// A missing file is a card that is not inserted; MemCardStart creates a formatted 0.MCD.
//
// Image layout: 16 blocks of 8 KiB. Block 0 holds the header frame ("MC"), 15 directory frames
// (one per data block) and the broken sector list; blocks 1-15 hold the file data. Every frame of
// block 0 is 128 bytes with an XOR checksum in its last byte.
//
// The asynchronous functions (MemCardExist, MemCardAccept, MemCardReadFile, MemCardWriteFile,
// MemCardReadData, MemCardWriteData) do their work at once and leave the result for MemCardSync,
// which returns it once (1) and then reports no registered command (-1).

#define MC_PORT(chan)		(((chan) >> 4) & 1)

#define MC_CARD_SIZE		(128 * 1024)
#define MC_BLOCK_SIZE		(8 * 1024)
#define MC_FRAME_SIZE		128
#define MC_NUM_BLOCKS		15

#define MC_STATE_FREE		0xA0	// also 0xA1-0xA3: deleted
#define MC_STATE_FIRST		0x51
#define MC_STATE_MIDDLE		0x52
#define MC_STATE_LAST		0x53

#pragma pack(push,1)
typedef struct MemoryCardFrame
{
	unsigned int state;		// MC_STATE_*
	unsigned int size;		// file size in bytes (first block only)
	unsigned short next;	// next block of the file (0-14), 0xFFFF last
	char name[21];
	char padding[96];
	unsigned char checksum;	// XOR of bytes 0-126
} MemoryCardFrame_s, *MemoryCardFrame_p;
#pragma pack(pop)

static int bCanUseMemoryCardFuncs = 0;
static int memoryCardsNew[2];			// a card not yet accepted since MemCardStart

static int memoryCardPending = 0;		// a result waits for MemCardSync
static int memoryCardCmds = 0;
static int memoryCardResult = 0;
static MemCB memoryCardCallback = NULL;

static int openPort = -1;				// MemCardOpen
static int openFirstBlock = -1;

static unsigned char cardImage[MC_CARD_SIZE];

static void MC_CardName(int port, char* buf)
{
	sprintf(buf, "%d.MCD", port);
}

// loads the card image of a port; 0 when no card is inserted
static int MC_Load(int port)
{
	char name[16];
	FILE* fp;
	size_t n;

	MC_CardName(port, name);
	fp = fopen(name, "rb");

	if (fp == NULL)
		return 0;

	memset(cardImage, 0, sizeof(cardImage));
	n = fread(cardImage, 1, sizeof(cardImage), fp);
	fclose(fp);

	return n > 0;
}

static int MC_Save(int port)
{
	char name[16];
	FILE* fp;

	MC_CardName(port, name);
	fp = fopen(name, "wb");

	if (fp == NULL)
		return 0;

	fwrite(cardImage, 1, sizeof(cardImage), fp);
	fclose(fp);
	return 1;
}

static int MC_IsFormatted(void)
{
	return cardImage[0] == 'M' && cardImage[1] == 'C';
}

static MemoryCardFrame_s* MC_Dir(int block)
{
	return (MemoryCardFrame_s*)&cardImage[(block + 1) * MC_FRAME_SIZE];
}

static void MC_Checksum(unsigned char* frame)
{
	unsigned char sum = 0;
	int i;

	for (i = 0; i < MC_FRAME_SIZE - 1; i++)
		sum ^= frame[i];

	frame[MC_FRAME_SIZE - 1] = sum;
}

static void MC_FreeDir(int block)
{
	MemoryCardFrame_s* dir = MC_Dir(block);

	memset(dir, 0, MC_FRAME_SIZE);
	dir->state = MC_STATE_FREE;
	dir->next = 0xFFFF;
	MC_Checksum((unsigned char*)dir);
}

static void MC_Format(void)
{
	int i;
	unsigned char* frame;

	memset(cardImage, 0, sizeof(cardImage));

	cardImage[0] = 'M';
	cardImage[1] = 'C';
	MC_Checksum(cardImage);

	for (i = 0; i < MC_NUM_BLOCKS; i++)
		MC_FreeDir(i);

	// broken sector list: none
	for (i = 16; i < 36; i++)
	{
		frame = &cardImage[i * MC_FRAME_SIZE];
		memset(frame, 0, MC_FRAME_SIZE);
		*(unsigned int*)frame = 0xFFFFFFFF;
		*(unsigned short*)(frame + 8) = 0xFFFF;
		MC_Checksum(frame);
	}

	// write test frame: a copy of the header
	memcpy(&cardImage[63 * MC_FRAME_SIZE], cardImage, MC_FRAME_SIZE);
}

// the first block of the named file, -1 if there is none
static int MC_FindFile(const char* name)
{
	int i;
	MemoryCardFrame_s* dir;

	for (i = 0; i < MC_NUM_BLOCKS; i++)
	{
		dir = MC_Dir(i);

		if ((dir->state & 0xFF) == MC_STATE_FIRST && strncmp(dir->name, name, 20) == 0)
			return i;
	}

	return -1;
}

// copies bytes from/to the file that starts at the block, from the file offset ofs
static int MC_Transfer(int first, unsigned char* buf, int ofs, int bytes, int write)
{
	int block = first;
	int count;
	int pos;

	// skip whole blocks
	while (ofs >= MC_BLOCK_SIZE)
	{
		block = MC_Dir(block)->next;

		if (block >= MC_NUM_BLOCKS)
			return 0;

		ofs -= MC_BLOCK_SIZE;
	}

	while (bytes > 0)
	{
		count = MC_BLOCK_SIZE - ofs;

		if (count > bytes)
			count = bytes;

		pos = (block + 1) * MC_BLOCK_SIZE + ofs;

		if (write)
			memcpy(&cardImage[pos], buf, count);
		else
			memcpy(buf, &cardImage[pos], count);

		buf += count;
		bytes -= count;
		ofs = 0;

		if (bytes > 0)
		{
			block = MC_Dir(block)->next;

			if (block >= MC_NUM_BLOCKS)
				return 0;
		}
	}

	return 1;
}

// leaves a command result for MemCardSync
static void MC_Finish(int cmds, int result)
{
	memoryCardCmds = cmds;
	memoryCardResult = result;
	memoryCardPending = 1;

	if (memoryCardCallback)
		memoryCardCallback(cmds, result);
}

// pattern match of the PsyQ directory functions: '?' any character, '*' the rest
static int MC_NameMatch(const char* pattern, const char* name)
{
	int i;

	for (i = 0; i < 20; i++)
	{
		if (pattern[i] == '*')
			return 1;

		if (pattern[i] == '\0')
			return name[i] == '\0';

		if (pattern[i] != '?' && pattern[i] != name[i])
			return 0;
	}

	return 1;
}

void MemCardInit(int val)
{
	bCanUseMemoryCardFuncs = 0;
	memoryCardPending = 0;
	memoryCardsNew[0] = 1;
	memoryCardsNew[1] = 1;
	openPort = -1;
}

void MemCardEnd()
{
	bCanUseMemoryCardFuncs = 0;
}

void MemCardStart()
{
	bCanUseMemoryCardFuncs = 1;
	memoryCardPending = 0;
	memoryCardsNew[0] = 1;
	memoryCardsNew[1] = 1;

	// slot 1 always holds a card: create a formatted one on the first start
	if (!MC_Load(0))
	{
		MC_Format();
		MC_Save(0);
	}
}

void MemCardStop()
{
	bCanUseMemoryCardFuncs = 0;
	memoryCardPending = 0;
	openPort = -1;
}

int MemCardExist(int chan)
{
	int port = MC_PORT(chan);

	if (!bCanUseMemoryCardFuncs)
		return 0;

	if (!MC_Load(port))
		MC_Finish(McFuncExist, McErrCardNotExist);
	else if (memoryCardsNew[port])
		MC_Finish(McFuncExist, McErrNewCard);
	else
		MC_Finish(McFuncExist, McErrNone);

	return 1;
}

int MemCardAccept(int chan)
{
	int port = MC_PORT(chan);

	if (!bCanUseMemoryCardFuncs)
		return 0;

	if (!MC_Load(port))
	{
		MC_Finish(McFuncAccept, McErrCardNotExist);
	}
	else if (!MC_IsFormatted())
	{
		MC_Finish(McFuncAccept, McErrNotFormat);
	}
	else if (memoryCardsNew[port])
	{
		memoryCardsNew[port] = 0;
		MC_Finish(McFuncAccept, McErrNewCard);
	}
	else
	{
		MC_Finish(McFuncAccept, McErrNone);
	}

	return 1;
}

int MemCardOpen(int chan, char* file, int flag)
{
	int port = MC_PORT(chan);
	int first;

	if (!bCanUseMemoryCardFuncs || !MC_Load(port))
		return McErrCardNotExist;

	if (!MC_IsFormatted())
		return McErrNotFormat;

	first = MC_FindFile(file);

	if (first < 0)
		return McErrFileNotExist;

	openPort = port;
	openFirstBlock = first;
	return McErrNone;
}

void MemCardClose()
{
	openPort = -1;
	openFirstBlock = -1;
}

int MemCardReadData(unsigned int* adrs, int ofs, int bytes)
{
	if (!bCanUseMemoryCardFuncs || openPort < 0 || (bytes % MC_FRAME_SIZE) != 0)
		return 0;

	if (!MC_Load(openPort))
	{
		MC_Finish(McFuncReadData, McErrCardNotExist);
		return 1;
	}

	MC_Finish(McFuncReadData, MC_Transfer(openFirstBlock, (unsigned char*)adrs, ofs, bytes, 0) ? McErrNone : McErrFileNotExist);
	return 1;
}

int MemCardWriteData(unsigned int* adrs, int ofs, int bytes)
{
	if (!bCanUseMemoryCardFuncs || openPort < 0 || (bytes % MC_FRAME_SIZE) != 0)
		return 0;

	if (!MC_Load(openPort))
	{
		MC_Finish(McFuncWriteData, McErrCardNotExist);
		return 1;
	}

	if (!MC_Transfer(openFirstBlock, (unsigned char*)adrs, ofs, bytes, 1))
	{
		MC_Finish(McFuncWriteData, McErrFileNotExist);
		return 1;
	}

	MC_Save(openPort);
	MC_Finish(McFuncWriteData, McErrNone);
	return 1;
}

int MemCardReadFile(int chan, char* file, unsigned int* adrs, int ofs, int bytes)
{
	int port = MC_PORT(chan);
	int first;

	if (!bCanUseMemoryCardFuncs || (bytes % MC_FRAME_SIZE) != 0)
		return 0;

	if (!MC_Load(port) || !MC_IsFormatted())
		return 0;

	first = MC_FindFile(file);

	if (first < 0)
		return 0;

	MC_Finish(McFuncReadFile, MC_Transfer(first, (unsigned char*)adrs, ofs, bytes, 0) ? McErrNone : McErrFileNotExist);
	return 1;
}

int MemCardWriteFile(int chan, char* file, unsigned int* adrs, int ofs, int bytes)
{
	int port = MC_PORT(chan);
	int first;

	if (!bCanUseMemoryCardFuncs || (bytes % MC_FRAME_SIZE) != 0)
		return 0;

	if (!MC_Load(port) || !MC_IsFormatted())
		return 0;

	first = MC_FindFile(file);

	if (first < 0)
		return 0;

	if (!MC_Transfer(first, (unsigned char*)adrs, ofs, bytes, 1))
	{
		MC_Finish(McFuncWriteFile, McErrFileNotExist);
		return 1;
	}

	MC_Save(port);
	MC_Finish(McFuncWriteFile, McErrNone);
	return 1;
}

int MemCardCreateFile(int chan, char* file, int blocks)
{
	int port = MC_PORT(chan);
	int freeBlocks[MC_NUM_BLOCKS];
	int numFree = 0;
	int i;
	MemoryCardFrame_s* dir;

	if (!bCanUseMemoryCardFuncs || !MC_Load(port))
		return McErrCardNotExist;

	if (!MC_IsFormatted())
		return McErrNotFormat;

	if (MC_FindFile(file) >= 0)
		return McErrAlreadyExist;

	for (i = 0; i < MC_NUM_BLOCKS; i++)
	{
		if ((MC_Dir(i)->state & 0xF0) == MC_STATE_FREE)
			freeBlocks[numFree++] = i;
	}

	if (blocks < 1 || blocks > numFree)
		return McErrBlockFull;

	for (i = 0; i < blocks; i++)
	{
		dir = MC_Dir(freeBlocks[i]);
		memset(dir, 0, MC_FRAME_SIZE);

		if (i == 0)
		{
			dir->state = MC_STATE_FIRST;
			dir->size = blocks * MC_BLOCK_SIZE;
			strncpy(dir->name, file, 20);
		}
		else
		{
			dir->state = (i == blocks - 1) ? MC_STATE_LAST : MC_STATE_MIDDLE;
		}

		dir->next = (i == blocks - 1) ? 0xFFFF : freeBlocks[i + 1];
		MC_Checksum((unsigned char*)dir);

		memset(&cardImage[(freeBlocks[i] + 1) * MC_BLOCK_SIZE], 0, MC_BLOCK_SIZE);
	}

	MC_Save(port);
	return McErrNone;
}

int MemCardDeleteFile(int chan, char* file)
{
	int port = MC_PORT(chan);
	int block;
	int next;

	if (!bCanUseMemoryCardFuncs || !MC_Load(port))
		return McErrCardNotExist;

	if (!MC_IsFormatted())
		return McErrNotFormat;

	block = MC_FindFile(file);

	if (block < 0)
		return McErrFileNotExist;

	while (block >= 0 && block < MC_NUM_BLOCKS)
	{
		next = MC_Dir(block)->next;
		MC_FreeDir(block);
		block = next;
	}

	MC_Save(port);
	return McErrNone;
}

int MemCardFormat(int chan)
{
	int port = MC_PORT(chan);

	if (!bCanUseMemoryCardFuncs || !MC_Load(port))
		return McErrCardNotExist;

	MC_Format();
	MC_Save(port);
	return McErrNone;
}

int MemCardUnformat(int chan)
{
	int port = MC_PORT(chan);

	if (!bCanUseMemoryCardFuncs || !MC_Load(port))
		return McErrCardNotExist;

	memset(cardImage, 0, sizeof(cardImage));
	MC_Save(port);
	return McErrNone;
}

int MemCardSync(int mode, int* cmds, int* rslt)
{
	if (!memoryCardPending)
		return -1;

	*cmds = memoryCardCmds;
	*rslt = memoryCardResult;
	memoryCardPending = 0;
	return 1;
}

MemCB MemCardCallback(MemCB func)
{
	MemCB old = memoryCardCallback;
	memoryCardCallback = func;
	return old;
}

int MemCardGetDirentry(int chan, char* name, struct DIRENTRY* dir, int* files, int ofs, int max)
{
	int port = MC_PORT(chan);
	int i;
	int found = 0;
	MemoryCardFrame_s* frame;

	*files = 0;

	if (!bCanUseMemoryCardFuncs || !MC_Load(port))
		return McErrCardNotExist;

	if (!MC_IsFormatted())
		return McErrNotFormat;

	for (i = 0; i < MC_NUM_BLOCKS && *files < max; i++)
	{
		frame = MC_Dir(i);

		if ((frame->state & 0xFF) != MC_STATE_FIRST || !MC_NameMatch(name, frame->name))
			continue;

		if (found++ < ofs)
			continue;

		memset(dir, 0, sizeof(struct DIRENTRY));
		memcpy(dir->name, frame->name, 20);
		dir->attr = frame->state & 0xF0;
		dir->size = frame->size;
		dir->next = NULL;
		dir->head = (i + 1) * (MC_BLOCK_SIZE / MC_FRAME_SIZE);
		dir++;
		(*files)++;
	}

	return McErrNone;
}
