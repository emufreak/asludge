#include <exec/types.h>
#include "people.h"
#include "sprites.h"

//destinationtypes
#define SCREEN 1
#define BACKDROP 2

struct CleanupQueue
{
    UWORD x;
    UWORD y;
    struct onScreenPerson *person;
    UWORD widthinwords;
    UWORD height;
    UWORD startxinbytes;
    UWORD starty;
    BOOL due;                   /* a change of an earlier script pass (CstChangesDue) */
    struct CleanupQueue *next;
};

APTR CstAllocVec( ULONG bytesize, ULONG requirements );
void CstBlankScreen( int x1, int y1, int x2, int y2);
UWORD * CstCreateCopperlist( int width);
void CstCreateZBufferLayer (BYTE *zbufferdata, UWORD x, UWORD y, UWORD width, UWORD height);
void CstDisplayCursor(UWORD x, UWORD y, UWORD height, UBYTE *spritedata);
void CstDrawBackdrop();
void CstFadeIn();
void CstFrameStats( UWORD frames);
extern UWORD CstFrameStep;
void CstChooseFrameRate();
void CstLeakDump( void);        /* LEAKTRACK builds only: printConsole ("LEAKS") */
void CstCountFrame();
void CstFadeOut();
void CstStartFadeIn( int count);
void CstScaleChanged( int horizon, int divide);
void CstBuildScaledSprites();
void CstChangesDue();
void CstHoldChanges();
void CstReleaseChanges();
void CstForgetScaledSprites( struct loadedSpriteBank *bank);
struct sprite *CstSpriteForPerson( struct sprite *single, struct onScreenPerson *person);
void CstStartFadeOut( int count, int r, int g, int b);
void CstSetFadeMask( int mask);
void CstSetFadeSpeed( int levels);
BOOL CstSetColour( int reg, int r, int g, int b);      /* setColour (custom.c) */
BOOL CstSetCopperSplit( int y1, int y2, int reg, int r, int g, int b);
void CstClearCopperSplits();
void CstRefreshSplits();
void CstApplySplits();
BOOL CstFillArea( int x1, int y1, int x2, int y2, int colour);
int CstSaveArea( int x1, int y1, int x2, int y2);
BOOL CstRestoreArea( int number);
void CstFreeBuffer();
void CstFreeVec( APTR memptr);
void CstFreeze();
void CstLoadBackdrop( BPTR fp, int x, int y, int loadpalette);
void CstPasteChar( struct sprite *single, WORD x, WORD y);
BOOL CstReserveBackdrop(int width, int height);
void CstRestoreScreen();
void CstPeopleBegin();          /* A7.1: a pass starts to record the persons it draws */
void CstDrawPeople();           /* A7.1: the persons are blitted after the restore, unless nothing changed since the buffer was drawn */
void CstPictureChanged();       /* A7.1: a z-buffer panel or a sprite bank was made or freed: the persons are drawn again */
void CstSaveSnapshot(BPTR fp);
BOOL CstRestoreSnapshot(BPTR fp);
void CstLoadReset();
void CstSaveAdditions(BPTR fp);
BOOL CstLoadAdditions(BPTR fp);
void CstScaleSprite( struct sprite *single, struct onScreenPerson *person, WORD x, WORD y, UWORD destinationtype);
void CstSetCl(UWORD *copperlist);
void CstSwapBuffer();
#ifdef SWAPPROBE
void CstProbeLine( int at);    /* a probe build (-DSWAPPROBE): the beam's line after the frame wait (0), the swap (1), the fade tick (2), the splits (3) */
#endif
void CstHwSpriteBegin();
BOOL CstHwSprite( const void *who, UWORD *block, int height, int x, int y);
void CstHwSpriteEnd();
BOOL CstCameraShake( int intensity, int duration, int falloff);   /* A13: cameraShake, cameraShakeStop (custom.c) */
void CstCameraShakeStop();
void CstShakePass();
void CstShakeSpriteOffset( int *dx, int *dy);
void CstHwSpriteSwap();
void CstUnfreeze();
void CstInitVBlankHandler();
BOOL CstParticlesLoad( int fileNumber);   /* A11: particlesLoad, particlesStart, particlesStop, particlesFree (custom.c) */
BOOL CstParticlesStart();
void CstParticlesStop();
void CstParticlesFree();
void CstParticlesPass();        /* after the swap: the draw buffer loses last time's squares */
void CstParticlesDraw();        /* after the persons: this pass's squares */
void CstParticlesSwap();        /* at the swap: the effect's sprites */
void CstParticlesCount();       /* printConsole ("PLANE5") */
void CstVBlankHandler();
BOOL CstFadeTableLoad( int fileNumber);   /* A12: fadeTableLoad, fadeTableStart, fadeTableRatio, fadeTableTicks (custom.c) */
void CstFadeTableStart( int kind, int frames, int out);
int CstFadeTableRatio();
int CstFadeTableTicks();
void CstFadeTableTick();        /* once a pass, after the game loop's wait for the end of the frame (main_sludge.c) */
void CstFadeTableLog();         /* once a pass: the line of a fade that has ended */
void CstFadeTableHold( int kind, int rho);      /* FADETEST builds: printConsole ("FHOLD kind rho") */
void CstFadeTableRegisters();   /* FADETEST builds: printConsole ("FREGS") */
