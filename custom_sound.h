/* The sound driver (custom_sound.c): one song (LSPlayer) and a sample on each of Paula's four channels. What sound.c calls; nobody else
   touches the sound hardware. Volumes are Paula's (0 to 64) in 16.16 fixed point, times are ticks (a tick is a frame, 1/50 s). */
#ifndef CUSTOM_SOUND_H
#define CUSTOM_SOUND_H

#include <exec/types.h>

#define CSTSOUNDCHANNELS 4
#define CSTSOUNDFULL (64L << 16)        /* full volume */

/* The engine's start and exit (main.c), and the Copper list (custom.c) */
void CstSoundStart( void);
void CstSoundStop( void);
ULONG *CstSoundCopper( ULONG *cl);
void CstSoundCopperGone( void);

/* The song */
BOOL CstSongStart( void *score, void *bank, ULONG at, BOOL loops, ULONG looptick, LONG volume);
void CstSongStop( void);
void CstSongFade( LONG volume, int ticks);
BOOL CstSongOn( void);

/* The samples: a sample is known by the address of its data */
void CstVoiceStart( int channel, UWORD *data, ULONG bytes, UWORD period, LONG volume, BOOL loops);
void CstVoiceFade( const UWORD *data, LONG volume, int ticks);
BOOL CstVoiceStop( const UWORD *data);

ULONG CstSoundAskedTick( void);
void CstSoundSettle( void);

#endif
