#ifndef PSYX_CDSTREAM_H
#define PSYX_CDSTREAM_H

/* Real time reads of the CD (CdlModeRT): the sound sectors (XA ADPCM) are played, the others go to the
   ring of the St functions (CdRead2 with CdlModeStream) or to the callback of CdReadyCallback.
   LIBCD.C passes the commands on. */

#include "psx/libcd.h"

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
extern "C" {
#endif

/* Finds a file in the folder of PsyX_CDFS_Init_Folder; NULL: none, or not in raw sectors */
extern CdlFILE* PsyX_CDStream_SearchFile(CdlFILE* fp, const char* name);

/* 1: the command is done; 0: it is not for the stream (it may still remember the position or the mode) */
extern int PsyX_CDStream_Command(u_char com, const u_char* param);

/* The sector of the CdReadyCallback being called; 0: not called from a callback of the stream */
extern int PsyX_CDStream_GetSector(void* madr, int size);

/* Stops the read and its sound */
extern void PsyX_CDStream_Stop(void);

/* CdInit: also forgets the mode */
extern void PsyX_CDStream_Reset(void);

#if defined(_LANGUAGE_C_PLUS_PLUS)||defined(__cplusplus)||defined(c_plusplus)
}
#endif

#endif // PSYX_CDSTREAM_H
