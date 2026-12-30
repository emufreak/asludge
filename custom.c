#define CSTCOPSIZE 640       /* (A11: a running particle effect adds a jump and the restore of up to 32 registers) */
#define CSTBPL1HIGH 28*2+1
#define CSTBPL1LOW 29*2+1
#define CSTBPL2HIGH 30*2+1
#define CSTBPL2LOW 31*2+1
#define CSTBPL3HIGH 32*2+1
#define CSTBPL3LOW 33*2+1
#define CSTBPL4HIGH 34*2+1
#define CSTBPL4LOW 35*2+1
#define CSTBPL5HIGH 36*2+1
#define CSTBPL5LOW 37*2+1
#define CSTMAXWIDTHSPRITE 208
#define CSTMAXHEIGHTSPRITE 200
// #define EMULATOR

/* (A13) The screen buffers and the backdrop: rows of 21 words, the picture 8 pixels in. The display fetches 21 words from DDFSTRT $30
   with a BPLCON1 base delay of 8, so the picture is where it was on the screen (the window is still DIWSTRT $2C81), and the frame's
   inner edges (picture x 8 and 312) are word edges of the bitmap: the camera shake moves the frame's hole alone with BPLCON1 (the
   Copper writes it in the middle of each line). Everything that addresses a buffer goes through these: a picture x is the bitmap's
   x - CSTORIGIN; the bitmap's columns 0-7 and 328-335 are not shown. The fetch at $30 takes sprite 7's DMA slots on every line of the
   picture: persons get sprites 2 to 6 (custom_hwsprite.c). The z-buffer's panels stay in the picture's own 40-byte rows.
   wiki/plan-amiga.md section 18. */
#define CSTROW 42                       /* bytes in a row of a screen buffer or the backdrop */
#define CSTROWWORDS 21
#define CSTORIGIN 8                     /* the picture's x 0 in the bitmap */
#define CSTROWS 256                     /* rows: winHeight */
#define CSTPLANE (CSTROW * CSTROWS)     /* a bitplane of a screen buffer or the backdrop */
#define CSTBITMAPWIDTH (CSTROWWORDS * 16)

#include <exec/execbase.h>
#include <exec/types.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <proto/graphics.h>
#include <hardware/custom.h>
#include <hardware/intbits.h>

#include "custom.h"
#include "moreio.h"
#include "gamefile.h"
#include "support/gcc8_c_support.h"
#include "zbuffer.h"
#include "profile.h"
#include "sludger.h"
#include "language.h"         /* gameSettings */
#include "stringy.h"
#include "fileset.h"          /* (A11) openFileFromNum, finishAccess: the particle file */

extern struct loadedFunction *allRunningFunctions;   /* sludger.c: the script threads */
extern char **allUserFunc;
extern int numUserFunc;

void CstRefreshSplits();
static UWORD CstClampChannel( int level);
static int CstSplitsInList = 0;      /* splits written into the Copper list at the moment */

extern int varfadeOut;
extern int varfadeIn;
extern int numColorsAdapt;
extern struct zBufferData *zBuffer;
extern unsigned int winWidth, winHeight;


UWORD textPaletteIndex = 0;
struct Interrupt *CstVbint;
UWORD CstLoadPalette = 0;
UWORD CstBackdropSize;
UWORD CstBackdropSizePlane;
UWORD *CstBackDrop;
UWORD *CstBackDropBackup;
UWORD *CstCopperList;
ULONG *CstViewBuffer;
ULONG *CstDrawBuffer;
struct CleanupQueue *CstCleanupQueueViewBuffer = NULL;
struct CleanupQueue *CstCleanupQueueDrawBuffer = NULL;
UWORD *CstClColor;
UWORD CstFrameCounter = 0;
ULONG CstPassesDrawn = 0, CstPassesSkipped = 0;     /* A7.1: the passes that blitted persons, and those that left the draw buffer alone */
ULONG CstPassesPartly = 0, CstPersonsBlitted = 0, CstPersonsRecorded = 0;
ULONG CstPersonsCut = 0;        /* (A7.6) blits of an unchanged person cut to a rectangle of the changed area */
static void CstForgetSignatures();      /* A7.1, with the rest of it below */
UWORD *CstPalette;
UWORD *CstClCursor;
UBYTE *CstZBufferResult;
UBYTE *CstZBufferWork;


ULONG CstClSprites[] = { 0x001200000, 0x001220000,0x001240000,0x001260000, 0x001280000,
        0x0012a0000, 0x0012c0000, 0x0012e0000, 0x001300000, 0x001320000, 0x001340000,
                 0x001360000, 0x001380000, 0x0013a0000, 0x0013c0000, 0x0013e0000  };

ULONG CstClScreen[] = { 0x001fc0000, 0x001060000, 0x0009687ff,
        0x0008e2c81, 0x00090f4c1,0x000920030, 0x0009400d0,   /* DIWSTRT $2C81, DIWSTOP $F4C1: line 44 to line 244; (A13) DDFSTRT $30: 21 words */
        0x001020088, 0x001040024, 0x001080000, 0x0010a0000, 0x001005200 };     /* (A13) BPLCON1 $0088: the bitmap's x 8 at the window's x 0 */

ULONG CstClBitplanes[] = { 0x0e00000, 0x0e20000, 0x0e40000, 0x0e60000,
    0x0e80000, 0x0ea0000, 0x0ec0000, 0x0ee0000,
    0x0f00000, 0x0f20000 };

ULONG CstClColorTemplate[] = {
    0x1800000, 0x1820000, 0x1840000, 0x1860000, 0x1880000, 0x18a0000, 0x18c0000, 0x18e0000,
    0x1900000, 0x1920000, 0x1940000, 0x1960000, 0x1980000, 0x19a0000, 0x19c0000, 0x19e0000,
    0x1a00000, 0x1a20000, 0x1a40000, 0x1a60000, 0x1a80000, 0x1aa0000, 0x1ac0000, 0x1ae0000,
    0x1b00000, 0x1b20000, 0x1b40000, 0x1b60000, 0x1b80000, 0x1ba0000, 0x1bc0000, 0x1be0000
};

/* ---- Fades ---------------------------------------------------------------------------------------------------------------- */

/* A fade moves the first `numColorsAdapt` colour registers one level on every pass of the game loop (a level is a sixteenth of a
   channel, so a fade takes 15 passes at most; setFadeSpeed makes it more levels a pass): fadeOut towards one colour, fadeIn towards the palette of the last backdrop that
   loaded one. The registers after them are not touched, so what is drawn in registers 16 to 31 stays as it is. The fade is over
   when no register changes any more; a script waits for it by counting passes. */

UWORD CstFadeColour = 0;        /* the colour fadeOut moves towards, as a colour word (0RGB) */
UWORD CstFadedRegisters = 0;    /* the registers a fade has taken from the palette: a palette that is loaded leaves them as they
                                   are, and fadeIn brings them to it (a room is loaded while the screen is black, then faded in) */

/* setFadeSpeed (levels): a fade that starts from now on moves a channel up to this many levels on every pass, so it takes 15 / levels
   passes at most (1, the default, is 15 passes). A flash of the original is at its colour at once and back in about 8 frames. The speed
   is taken when a fade starts (CstFadeStep), so a script can set it, start a fade and set it back. */
UWORD CstFadeSpeed = 1;
static UWORD CstFadeStep = 1;   /* the speed of the fade that runs */

static void CstFtCancel();              /* the table fades (A12), below the fades by passes */
static void CstFtPaletteLoaded();

static UWORD CstStepChannel( UWORD value, UWORD target) {
  if( value < target) return target - value > CstFadeStep ? value + CstFadeStep : target;
  if( value > target) return value - target > CstFadeStep ? value - CstFadeStep : target;
  return value;
}

static UWORD CstStepColour( UWORD colour, UWORD target) {
  UWORD r = CstStepChannel( (colour >> 8) & 15, (target >> 8) & 15);
  UWORD g = CstStepChannel( (colour >> 4) & 15, (target >> 4) & 15);
  UWORD b = CstStepChannel( colour & 15, target & 15);
  return (r << 8) | (g << 4) | b;
}

/* A fade mask (E14, A6): registers 16 to 30 (bit n is register 16 + n) that fade with every fade, besides the first `count`. The
   wisps are hardware sprites and can only draw in registers that lie between the frame's: a flash brightens them, and not the frame. */
UWORD CstFadeMask = 0;          /* set by setFadeMask */
UWORD CstFadedMask = 0;         /* the registers of the mask that a fade has taken from the palette (a mask that changes while they are faded must not strand them) */

static BOOL CstRegisterFades( int i, int count, UWORD mask) {
  return i < count || (i >= 16 && i < 31 && ((mask >> (i - 16)) & 1));
}

/* To fade the first `count` registers and those of the mask one level: each moves towards its entry in the palette, or towards the
   one colour when there is no palette. Says whether anything changed. */
static BOOL CstFadeRegisters( int count, UWORD colour, UWORD *palette, UWORD mask) {
  UWORD *register_ = CstClColor + 1;   /* the Copper list holds a MOVE per register: its opcode, then the colour */
  BOOL changed = FALSE;
  int last = count;
  if( mask) last = 31;
  for(int i=0; i<last; i++) {
    if( CstRegisterFades( i, count, mask)) {
      UWORD target = palette ? palette[i] : colour;
      if( *register_ != target) {
        *register_ = CstStepColour( *register_, target);
        changed = TRUE;
      }
    }
    register_ += 2;
  }
  return changed;
}

/* setFadeMask (mask): the registers 16 to 30 that fade with every fadeOut and fadeIn from now on. */
void CstSetFadeMask( int mask) {
  CstFadeMask = (UWORD) (mask & 0x7fff);
}

/* setFadeSpeed (levels): 1 to 15 (out of range is clamped) */
void CstSetFadeSpeed( int levels) {
  CstFadeSpeed = (UWORD) (levels < 1 ? 1 : levels > 15 ? 15 : levels);
}

static int CstClampRegisters( int count) {
  return count < 0 ? 0 : count > 32 ? 32 : count;
}

static UWORD CstClampChannel( int level) {
  return level < 0 ? 0 : level > 15 ? 15 : level;
}

/* fadeOut (count, r, g, b): the first `count` registers fade to the colour, each channel 0 to 15. */
void CstStartFadeOut( int count, int r, int g, int b) {
  CstFtCancel();      /* (A12) a fade by passes takes over from a table fade where it stands */
  CstFadeColour = (CstClampChannel( r) << 8) | (CstClampChannel( g) << 4) | CstClampChannel( b);
  numColorsAdapt = CstClampRegisters( count);
  if( numColorsAdapt > CstFadedRegisters) CstFadedRegisters = numColorsAdapt;
  CstFadedMask |= CstFadeMask;
  CstFadeStep = CstFadeSpeed;
  varfadeIn = 0;
  varfadeOut = 1;
}

/* fadeIn (count): the first `count` registers fade to their palette. */
void CstStartFadeIn( int count) {
  CstFtCancel();
  numColorsAdapt = CstClampRegisters( count);
  CstFadeStep = CstFadeSpeed;
  varfadeOut = 0;
  varfadeIn = 1;
}

void CstFadeOut() {
  if( !CstFadeRegisters( numColorsAdapt, CstFadeColour, NULL, CstFadeMask)) {
    varfadeOut = 0;
    KPrintF("FADE: out finished");
  }
  CstRefreshSplits();
}

void CstFadeIn() {
  if( !CstPalette || !CstFadeRegisters( numColorsAdapt, 0, CstPalette, CstFadeMask | CstFadedMask)) {
    varfadeIn = 0;
    if( numColorsAdapt >= CstFadedRegisters) CstFadedRegisters = 0;
    CstFadedMask = 0;
    KPrintF("FADE: in finished");
  }
  CstRefreshSplits();
}

/* ---- Table fades (A12: fadeTableLoad, fadeTableStart, fadeTableRatio, fadeTableTicks) ------------------------------------------ */

/* The original shows a fade as a few whole EGA palettes in a row, with a blend of two neighbouring colours for a frame or four at each
   step (wiki/queries/graves-ending-fades.md). tools/amiga/fadetables.py works that out for each of the 16 colours and writes a table
   file: for each kind of fade and each colour, the words the colour shows from each ratio rho (0 to 4096) on. This fade moves a ratio and shows
   the word of each register's colour at it. Nothing about a room or a colour is in the engine: the file names the colours (the words
   the colours have at rho 0) and a register is the colour whose word its palette entry has.
     - rho moves by 1 / frames of the whole way every frame, from where it is (a fade from part way is shorter, as the original's). It comes from
       VblankTicks, so a pass that takes longer than a frame does not stretch the fade. The colour words are written once a pass, so a
       pass of several frames skips the blends of the frames in between.
     - The registers it moves are 0 to 15 and those of the fade mask (E14), which the fades by passes take too. A register whose
       palette word is none of the colours (setColour: the Cave's darkened characters) follows the nearest colour and shows its own
       word again at rho 0.
     - The game loop writes them after its wait for the end of the frame (main_sludge.c, line 300 or 301) and the swap, when the Copper is done
       with its list: a word written then shows in the next frame's first lines, without a tear. Not in an interrupt: the frame interrupt
       holds counters only (the work here takes 4 to 7 raster lines; called from it, it halved the frame rate).
     - A fade by passes, started while a table fade holds the registers, takes over where they are. */

#define CSTFT_UNITS 4096
#define CSTFT_MAXKINDS 4
#define CSTFT_HEADER 12

extern volatile ULONG VblankTicks;      /* main.c */

static UBYTE *CstFtFile = NULL;                         /* the table file (any memory) */
static UWORD CstFtKinds = 0;
static struct { const UWORD *entries; UWORD count; } CstFtColours[CSTFT_MAXKINDS][16];     /* a colour's entries: rho, word, rho, word, ... */
static UWORD CstFtIndex[16];                            /* the entry each colour shows now */
static BYTE CstFtOf[32];                                /* the colour each register of the fade shows, -1: none */
static UWORD CstFtMatched, CstFtUnmatched;              /* for the log */
static volatile UWORD CstFtRho = 0;                     /* the ratio now, 0 to 4096 */
static UWORD CstFtRho0 = 0, CstFtTarget = 0, CstFtLength = 0, CstFtKind = 0;
static ULONG CstFtStart = 0;                            /* VblankTicks of the start */
static volatile BOOL CstFtRunning = FALSE;             /* rho is moving */
static volatile BOOL CstFtBusy = FALSE;                /* the game is changing the state: the tick leaves this pass alone (it runs in the game loop now, so it never finds it set) */
static BOOL CstFtOwns = FALSE;                         /* a table fade holds the registers (rho above 0, or moving) */
static volatile BOOL CstFtFinished = FALSE;            /* the tick reached the target: the log line is the next pass's */
static ULONG CstFtTook = 0;
static ULONG CstFtWrites = 0, CstFtSkipped = 0;        /* the passes the tick wrote the colours in, and those it left alone (the game was changing the state) */

static void CstFtFree() {
  CstFtBusy = TRUE;
  CstFtRunning = FALSE;
  if( CstFtOwns) {
    CstFtOwns = FALSE;
    CstFadedRegisters = 0;
    CstFadedMask = 0;
  }
  if( CstFtFile) CstFreeVec( CstFtFile);
  CstFtFile = NULL;
  CstFtKinds = 0;
  CstFtRho = 0;
  CstFtBusy = FALSE;
}

/* fadeTableLoad (file): reads the table file; FALSE (and a log line) if the file is not one. A new load replaces the old table. */
BOOL CstFadeTableLoad( int fileNumber) {
  CstFtFree();
  ULONG length = openFileFromNum( fileNumber);
  UBYTE head[CSTFT_HEADER];
  if( length < CSTFT_HEADER || GfRead( head, CSTFT_HEADER) != CSTFT_HEADER) {
    finishAccess();
    KPrintF("FADET: the file can't be read");
    return FALSE;
  }
  UWORD *h = (UWORD *) head;
  if( head[0] != 'A' || head[1] != 'F' || head[2] != 'A' || head[3] != 'D' || h[2] != 1 || h[3] < 1 || h[3] > CSTFT_MAXKINDS || h[4] != 16 || h[5] != CSTFT_UNITS) {
    finishAccess();
    KPrintF("FADET: not a fade table file of version 1");
    return FALSE;
  }
  UBYTE *file = CstAllocVec( length, MEMF_ANY);
  if( !file) {
    finishAccess();
    KPrintF("FADET: no memory");
    return FALSE;
  }
  CopyMem( head, file, CSTFT_HEADER);
  BOOL ok = GfRead( file + CSTFT_HEADER, length - CSTFT_HEADER) == length - CSTFT_HEADER;
  finishAccess();
  UWORD kinds = h[3];
  ULONG at = CSTFT_HEADER;
  for(int k=0; ok && k<kinds; k++) {
    for(int c=0; ok && c<16; c++) {
      if( at + 2 > length) { ok = FALSE; break; }
      UWORD n = *(UWORD *) (file + at);
      at += 2;
      if( !n || at + 4UL * n > length) { ok = FALSE; break; }
      const UWORD *e = (const UWORD *) (file + at);
      ok = e[0] == 0;
      for(int i=0; ok && i<n; i++) ok = e[2 * i] <= CSTFT_UNITS && e[2 * i + 1] <= 0xfff && (!i || e[2 * i] > e[2 * i - 2]);
      CstFtColours[k][c].entries = e;
      CstFtColours[k][c].count = n;
      at += 4UL * n;
    }
  }
  if( !ok || at != length) {
    CstFreeVec( file);
    KPrintF("FADET: the file is damaged");
    return FALSE;
  }
  CstFtFile = file;
  CstFtKinds = kinds;
  KPrintF("FADET: loaded %ld kinds, %ld bytes", (long) kinds, (long) length);
  return TRUE;
}

/* The registers of the fade, each with the colour its palette word is. */
static void CstFtMatch() {
  CstFtMatched = CstFtUnmatched = 0;
  for(int r=0; r<32; r++) {
    CstFtOf[r] = -1;
    if( r == 31 || !CstPalette || !CstRegisterFades( r, 16, CstFadedMask)) continue;
    for(int c=0; c<16; c++) {
      if( CstFtColours[CstFtKind][c].entries[1] == CstPalette[r]) { CstFtOf[r] = c; break; }
    }
    if( CstFtOf[r] >= 0) { CstFtMatched++; continue; }
    /* not one of the colours: the nearest one (the sum of the squared channel differences) */
    UWORD best = 0xffff;
    for(int c=0; c<16; c++) {
      UWORD a = CstFtColours[CstFtKind][c].entries[1], b = CstPalette[r];
      int dr = ((a >> 8) & 15) - ((b >> 8) & 15), dg = ((a >> 4) & 15) - ((b >> 4) & 15), db = (a & 15) - (b & 15);
      UWORD d = (UWORD) (dr * dr + dg * dg + db * db);
      if( d < best) { best = d; CstFtOf[r] = c; }
    }
    CstFtUnmatched++;
  }
}

/* The words of the ratio into the Copper list: each colour moves to its entry for rho, up or down the list, and each register takes its colour's word. */
static void CstFtShow( UWORD rho) {
  UWORD words[16];
  CstFtRho = rho;
  for(int c=0; c<16; c++) {
    const UWORD *e = CstFtColours[CstFtKind][c].entries;
    UWORD last = CstFtColours[CstFtKind][c].count - 1;
    UWORD i = CstFtIndex[c];
    while( i < last && e[2 * (i + 1)] <= rho) i++;
    while( i > 0 && e[2 * i] > rho) i--;
    CstFtIndex[c] = i;
    words[c] = e[2 * i + 1];
  }
  for(int r=0; r<31; r++)
    if( CstFtOf[r] >= 0) CstClColor[2 * r + 1] = rho ? words[(int) CstFtOf[r]] : CstPalette[r];   /* (rho 0: the palette, also a word none of the colours has) */
  CstRefreshSplits();     /* (a split puts a register back to the word it has in the list) */
}

/* A fade back to rho 0 is over: the registers show their palette again (the words of rho 0 are the palette's), and a palette load writes them again. */
static void CstFtRelease() {
  CstFtOwns = FALSE;
  CstFadedRegisters = 0;
  CstFadedMask = 0;
}

#ifdef FADETEST
/* A test build: what the tick's table work costs, in colour clocks (0.28 microseconds; a raster line is 227), from the beam's position (VPOSR/VHPOSR). */
static ULONG CstFtTickSum = 0, CstFtTickMax = 0, CstFtTickCount = 0;
static ULONG CstFtBeam() {
  ULONG v = *(volatile ULONG *) 0xDFF004;          /* VPOSR, VHPOSR */
  return (((v >> 8) & 511) * 227) + 2 * (v & 255);
}
#endif

/* Called by the game loop once a pass, after its wait for the end of the frame and the swap (main_sludge.c). */
void CstFadeTableTick() {
  if( !CstFtRunning) return;
  if( CstFtBusy) {
    CstFtSkipped++;
    return;
  }
#ifdef FADETEST
  ULONG beam0 = CstFtBeam();
#endif
  CstFtWrites++;
  ULONG elapsed = VblankTicks - CstFtStart;
  UWORD rho = CstFtTarget;
  if( elapsed < CstFtLength) {
    UWORD delta = (UWORD) ((elapsed << 12) / CstFtLength);
    if( CstFtTarget > CstFtRho0) rho = CstFtRho0 + delta < CstFtTarget ? CstFtRho0 + delta : CstFtTarget;
    else rho = delta < CstFtRho0 ? CstFtRho0 - delta : 0;
  }
  CstFtShow( rho);
  if( rho == CstFtTarget) {
    CstFtRunning = FALSE;
    CstFtTook = elapsed;
    CstFtFinished = TRUE;
    if( rho == 0) CstFtRelease();
  }
#ifdef FADETEST
  {
    ULONG d = (CstFtBeam() + 313UL * 227 - beam0) % (313UL * 227);
    CstFtTickSum += d; CstFtTickCount++;
    if( d > CstFtTickMax) CstFtTickMax = d;
  }
#endif
}

/* fadeTableStart (kind, frames, out): rho moves to 1 (out) or 0 from where it is, 1 / frames of the way a frame; 0 frames takes it there at once. */
void CstFadeTableStart( int kind, int frames, int out) {
  if( !CstFtFile || kind < 0 || kind >= CstFtKinds || !CstClColor) {
    KPrintF("FADET: no table, or no kind %ld", (long) kind);
    return;
  }
  CstFtBusy = TRUE;
  varfadeOut = 0;
  varfadeIn = 0;
  CstFtKind = kind;
  CstFadedMask |= CstFadeMask;
  if( CstFadedRegisters < 16) CstFadedRegisters = 16;
  CstFtMatch();
  for(int c=0; c<16; c++) CstFtIndex[c] = 0;
  CstFtOwns = TRUE;
  CstFtRho0 = CstFtRho;
  CstFtTarget = out ? CSTFT_UNITS : 0;
  CstFtLength = frames < 0 ? 0 : frames > 65535 ? 65535 : frames;
  CstFtStart = VblankTicks;
  CstFtFinished = FALSE;
  CstFtWrites = CstFtSkipped = 0;
  if( !CstFtLength || CstFtRho0 == CstFtTarget) {
    CstFtRunning = FALSE;
    CstFtShow( CstFtTarget);
    if( !CstFtTarget) CstFtRelease();
    CstFtTook = 0;
    CstFtFinished = TRUE;
  } else {
    CstFtShow( CstFtRho0);
    CstFtRunning = TRUE;
  }
  CstFtBusy = FALSE;
  KPrintF("FADET: kind %ld, %ld frames, %s from rho %ld; %ld registers matched, %ld by the nearest", (long) kind, (long) frames, out ? "out" : "in",
          (long) CstFtRho0, (long) CstFtMatched, (long) CstFtUnmatched);
}

/* A fade by passes starts: it takes the registers as they are. */
static void CstFtCancel() {
  CstFtRunning = FALSE;
  CstFtOwns = FALSE;
}

/* A palette is loaded while a table fade holds the registers: its words are the registers' colours from now on. */
static void CstFtPaletteLoaded() {
  if( !CstFtOwns) return;
  CstFtBusy = TRUE;
  CstFtMatch();
  CstFtBusy = FALSE;
}

int CstFadeTableRatio() {
  return CstFtRho;
}

/* The frames since the last fadeTableStart: a script waits for the time of a fade by this, not by passes (a pass can be longer than a frame). */
int CstFadeTableTicks() {
  ULONG ticks = VblankTicks - CstFtStart;
  return ticks > 0x7fffffffUL ? 0x7fffffff : (int) ticks;
}

/* Called by the game loop once a pass: the line of a fade that has ended. */
void CstFadeTableLog() {
  if( CstFtFinished) {
    CstFtFinished = FALSE;
    KPrintF("FADET: reached rho %ld after %ld frames, the colours written in %ld, left alone in %ld", (long) CstFtRho, (long) CstFtTook, (long) CstFtWrites, (long) CstFtSkipped);
#ifdef FADETEST
    KPrintF("FADET: the tick's work took %ld colour clocks on average and %ld at most, in %ld frames (a line is 227)", (long) (CstFtTickCount ? CstFtTickSum / CstFtTickCount : 0), (long) CstFtTickMax, (long) CstFtTickCount);
    CstFtTickSum = CstFtTickMax = CstFtTickCount = 0;
#endif
  }
}

#ifdef FADETEST
/* A test build (build-engine.ps1 -Define FADETEST): printConsole ("FHOLD kind rho") shows the kind at the ratio and stays there (the pictures of
   A12.3), printConsole ("FREGS") logs the ratio and the 32 colour words the Copper list holds. */
void CstFadeTableHold( int kind, int rho) {
  if( !CstFtFile || kind < 0 || kind >= CstFtKinds || rho < 0 || rho > CSTFT_UNITS) return;
  CstFtBusy = TRUE;
  CstFtRunning = FALSE;
  varfadeOut = 0;
  varfadeIn = 0;
  CstFtKind = kind;
  CstFadedMask |= CstFadeMask;
  if( CstFadedRegisters < 16) CstFadedRegisters = 16;
  CstFtMatch();
  for(int c=0; c<16; c++) CstFtIndex[c] = 0;
  CstFtOwns = TRUE;
  CstFtShow( rho);
  if( !rho) CstFtRelease();
  CstFtBusy = FALSE;
}

void CstFadeTableRegisters() {
  CstFtBusy = TRUE;     /* (the tick leaves the pass alone: the ratio and the words are of one frame) */
  KPrintF("FREGS: rho %ld, ticks %ld, running %ld, owns %ld, faded %ld", (long) CstFtRho, (long) CstFadeTableTicks(), (long) CstFtRunning, (long) CstFtOwns, (long) CstFadedRegisters);
  for(int half=0; half<2; half++) {
    long w[16];
    for(int i=0; i<16; i++) w[i] = CstClColor[2 * (16 * half + i) + 1];
    KPrintF("FREGS: %ld-%ld: %03lx %03lx %03lx %03lx %03lx %03lx %03lx %03lx %03lx %03lx %03lx %03lx %03lx %03lx %03lx %03lx", (long) (16 * half), (long) (16 * half + 15),
            w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
  }
  CstFtBusy = FALSE;
}
#endif

/* setColour (register, r, g, b): the palette entry of a register (0 to 31) is the colour, each channel 0 to 15. It goes the way of a
   palette that a backdrop loads: into the Copper list in the next pass, where a fade that holds the register leaves it until the fade
   gives it back (a fade back to the palette ends at it, a table fade matches it again), and the next backdrop that loads a palette
   replaces it. One register a call, nothing about a room here: the Cave darkens its characters with it (their registers hold no room
   art there, wiki/decisions/cave-darkness-by-registers.md). FALSE, and nothing changed, without a palette or for another register. */
BOOL CstSetColour( int reg, int r, int g, int b) {
  if( !CstPalette || reg < 0 || reg > 31) return FALSE;
  CstPalette[reg] = (CstClampChannel( r) << 8) | (CstClampChannel( g) << 4) | CstClampChannel( b);
  CstLoadPalette = 1;
  return TRUE;
}

/* To load the palette of a backdrop into the Copper list: the registers a fade has taken keep their colour. */
static void CstLoadPaletteIntoCopper() {
  if( !CstPalette) return;
  UWORD *register_ = CstClColor + 1;
  for(int i=0; i<32; i++) { //ToDo Support other number of bitplanes
    if( i >= CstFadedRegisters && !CstRegisterFades( i, 0, CstFadedMask)) *register_ = CstPalette[i];
    register_ += 2;
  }
  CstLoadPalette = 0;
  CstFtPaletteLoaded();
  CstRefreshSplits();
}

/* The interpreter makes a small object for nearly everything it does (a stack entry for every value it pushes, strings, stacks),
   and Exec's AllocVec and FreeVec are slow next to what a script instruction needs. Requests for ordinary memory of up to 52 bytes
   are served from blocks of 32 and 64 bytes cut out of chunks of 16 KB, kept on free lists and never given back to Exec. A pooled
   block starts with a marker word 0xD00D0000 | block size << 8 | requested size, which is how CstFreeVec knows it; four bytes
   after the requested size hold an end marker that CstFreeVec checks. */

/* On since A5 (the Makefile defines CST_POOL). It was off from A3e: the pool gained 15 to 30 % in a benchmark and 4 % in Road, and
   with it AvailMem hung after the first 100 passes; that was defect 1 (the pointer arrays of initSludge), which is fixed. The reason to
   have it is not the first minutes but the whole game: Exec's free list is searched from its head by every free, and the interpreter
   frees about 330 blocks a second; the list grew from 150 blocks to 600 in 8,000 frames, and by the Graves it made a script instruction
   twice as slow (the same acts took 18.5 minutes of game time without the pool and 10.7 with it, at the real speed). A pooled block never
   goes back to Exec, so the small blocks do not cut its free list up. */
#ifdef CST_POOL
#define CST_POOL_CHUNK 8192
#define CST_POOL_MAGIC 0xD00D0000UL
#define CST_POOL_LARGE 64            /* the biggest block; a request of up to CST_POOL_LARGE - 8 bytes is pooled */
#define CST_POOL_CLASSES 5

static const UBYTE CstPoolBlock[CST_POOL_CLASSES] = { 16, 24, 32, 48, 64 };     /* the block sizes: 8, 16, 24, 40 and 56 bytes and the 8 of the markers */
static UBYTE *CstPoolFree[CST_POOL_CLASSES];
static ULONG CstPoolChunks[CST_POOL_CLASSES];     /* the chunks taken from Exec, for the log (and never given back) */

static int CstPoolClass( ULONG block) {
    return block == 16 ? 0 : block == 24 ? 1 : block == 32 ? 2 : block == 48 ? 3 : 4;
}

static BOOL CstPoolRefill( int class) {
    ULONG block = CstPoolBlock[class];
    UBYTE *chunk = AllocVec( CST_POOL_CHUNK, MEMF_ANY);
    if( !chunk) return FALSE;
    CstPoolChunks[class]++;
    for( ULONG offset = 0; offset + block <= CST_POOL_CHUNK; offset += block) {
        UBYTE *b = chunk + offset;
        *(ULONG *) (b + 4) = (ULONG) CstPoolFree[class];
        CstPoolFree[class] = b;
    }
    return TRUE;
}

static APTR CstPoolAlloc( ULONG bytesize, ULONG requirements) {
    int class = bytesize <= 8 ? 0 : bytesize <= 16 ? 1 : bytesize <= 24 ? 2 : bytesize <= 40 ? 3 : 4;
    ULONG block = CstPoolBlock[class];
    if( !CstPoolFree[class] && !CstPoolRefill( class)) {
        KPrintF("CstAllocVec: Allocation of ram failed. Reboot recommended\n", 40);
        Exit(1);
    }
    UBYTE *b = CstPoolFree[class];
    CstPoolFree[class] = (UBYTE *) *(ULONG *) (b + 4);
    if( requirements & MEMF_CLEAR) {      /* a block that is used again holds what was in it; its end marker goes in after this */
        for( ULONG offset = 4; offset < block; offset += 4) *(ULONG *) (b + offset) = 0;
    }
    *(ULONG *) b = CST_POOL_MAGIC | (block << 8) | bytesize;
    *(ULONG *) (b + 4 + ((bytesize + 1) & ~1UL)) = 0xBEEFDEADUL;     /* (at an even address: a 68000 stops at a long word at an odd one) */
    return b + 4;
}

static void CstPoolFreeBlock( UBYTE *b) {
    ULONG header = *(ULONG *) b;
    ULONG block = (header >> 8) & 0xff;
    ULONG bytesize = header & 0xff;
    static UWORD reported = 0;
    if( *(ULONG *) (b + 4 + ((bytesize + 1) & ~1UL)) != 0xBEEFDEADUL && reported < 20) {
        reported++;
        KPrintF("CstFreeVec: pooled block of %ld bytes overflowed\n", (long) bytesize);
    }
    int class = CstPoolClass( block);
    *(ULONG *) b = 0x12345678;
    *(ULONG *) (b + 4) = (ULONG) CstPoolFree[class];
    CstPoolFree[class] = b;
}

#endif

#ifdef LEAKTRACK
/* A debugging build (build-engine.ps1 -Define LEAKTRACK,CST_POOL, a game folder with printConsole ("LEAKS") in it): every block that
   CstAllocVec hands out is entered in a table (its address, the address its caller returns to, its size, a serial number) and taken
   out again by CstFreeVec. printConsole ("LEAKS") lists the blocks that are alive, grouped by caller and size, the most numerous first,
   with the contents of the newest block of each group. Two such lists, taken at the same point of a repeated walk, show what grows.
   The table is 512 KB: run with 4 MB of chip RAM (a3.ps1 -ChipMb 4). Nothing of this exists in a normal build. */
#define LT_SLOTS 32768UL
struct LtRec { ULONG ptr; ULONG ra; ULONG size; ULONG serial; };
static struct LtRec *LtTable;
static ULONG LtSerial, LtLive, LtFull, LtMiss;

static ULONG LtHash( ULONG p) { return ((p >> 2) * 2654435761UL >> 11) & (LT_SLOTS - 1); }

static void LtAdd( APTR p, ULONG size, ULONG ra) {
    if( !LtTable) {
        LtTable = AllocVec( LT_SLOTS * sizeof (struct LtRec), MEMF_ANY | MEMF_CLEAR);
        if( !LtTable) return;
    }
    ULONG h = LtHash( (ULONG) p);
    for( ULONG n = 0; n < LT_SLOTS; n++, h = (h + 1) & (LT_SLOTS - 1)) {
        struct LtRec *r = &LtTable[h];
        if( r->ptr == 0) {
            r->ptr = (ULONG) p; r->ra = ra; r->size = size; r->serial = ++LtSerial; LtLive++;
            return;
        }
    }
    LtFull++;
}

static void LtRemove( APTR p) {
    if( !LtTable) return;
    ULONG i = LtHash( (ULONG) p);
    ULONG n;
    for( n = 0; n < LT_SLOTS; n++, i = (i + 1) & (LT_SLOTS - 1)) {
        if( LtTable[i].ptr == (ULONG) p) break;
        if( LtTable[i].ptr == 0) { LtMiss++; return; }
    }
    if( n == LT_SLOTS) { LtMiss++; return; }
    LtTable[i].ptr = 0;
    LtLive--;
    ULONG j = i;
    for(;;) {                                   /* close the gap: later entries of the cluster move back if their own place allows it */
        j = (j + 1) & (LT_SLOTS - 1);
        if( LtTable[j].ptr == 0) break;
        ULONG k = LtHash( LtTable[j].ptr);
        if( i <= j ? (i < k && k <= j) : (i < k || k <= j)) continue;
        LtTable[i] = LtTable[j];
        LtTable[j].ptr = 0;
        i = j;
    }
}

#define LT_GROUPS 600
struct LtGroup { ULONG ra; ULONG size; ULONG count; ULONG first; ULONG last; ULONG sample; };
static struct LtGroup LtGroups[LT_GROUPS];

static void LtText( char *out, const UBYTE *p, ULONG size) {
    static const char hex[] = "0123456789abcdef";
    ULONG n = size < 16 ? size : 16;
    char *o = out;
    for( ULONG i = 0; i < n; i++) { *o++ = hex[p[i] >> 4]; *o++ = hex[p[i] & 15]; if( (i & 3) == 3) *o++ = ' '; }
    *o++ = '|';
    for( ULONG i = 0; i < n; i++) *o++ = (p[i] >= 32 && p[i] < 127) ? (char) p[i] : '.';
    *o = 0;
}

void CstLeakDump( void) {
    if( !LtTable) { KPrintF("LEAK: nothing tracked\n"); return; }
    ULONG used = 0, lost = 0;
    for( ULONG s = 0; s < LT_SLOTS; s++) {
        struct LtRec *r = &LtTable[s];
        if( !r->ptr) continue;
        ULONG g;
        for( g = 0; g < used; g++) if( LtGroups[g].ra == r->ra && LtGroups[g].size == r->size) break;
        if( g == used) {
            if( used == LT_GROUPS) { lost++; continue; }
            used++;
            LtGroups[g].ra = r->ra; LtGroups[g].size = r->size; LtGroups[g].count = 0;
            LtGroups[g].first = r->serial; LtGroups[g].last = 0; LtGroups[g].sample = 0;
        }
        LtGroups[g].count++;
        if( r->serial < LtGroups[g].first) LtGroups[g].first = r->serial;
        if( r->serial >= LtGroups[g].last) { LtGroups[g].last = r->serial; LtGroups[g].sample = r->ptr; }
    }
    KPrintF("LEAK: ---- live %ld, allocations so far %ld, groups %ld (not shown %ld), table full %ld, unknown frees %ld, code base %lx\n",
            (long) LtLive, (long) LtSerial, (long) used, (long) lost, (long) LtFull, (long) LtMiss, (unsigned long) &CstAllocVec);
    for( ULONG top = 0; top < 70; top++) {      /* the 70 most numerous groups, one after the other */
        ULONG best = used;
        for( ULONG g = 0; g < used; g++) if( LtGroups[g].count && (best == used || LtGroups[g].count > LtGroups[best].count)) best = g;
        if( best == used) break;
        char text[80];
        LtText( text, (const UBYTE *) LtGroups[best].sample, LtGroups[best].size);
        KPrintF("LEAK: ra %lx size %ld count %ld serial %ld..%ld  %s\n", (unsigned long) LtGroups[best].ra, (long) LtGroups[best].size,
                (long) LtGroups[best].count, (long) LtGroups[best].first, (long) LtGroups[best].last, text);
        LtGroups[best].count = 0;
    }
    KPrintF("LEAK: ---- end\n");
}

static APTR CstAllocVecReal( ULONG bytesize, ULONG requirements );

__attribute__((noinline)) APTR CstAllocVec( ULONG bytesize, ULONG requirements ) {
    APTR p = CstAllocVecReal( bytesize, requirements);
    LtAdd( p, bytesize, (ULONG) __builtin_return_address( 0));
    return p;
}

static APTR CstAllocVecReal( ULONG bytesize, ULONG requirements ) {
#else
APTR CstAllocVec( ULONG bytesize, ULONG requirements ) {
#endif
#ifdef PROFILE
    profAllocs++;
#endif
#ifdef CST_POOL
    if( !(requirements & ~MEMF_CLEAR) && bytesize <= CST_POOL_LARGE - 8) return CstPoolAlloc( bytesize, requirements);
#endif
    UBYTE *retval = AllocVec( bytesize+8, requirements );

    if( retval == 0) {
        KPrintF("CstCstAllocVec: Allocation of ram failed. Reboot recommended\n", 40);
        Exit(1);
    }
    *retval++ = 0xde;
    *retval++ = 0xad;
    *retval++ = 0xbe;
    *retval++ = 0xef;

    UBYTE *endmarker = retval + bytesize;
    *endmarker++ = 0xbe;
    *endmarker++ = 0xef;
    *endmarker++ = 0xde;
    *endmarker++ = 0xad;


    return retval;
}

void CstFreeVec( APTR memptr ) {
    if( memptr == 0) {
        KPrintF("CstFreeVec: Attempt to free NULL pointer\n", 36);
        return;
    }

#ifdef PROFILE
    profFrees++;
#endif
#ifdef LEAKTRACK
    LtRemove( memptr);
#endif
    UBYTE *startmarker = memptr - 4;
#ifdef CST_POOL
    if( (*(ULONG *) startmarker & 0xffff0000UL) == CST_POOL_MAGIC) {
        CstPoolFreeBlock( startmarker);
        return;
    }
#endif
    UBYTE *cursor = startmarker;
    UBYTE *endmarker = startmarker;
    ULONG *lengthdump;
    ULONG length = 0;
    if( *startmarker != 0xde || *(startmarker+1) != 0xad || *(startmarker+2) != 0xbe || *(startmarker+3) != 0xef) {
        KPrintF("CstFreeVec: Memory corruption detected\n");
        return;                         /* (not a block of ours, or one that was freed already: Exec must not see it, it would damage its free list) */
    } else {
        *cursor++ = 0x12;
        *cursor++ = 0x34;
        *cursor++ = 0x56;
        *cursor++ = 0x78;

        lengthdump = (ULONG *) endmarker - 1;
        length = *lengthdump - 4;
        endmarker += length - 4;
        if( *endmarker != 0xbe || *(endmarker+1) != 0xef || *(endmarker+2) != 0xde || *(endmarker+3) != 0xad) {
            KPrintF("CstFreeVec: Memory corruption detected\n", 52);
        } else {
            *endmarker++ = 0x87;
            *endmarker++ = 0x65;
            *endmarker++ = 0x43;
            *endmarker++ = 0x21;
        }
    }

    FreeVec( startmarker );
}


/* A rectangle of the backdrop in words of 16 pixels across, with the masks that cut its first and last word to the pixels in it. */
struct CstArea
{
  WORD firstword, words;
  WORD y, rows;
  UWORD firstmask, lastmask;
};

static BOOL CstClipArea( struct CstArea *area, int x1, int y1, int x2, int y2, int origin);
static void CstFillPlanes( struct CstArea *area, int colour);
static void CstQueueBackdropChange( struct CstArea *area);

/* blankScreen (x1, y1, x2, y2): the backdrop's rectangle in colour 0, for both buffers. (A13) Through the area code, which knows the
   bitmap's layout; it used to clear whole words from x1 / 8 (the picture's x 0 is not a word edge any more). */
void CstBlankScreen( int x1, int y1, int x2, int y2) {
  struct CstArea area;
  if( !CstBackDrop) {
    KPrintF("CstBlankScreen: Backdrop empty nothing to do\n");
    return;
  }
  if( !CstClipArea( &area, x1, y1, x2, y2, CSTORIGIN)) return;
  CstFillPlanes( &area, 0);
  CstQueueBackdropChange( &area);
}

/* ---- Drawing into the backdrop: fillArea, saveArea, restoreArea ----------------------------------------------------------- */


/* A box that is drawn into the backdrop and taken out again: its pixels before the drawing. */
struct CstSavedArea
{
  struct CstArea area;
  UWORD *planes;          /* five planes of area.words * area.rows words, one after the other; NULL: the slot is free */
};

#define CSTMAXSAVES 8
static struct CstSavedArea CstSaves[CSTMAXSAVES];

/* To find the part of a rectangle that is on the screen (x2 and y2 are the first column and row after it). The words and masks are
   counted from `origin` pixels left of the picture: CSTORIGIN in a screen buffer or the backdrop, 0 in a z-buffer panel (A13). */
static BOOL CstClipArea( struct CstArea *area, int x1, int y1, int x2, int y2, int origin) {
  if( x1 < 0) x1 = 0;
  if( y1 < 0) y1 = 0;
  if( x2 > (int) winWidth) x2 = winWidth;
  if( y2 > (int) winHeight) y2 = winHeight;
  if( x2 <= x1 || y2 <= y1) {
    return FALSE;
  }
  x1 += origin;
  x2 += origin;
  area->firstword = x1 >> 4;
  area->words = ((x2 - 1) >> 4) - area->firstword + 1;
  area->y = y1;
  area->rows = y2 - y1;
  area->firstmask = 0xffff >> (x1 & 15);
  area->lastmask = (UWORD) (0xffff << (15 - ((x2 - 1) & 15)));
  return TRUE;
}

static ULONG CstAreaOffset( struct CstArea *area) {
  return area->y * CSTROW + area->firstword * 2;
}

/* To queue the copy of a rectangle of the backdrop into one of the screen buffers (CstRestoreScreen does it before the next frame
   is drawn into that buffer). */
static void CstQueueBackdropRectangle( struct CleanupQueue **queue, struct CstArea *area) {
  struct CleanupQueue *entry = CstAllocVec( sizeof(struct CleanupQueue), MEMF_ANY | MEMF_CLEAR);
  entry->next = *queue;
  entry->x = area->firstword * 16 - CSTORIGIN;      /* (the picture's x of the first word; only logged) */
  entry->y = area->y;
  entry->person = NULL;
  entry->widthinwords = area->words;
  entry->height = area->rows;
  entry->startxinbytes = area->firstword * 2;
  entry->starty = area->y;
  *queue = entry;
}

/* A change of the backdrop reaches both screen buffers: the one that is drawn into next, and the one that is shown. */
static void CstQueueBackdropChange( struct CstArea *area) {
  CstQueueBackdropRectangle( &CstCleanupQueueDrawBuffer, area);
  CstQueueBackdropRectangle( &CstCleanupQueueViewBuffer, area);
}

/* To fill the pixels of an area with a colour: on each plane, the blitter sets them (D = A or C) or clears them (D = C and not A),
   as the colour's bit for the plane says, where A is a word of ones that the area's masks cut to its pixels. */
static void CstFillPlanes( struct CstArea *area, int colour) {
  volatile struct Custom *custom = (struct Custom*)0xdff000;
  LONG screenrow = CSTROW;
  ULONG screenplane = CSTPLANE;
  ULONG at = (ULONG) CstBackDrop + CstAreaOffset( area);

  WaitBlit();
  custom->bltafwm = area->firstmask;
  custom->bltalwm = area->lastmask;
  custom->bltcmod = screenrow - area->words * 2;
  custom->bltdmod = screenrow - area->words * 2;
  custom->bltcon1 = 0;
  custom->bltadat = 0xffff;
  for(int plane=0; plane<5; plane++) //ToDo other numbers of Bitplanes
  {
    custom->bltcon0 = 0x300 | (((colour >> plane) & 1) ? 0xfa : 0x0a);
    custom->bltcpt = (APTR) at;
    custom->bltdpt = (APTR) at;
    custom->bltsize = (area->rows << 6) | area->words;
    at += screenplane;
    WaitBlit();
  }
}

/* fillArea (x1, y1, x2, y2, colour): colour is a register, 0 to 31; the area runs up to but not including x2 and y2. */
BOOL CstFillArea( int x1, int y1, int x2, int y2, int colour) {
  struct CstArea area;
  if( !CstBackDrop || colour < 0 || colour > 31 || !CstClipArea( &area, x1, y1, x2, y2, CSTORIGIN)) {
    return FALSE;
  }
  CstFillPlanes( &area, colour);
  CstQueueBackdropChange( &area);
  return TRUE;
}

/* To copy the five planes of an area between the backdrop and a saved block (A to D, no logic). */
static void CstCopyArea( struct CstArea *area, UWORD *saved, BOOL fromBackdrop) {
  volatile struct Custom *custom = (struct Custom*)0xdff000;
  LONG screenrow = CSTROW;
  ULONG screenplane = CSTPLANE;
  ULONG blockplane = area->words * 2 * area->rows;
  ULONG backdrop = (ULONG) CstBackDrop + CstAreaOffset( area);
  ULONG block = (ULONG) saved;

  WaitBlit();
  custom->bltafwm = 0xffff;
  custom->bltalwm = 0xffff;
  custom->bltcon0 = 0x9f0;
  custom->bltcon1 = 0;
  custom->bltamod = fromBackdrop ? screenrow - area->words * 2 : 0;
  custom->bltdmod = fromBackdrop ? 0 : screenrow - area->words * 2;
  for(int plane=0; plane<5; plane++) //ToDo other numbers of Bitplanes
  {
    custom->bltapt = (APTR) (fromBackdrop ? backdrop : block);
    custom->bltdpt = (APTR) (fromBackdrop ? block : backdrop);
    custom->bltsize = (area->rows << 6) | area->words;
    backdrop += screenplane;
    block += blockplane;
    WaitBlit();
  }
}

static int CstFreeSaveSlot() {
  for(int slot=0; slot<CSTMAXSAVES; slot++) {
    if( !CstSaves[slot].planes) return slot;
  }
  return -1;
}

/* saveArea (x1, y1, x2, y2): keep the pixels of the backdrop under the area (whole words of 16 pixels: x1 rounds down and x2
   up; (A13) on the picture's 16-pixel grid, so the bitmap's words saved are a word wider than the area at most). Returns a number to
   give restoreArea, or 0 when there is no room. */
int CstSaveArea( int x1, int y1, int x2, int y2) {
  struct CstArea area;
  int slot = CstFreeSaveSlot();
  if( !CstBackDrop || slot < 0 || !CstClipArea( &area, x1 & ~15, y1, (x2 + 15) & ~15, y2, CSTORIGIN)) {
    return 0;
  }
  UWORD *block = CstAllocVec( 5 * area.words * 2 * area.rows, MEMF_CHIP);
  CstCopyArea( &area, block, TRUE);
  CstSaves[slot].area = area;
  CstSaves[slot].planes = block;
  return slot + 1;
}

/* restoreArea (number): put the saved pixels back into the backdrop and let the number go. */
BOOL CstRestoreArea( int number) {
  if( number < 1 || number > CSTMAXSAVES || !CstSaves[number - 1].planes || !CstBackDrop) {
    return FALSE;
  }
  struct CstSavedArea *saved = &CstSaves[number - 1];
  CstCopyArea( &saved->area, saved->planes, FALSE);
  CstQueueBackdropChange( &saved->area);
  CstFreeVec( saved->planes);
  saved->planes = NULL;
  return TRUE;
}

/* To let go of every saved area (the backdrop they belong to is gone). */
static void CstForgetSavedAreas() {
  for(int slot=0; slot<CSTMAXSAVES; slot++) {
    if( CstSaves[slot].planes) CstFreeVec( CstSaves[slot].planes);
    CstSaves[slot].planes = NULL;
  }
}

/* ---- Frame statistics ------------------------------------------------------------------------------------------------- */

#define CSTSTATPASSES 100
#define CSTFRAMELINES 313        /* raster lines in a PAL frame */
#define CSTFRAMESTART 300        /* the game loop starts a pass at the Copper interrupt on this line (CstEndFrame). Line 301 until 2026-12-07:
                                    exec's dispatch brings the loop back about 190 colour clocks after the interrupt, so its beam test (lines
                                    300 and 301, main_sludge.c) had a few dozen left and a miss cost a frame (defect 9, wiki/queries/cave-frame-rate.md) */
#define CSTFRAMEIRQ 298          /* the line on which the Copper raises the frame interrupt (CstEndFrame), two before the pass starts: AROS's
                                    dispatch takes about 490 colour clocks (Kickstart 3.1's about 200), so with the interrupt on line 300 its
                                    count came on line 302, after the loop's window, and every pass lost two frames (18 fps at rest, 2026-12-22;
                                    defect 33). From line 298 the count comes on line 300 under AROS and on line 298 under Kickstart, where the
                                    loop then waits for line 300 as before. Nothing in the Copper list is below line 244 (DIWSTOP). */

/* To measure the game loop: after the work of a pass, note the raster line it ended on, and every 100 passes write one line to
   the log: the lines the work took on average and at most (a frame is 313 lines, 64 microseconds each) and the number of
   passes that ran over a frame, which the loop then waits one more frame for. `frames` is the number of frame interrupts that came
   while the pass was working. (With 25 pictures a second a pass has two frames, 626 lines: CstFrameStep.) */
void CstFrameStats( UWORD frames)
{
  static UWORD passes, overruns, longest;
  static ULONG total;

  if( !KLogOn) return;     /* DEBUGMODE=0: the statistics have no reader, and the thread and free list walks cost time */
  UWORD line = (*(volatile ULONG *) 0xDFF004 >> 8) & 0x1ff;
  UWORD used = line >= CSTFRAMESTART ? line - CSTFRAMESTART : line + CSTFRAMELINES - CSTFRAMESTART;   /* before or after the next start line */
  if( frames >= CstFrameStep) {
    overruns++;
  } else {
    if( frames && line != CSTFRAMEIRQ && line != CSTFRAMEIRQ + 1) used += CSTFRAMELINES;     /* the second frame of the pass */
    total += used;
    if( used > longest) longest = used;
  }
  if( ++passes == CSTSTATPASSES) {
    KPrintF("FRAME: %ld passes, the work took %ld lines on average and %ld at most (of %ld), %ld ran over a frame\n",
            (long) CSTSTATPASSES, (long) (total / (CSTSTATPASSES - overruns > 0 ? CSTSTATPASSES - overruns : 1)), (long) longest,
            (long) CSTFRAMELINES * CstFrameStep, (long) overruns);
    KPrintF("DRAW: persons blitted in %ld passes, the buffer left alone in %ld", (long) CstPassesDrawn, (long) CstPassesSkipped);
    /* (A7.2; KPrintF formats into 128 bytes on the stack: a longer line overwrites the return address, so this is a line of its own) */
    KPrintF("DRAWN: %ld passes in part, %ld of %ld persons blitted, %ld cut to the change", (long) CstPassesPartly, (long) CstPersonsBlitted,
            (long) CstPersonsRecorded, (long) CstPersonsCut);
    CstPassesDrawn = CstPassesSkipped = CstPassesPartly = CstPersonsBlitted = CstPersonsRecorded = CstPersonsCut = 0;
    KPrintF("CHIP: %ld bytes free, the largest block %ld", (long) AvailMem( MEMF_CHIP), (long) AvailMem( MEMF_CHIP | MEMF_LARGEST));
    {
      long threads = 0;     /* every running script thread costs the interpreter something in every pass, asleep or not (A5) */
      for( struct loadedFunction *thread = allRunningFunctions; thread; thread = thread->next) threads++;
      KPrintF("THREADS: %ld running", threads);
#ifdef CST_POOL
      KPrintF("POOL: %ld KB in chunks (%ld, %ld, %ld, %ld, %ld of 8 KB for blocks of 16, 24, 32, 48, 64 bytes)", (long) ((CstPoolChunks[0] + CstPoolChunks[1] + CstPoolChunks[2] + CstPoolChunks[3] + CstPoolChunks[4]) * (CST_POOL_CHUNK / 1024)), (long) CstPoolChunks[0], (long) CstPoolChunks[1], (long) CstPoolChunks[2], (long) CstPoolChunks[3], (long) CstPoolChunks[4]);
#endif
      {
        long chunks = 0;    /* exec's free list is searched from its head for every allocation and every free: its length is the cost (A5) */
        Forbid();
        for( struct MemHeader *header = (struct MemHeader *) SysBase->MemList.lh_Head; header->mh_Node.ln_Succ; header = (struct MemHeader *) header->mh_Node.ln_Succ)
          for( struct MemChunk *chunk = header->mh_First; chunk; chunk = chunk->mc_Next) chunks++;
        Permit();
        KPrintF("CHUNKS: %ld free blocks", chunks);
      }
      for( struct loadedFunction *thread = allRunningFunctions; thread; thread = thread->next) {
        KPrintF("THR: %s wait %ld%s", allUserFunc && thread->originalNumber >= 0 && thread->originalNumber < numUserFunc ? allUserFunc[thread->originalNumber] : "?",
                (long) thread->timeLeft, thread->calledBy ? ", called" : ", thread");
      }
    }
    passes = overruns = longest = 0;
    total = 0;
  }
}

/* ---- Frames per second ---------------------------------------------------------------------------------------------- */

#define CSTTICKSPERSECOND 50     /* the frame interrupt of a PAL screen (313 lines, see CSTFRAMELINES) */

extern volatile ULONG VblankTicks;      /* main.c: counted by the frame interrupt */
extern int lastFramesPerSecond;         /* sludger.c: what the script's getFramesPerSecond () returns */

/* To count the frames the game loop really achieves: call it once per pass. When a second of frame interrupts has gone by, the
   passes made in that time (scaled to exactly one second if the pass that closed it ran a little over) become the number that
   getFramesPerSecond () returns: 50 for a loop that keeps up, 25 for one that needs two frames a pass. It is -1 until the first
   second is over. */
void CstCountFrame()
{
  static BOOL started = FALSE;
  static ULONG secondStart;
  static ULONG passes;

  if( !started) {
    started = TRUE;
    secondStart = VblankTicks;
  }
  passes++;
  ULONG elapsed = VblankTicks - secondStart;
  if( elapsed >= CSTTICKSPERSECOND) {
    lastFramesPerSecond = elapsed == CSTTICKSPERSECOND ? (int) passes : (int) ((passes * CSTTICKSPERSECOND + elapsed / 2) / elapsed);
    passes = 0;
    secondStart += elapsed;
  }
}

/* ---- 50 or 25 pictures a second ------------------------------------------------------------------------------------------ */

/* The game counts its time in frames of a fiftieth of a second. A processor slower than the A1200's (a plain 68000) shows every second
   one: a pass of the game loop then moves the game on by two frames and has two frames of time for it (main_sludge.c), so everything keeps
   its speed. The A1200 and all that is faster show every frame, also where the A1200 can't hold them. */
UWORD CstFrameStep = 1;         /* the frames of game time in a pass: 1 (50 pictures a second) or 2 (25) */

#define CSTA1200CLOCKS 690      /* what CstTimeProcessor () measures on an A1200 (68EC020 at 14 MHz, chip RAM only) */
#define CSTSLOWCPU 70           /* below this many percent of an A1200: 25 pictures a second */

/* How long the processor takes for a fixed piece of work, in colour clocks (0.28 us, 227 a raster line). The work is what the game does
   most: words read, changed and written back, and code that is longer than a 68020's instruction cache. It is timed at the top of the
   frame, where no bitplane takes the bus whatever screen is open, and four times: the shortest counts. The interrupts are off for it, about
   a millisecond, from the end of the frame before: the system's own work at the top of the frame takes a 68000 more lines than there are. */
#define CSTLINE() ((*(volatile ULONG *) 0xDFF004 >> 8) & 0x1ff)
static ULONG CstBeamClock() {
  ULONG beam;
  do beam = *(volatile ULONG *) 0xDFF004 & 0x1ffff; while( (beam & 0xff) < 4);     /* (the first clocks of a line still read as the line before) */
  return (beam >> 8) * 227 + (beam & 0xff);
}

static ULONG CstTimeProcessor() {
  static volatile ULONG data[2];
  ULONG best = 0xffff;
  for( int i=0; i<4; i++) {
    while( CSTLINE() < 200) {}
    while( CSTLINE() < 304) {}
    Disable();
    while( CSTLINE() > 200) {}
    ULONG start = CstBeamClock();
    __asm volatile (
      ".rept 64\n"
      "move.l (%0),%%d0\n"
      "add.l %%d0,%%d1\n"
      "lsr.l #3,%%d0\n"
      "move.l %%d1,4(%0)\n"
      ".endr\n" : : "a" (data) : "d0", "d1", "memory", "cc");
    ULONG took = CstBeamClock() - start;
    Enable();
    if( took < best) best = took;
  }
  return best ? best : 1;
}

/* Called once at the start, while the Shell can still be written to. gamedata.ini may say FRAMERATE=50 or 25 itself. */
void CstChooseFrameRate() {
  char text[120];
  ULONG clocks = CstTimeProcessor();
  int percent = (int) (CSTA1200CLOCKS * 100 / clocks);
  int rate = gameSettings.frameRate;
  if( rate != 50 && rate != 25) rate = percent < CSTSLOWCPU ? 25 : 50;
  CstFrameStep = 50 / rate;
  sprintf( text, "Processor: %d percent of an Amiga 1200's speed, %d frames a second%s\n", percent, rate, gameSettings.frameRate == rate ? " (gamedata.ini)" : "");
  Write( Output(), (APTR) text, strlen( text));
  KPrintF("%s", text);
  KPrintF("Processor: %ld colour clocks", (long) clocks);
}

/* ---- The Copper list ------------------------------------------------------------------------------------------------ */

/* The picture is 200 lines of the 256 the screen has; it starts on raster line 44 (DIWSTRT), so line 244 is the first below it. */
#define CSTPICTURETOP 44
#define CSTPICTUREHEIGHT 200
#define CSTBELOWPICTURE (CSTPICTURETOP + CSTPICTUREHEIGHT)
#define CSTWAIT(line) ((((ULONG) (line)) << 24) | 0x00010000 | 0xFFFE)
#define CSTMOVE(reg, value) ((((ULONG) 0x180 + 2 * (reg)) << 16) | (value))
#define CSTMOVER(reg, value) ((((ULONG) (reg)) << 16) | (UWORD) (value))     /* a MOVE to any custom register (COP2LC, COPJMP2) */
#define CSTWAITH(line, hp) (((((ULONG) (line)) & 0xff) << 24) | ((((ULONG) (hp)) & 0xfe) << 16) | 0x00010000 | 0xFFFE)

#define CSTMAXSPLITS 4          /* a split is two events in the list, each a WAIT and a MOVE: 4 splits take 16 of its longs */

/* A Copper split gives a colour register another colour for the lines y1 to y2 - 1 of the picture; the lines before and after
   have the register's colour of the moment. */
struct CstSplit
{
  WORD y1, y2;
  UWORD reg, colour;
};

/* One change of a register by the Copper: at a line, set it to a colour. */
struct CstSplitEvent
{
  WORD line;
  UWORD reg, colour;
  BOOL sets;    /* the start of a split (the end of one is sorted before a start on the same line) */
};

static struct CstSplit CstSplits[CSTMAXSPLITS];
static int CstSplitCount = 0;
static UWORD *CstShakeTailJump = NULL;  /* (A13) the tail's MOVEs to COP2LC while it jumps to a shake block (CstSwapBuffer sets them) */
static ULONG *CstCopperTail = NULL;     /* where the part of the list starts that depends on the splits (after the colours) */
static BOOL CstSplitsDirty = FALSE;     /* the tail must be written again, at the end of the frame (CstApplySplits) */
static ULONG CstSplitsVersion = 1;      /* (A13) counts the changes of the split events: a shake block knows the version it holds */
static int CstCopperWidth = 0;          /* the screen's width in bytes, which the tail needs for the modulos */

static ULONG *CstBlankBelowPicture( ULONG *cl);
static ULONG *CstCopyLongs( ULONG *to, ULONG *from, int count);
static ULONG *CstSetModulo( ULONG *cl, int width);
static ULONG *CstCopperSplits( ULONG *cl);
static ULONG *CstEndFrame( ULONG *cl);
static void CstBuildCopperTail( ULONG *cl, int width);
static BOOL CstPartRunning();                                   /* the particle effect (A11), below the splits */
static ULONG *CstPartTail( ULONG *cl, struct CstSplitEvent *events, int count);
static void CstPartFreeLater();
static BOOL CstShakeInList();                                   /* the camera shake (A13), below the splits */
static ULONG *CstShakeTail( ULONG *cl, struct CstSplitEvent *events, int count);
static void CstShakeApply();

/* To make the Copper list: set the sprite pointers, the screen and the bitplane pointers, load the 32 colours, and end it with the
   part that can change while the game runs (the splits), the switch-off of the bitplanes below the picture and the interrupt that
   the game loop waits for. */
UWORD * CstCreateCopperlist( int width) {
  /* From CstAllocVec like the screen buffers: the markers around the list are checked when CstFreeBuffer frees it (a list that
     grows past CSTCOPSIZE shows up as memory corruption), and a failed allocation is reported there and ends the program. */
  ULONG *list = CstAllocVec( CSTCOPSIZE, MEMF_CHIP);
  ULONG *cl = list;

  CstClCursor = (UWORD *) cl;
  cl = CstCopyLongs( cl, CstClSprites, 16);
  cl = CstCopyLongs( cl, CstClScreen, 12);
  cl = CstCopyLongs( cl, CstClBitplanes, 10);
  CstClColor = (UWORD *) cl;
  cl = CstCopyLongs( cl, CstClColorTemplate, 32);
  CstCopperTail = cl;
  CstCopperWidth = width;
  CstSplitCount = 0;
  CstSplitsInList = 0;
  CstBuildCopperTail( cl, width);
  return (UWORD *) list;
}

static void CstBuildCopperTail( ULONG *cl, int width) {
  cl = CstSetModulo( cl, width);
  cl = CstCopperSplits( cl);
  cl = CstBlankBelowPicture( cl);
  cl = CstEndFrame( cl);
}

static ULONG *CstCopyLongs( ULONG *to, ULONG *from, int count) {
  for(int i=0; i<count; i++)
    *to++ = *from++;
  return to;
}

/* A screen that is wider than the 42 bytes the display fetches (A13: 21 words from DDFSTRT $30) needs the bitplane modulos. */
static ULONG *CstSetModulo( ULONG *cl, int width) {
  if(width > CSTROW) {
    UWORD *cw = (UWORD *) cl;
    *cw++ = 0x108;
    *cw++ = width - CSTROW;
    *cw++ = 0x10a;
    *cw++ = width - CSTROW;
    cl = (ULONG *) cw;
  }
  return cl;
}

/* Below the picture the display fetches no bitplanes and shows black, whatever colour 0 is at that moment (a white flash
   would otherwise light the band up). The list sets BPLCON0 and COLOR00 again at the top of the next frame. */
static ULONG *CstBlankBelowPicture( ULONG *cl) {
  *cl++ = CSTWAIT( CSTBELOWPICTURE);
  *cl++ = 0x01000200;   /* BPLCON0: no bitplanes */
  *cl++ = 0x01800000;   /* COLOR00: black */
  return cl;
}

static ULONG *CstEndFrame( ULONG *cl) {
  *cl++ = 0xffdffffe;   /* wait for the end of line 255, so that the waits that follow may be below it */
  *cl++ = ((ULONG) (CSTFRAMEIRQ & 0xff) << 24) | 0x0001ff00;   /* wait for line 298 ... */
  *cl++ = 0x9c8010;     /* ... and raise the Copper interrupt */
  *cl++ = 0xfffffffe;
  return cl;
}

/* ---- Copper splits (setCopperSplit, clearCopperSplits) ---- */

/* The Copper runs the list top to bottom once a frame and a WAIT for a line that has gone by does not wait, so the changes of the
   registers must be in the order of their lines. Every split gives two events (set the colour at y1, put the register back at
   y2); they are sorted by line, and by "put back" before "set" on the same line, so that a split may start where another one
   ends. Two splits on the same register must not overlap. The colour a register goes back to is the one it has in the list. */

/* To add a split to the list. Says no if it is not on the picture or the table is full. */
BOOL CstSetCopperSplit( int y1, int y2, int reg, int r, int g, int b) {
  if( reg < 0 || reg > 31) return FALSE;
  if( y1 < 0) y1 = 0;
  if( y2 > CSTPICTUREHEIGHT) y2 = CSTPICTUREHEIGHT;
  if( y2 <= y1 || CstSplitCount == CSTMAXSPLITS) return FALSE;

  struct CstSplit *split = &CstSplits[CstSplitCount++];
  split->y1 = y1;
  split->y2 = y2;
  split->reg = reg;
  split->colour = (CstClampChannel( r) << 8) | (CstClampChannel( g) << 4) | CstClampChannel( b);
  CstRefreshSplits();
  return TRUE;
}

void CstClearCopperSplits() {
  CstSplitCount = 0;
  CstRefreshSplits();
}

/* To have the splits written into the list again (they changed, or the colour a register goes back to did). The list is not
   written here but by CstApplySplits, once the frame is over: the Copper reads the list while the beam draws the picture, and a
   write at any other time tears it. The Copper waits at the first WAIT of the tail for most of the frame and, when it goes on,
   takes the instruction that is at its place in the list at that moment, so a split that was rewritten under it can leave the
   register white for the rest of the frame (the options below the one the mouse is over, in the dialog panel), or set it at the
   old split's line. Found 2026-11-16. */
void CstRefreshSplits() {
  CstSplitsVersion++;
  if( CstCopperTail && (CstSplitCount > 0 || CstSplitsInList > 0 || CstPartRunning() || CstShakeInList())) {   /* (the effect puts registers back below its window; the shake's blocks hold the splits) */
    CstSplitsDirty = TRUE;
  }
}

/* Called by the game loop after its wait for the end of the frame (raster line 300 or 301), the swap and the fade's tick. The Copper raises its
   interrupt at line 298 (CSTFRAMEIRQ, the last instruction but one of the list; until 2026-12-07 line 301, until 2026-12-22 line 300) and then stops at the end of the
   list until the next frame starts, so from line 302 on nothing reads the tail and it can be written as a whole: 20 or 30 longs, a few microseconds, with
   the next frame's first instructions (the sprites, the colours) some lines away. */
void CstApplySplits() {
  if( CstSplitsDirty) {
    CstSplitsDirty = FALSE;
    ULONG line;
    do {
      line = (*(volatile ULONG *) 0xdff004) & 0x1ff00;
    } while( line >= (300 << 8) && line <= (301 << 8));
    CstBuildCopperTail( CstCopperTail, CstCopperWidth);
  }
  CstShakeApply();        /* (A13) the shake's offset into the block of the buffer that the swap has just put on the screen */
  CstPartFreeLater();     /* (A11) a particle effect's Copper block and sprite lists, once nothing reads them */
}

static int CstEventsOf( struct CstSplitEvent *events) {
  int count = 0;
  for(int i=0; i<CstSplitCount; i++) {
    struct CstSplit *split = &CstSplits[i];
    events[count].line = CSTPICTURETOP + split->y1;
    events[count].reg = split->reg;
    events[count].colour = split->colour;
    events[count++].sets = TRUE;
    events[count].line = CSTPICTURETOP + split->y2;
    events[count].reg = split->reg;
    events[count].colour = CstClColor[2 * split->reg + 1];
    events[count++].sets = FALSE;
  }
  return count;
}

/* An insertion sort: there are at most eight events, and equal ones stay in the order they were made in. */
static void CstSortEvents( struct CstSplitEvent *events, int count) {
  for(int i=1; i<count; i++) {
    struct CstSplitEvent moving = events[i];
    int j = i;
    while( j > 0 && (events[j - 1].line > moving.line || (events[j - 1].line == moving.line && events[j - 1].sets && !moving.sets))) {
      events[j] = events[j - 1];
      j--;
    }
    events[j] = moving;
  }
}

static ULONG *CstCopperSplits( ULONG *cl) {
  struct CstSplitEvent events[2 * CSTMAXSPLITS];
  int count = CstEventsOf( events);
  CstSortEvents( events, count);
  CstShakeTailJump = NULL;
  if( CstPartRunning()) {
    cl = CstPartTail( cl, events, count);      /* (A11) the jump into the effect's block, the events inside its window in the block */
  } else if( CstShakeInList()) {
    cl = CstShakeTail( cl, events, count);     /* (A13) the jump into the shown buffer's shake block, which holds the events */
  } else {
    for(int i=0; i<count; i++) {
      *cl++ = CSTWAIT( events[i].line);
      *cl++ = CSTMOVE( events[i].reg, events[i].colour);
    }
  }
  CstSplitsInList = count / 2;
  return cl;
}

/* ---- The camera shake (A13: cameraShake, cameraShakeStop) --------------------------------------------------------------------- */

/* The picture inside the frame moves, the frame and the toolbar don't (the user: "the border should not move just the content", the
   Copper only). wiki/plan-amiga.md section 18; measured in the POC poc/shake (method A30, A13.0).
     - Horizontally: the display fetches 21 words from DDFSTRT $30 with a base delay of 8 (CstClScreen), and the frame's inner edges are
       word edges of the bitmap (CSTORIGIN). On each line of the hole the Copper sets BPLCON1 = 8 + dx before word 1 goes into Denise's
       shifters and 8 again before word 20 does: words 1 to 19, the hole, come dx pixels later (dx 0 to 7, only to the right: a delay
       below 8 would cut the frame's left bar). The hole's left dx columns are colour 0. On the corner ornaments' rows (7-12, 166-170)
       only words 2 to 18 move: the ornaments reach into words 1 and 19.
     - Vertically: the modulos move the rows with the 8-pixel bars (13 to 165) by dy: -dy rows at the end of the row above the first
       moved one, +dy rows at the end of the last. The corner rows don't follow; |dy| rows show twice at the top or the bottom.
     - The model is the original's (QuestCameraComponent.cs 412-481) in whole numbers, shared with the POC and the checks
       (tools/amiga/shaketab.py; its table is custom_shake_tab.h): the intensity stays for the duration, then falls to 0 in a straight
       line over the falloff; the noise is read at the frame counter, so the shake's phase follows the clock as the original's does.
     - Each buffer has a Copper block: every line of the hole with its two WAITs and MOVEs, the split events merged in by line, then the
       end of the frame. While a shake is on, the list's tail only jumps into the block of the buffer on the screen; the swap switches
       the jump with the bitplane pointers. The offset is worked out once a pass for the buffer that is drawn (CstShakePass), the
       persons' hardware sprites are placed with it (custom_hwsprite.c), and it goes into that buffer's block after the frame wait and the
       swap that shows it, before the Copper reaches the hole (CstShakeApply: one word a line when dx changed, the modulos of two rows):
       the frame interrupt keeps only counters.
     - A block is written whole (about 1,000 longs, 1.8 ms on the A1200) only when nothing reads it, never at line 302, where the
       tail has to be ready within about 14 lines: both when a shake starts with no block in the list, and a buffer's own block in
       the pass that draws it when the split events changed (CstSplitsVersion), so a split change shows with the buffer drawn after it.
     - Never with a particle effect (A11): both use the hole's lines. particlesStart stops a shake, cameraShake refuses to start one
       while an effect runs.
   The engine built with -DSHAKEHOLD (a dev build for the pictures of A13.5) holds cameraShake (dx, dy, 0) as that offset in pixels
   until cameraShakeStop. */

#include "custom_shake_tab.h"

extern volatile ULONG VblankTicks;      /* main.c */

#define CSTSHAKE_HOLE0 7            /* the frame's hole: rows 7 to 170 (gui/picture_frame.png) */
#define CSTSHAKE_HOLE1 170
#define CSTSHAKE_BAR0 13            /* the rows whose frame sides are the 8-pixel bars */
#define CSTSHAKE_BAR1 165
#define CSTSHAKE_LINES (CSTSHAKE_HOLE1 - CSTSHAKE_HOLE0 + 1)
#define CSTSHAKE_HSET 0x3c          /* A13.0's calibration: BPLCON1 = 8 + dx clean from WAITs $38-$3E (before word 1's copy), */
#define CSTSHAKE_HRESET 0xd4        /* = 8 from $D4-$D6 (before word 20's); */
#define CSTSHAKE_ORN 8              /* on the ornament rows one word further in */
#define CSTSHAKE_BLOCKLONGS (6 * CSTSHAKE_LINES + 4 * CSTMAXSPLITS + 3 + 4)
#define CSTBPLCON1 0x102
#define CSTBPL1MOD 0x108
#define CSTBPL2MOD 0x10a

struct CstShakeBuffer { ULONG *buffer; WORD dx, dy; };

static ULONG *CstShakeBlock[2] = { NULL, NULL };   /* chip RAM, from the first shake on */
static UWORD CstShakeAt[2][CSTSHAKE_LINES];       /* the index of each hole line's MOVE to BPLCON1 in a block */
static UWORD CstShakeCon[2];                      /* the BPLCON1 a block holds on the hole's lines */
static ULONG CstShakeBlockVersion[2] = { 0, 0 };  /* the split events' version a block was written with (0: never) */
static WORD CstShakeModRow[2][2];                 /* the two rows of a block whose modulos are not 0 (-1: none) */
static struct CstShakeBuffer CstShakeBuffers[2];  /* the offset each buffer was drawn with; block k is buffer k's */
static BOOL CstShakeOn = FALSE;                   /* the model runs */
static ULONG CstShakeStartTick;
static LONG CstShakeI0, CstShakeDur, CstShakeFall; /* 1/256 px, frames, frames */
static int CstShakeWorstDx = 0, CstShakeWorstDy = 0;
static ULONG CstShakePasses = 0;
static ULONG CstShakeWriteCc = 0, CstShakeBuildCc = 0;   /* the most colour clocks a pass's offset writes and the blocks' build took */
static ULONG CstShakeBackReads = 0;     /* timings whose end read the beam before their start (left out of the most) */
static LONG CstShakeLine0 = 999, CstShakeLine1 = -1;     /* the first and the last line a pass's offset writes started on */

/* The time in colour clocks (227 a line, 0.28 us each), to time the shake's work for its log: the frames (VblankTicks) and the beam's
   place counted from line CSTFRAMEIRQ, where the Copper's interrupt counts the frame (main.c, INTB_COPER), so that the two go up together.
   A timing that ends before it starts is counted, not taken for a frame less a little. (With the beam alone the writes came out as
   20,018 us at the real speed in every shake; with the beam from line 0 a write that started at line 300, before the interrupt, got
   a frame too many.) */
static ULONG CstShakeBeam() {
  ULONG ticks = VblankTicks;
  ULONG vh = *(volatile ULONG *) 0xdff004;
  LONG at = (LONG) (((vh >> 8) & 0x1ff) * 227 + (vh & 0xff)) - CSTFRAMEIRQ * 227;
  if( at < 0) at += 313 * 227;
  return ticks * (313 * 227) + (ULONG) at;
}

static void CstShakeTime( ULONG start, ULONG *most) {
  LONG took = (LONG) (CstShakeBeam() - start);
  if( took < 0) {
    CstShakeBackReads++;
    return;
  }
  if( (ULONG) took > *most) *most = took;
}

static void CstShakeLogCost() {
  KPrintF("SHAKE: offsets written from line %ld to %ld, at most %ld us a pass; a block's build %ld us; %ld read back",
          (long) CstShakeLine0, (long) CstShakeLine1, (long) (CstShakeWriteCc * 282 / 1000), (long) (CstShakeBuildCc * 282 / 1000),
          (long) CstShakeBackReads);
}

static int CstShakeIndexOf( ULONG *buffer) {
  for(int i=0; i<2; i++) if( CstShakeBuffers[i].buffer == buffer) return i;
  for(int i=0; i<2; i++) if( !CstShakeBuffers[i].buffer) { CstShakeBuffers[i].buffer = buffer; return i; }
  return 0;
}

/* Is the tail to jump into a block: the model runs, or a buffer was drawn with an offset (it is still to be shown, or on the screen). */
static BOOL CstShakeInList() {
  return CstShakeOn || CstShakeBuffers[0].dx || CstShakeBuffers[0].dy || CstShakeBuffers[1].dx || CstShakeBuffers[1].dy;
}

static void CstShakeBuildBlock( int b) {
  struct CstSplitEvent events[2 * CSTMAXSPLITS];
  int count = CstEventsOf( events);
  CstSortEvents( events, count);
  ULONG start = CstShakeBeam();
  ULONG *cl = CstShakeBlock[b];
  int e = 0;
  CstShakeBlockVersion[b] = CstSplitsVersion;
  CstShakeCon[b] = 0x0088;
  CstShakeModRow[b][0] = CstShakeModRow[b][1] = -1;
  for(int r = CSTSHAKE_HOLE0; r <= CSTSHAKE_HOLE1; r++) {
    int line = CSTPICTURETOP + r;
    for( ; e < count && events[e].line <= line; e++) {
      *cl++ = CSTWAIT( events[e].line);
      *cl++ = CSTMOVE( events[e].reg, events[e].colour);
    }
    int orn = (r < CSTSHAKE_BAR0 || r > CSTSHAKE_BAR1) ? CSTSHAKE_ORN : 0;
    *cl++ = CSTWAITH( line, CSTSHAKE_HSET + orn);
    CstShakeAt[b][r - CSTSHAKE_HOLE0] = cl - CstShakeBlock[b];
    *cl++ = CSTMOVER( CSTBPLCON1, 0x0088);
    *cl++ = CSTMOVER( CSTBPL1MOD, 0);
    *cl++ = CSTMOVER( CSTBPL2MOD, 0);
    *cl++ = CSTWAITH( line, CSTSHAKE_HRESET - orn);
    *cl++ = CSTMOVER( CSTBPLCON1, 0x0088);
  }
  for( ; e < count; e++) {
    *cl++ = CSTWAIT( events[e].line);
    *cl++ = CSTMOVE( events[e].reg, events[e].colour);
  }
  cl = CstBlankBelowPicture( cl);
  CstEndFrame( cl);
  CstShakeTime( start, &CstShakeBuildCc);
}

/* The tail while shaking (CstCopperSplits, at line 302): only the jump into the block of the buffer on the screen, at the top of the
   frame (its MOVEs follow the colours, with no WAIT before them); the blocks hold the split events (CstShakeBuildBlock). */
static ULONG *CstShakeTail( ULONG *cl, struct CstSplitEvent *events, int count) {
  (void) events;
  (void) count;
  ULONG block = (ULONG) CstShakeBlock[CstShakeIndexOf( CstViewBuffer)];
  CstShakeTailJump = (UWORD *) cl;
  *cl++ = CSTMOVER( 0x084, block >> 16);         /* COP2LCH */
  *cl++ = CSTMOVER( 0x086, block & 0xffff);      /* COP2LCL */
  *cl++ = CSTMOVER( 0x08a, 0);                   /* COPJMP2: the block ends the frame */
  return cl;
}

/* A block's offset: BPLCON1 = 8 + dx on every line of the hole (one word a line, only when dx changed), and the modulos of dy (see the
   top of the section) on two rows; the two rows that had them get 0 again. */
static void CstShakeSetMod( int b, int r, WORD mod) {
  ULONG *at = CstShakeBlock[b] + CstShakeAt[b][r - CSTSHAKE_HOLE0];
  at[1] = CSTMOVER( CSTBPL1MOD, mod);
  at[2] = CSTMOVER( CSTBPL2MOD, mod);
}

static void CstShakeWrite( int b, int dx, int dy) {
  ULONG *block = CstShakeBlock[b];
  UWORD con = 0x0088 + 0x0011 * dx;
  if( con != CstShakeCon[b]) {
    for(int i=0; i<CSTSHAKE_LINES; i++) ((UWORD *) (block + CstShakeAt[b][i]))[1] = con;
    CstShakeCon[b] = con;
  }
  for(int k=0; k<2; k++) {
    if( CstShakeModRow[b][k] >= 0) CstShakeSetMod( b, CstShakeModRow[b][k], 0);
    CstShakeModRow[b][k] = -1;
  }
  if( dy) {
    int first = CSTSHAKE_BAR0, last = CSTSHAKE_BAR1;   /* the rows that show another row: dy > 0: 13 + dy to 165, dy < 0: 13 to 165 + dy */
    if( dy > 0) first += dy; else last += dy;
    CstShakeSetMod( b, first - 1, -CSTROW * dy);
    CstShakeSetMod( b, last, CSTROW * dy);
    CstShakeModRow[b][0] = first - 1;
    CstShakeModRow[b][1] = last;
  }
}

/* After the frame wait and the swap (CstApplySplits): the buffer that the swap has just put on the screen (the one this pass drew) gets its
   offset into its block. Nothing reads the block now: the Copper jumps into it at the top of the next frame and reaches the hole's first
   line at line 51 (the writes end by line 10 at the latest). */
static void CstShakeApply() {
  if( !CstShakeTailJump) return;
  ULONG start = CstShakeBeam();
  LONG line = (LONG) ((*(volatile ULONG *) 0xdff004 >> 8) & 0x1ff);
  if( line < CstShakeLine0) CstShakeLine0 = line;
  if( line > CstShakeLine1) CstShakeLine1 = line;
  int b = CstShakeIndexOf( CstViewBuffer);
  CstShakeWrite( b, CstShakeBuffers[b].dx, CstShakeBuffers[b].dy);
  CstShakeTime( start, &CstShakeWriteCc);
}

/* The swap: the tail jumps into the block of the buffer that goes on the screen (with the bitplane pointers, at the top of the frame). */
static void CstShakeSwap() {
  if( !CstShakeTailJump) return;
  ULONG block = (ULONG) CstShakeBlock[CstShakeIndexOf( CstViewBuffer)];
  CstShakeTailJump[1] = (UWORD) (block >> 16);
  CstShakeTailJump[3] = (UWORD) (block & 0xffff);
}

/* cameraShake (intensity, duration, falloff): intensity in 1/100 pixel, duration and falloff in 1/100 s (the C#'s Camera.Shake (0.5,
   2.4) is cameraShake (50, 240, 15): its defaults are 0.1 s and 0.15 s). A new shake replaces the running one. FALSE when a particle
   effect runs (it is not started). */
BOOL CstCameraShake( int intensity, int duration, int falloff) {
  if( CstPartRunning()) {
    KPrintF("SHAKE: not started (%ld, %ld, %ld): a particle effect runs", (long) intensity, (long) duration, (long) falloff);
    return FALSE;
  }
  if( !CstShakeBlock[0]) {
    for(int b=0; b<2; b++) CstShakeBlock[b] = CstAllocVec( 4 * CSTSHAKE_BLOCKLONGS, MEMF_CHIP);
    if( !CstShakeBlock[0] || !CstShakeBlock[1]) {
      KPrintF("SHAKE: no chip RAM for the blocks");
      return FALSE;
    }
  }
#ifdef SHAKEHOLD
  CstShakeI0 = intensity;                       /* (the dev build: the offset itself, held) */
  CstShakeDur = duration;
  CstShakeFall = 0;
#else
  CstShakeI0 = (intensity * 256 + 50) / 100;
  CstShakeDur = (duration + 1) / 2;
  CstShakeFall = (falloff + 1) / 2;
#endif
  CstShakePasses = 0;
  CstShakeWorstDx = CstShakeWorstDy = 0;
  CstShakeWriteCc = CstShakeBuildCc = CstShakeBackReads = 0;
  CstShakeLine0 = 999;
  CstShakeLine1 = -1;
  if( !CstShakeTailJump) {
    for(int b=0; b<2; b++) CstShakeBuildBlock( b);     /* (no block is in the list: the Copper reads neither) */
  }
  CstShakeStartTick = VblankTicks;
  CstShakeOn = TRUE;
  KPrintF("SHAKE: start I %ld/256 px, %ld + %ld frames, at tick %ld", (long) CstShakeI0, (long) CstShakeDur, (long) CstShakeFall,
          (long) CstShakeStartTick);
  return TRUE;
}

/* cameraShakeStop (): the model stops; the next two passes draw both buffers at rest, so the picture is still from the second frame
   on. The buffer that this pass drew keeps its offset until it has been shown: its persons' sprites were placed with it. */
void CstCameraShakeStop() {
  if( CstShakeOn) {
    KPrintF("SHAKE: stopped at frame %ld after %ld passes", (long) (VblankTicks - CstShakeStartTick), (long) CstShakePasses);
    CstShakeLogCost();
  }
  CstShakeOn = FALSE;
}

/* The shake ends at once, both offsets 0 (a particle effect takes the hole's lines, the buffers go): a frame's sprites may be off. */
static void CstShakeHalt() {
  CstCameraShakeStop();
  for(int b=0; b<2; b++) CstShakeBuffers[b].dx = CstShakeBuffers[b].dy = 0;
  if( CstShakeTailJump && CstCopperTail) CstSplitsDirty = TRUE;
}

/* The pass (sludgeDisplay, after the swap): the offset of the buffer that is drawn now, for the frame counter now. When the tail has to
   take the jump in or out, it is written again at line 302. */
void CstShakePass() {
  BOOL before = CstShakeTailJump != NULL;
  struct CstShakeBuffer *buf = &CstShakeBuffers[CstShakeIndexOf( CstDrawBuffer)];
  int dx = 0, dy = 0;
  if( CstShakeOn) {
    LONG k = (LONG) (VblankTicks - CstShakeStartTick);
#ifdef SHAKEHOLD
    dx = CstShakeI0;
    dy = CstShakeDur;
#else
    LONG i = -1;
    if( k < CstShakeDur) i = CstShakeI0;
    else if( k < CstShakeDur + CstShakeFall) i = CstShakeI0 * (CstShakeDur + CstShakeFall - k) / CstShakeFall;
    if( i < 0) {
      CstShakeOn = FALSE;
      KPrintF("SHAKE: end at frame %ld (%ld + %ld) after %ld passes, the most dx %ld, dy %ld", (long) k, (long) CstShakeDur,
              (long) CstShakeFall, (long) CstShakePasses, (long) CstShakeWorstDx, (long) CstShakeWorstDy);
      CstShakeLogCost();
    } else {
      const short *noise = &shakeNoise[2 * (VblankTicks % SHAKE_PERIOD)];
      dx = (i * noise[0] + 16384) >> 15;
      dy = (i * noise[1] + 16384) >> 15;
    }
#endif
    if( dx < 0) dx = 0;
    if( dx > SHAKE_DX_MAX) dx = SHAKE_DX_MAX;
    if( dy < -SHAKE_DY_MAX) dy = -SHAKE_DY_MAX;
    if( dy > SHAKE_DY_MAX) dy = SHAKE_DY_MAX;
    if( CstShakeOn) {
      CstShakePasses++;
      if( dx > CstShakeWorstDx) CstShakeWorstDx = dx;
      if( (dy < 0 ? -dy : dy) > CstShakeWorstDy) CstShakeWorstDy = dy < 0 ? -dy : dy;
    }
  }
  buf->dx = dx;
  buf->dy = dy;
  BOOL inList = CstShakeInList();
  int b = buf - CstShakeBuffers;
  if( inList && CstShakeBlockVersion[b] != CstSplitsVersion) CstShakeBuildBlock( b);   /* (the split events changed: the block of the
                                                                                          buffer drawn now, which the Copper does not read) */
  if( inList != before) CstSplitsDirty = TRUE;
}

/* The offset of the buffer that is drawn now, for the persons' hardware sprites (custom_hwsprite.c). */
void CstShakeSpriteOffset( int *dx, int *dy) {
  struct CstShakeBuffer *buf = &CstShakeBuffers[CstShakeIndexOf( CstDrawBuffer)];
  *dx = buf->dx;
  *dy = buf->dy;
}

/* The screen buffers are given up or made again (CstFreeBuffer, CstReserveBackdrop): a shake ends, the blocks forget their buffers. */
static void CstShakeForgetBuffers() {
  CstShakeHalt();
  for(int b=0; b<2; b++) {
    CstShakeBuffers[b].buffer = NULL;
    CstShakeBuffers[b].dx = CstShakeBuffers[b].dy = 0;
  }
  CstShakeTailJump = NULL;
}

/* ---- The particle effect (A11: particlesLoad, particlesStart, particlesStop, particlesFree) ---------------------------------- */

/* A baked effect: tools/amiga/explode.py simulates it and writes the file (its format is in that script's docstring; the Graves'
   explosion is graves/explode.par). The engine only adds steps and plots: no physics here, and nothing about the Graves.
     - White particles are bits in one plane (plane 5). On the file's window of lines a Copper block turns white every register that
       the picture selects with that plane set; the registers that the frame's side borders need are switched in the middle of each
       line (on at x_on, back at x_off). The block is a list of its own (about 5 KB of chip RAM): the main list's tail jumps to it
       (COP2LC, COPJMP2) and it jumps back, where the tail puts those registers back for the lines below the window.
     - Each white particle is a start corner and one word a frame: its move since the frame before (dx, dy, -8 to 7) and the side of
       its square (0: not drawn). A pass adds the words of every frame that has passed and ORs the squares into the plane of the
       buffer it draws; it first clears the rectangle that buffer had (the blitter), before the backdrop is put back under the persons,
       so that what a script pastes in the same pass is kept.
     - Light cyan particles are ready sprite lists: at the swap the effect's sprites point at the lists of the frame that the buffer
       now shown was drawn with (persons get no sprite of the effect while it runs: custom_hwsprite.c CstHwSpriteBlocked).
   The effect is tied to time, not to passes: frame = ticks since frame 0 * rate / 50. At the last frame, or at particlesStop, both
   buffers' rectangles are cleared, the sprites are switched off and the tail loses its jump at the end of the frame (CstApplySplits);
   the block and the sprite lists are given back only after that, because the Copper and the sprite DMA read them during the frame. */

#define CSTPART_HEADER 44
#define CSTPART_MAXREGS 32

struct CstPartHead { UWORD birth, count; WORD x, y; ULONG first; };     /* as in the file: 12 bytes */
struct CstPartState { UWORD *base, *cur; WORD x, y; UWORD birth, count; };   /* the corner after the word at cur (its words start at base) */
struct CstPartRect { ULONG *buffer; WORD x0, x1, y0, y1; WORD frame; };  /* words x0..x1, rows y0..y1 (y1 < y0: none) */

extern UWORD CstHwSpriteBlocked;        /* custom_hwsprite.c */
BOOL CstHwSpriteInUse( int sprite);

static int CstPartStatus = 0;           /* 0 nothing loaded, 1 loaded, 2 running */
static UBYTE *CstPartFile = NULL;       /* the file up to the sprite lists (any memory) */
static UWORD *CstPartLists = NULL;      /* the sprite lists (chip RAM) */
static ULONG *CstPartBlock = NULL;      /* the Copper block (chip RAM) */
static UWORD *CstPartNull = NULL;       /* an empty sprite (chip RAM) */
static struct CstPartState *CstPartState = NULL;
#define CSTPART_LATER 6
static APTR CstPartLater[CSTPART_LATER];     /* chip RAM to give back once the frame is over (CstApplySplits) */
static UWORD CstPartFrames, CstPartRate, CstPartPlane, CstPartY0, CstPartY1, CstPartSets, CstPartMids, CstPartChans, CstPartCount;
static UWORD CstPartX0, CstPartX1;     /* the hole's columns (checked: inside the screen) */
static UWORD CstPartWaitL, CstPartWaitR;   /* the WAIT positions most lines use (for the log) */
static UBYTE *CstPartLineWaits;            /* per window line: the WAIT positions of its left and right edge (the file's) */
static ULONG CstPartWordCount, CstPartListBytes, CstPartBlockLongs;
static UWORD *CstPartSet, *CstPartMid, *CstPartChan, *CstPartWords;
static struct CstPartHead *CstPartHeads;
static ULONG *CstPartOffsets;
static ULONG CstPartStart;              /* VblankTicks of frame 0 */
static BOOL CstPartStarted;             /* frame 0 has been drawn */
static int CstPartFrame, CstPartLastFrame;
static ULONG CstPartPasses, CstPartLate, CstPartWorstGap;
static ULONG CstPartWorstLines;        /* the longest plot of a pass, in raster lines (the clear runs in the blitter meanwhile) */
static ULONG CstPartAllLines;          /* the plots' lines, all told (the average is this over the passes) */
static struct CstPartRect CstPartRects[2];
static ULONG CstPartMask[8][16];        /* n pixels from column s of a longword */
static ULONG CstPartBlockReturn = 0;    /* the address the block jumps back to, as written into it */
static int CstPartBlockReturnAt = 0;    /* the index of its COP2LCH MOVE */
static struct CstSplitEvent CstPartInside[2 * CSTMAXSPLITS];     /* the split events the block holds (lines inside the window) */
static int CstPartInsideCount = -1;

static BOOL CstPartIsEffectRegister( UWORD reg) {
  for(int i=0; i<CstPartSets; i++) if( CstPartSet[2 * i] == reg) return TRUE;
  for(int i=0; i<CstPartMids; i++) if( CstPartMid[5 * i] == reg) return TRUE;
  return FALSE;
}

static int CstPartFirstLine() { return CSTPICTURETOP + CstPartY0; }
static int CstPartLastLine() { return CSTPICTURETOP + CstPartY1; }

/* The WAIT positions of the two edges of a line, in colour clocks: the file's for that line. Where a MOVE then shows depends on the
   bitplane fetch (with five lowres planes the fifth takes one of the Copper's slots in eight colour clocks: the MOVEs land 8 or 12 pixels
   apart), so the bake was calibrated on the emulator (A11.1: tools/amiga/explode.py CAL_LEFT, CAL_RIGHT) and picks them per line
   (the frame's corner ornaments reach into the hole on a few lines). */
static void CstPartWaits( int line, UWORD *left, UWORD *right) {
  int i = line - CstPartFirstLine();
  *left = CstPartLineWaits[2 * i];
  *right = CstPartLineWaits[2 * i + 1];
}

/* The mid-line registers in the order of their x (on: by x_on, off: by x_off) */
static void CstPartSortedMids( int *order, int field) {
  for(int i=0; i<CstPartMids; i++) order[i] = i;
  for(int i=1; i<CstPartMids; i++) {
    int m = order[i], j = i;
    while( j > 0 && (WORD) CstPartMid[5 * order[j - 1] + field] > (WORD) CstPartMid[5 * m + field]) { order[j] = order[j - 1]; j--; }
    order[j] = m;
  }
}

/* To write the block: the window's registers set at the end of the line before it, then on every line the split events of that line
   (registers the effect does not set) and the two edges, then the jump back (its address is patched in by the tail). */
static void CstPartBuildBlock( struct CstSplitEvent *inside, int count) {
  ULONG *cl = CstPartBlock;
  int on[CSTPART_MAXREGS], off[CSTPART_MAXREGS];
  CstPartSortedMids( on, 3);
  CstPartSortedMids( off, 4);
  *cl++ = CSTWAITH( CstPartFirstLine() - 1, 0xe2);
  for(int i=0; i<CstPartSets; i++) *cl++ = CSTMOVE( CstPartSet[2 * i], CstPartSet[2 * i + 1]);
  int e = 0;
  for(int line = CstPartFirstLine(); line <= CstPartLastLine(); line++) {
    for( ; e < count && inside[e].line <= line; e++) {
      if( inside[e].line < line || CstPartIsEffectRegister( inside[e].reg)) continue;
      *cl++ = CSTWAITH( line, 0);
      *cl++ = CSTMOVE( inside[e].reg, inside[e].colour);
    }
    UWORD left, right;
    CstPartWaits( line, &left, &right);
    *cl++ = CSTWAITH( line, left);
    for(int i=0; i<CstPartMids; i++) *cl++ = CSTMOVE( CstPartMid[5 * on[i]], CstPartMid[5 * on[i] + 1]);
    *cl++ = CSTWAITH( line, right);
    for(int i=0; i<CstPartMids; i++) *cl++ = CSTMOVE( CstPartMid[5 * off[i]], CstPartMid[5 * off[i] + 2]);
  }
  CstPartBlockReturnAt = cl - CstPartBlock;
  *cl++ = CSTMOVER( 0x084, CstPartBlockReturn >> 16);      /* COP2LCH */
  *cl++ = CSTMOVER( 0x086, CstPartBlockReturn & 0xffff);   /* COP2LCL */
  *cl++ = CSTMOVER( 0x08a, 0);                             /* COPJMP2 */
  for(int i=0; i<count; i++) CstPartInside[i] = inside[i];
  CstPartInsideCount = count;
}

/* The tail while the effect runs (called by CstCopperSplits with the sorted split events): the events above the window, the jump into
   the block, the effect's registers put back as they are below the window, the events below it. The block is written again if the
   events inside the window are not the ones it holds; the tail is written at line 302, when the Copper reads neither. */
static ULONG *CstPartTail( ULONG *cl, struct CstSplitEvent *events, int count) {
  int first = CstPartFirstLine(), last = CstPartLastLine();
  UWORD value[CSTPART_MAXREGS];
  for(int r=0; r<CSTPART_MAXREGS; r++) value[r] = CstClColor[2 * r + 1];
  struct CstSplitEvent inside[2 * CSTMAXSPLITS];
  int n = 0, i = 0;
  for( ; i < count && events[i].line < first; i++) {
    *cl++ = CSTWAIT( events[i].line);
    *cl++ = CSTMOVE( events[i].reg, events[i].colour);
    value[events[i].reg] = events[i].colour;
  }
  for( ; i < count && events[i].line <= last; i++) {
    inside[n++] = events[i];
    value[events[i].reg] = events[i].colour;
  }
  BOOL same = n == CstPartInsideCount;
  for(int k=0; same && k<n; k++)
    same = inside[k].line == CstPartInside[k].line && inside[k].reg == CstPartInside[k].reg && inside[k].colour == CstPartInside[k].colour;
  if( !same) CstPartBuildBlock( inside, n);
  *cl++ = CSTMOVER( 0x084, ((ULONG) CstPartBlock) >> 16);
  *cl++ = CSTMOVER( 0x086, ((ULONG) CstPartBlock) & 0xffff);
  *cl++ = CSTMOVER( 0x08a, 0);
  CstPartBlockReturn = (ULONG) cl;
  CstPartBlock[CstPartBlockReturnAt] = CSTMOVER( 0x084, CstPartBlockReturn >> 16);
  CstPartBlock[CstPartBlockReturnAt + 1] = CSTMOVER( 0x086, CstPartBlockReturn & 0xffff);
  *cl++ = CSTWAITH( last, 0xe2);
  for(int k=0; k<CstPartSets; k++) *cl++ = CSTMOVE( CstPartSet[2 * k], value[CstPartSet[2 * k]]);
  for(int k=0; k<CstPartMids; k++) *cl++ = CSTMOVE( CstPartMid[5 * k], value[CstPartMid[5 * k]]);
  for( ; i < count; i++) {
    *cl++ = CSTWAIT( events[i].line);
    *cl++ = CSTMOVE( events[i].reg, events[i].colour);
  }
  return cl;
}

static void CstPartSetSprite( int sprite, APTR list) {
  ULONG ptr = (ULONG) list;
  CstClCursor[4 * sprite + 1] = (UWORD) (ptr >> 16);
  CstClCursor[4 * sprite + 3] = (UWORD) (ptr & 0xffff);
}

static struct CstPartRect *CstPartRectOf( ULONG *buffer) {
  for(int i=0; i<2; i++) if( CstPartRects[i].buffer == buffer) return &CstPartRects[i];
  for(int i=0; i<2; i++) if( !CstPartRects[i].buffer) { CstPartRects[i].buffer = buffer; return &CstPartRects[i]; }
  return &CstPartRects[0];
}

/* The blitter puts the effect's plane back as the backdrop has it in the rectangle a buffer drew: the squares go, and whatever else
   has that plane set there stays (the frame's corner ornaments reach into the hole; a first version cleared the plane in whole words
   and blanked the frame's border beside the hole). The persons are restored and drawn after this. */
static void CstPartClear( struct CstPartRect *r) {
  if( r->y1 >= r->y0 && r->buffer && CstBackDrop) {
    volatile struct Custom *custom = (struct Custom*)0xdff000;
    int words = r->x1 - r->x0 + 1;
    ULONG offset = CstPartPlane * CSTPLANE + r->y0 * CSTROW + r->x0 * 2;
    WaitBlit();
    custom->bltcon0 = 0x09f0;                     /* D = A */
    custom->bltcon1 = 0;
    custom->bltafwm = 0xffff;
    custom->bltalwm = 0xffff;
    custom->bltamod = CSTROW - 2 * words;
    custom->bltdmod = CSTROW - 2 * words;
    custom->bltapt = (APTR) ((UBYTE *) CstBackDrop + offset);
    custom->bltdpt = (APTR) ((UBYTE *) r->buffer + offset);
    custom->bltsize = ((r->y1 - r->y0 + 1) << 6) | words;
  }
  r->y0 = 32767;
  r->y1 = -1;
  r->x0 = 32767;
  r->x1 = -1;
  r->frame = -1;
}

static void CstPartEnd( const char *why) {
  for(int i=0; i<2; i++) CstPartClear( &CstPartRects[i]);
  WaitBlit();
  for(int c=0; c<CstPartChans; c++) CstPartSetSprite( CstPartChan[c], CstPartNull);
  CstHwSpriteBlocked = 0;
  CstPartStatus = 1;
  CstSplitsDirty = TRUE;          /* the jump goes out of the tail at the end of this frame */
  KPrintF("PART: end (%s) at frame %ld; %ld passes drew, %ld late, worst gap %ld; plot %ld lines a pass, %ld at most", why,
          (long) CstPartLastFrame, (long) CstPartPasses, (long) CstPartLate, (long) CstPartWorstGap,
          (long) (CstPartPasses ? CstPartAllLines / CstPartPasses : 0), (long) CstPartWorstLines);
}

/* What was given up while the Copper or the sprite DMA might still read it goes back now (CstApplySplits, at line 302). */
static void CstPartFreeLater() {
  for(int i=0; i<CSTPART_LATER; i++) {
    if( CstPartLater[i]) {
      CstFreeVec( CstPartLater[i]);
      CstPartLater[i] = NULL;
    }
  }
}

static void CstPartGiveBackLater( APTR memory) {
  if( !memory) return;
  for(int i=0; i<CSTPART_LATER; i++) {
    if( !CstPartLater[i]) {
      CstPartLater[i] = memory;
      return;
    }
  }
  KPrintF("PART: no slot to give memory back after the frame: given back now");
  CstFreeVec( memory);
}

static BOOL CstPartRunning() { return CstPartStatus == 2; }

void CstParticlesFree() {
  if( CstPartStatus == 2) CstPartEnd( "free");
  if( CstPartFile) CstFreeVec( CstPartFile);
  if( CstPartState) CstFreeVec( CstPartState);
  CstPartGiveBackLater( CstPartBlock);       /* the tail may still jump into it in this frame */
  CstPartGiveBackLater( CstPartLists);       /* the sprite DMA may still read this frame's lists */
  CstPartFile = NULL;
  CstPartState = NULL;
  CstPartBlock = NULL;
  CstPartLists = NULL;
  CstPartStatus = 0;
}

/* particlesLoad (file): reads the effect; FALSE (and a log line) if the file is not one or memory is short. */
BOOL CstParticlesLoad( int fileNumber) {
  ULONG ticks = VblankTicks;
  CstParticlesFree();
  if( !CstPartNull) CstPartNull = CstAllocVec( 8, MEMF_CHIP | MEMF_CLEAR);
  for(int n=0; n<8; n++)
    for(int s=0; s<16; s++) CstPartMask[n][s] = n ? (0xffffffffUL << (32 - n)) >> s : 0;
  ULONG length = openFileFromNum( fileNumber);
  UBYTE head[CSTPART_HEADER];
  if( length < CSTPART_HEADER || GfRead( head, CSTPART_HEADER) != CSTPART_HEADER) {
    finishAccess();
    KPrintF("PART: the file can't be read");
    return FALSE;
  }
  UWORD *h = (UWORD *) head;
  if( head[0] != 'A' || head[1] != 'P' || head[2] != 'A' || head[3] != 'R' || h[2] != 1) {
    finishAccess();
    KPrintF("PART: not a particle file of version 1");
    return FALSE;
  }
  CstPartFrames = h[3]; CstPartRate = h[4]; CstPartPlane = h[5]; CstPartY0 = h[6]; CstPartY1 = h[7]; CstPartX0 = h[8]; CstPartX1 = h[9];
  CstPartWaitL = h[12]; CstPartWaitR = h[13];
  CstPartSets = h[14]; CstPartMids = h[15]; CstPartChans = h[16]; CstPartCount = h[17];
  CstPartWordCount = *(ULONG *) (head + 36);
  CstPartListBytes = *(ULONG *) (head + 40);
  ULONG at = CSTPART_HEADER + 4 * CstPartSets + 10 * CstPartMids + 2 * CstPartChans;
  ULONG waitsAt = at;
  at += 2 * (CstPartY1 - CstPartY0 + 1);
  at = (at + 3) & ~3UL;
  ULONG headsAt = at;
  at += 12 * CstPartCount;
  ULONG wordsAt = at;
  at += 2 * CstPartWordCount;
  at = (at + 3) & ~3UL;
  ULONG offsetsAt = at;
  at += 4UL * CstPartFrames * CstPartChans;
  if( at + CstPartListBytes != length || !CstPartFrames || !CstPartRate || CstPartRate > 50 || CstPartPlane > 4 || CstPartY1 < CstPartY0
      || CSTPICTURETOP + CstPartY1 > 255 || CstPartY0 == 0 || CstPartSets + CstPartMids > CSTPART_MAXREGS || CstPartChans > 7
      || h[10] != 128 || h[11] != CSTPICTURETOP || CstPartX0 >= CstPartX1 || CstPartX1 > 320 || CstPartWaitL > 0xe2 || CstPartWaitR > 0xe2) {           /* (the sprite lists' control words are made for this screen's origin) */
    finishAccess();
    KPrintF("PART: the file's header does not fit its length or the screen");
    return FALSE;
  }
  CstPartFile = CstAllocVec( at, MEMF_ANY);
  CstPartLists = CstAllocVec( CstPartListBytes, MEMF_CHIP);
  CstPartState = CstAllocVec( sizeof( struct CstPartState) * (CstPartCount + 1), MEMF_ANY);
  ULONG lines = CstPartY1 - CstPartY0 + 1;
  CstPartBlockLongs = 1 + CstPartSets + lines * (2 + 2 * CstPartMids) + 2 * 2 * CSTMAXSPLITS + 3;
  CstPartBlock = CstAllocVec( 4 * CstPartBlockLongs, MEMF_CHIP);
  if( !CstPartFile || !CstPartLists || !CstPartState || !CstPartBlock || !CstPartNull) {
    finishAccess();
    KPrintF("PART: no memory");
    CstPartStatus = 1;
    CstParticlesFree();
    return FALSE;
  }
  CopyMem( head, CstPartFile, CSTPART_HEADER);
  BOOL ok = GfRead( CstPartFile + CSTPART_HEADER, at - CSTPART_HEADER) == at - CSTPART_HEADER
         && GfRead( CstPartLists, CstPartListBytes) == CstPartListBytes;
  finishAccess();
  CstPartSet = (UWORD *) (CstPartFile + CSTPART_HEADER);
  CstPartMid = CstPartSet + 2 * CstPartSets;
  CstPartChan = CstPartMid + 5 * CstPartMids;
  CstPartLineWaits = CstPartFile + waitsAt;
  for(int i=0; ok && i<2 * (CstPartY1 - CstPartY0 + 1); i++) ok = CstPartLineWaits[i] <= 0xe2;
  CstPartHeads = (struct CstPartHead *) (CstPartFile + headsAt);
  CstPartWords = (UWORD *) (CstPartFile + wordsAt);
  CstPartOffsets = (ULONG *) (CstPartFile + offsetsAt);
  for(int i=0; ok && i<CstPartSets + CstPartMids; i++) {
    UWORD reg = i < CstPartSets ? CstPartSet[2 * i] : CstPartMid[5 * (i - CstPartSets)];
    ok = reg < 32;
  }
  for(int c=0; ok && c<CstPartChans; c++) ok = CstPartChan[c] >= 1 && CstPartChan[c] <= 7;
  for(int i=0; ok && i<CstPartCount; i++) ok = CstPartHeads[i].first + CstPartHeads[i].count <= CstPartWordCount && CstPartHeads[i].count;
  for(ULONG k=0; ok && k<(ULONG) CstPartFrames * CstPartChans; k++) ok = CstPartOffsets[k] + 4 <= CstPartListBytes && !(CstPartOffsets[k] & 1);
  CstPartStatus = 1;
  if( !ok) {
    KPrintF("PART: the file is damaged");
    CstParticlesFree();
    return FALSE;
  }
  KPrintF("PART: loaded %ld particles, %ld frames at %ld/s, %ld bytes of sprite lists, block %ld bytes, in %ld frames", (long) CstPartCount,
          (long) CstPartFrames, (long) CstPartRate, (long) CstPartListBytes, (long) (4 * CstPartBlockLongs), (long) (VblankTicks - ticks));
  return TRUE;
}

/* particlesStart (): plays the loaded effect from frame 0; FALSE if nothing is loaded or a person has one of its sprites. */
BOOL CstParticlesStart() {
  if( CstPartStatus == 2) CstPartEnd( "restart");
  if( CstPartStatus != 1) return FALSE;
  UWORD blocked = 0;
  for(int c=0; c<CstPartChans; c++) {
    if( CstHwSpriteInUse( CstPartChan[c])) {
      KPrintF("PART: sprite %ld is a person's: not started", (long) CstPartChan[c]);
      return FALSE;
    }
    if( CstPartChan[c] >= 2) blocked |= 1 << (CstPartChan[c] - 2);
  }
  CstHwSpriteBlocked = blocked;
  if( CstShakeOn) {
    KPrintF("SHAKE: stopped by the particle effect");     /* (A13: the two use the hole's lines) */
    CstShakeHalt();
  }
  for(int i=0; i<CstPartCount; i++) {
    CstPartState[i].x = CstPartHeads[i].x + CSTORIGIN;    /* (A13) the plot works in the bitmap's x */
    CstPartState[i].y = CstPartHeads[i].y;
    CstPartState[i].base = CstPartWords + CstPartHeads[i].first;
    CstPartState[i].cur = CstPartState[i].base;   /* (word 0 moves nothing) */
    CstPartState[i].birth = CstPartHeads[i].birth;
    CstPartState[i].count = CstPartHeads[i].count;
  }
  for(int i=0; i<2; i++) {
    CstPartRects[i].buffer = NULL;
    CstPartRects[i].y0 = 32767;
    CstPartRects[i].y1 = -1;
    CstPartRects[i].frame = -1;
  }
  CstPartInsideCount = -1;                  /* the tail writes the block at the end of this frame */
  CstPartStarted = FALSE;
  CstPartFrame = CstPartLastFrame = 0;
  CstPartPasses = CstPartLate = CstPartWorstGap = CstPartWorstLines = CstPartAllLines = 0;
  CstPartStatus = 2;
  CstSplitsDirty = TRUE;
  KPrintF("PART: start");
  return TRUE;
}

void CstParticlesStop() {
  if( CstPartStatus == 2) CstPartEnd( "stop");
}

/* After the swap: the buffer to draw into loses last time's squares, and the frame of this pass is worked out (or the effect ends). */
void CstParticlesPass() {
  if( CstPartStatus != 2) return;
  CstPartClear( CstPartRectOf( CstDrawBuffer));
  if( !CstPartStarted) return;
  int frame = (int) (((VblankTicks - CstPartStart) * CstPartRate) / 50);
  if( frame >= CstPartFrames) {
    CstPartEnd( "time");
    return;
  }
  if( frame - CstPartLastFrame > 1) {
    CstPartLate++;
    if( (ULONG) (frame - CstPartLastFrame) > CstPartWorstGap) CstPartWorstGap = frame - CstPartLastFrame;
  }
  CstPartFrame = frame;
}

/* After the persons: the squares of this pass's frame are ORed into the plane, in front of everything. */
void CstParticlesDraw() {
  if( CstPartStatus != 2) return;
  if( !CstPartStarted) {
    CstPartStarted = TRUE;
    CstPartStart = VblankTicks;
    CstPartFrame = 0;
  }
  int frame = CstPartFrame;
  struct CstPartRect *r = CstPartRectOf( CstDrawBuffer);
  UBYTE *plane = (UBYTE *) CstDrawBuffer + CstPartPlane * CSTPLANE;
  WORD y0 = r->y0, y1 = r->y1;
  WaitBlit();                                /* the persons' blits and the clear are done */
  ULONG lineStart = ((*(volatile ULONG *) 0xdff004) >> 8) & 0x1ff;
  /* Everything is in chip RAM on an A1200 without fast RAM, the code and the stack included, and the five-plane display reads it too: the
     loop must fit the 68020's instruction cache (256 bytes) and keep its variables in registers. So a particle's state holds pointers,
     only the rows are tracked (the clear restores whole rows), and a square inside one word of the plane is ORed as a word. */
  const ULONG *masks = &CstPartMask[0][0];
  struct CstPartState *st = CstPartState, *stEnd = CstPartState + CstPartCount;
  for( ; st < stEnd; st++) {
    UWORD k = (UWORD) (frame - st->birth);           /* (a particle not born yet wraps round to a big number) */
    if( k >= st->count) continue;
    UWORD *want = st->base + k, *cur = st->cur;
    int x = st->x, y = st->y;
    if( __builtin_expect( cur < want, 1)) {     /* (once a pass for a live particle: kept in line, in the cache with the rest) */
      do {
        UWORD w = *++cur;
        x += ((WORD) w) >> 12;
        y += ((WORD) (w << 4)) >> 12;
      } while( cur < want);
      st->cur = cur;
      st->x = x;
      st->y = y;
    }
    int n = *want & 7;
    if( !n || (UWORD) x > CSTBITMAPWIDTH - 7 || (UWORD) y > 256 - 7) continue;     /* (A13: x is the bitmap's) */
    ULONG row;                                  /* (A13) y * 42: one MULU (6 bytes) keeps the loop in the cache, the shifts made it 266 */
    __asm__( "mulu.w #42,%0" : "=d" (row) : "0" (y));
    UBYTE *at = plane + row + ((x >> 3) & ~1);
    ULONG mask = masks[(n << 4) + (x & 15)];
    if( (x & 15) + n <= 16) {
      UWORD m16 = mask >> 16;
      do { *(UWORD *) at |= m16; at += CSTROW; } while( --n);
    } else {
      do { *(ULONG *) at |= mask; at += CSTROW; } while( --n);
    }
    if( y < y0) y0 = y;
    if( y + 6 > y1) y1 = y + 6;
  }
  r->x0 = 0; r->x1 = CSTROWWORDS - 1; r->y0 = y0; r->y1 = y1 > 255 ? 255 : y1;
  r->frame = frame;
  CstPartLastFrame = frame;
  CstPartPasses++;
  ULONG lineEnd = ((*(volatile ULONG *) 0xdff004) >> 8) & 0x1ff;
  ULONG lines = lineEnd >= lineStart ? lineEnd - lineStart : lineEnd + 313 - lineStart;
  if( lines > CstPartWorstLines) CstPartWorstLines = lines;
  CstPartAllLines += lines;
}

/* At the swap: the effect's sprites show the lists of the frame the buffer now on the screen was drawn with. */
void CstParticlesSwap() {
  if( CstPartStatus != 2) return;
  struct CstPartRect *r = CstPartRectOf( CstViewBuffer);
  for(int c=0; c<CstPartChans; c++)
    CstPartSetSprite( CstPartChan[c], r->frame >= 0 ? (APTR) ((UBYTE *) CstPartLists + CstPartOffsets[r->frame * CstPartChans + c]) : CstPartNull);
}

/* printConsole ("PLANE5"): the bits of plane 5 inside the hole that differ from the backdrop's, in both buffers (A11.4: 0 after the end;
   the persons there have no pixel in registers 16 to 31). */
void CstParticlesCount() {
  ULONG *buffers[2] = { CstDrawBuffer, CstViewBuffer };
  for(int b=0; b<2; b++) {
    ULONG bits = 0;
    UBYTE *plane = (UBYTE *) buffers[b] + 4 * CSTPLANE;
    UBYTE *back = (UBYTE *) CstBackDrop + 4 * CSTPLANE;
    for(int y=7; y<171 && buffers[b] && CstBackDrop; y++)
      for(int x=2; x<40; x++) {             /* (A13) the bitmap's bytes 2 to 39: the picture's x 8 to 311 */
        UBYTE v = plane[y * CSTROW + x] ^ back[y * CSTROW + x];
        while( v) { bits += v & 1; v >>= 1; }
      }
    KPrintF("PART: plane 5 of buffer %ld differs from the backdrop in %ld pixels of lines 7-170, x 8-311", (long) b, (long) bits);
  }
}

/* To make the picture of a z-buffer layer: the plane is cleared, then the rectangle of the layer (any x and width) is set to ones.
   The blitter writes a word of ones through the masks of the first and the last word of the rectangle. */
void CstCreateZBufferLayer (BYTE *zbufferdata, UWORD x, UWORD y, UWORD width, UWORD height)
{
  volatile struct Custom *custom = (struct Custom*)0xdff000;

  #ifdef EMULATOR
    debug_register_bitmap(zbufferdata, "extrazbufferlayer", 320, 250, 1, 0);
  #endif

  WaitBlit();
  custom->bltafwm = 0xffff;
  custom->bltalwm = 0xffff;
  custom->bltdmod = 0;
  custom->bltcon0 =  0x1f0;
  custom->bltcon1 = 0x0;
  custom->bltdpt = zbufferdata;
  custom->bltadat = 0;
  custom->bltsize = 256 * 64 + 20;

  struct CstArea area;
  /* a box's panel comes before its picture: in a cut pass the persons there must not be drawn behind it yet (CstMeetsHeld) */
  if( CstClipArea( &area, x, y, x + width, y + height, CSTORIGIN)) CstQueueBackdropChange( &area);
  if( !CstClipArea( &area, x, y, x + width, y + height, 0)) {      /* (a panel is in the picture's own 40-byte rows) */
    return;
  }
  WaitBlit();
  custom->bltafwm = area.firstmask;
  custom->bltalwm = area.lastmask;
  custom->bltdmod = winWidth / 8 - area.words * 2;          /* (the panel's 40-byte rows, not the screen's) */
  custom->bltcon0 =  0x1f0;
  custom->bltcon1 = 0x0;
  custom->bltdpt = zbufferdata + (area.y * (winWidth / 8)) + area.firstword * 2;
  custom->bltadat = 0xffff;
  custom->bltsize = (area.rows << 6) | area.words;
}

void CstDisplayCursor(UWORD x, UWORD y, UWORD height, UBYTE *spritedata)
{
  spritedata[0] = (UBYTE) (y & 0xff); //Low 8 Bits of y
  spritedata[1] = (UBYTE) (x >> 1); //High 8 Bits of x
  spritedata[2] = (UBYTE) (y+height & 0xff); //Sprite Stop Low 8 Bits

  UWORD lowbitx = x & 0x1;
  UWORD vstophighbit = ((y+height) & 0x100) >> 7;
  UWORD vstarthighbit = (y & 0x100) >> 6;

  spritedata[3] = lowbitx + vstophighbit + vstarthighbit; //Low Bit X, Sprite Stop High Bit

  ULONG ptr = (ULONG) spritedata;
  UWORD loptr = (UWORD) ptr & 0xffff;
  UWORD hiptr = ptr >> 16;

  CstClCursor[1] = hiptr;
  CstClCursor[3] = loptr;

}

void CstFreeBuffer( ) {
  CstShakeForgetBuffers();
  CstForgetSavedAreas();
  CstParticlesFree();
  CstPartFreeLater();
  if( CstDrawBuffer) CstFreeVec( (UBYTE *) CstDrawBuffer - CSTROW);     /* (A13) the buffers start a row of border earlier (CstReserveBackdrop); */
  if( CstViewBuffer) CstFreeVec( (UBYTE *) CstViewBuffer - CSTROW);     /* freeing the pointer itself left them to Exec as "corruption" */
  if( CstCopperList) CstFreeVec(CstCopperList);
  if( CstBackDrop) CstFreeVec(CstBackDrop);
  if( CstBackDropBackup) CstFreeVec(CstBackDropBackup);
  CstDrawBuffer = NULL;
  CstViewBuffer = NULL;
  CstForgetSignatures();
  CstCopperList = NULL;
  CstBackDrop = NULL;
  CstBackDropBackup = NULL;

}



void CstFreeze( ) {

  KPrintF("CstFreeze: Freezing Background Started");

  UWORD size = CstBackdropSize;

  //Writing to Framebuffer
  volatile struct Custom *custom = (struct Custom*)0xdff000;

  //Backup Existing Backdrop to save location
  CstBackDropBackup = CstAllocVec(size, MEMF_ANY);
  if( !CstBackDropBackup)
  {
    KPrintF("CstFreeze: Cannot allocate Memory for CstBackDropBackup");
  }

  if( !CstBackDrop)
  {
    KPrintF("CstFreeze: Error - CstBackDrop is empty - this should not happen\n");
  }

#ifdef EMULATOR
  debug_register_bitmap(CstBackDropBackup, "BackDropBackup", CSTBITMAPWIDTH, winHeight, 5, 0);
#endif

  ULONG *src = (ULONG *) CstBackDrop;
  ULONG *dst = (ULONG *) CstBackDropBackup;
  for(int i=0;i<size/4;i++)
  {
    *dst++ = *src++;
  }

  //Replace existing Backdrop with ViewBuffer
  src = (ULONG *) CstViewBuffer;
  dst = (ULONG *) CstBackDrop;

  for(int i=0;i<size/4;i++)
  {
    *dst++ = *src++;
  }

  struct CleanupQueue *next = CstCleanupQueueDrawBuffer;
  CstCleanupQueueDrawBuffer = CstAllocVec( sizeof(struct CleanupQueue), MEMF_ANY | MEMF_CLEAR);
  CstCleanupQueueDrawBuffer->next = next;
  CstCleanupQueueDrawBuffer->x = 0;
  CstCleanupQueueDrawBuffer->y = 0;
  CstCleanupQueueDrawBuffer->person = NULL;
  CstCleanupQueueDrawBuffer->widthinwords = CSTROWWORDS;
  CstCleanupQueueDrawBuffer->height = winHeight;
  CstCleanupQueueDrawBuffer->startxinbytes = 0;
  CstCleanupQueueDrawBuffer->starty = 0;

  next = CstCleanupQueueViewBuffer;
  CstCleanupQueueViewBuffer = CstAllocVec( sizeof(struct CleanupQueue), MEMF_ANY | MEMF_CLEAR);
  CstCleanupQueueViewBuffer->next = next;
  CstCleanupQueueViewBuffer->x = 0;
  CstCleanupQueueViewBuffer->y = 0;
  CstCleanupQueueViewBuffer->person = NULL;
  CstCleanupQueueViewBuffer->widthinwords = CSTROWWORDS;
  CstCleanupQueueViewBuffer->height = winHeight;
  CstCleanupQueueViewBuffer->startxinbytes = 0;
  CstCleanupQueueViewBuffer->starty = 0;

  //KPrintF("CstFreeze: Finished");

}

void CstInitVBlankHandler( ) {
  if ((CstVbint = AllocMem(sizeof(struct Interrupt),
                         MEMF_PUBLIC|MEMF_CLEAR))) {
    CstVbint->is_Node.ln_Type = NT_INTERRUPT;
    CstVbint->is_Node.ln_Pri = -60;
    CstVbint->is_Node.ln_Name = "VertB-Example";
    CstVbint->is_Data = NULL;
    CstVbint->is_Code = CstVBlankHandler;
  }

  AddIntServer( INTB_COPER, CstVbint);

}

void CstLoadBackdrop( BPTR fp, int x, int y, int loadpalette) {


	// (quiet) KPrintF("CstLoadBackDrop: Loading of Background started");

    UWORD width = get2bytes(fp);
    UWORD height = get2bytes(fp);

    UWORD widthbyteslayer = width/8;
    UWORD widthwordslayer = widthbyteslayer/2;
    UWORD sizeplane =  widthbyteslayer*height;
    UWORD size = sizeplane * 5; //Todo other number of bitplanes

  //Load Palette to Copper

    UWORD reg = 0x180;

    if(loadpalette)
    {
        if(CstPalette) {
            CstFreeVec(CstPalette);
            CstPalette = NULL;
        }

        CstPalette = CstAllocVec(32*2,MEMF_ANY); //ToDo other number of bitplanes
        CstLoadPalette = 1;
        UWORD *tmp = CstPalette;
        for(int i=0;i<32;i++) { //ToDo Support other number of bitplanes
            *tmp++ = get2bytes(fp);
        }
    }
    else
    {
        for(int i=0;i<32;i++)
        {
            get2bytes(fp); //Skip Palette Data in Stream
        }
    }


  //Load Picture From Disk
  UWORD *tmpbuffer = CstAllocVec(size + 2, MEMF_CHIP); //Todo other number of bitplanes; (A13) +2: the shifted blit reads a word past the last row
  if( !tmpbuffer)
  {
    KPrintF("CstLoadBackDrop: Cannot allocate Memory for tmpbuffer");
  }
  UWORD *tmpmask = CstAllocVec(sizeplane + 2, MEMF_CHIP);
  if( !tmpmask)
  {
    KPrintF("CstLoadBackDrop: Cannot allocate Memory for tmpmask");
  }

#ifdef EMULATOR
  debug_register_bitmap(tmpbuffer, "tmpbuffer.bpl", width, height, 5, 0);
  debug_register_bitmap(tmpbuffer, "tmpmask.bpl", width, height, 1, 0);
#endif

  UWORD count = readBytes( fp, tmpbuffer, size & ~1) / 2;
  if(!count) {
    KPrintF("Error while reading stream");
    return;
  }
  count = readBytes( fp, tmpmask, sizeplane & ~1) / 2;


  if(!count) {
    KPrintF("Error while reading stream");
    return;
  }

  //Writing to Framebuffer
  volatile struct Custom *custom = (struct Custom*)0xdff000;

  /* (A13) The layer goes to the bitmap's x + CSTORIGIN, which is not a word edge: the blitter shifts the mask (A) and the planes (B)
     right by (x + 8) mod 16 (8 for a layer on the picture's 16-pixel grid) and writes a word more than the layer has, for what the
     shift pushes out of its last word. For that word the sources read on into the next row (their modulos -2); the last word mask
     clears A's word there, so the screen (C) stays where it is, and the cleared word is what the next row's first word gets
     shifted in. */
  int bx = x + CSTORIGIN;
  int shift = bx & 15;
  UWORD blitwords = widthwordslayer + (shift ? 1 : 0);
  ULONG backdropcursor = (ULONG) CstBackDrop + CSTROW * y + (bx >> 4) * 2;

 	// (quiet) KPrintF("CstLoadBackDrop: Starting Blit");


  WaitBlit();

  custom->bltafwm = 0xffff;
  custom->bltalwm = shift ? 0 : 0xffff;
  custom->bltamod = shift ? -2 : 0;
  custom->bltbmod = shift ? -2 : 0;
  custom->bltcmod = CSTROW - blitwords * 2;
  custom->bltdmod = CSTROW - blitwords * 2;
  custom->bltcon0 = 0xfca | (shift << 12);
  custom->bltcon1 = shift << 12;

  ULONG tmpbuffercursor = (ULONG) tmpbuffer;
  for(int i=0;i<5;i++) //Todo other number of bitplanes
  {
    WaitBlit();
    custom->bltapt = (APTR) tmpmask;
    custom->bltbpt = (APTR) tmpbuffercursor;
    custom->bltcpt = (APTR)backdropcursor;
    custom->bltdpt = (APTR) backdropcursor;
    custom->bltsize = (height<<6)+blitwords;
    tmpbuffercursor += sizeplane;
    backdropcursor += CstBackdropSizePlane;
  }

  WaitBlit();

 	// (quiet) KPrintF("CstLoadBackDrop: Freeing Memory");


  CstFreeVec(tmpbuffer);
  CstFreeVec(tmpmask);

  tmpbuffer = NULL;
  tmpmask = NULL;

  struct CleanupQueue *next = CstCleanupQueueDrawBuffer;
  CstCleanupQueueDrawBuffer = CstAllocVec( sizeof(struct CleanupQueue), MEMF_ANY | MEMF_CLEAR);
  CstCleanupQueueDrawBuffer->next = next;
  CstCleanupQueueDrawBuffer->x = 0;
  CstCleanupQueueDrawBuffer->y = 0;
  CstCleanupQueueDrawBuffer->person = NULL;
  CstCleanupQueueDrawBuffer->widthinwords = CSTROWWORDS;
  CstCleanupQueueDrawBuffer->height = winHeight;
  CstCleanupQueueDrawBuffer->startxinbytes = 0;
  CstCleanupQueueDrawBuffer->starty = 0;

  next = CstCleanupQueueViewBuffer;
  CstCleanupQueueViewBuffer = CstAllocVec( sizeof(struct CleanupQueue), MEMF_ANY | MEMF_CLEAR);
  CstCleanupQueueViewBuffer->next = next;
  CstCleanupQueueViewBuffer->x = 0;
  CstCleanupQueueViewBuffer->y = 0;
  CstCleanupQueueViewBuffer->person = NULL;
  CstCleanupQueueViewBuffer->widthinwords = CSTROWWORDS;
  CstCleanupQueueViewBuffer->height = winHeight;
  CstCleanupQueueViewBuffer->startxinbytes = 0;
  CstCleanupQueueViewBuffer->starty = 0;

  // (quiet) KPrintF("CstLoadBackDrop: Finished");

}

ULONG test = 0;

void CstPasteChar( struct sprite *single, WORD x, WORD y)
{

  volatile struct Custom *custom = (struct Custom*)0xdff000;
  //custom->color[0] = 0x0f0;
  UWORD *destination = 0;
  destination = (UWORD *) CstBackDrop;

  if( !destination) {
    KPrintF("FATAL CstPasteChar: Destination Backdrop is empty\n");
    return;
  }

  UWORD extrawords; //When Input is shifted sometimes an extra word has to be written to cover the whole sprite
  UWORD cutwordssource; //If some words are completely outside of screen
  UWORD cutmaskpixel; //Single pixels outside of Screen need to be masked out to prevent corruption of background
  UWORD bltalwm; //Mask out all or part of last word as out of range of source.
  ULONG bltapt; //Start Position Source Mask
  ULONG bltbpt; //Start Position Source
  ULONG bltcpt; //Start Position Background
  ULONG bltdpt; //Start Position DrawBuffer
  ULONG bltcon0; //Channel configuration and shift mask
  ULONG bltcon1; //Shift Source
  ULONG ystartdst;
  ULONG ystartsrc;
  ULONG blitheight;
  ULONG blitwidth;

  bltcon0 = 0;

  /* A glyph that starts at or beyond the right edge is not on the screen. The test below (x - width > winWidth) let one that starts a few
     pixels beyond through: its blit began at word 20 of the row, which is word 0 of the next row, and wrote the glyph there (the pixels at the
     left edge of the line below the text were wrong), and no clean-up rectangle was queued for it (it is clipped to no words), so the
     screen buffers did not even see it. Found by the check build of A7.4 (a text at y 168 with a glyph at x 325). */
  if( x >= (int) winWidth) {
    return;
  }
  /* (A13) From here on in the bitmap's x (the picture's + CSTORIGIN) and its 21-word rows: a glyph is clipped at the bitmap's edges,
     which are 8 pixels outside the picture's (the columns between are not shown). */
  int bx = x + CSTORIGIN;

  blitwidth = single->width/16;
  if(blitwidth == 0) blitwidth = 1;

  if( y < 0) {
    if(y + single->height < 0) {
      KPrintF("CstScaleSprite: Sprite not on screen nothing to do");
      return;
    }
    ystartdst = 0;
    ystartsrc = y*-1;
    blitheight = single->height+y;
  } else if(y+single->height > (int) winHeight) {
    if(y  > (int) winHeight) {
      KPrintF("CstScaleSprite: Sprite not on screen nothing to do");
      return;
    }
    ystartdst = y;
    ystartsrc = 0;
    blitheight = winHeight-y;
  } else {
    ystartdst = y;
    ystartsrc = 0;
    blitheight = single->height;
  }


  int firstword; //First word of a row that the blit writes (-1: it starts one word left of the screen)

  if( bx < 0) { //Leftmost part outside screen
    if(bx + single->width < 0) {
      KPrintF("CstScaleSprite: Sprite not on screen nothing to do");
      return;

    }

    extrawords = 1;

    cutwordssource = (bx*-1)/16;
    cutmaskpixel = (bx*-1)%16;
    bltalwm = 0; //Last Word of this channel almost masked out
    bltapt = ((ULONG) single->data)+cutwordssource*2+ystartsrc*single->width/8;
    bltcpt = ((ULONG) destination) + ystartdst*CSTROW - 2;
    bltdpt = ((ULONG) destination) + ystartdst*CSTROW - 2;
    bltcon0 = ((16-cutmaskpixel) << 12);
    firstword = -1;
  } else if(bx + single->width > CSTBITMAPWIDTH) { //Rightmost part outside screen

    if(bx - single->width > CSTBITMAPWIDTH)
    {
      KPrintF("CstScaleSprite: Sprite not on screen nothing to do");
      return;
    }
    extrawords = 0; //Shifted out part of source outside screen. No need to blit this
    cutwordssource = (bx+single->width - CSTBITMAPWIDTH)/16;
    cutmaskpixel = 0;
    bltalwm = 0xffff; //Last word contains source data to be blit
    bltapt = (ULONG) single->data+ystartsrc*single->width/8;
    bltcpt = ((ULONG) destination) + ystartdst*CSTROW + (bx/16)*2;
    bltdpt = ((ULONG) destination) + ystartdst*CSTROW + (bx/16)*2;
    bltcon0 = ((single->width%16) << 12);
    firstword = bx/16;
  } else { //Whole Sprite on Screen

    extrawords = 1;
    cutwordssource = 0;
    cutmaskpixel = 0;
    bltalwm = 0; //Last Word of this channel almost masked out
    bltapt = (ULONG) single->data+ystartsrc*(single->width/16)*2;
    bltcpt = ((ULONG) destination) + ystartdst*CSTROW + (bx/16)*2;
    bltdpt = ((ULONG) destination) + ystartdst*CSTROW + (bx/16)*2;
    bltcon0 = ((bx%16) << 12);
    firstword = bx/16;
  }

  /* The paste changes the backdrop, so both screen buffers must get the new pixels, and the clean-up rectangle must hold every word
     the blit writes below. It used to be single->width/16 + extrawords words: a glyph is narrower than 16 pixels, so that was one
     word, while the blit (blitwidth, at least one word, plus the extra word the shift pushes pixels into) writes two. The pixels
     of a glyph that crossed into the second word never reached the buffers' own copy of the picture, except by the rectangle of
     another paste, so the last glyph of a line showed without them, and the two buffers showed different ones when a box was
     drawn over several frames (the box's fill is restored into one buffer a frame before the other): the last letter flickered. */
  struct CstArea area;
  area.firstword = firstword;
  area.words = (int) blitwidth - (int) cutwordssource + (int) extrawords;
  if( area.firstword < 0) { //the word left of the screen is not on it
    area.words += area.firstword;
    area.firstword = 0;
  }
  if( area.firstword + area.words > CSTROWWORDS) {
    area.words = CSTROWWORDS - area.firstword;
  }
  area.y = ystartdst;
  area.rows = blitheight;
  if( area.words > 0) {
    CstQueueBackdropChange( &area);
  }

  UWORD bltafwm = 0xffff >> cutmaskpixel;
  WORD bltamod = cutwordssource*2-(extrawords*2); //Jump to next line
  WORD bltcmod = CSTROW-blitwidth*2-extrawords*2+cutwordssource*2;
  WORD bltdmod = CSTROW-blitwidth*2-extrawords*2+cutwordssource*2;

  WaitBlit();

  custom->bltafwm = bltafwm;
  custom->bltalwm = bltalwm;
  custom->bltamod = bltamod;
  custom->bltcmod = bltcmod;
  custom->bltdmod = bltdmod;

  UWORD bltcptplus = CSTPLANE;
  UWORD tmp = textPaletteIndex;

  UWORD minterm;
  //Apply palette color to planeblit
  //Ugly double code in the name of performance
  UWORD tmp2 = tmp & 0x01;
  if(tmp2) {
    minterm = 0xbfa;
  } else {
    minterm = 0xb0a;
  }

  for(int i=0;i<5;i++) //ToDo other numbers of Bitplanes
  {

    custom->bltcon0 = bltcon0 + minterm;
    custom->bltapt = (APTR) bltapt;
    custom->bltcpt = (APTR) bltcpt;
    custom->bltdpt = (APTR) bltdpt;
    custom->bltsize = (blitheight << 6) + blitwidth-cutwordssource+extrawords;
    bltcpt += bltcptplus;
    bltdpt += bltcptplus;

    //Apply palette color to planeblit
    //Ugly double code in the name of performance
    tmp = tmp >> 1;
    tmp2 = tmp & 0x01;
    if(tmp2) {
      minterm = 0xbfa;
    } else {
      minterm = 0xb0a;
    }

    WaitBlit();
  }
  //custom->color[0] = 0x000;
}


static BOOL CstPeopleUnchanged();       /* A7.1, below */
static BOOL CstPeopleSkipped = FALSE;   /* this pass leaves the draw buffer as it is: no restore, and CstDrawPeople draws nothing */
static BOOL CstPeoplePartly();          /* A7.2, below */
static BOOL CstPeoplePartial = FALSE;   /* this pass restores and draws only what changed: CstDrawPeople blits the persons marked in CstJobRedraw */
#ifdef DIRTYCHECK
static BOOL CstCheckArmed = FALSE;      /* a buffer is checked once the restore has had something to do: before the first backdrop it holds whatever the memory held */
#endif

static BOOL CstPictureHeld = FALSE;     /* this pass draws nothing, and its buffer is not shown (CstMeetsHeld) */
static BOOL CstMeetsHeld( BOOL all);
static BOOL CstCoveredLater( struct CleanupQueue *e);

void CstRestoreScreen()
{
  volatile struct Custom *custom = (struct Custom*)0xdff000;
  //custom->color[0] = 0xf00;
  //struct CleanupQueue *cursor  = CstCleanupQueueDrawBuffer;
  CstPeopleSkipped = FALSE;
  CstPeoplePartial = FALSE;
  CstPictureHeld = FALSE;
  if( !CstDrawBuffer) {
    return;
  }
  if( CstLoadPalette && CstPalette)
  {
    CstLoadPaletteIntoCopper();
  }
  if( !CstCleanupQueueDrawBuffer) {
    CstPictureHeld = CstMeetsHeld( TRUE);
    return;
  }
#ifdef DIRTYCHECK
  CstCheckArmed = TRUE;
#endif

  /* A7.1: the draw buffer holds the backdrop and exactly the persons that this pass draws, so there is nothing to restore and nothing
     to draw: its queue holds only the rectangles of those persons, which stay for the pass after next. */
  if( CstPeopleUnchanged()) {
    CstPeopleSkipped = TRUE;
    return;
  }

  /* A7.2: only the rectangles that changed are put back, and only the persons in them are drawn again (CstPeoplePartly). */
  if( CstPeoplePartly()) {
    CstPeoplePartial = TRUE;
    return;
  }

  if( CstMeetsHeld( TRUE)) {
    CstPictureHeld = TRUE;
    return;
  }

  WaitBlit();

  custom->bltafwm = 0xffff;
  custom->bltalwm = 0xffff;
  custom->bltcon0 = 0x9f0;

  while(CstCleanupQueueDrawBuffer)
  {

    /*if( CstCleanupQueueDrawBuffer->person && CstCleanupQueueDrawBuffer->person->samePosCount < 3
      || CstCleanupQueueDrawBuffer->person == NULL)
    {*/
      custom->bltamod = CSTROW-CstCleanupQueueDrawBuffer->widthinwords*2;
      custom->bltdmod = CSTROW-CstCleanupQueueDrawBuffer->widthinwords*2;
      ULONG bltapt = ((ULONG) CstBackDrop) + CstCleanupQueueDrawBuffer->starty*CSTROW + CstCleanupQueueDrawBuffer->startxinbytes;
      ULONG bltdpt = ((ULONG) CstDrawBuffer) + CstCleanupQueueDrawBuffer->starty*CSTROW + CstCleanupQueueDrawBuffer->startxinbytes;
      for(int i = CstCoveredLater( CstCleanupQueueDrawBuffer) ? 5 : 0;i<5;i++) //ToDo other numbers of Bitplanes
      {
        custom->bltapt = (APTR) bltapt;
        custom->bltdpt = (APTR) bltdpt;
        custom->bltsize = (CstCleanupQueueDrawBuffer->height << 6) + CstCleanupQueueDrawBuffer->widthinwords;
        bltapt += CSTPLANE;
        bltdpt += CSTPLANE;
        WaitBlit();
      }
    //}
    struct CleanupQueue *todelete = CstCleanupQueueDrawBuffer;
    CstCleanupQueueDrawBuffer = CstCleanupQueueDrawBuffer->next;
    CstFreeVec(todelete);
    todelete = NULL;
  }
  //custom->color[0] = 0x000;
}

/* ---- Drawing a sprite ----------------------------------------------------------------------------------------------- */

/* The Makefile has no optimisation flag (-Ofast is commented out), so the engine is compiled without optimising, except for
   what asks for it. The drawing is what runs for every sprite on every frame: it is compiled with -Ofast, and its helpers are
   inlined into CstScaleSprite, so that splitting it into small functions costs nothing. */
#pragma GCC push_options
#pragma GCC optimize ("Ofast")
#define CSTINLINE static inline __attribute__((always_inline))

#define CSTSCREENWORDS CSTROWWORDS   /* (A13) the bitmap's words in a row: 21, the picture 8 pixels in */

/* Where a sprite lands on the screen, clipped: the part of it that has a pixel on the screen. A sprite is `words` words wide
   (a multiple of 16 pixels), and x, y, its top left corner on the screen, may lie off the screen on every side. */
struct CstPlacement
{
  WORD x, y;
  WORD words;
  WORD firstword, lastword;   /* the words of a row that have a pixel on the screen */
  WORD firstrow, endrow;      /* the rows that have one: first, and the one after the last */
};

CSTINLINE BOOL CstPlaceSprite( struct CstPlacement *place, struct sprite *single, WORD x, WORD y);
CSTINLINE UBYTE *CstSpriteMask( struct sprite *single, struct onScreenPerson *person, struct CstPlacement *place);
CSTINLINE void CstBlitSprite( struct sprite *single, UBYTE *mask, struct CstPlacement *place, UWORD *destination);
CSTINLINE void CstBlitSpriteCut( struct sprite *single, UBYTE *mask, struct CstPlacement *place, UWORD *destination, BOOL leftcut, BOOL rightcut);
CSTINLINE void CstQueueCleanup( struct onScreenPerson *person, struct CstPlacement *place, BOOL bothbuffers);
CSTINLINE void CstQueueCleanupRectangle( struct CleanupQueue **queue, struct onScreenPerson *person, struct CstPlacement *place, int firstscreenword, int lastscreenword);
CSTINLINE int CstCharacterDepth( struct onScreenPerson *person);
CSTINLINE BOOL CstBehindPanel( struct sprite *single, struct onScreenPerson *person, int depth, struct CstPlacement *place, struct zBufferData *panel);
CSTINLINE BOOL CstOnFrontPanel( struct sprite *single, struct CstPlacement *place);
CSTINLINE UBYTE *CstTakePanelOut( struct CstPlacement *place, struct zBufferData *panel, int firstrow, int endrow, UBYTE *own, UBYTE *mask);
CSTINLINE void CstCopyMask( UBYTE *from, UBYTE *to, LONG offset, LONG row, int words, int rows);
CSTINLINE void CstRecordPerson( struct sprite *single, struct onScreenPerson *person, struct CstPlacement *place);

/* To draw a sprite: place it on the screen, find the mask that its pixels are drawn through (its own, less what the z-buffer
   puts in front of it), blit its five planes through that mask, and queue the clean-up that puts the background back. */
void CstScaleSprite( struct sprite *single, struct onScreenPerson *person, WORD x, WORD y, UWORD destinationtype)
{
  struct CstPlacement place;
  if( !CstPlaceSprite( &place, single, x, y)) {
    return;
  }
  if( destinationtype == SCREEN) {
    CstRecordPerson( single, person, &place);     /* A7.1: CstDrawPeople draws it, after the restore, unless nothing changed */
    return;
  }
  UBYTE *mask = CstSpriteMask( single, person, &place);
  CstBlitSprite( single, mask, &place, (UWORD *) CstBackDrop);
  CstQueueCleanup( person, &place, TRUE);
}

/* To place a sprite: find the first and the last column and row of it that are on the screen, if there are any. */
CSTINLINE BOOL CstPlaceSprite( struct CstPlacement *place, struct sprite *single, WORD x, WORD y)
{
  int firstcolumn = x < 0 ? -x : 0;
  int lastcolumn = (int) winWidth - x - 1;
  if( lastcolumn > single->width - 1) lastcolumn = single->width - 1;
  int firstrow = y < 0 ? -y : 0;
  int endrow = (int) winHeight - y;
  if( endrow > single->height) endrow = single->height;
  if( lastcolumn < firstcolumn || endrow <= firstrow) {
    return FALSE;   /* nothing of it is on the screen */
  }

  place->x = x;
  place->y = y;
  place->words = single->width >> 4;
  place->firstword = firstcolumn >> 4;
  place->lastword = lastcolumn >> 4;
  place->firstrow = firstrow;
  place->endrow = endrow;
  return TRUE;
}

/* To blit a sprite: for each of the five bitplanes, copy the sprite's pixels to the screen where the mask is set and keep the
   screen where it isn't (D = A and B, or C and not A; A the mask, B the plane, C the screen). The blitter shifts both A and B
   right by x mod 16 and writes one word more than the sprite has, for what the shift pushes out of the last word. That word is
   left out when the sprite ends at the right edge of the screen (those pixels are off it), and the first word is written one
   word to the left of the screen when the sprite starts off the left edge (the mask keeps it from changing anything there). */
CSTINLINE void CstBlitSprite( struct sprite *single, UBYTE *mask, struct CstPlacement *place, UWORD *destination)
{
  CstBlitSpriteCut( single, mask, place, destination, FALSE, FALSE);
}

/* (A7.6) The same, cut at a word of the bitmap inside the sprite as at the screen's edges: `leftcut`, the first word written is left
   alone (only the bits that the shift carries out of it into the next word are drawn); `rightcut`, the extra word is not written
   (CstCutPlacement says which; both only with a shift). */
CSTINLINE void CstBlitSpriteCut( struct sprite *single, UBYTE *mask, struct CstPlacement *place, UWORD *destination, BOOL leftcut, BOOL rightcut)
{
  volatile struct Custom *custom = (struct Custom*)0xdff000;
  int bx = place->x + CSTORIGIN;                              /* (A13) the bitmap's x: the placement is the picture's */
  int shift = bx & 15;
  int firstscreenword = (bx >> 4) + place->firstword;         /* -1 when the first word starts off the bitmap's left edge */
  int words = place->lastword - place->firstword + 1;
  int written = words + (shift && !rightcut ? 1 : 0);
  if( firstscreenword + written > CSTSCREENWORDS) written = CSTSCREENWORDS - firstscreenword;

  UWORD firstwordmask = firstscreenword < 0 || leftcut ? 0xffff >> (16 - shift) : 0xffff;   /* the pixels left of the screen, or of the cut */
  UWORD lastwordmask = written > words ? 0 : 0xffff << shift;   /* the extra word has no pixels of its own; if it is left out, the bits
                                                                   the shift would push out of the last word are cleared, or they would
                                                                   come in at the start of the next row */
  LONG sourcerow = place->words * 2;
  LONG sourceoffset = place->firstrow * sourcerow + place->firstword * 2;
  LONG screenrow = CSTROW;
  LONG screenoffset = (place->y + place->firstrow) * screenrow + firstscreenword * 2;
  ULONG sourceplane = sourcerow * single->height;
  ULONG screenplane = CSTPLANE;
  UWORD size = ((place->endrow - place->firstrow) << 6) | written;

  ULONG bltapt = (ULONG) mask + sourceoffset;
  ULONG bltbpt = (ULONG) single->data + sourceoffset;
  ULONG bltcpt = (ULONG) destination + screenoffset;

  WaitBlit();
  custom->bltafwm = firstwordmask;
  custom->bltalwm = lastwordmask;
  custom->bltamod = sourcerow - written * 2;
  custom->bltbmod = sourcerow - written * 2;
  custom->bltcmod = screenrow - written * 2;
  custom->bltdmod = screenrow - written * 2;
  custom->bltcon0 = 0xfca + (shift << 12);
  custom->bltcon1 = shift << 12;
  for(int plane=0; plane<5; plane++) //ToDo other numbers of Bitplanes
  {
    custom->bltapt = (APTR) bltapt;
    custom->bltbpt = (APTR) bltbpt;
    custom->bltcpt = (APTR) bltcpt;
    custom->bltdpt = (APTR) bltcpt;
    custom->bltsize = size;
    bltbpt += sourceplane;
    bltcpt += screenplane;
    WaitBlit();
  }
}

/* To queue the clean-up of a sprite: remember the rectangle that it covers, so that the background is copied back over it before
   the next frame is drawn into this buffer. A paste into the backdrop changes both buffers, so it is queued for both. */
CSTINLINE void CstQueueCleanup( struct onScreenPerson *person, struct CstPlacement *place, BOOL bothbuffers)
{
  int bx = place->x + CSTORIGIN;          /* (A13) the bitmap's x */
  int firstscreenword = (bx >> 4) + place->firstword;
  int lastscreenword = firstscreenword + place->lastword - place->firstword + ((bx & 15) ? 1 : 0);
  if( firstscreenword < 0) firstscreenword = 0;
  if( lastscreenword > CSTSCREENWORDS - 1) lastscreenword = CSTSCREENWORDS - 1;

  CstQueueCleanupRectangle( &CstCleanupQueueDrawBuffer, person, place, firstscreenword, lastscreenword);
  if( bothbuffers) {
    CstQueueCleanupRectangle( &CstCleanupQueueViewBuffer, person, place, firstscreenword, lastscreenword);
  }
}

CSTINLINE void CstQueueCleanupRectangle( struct CleanupQueue **queue, struct onScreenPerson *person, struct CstPlacement *place, int firstscreenword, int lastscreenword)
{
  struct CleanupQueue *entry = CstAllocVec( sizeof(struct CleanupQueue), MEMF_ANY | MEMF_CLEAR);
  entry->next = *queue;
  entry->x = place->x;
  entry->y = place->y;
  entry->person = person;
  entry->widthinwords = lastscreenword - firstscreenword + 1;
  entry->height = place->endrow - place->firstrow;
  entry->startxinbytes = firstscreenword * 2;
  entry->starty = place->y + place->firstrow;
  *queue = entry;
}

/* ---- A7.1: the persons are drawn after the restore, and not at all when nothing has changed ------------------------------------ */

/* drawPeople (people.c) used to blit every shown person as it went. It now only works out which picture each person has and where, and
   records it (CstRecordPerson, from CstScaleSprite): CstDrawPeople blits the recorded persons after CstRestoreScreen, and does not, when
   the buffer it would draw into already holds exactly that. Each screen buffer keeps the signature it was drawn with: the picture of
   every person, in the order drawn, with its place, its depth and its flags, and the version of the z-buffer and the sprite banks. The
   buffer is out of date only if one of those differs or if its clean-up queue holds a rectangle of the backdrop, which every change of the
   backdrop queues for both buffers (CstQueueBackdropChange, CstBlankScreen, CstLoadBackdrop, ...: an entry that has no person). Any
   change redraws everything, in this pass and in the next (one for each buffer), as before. Hardware sprites, the mouse test and the
   animation ticks are not part of it: they run in every pass. */

#define CSTMAXJOBS 64           /* persons one pass can draw (the busiest room has about a dozen); the rest are not drawn */

struct CstJob
{
  struct sprite *single;
  struct onScreenPerson *person;
  struct CstPlacement place;
  WORD depth;                   /* the line the z-buffer judges the person by (CstCharacterDepth) */
  UWORD extra;                  /* the person's EXTRA_ flags: NOZB takes the z-buffer out of the mask */
};

struct CstSigEntry
{
  struct sprite *single;
  struct onScreenPerson *person;  /* (A7.2) whose picture it was: a person's rectangle in the clean-up queue is found by it */
  WORD x, y;
  WORD depth;
  UWORD extra;
};

struct CstSignature
{
  BOOL valid;                   /* the buffer has been drawn with this (not after the buffers were made or freed) */
  UWORD count;
  ULONG picture;                /* CstPictureVersion */
  struct CstSigEntry entry[CSTMAXJOBS];
};

static struct CstJob CstJobs[CSTMAXJOBS];
static UWORD CstJobCount = 0;
static BOOL CstJobsLost = FALSE;
static struct CstSignature CstSigs[2];
static struct CstSignature *CstSigDraw = &CstSigs[0];   /* the signature of the draw buffer; swapped with the buffers (CstSwapBuffer) */
static struct CstSignature *CstSigView = &CstSigs[1];
static ULONG CstPictureVersion = 0;

/* A z-buffer panel was made, freed or replaced, or a sprite bank went (a new one may sit at the address of the old one): the pictures
   that persons were drawn with may be other ones now. */
void CstPictureChanged()
{
  CstPictureVersion++;
}

/* The buffers are made or freed: nothing is known about what they hold. */
static void CstForgetSignatures()
{
  CstSigs[0].valid = FALSE;
  CstSigs[1].valid = FALSE;
}

/* The pass starts (drawPeople): no person is recorded yet. */
void CstPeopleBegin()
{
  CstJobCount = 0;
  CstJobsLost = FALSE;
}

CSTINLINE void CstRecordPerson( struct sprite *single, struct onScreenPerson *person, struct CstPlacement *place)
{
  if( CstJobCount >= CSTMAXJOBS) {
    CstJobsLost = TRUE;
    return;
  }
  struct CstJob *job = &CstJobs[CstJobCount++];
  job->single = single;
  job->person = person;
  job->place = *place;
  job->depth = person ? (WORD) CstCharacterDepth( person) : 0;
  job->extra = person ? (UWORD) person->extra : 0;
}

/* Does the draw buffer hold exactly what the persons of this pass would make of the backdrop? */
static BOOL CstPeopleUnchanged()
{
  struct CstSignature *sig = CstSigDraw;
#ifdef NOSKIP
  return FALSE;                  /* (the check build with the skip switched off: what differs then was wrong before A7.1) */
#endif
  if( !sig->valid || CstJobsLost || sig->count != CstJobCount || sig->picture != CstPictureVersion) {
    return FALSE;
  }
  for(struct CleanupQueue *entry = CstCleanupQueueDrawBuffer; entry; entry = entry->next) {
    if( !entry->person) return FALSE;      /* a change of the backdrop that the buffer has not had yet */
  }
  for(int i=0; i<CstJobCount; i++) {
    struct CstJob *job = &CstJobs[i];
    struct CstSigEntry *was = &sig->entry[i];
    if( was->single != job->single || was->x != job->place.x || was->y != job->place.y || was->depth != job->depth || was->extra != job->extra) {
      return FALSE;
    }
  }
  return TRUE;
}

/* ---- A7.2: only what changed is restored and drawn again ---------------------------------------------------------------------- */

/* A7.1 draws everything again when anything has changed: in the Cave the water's picture changes every few frames, and each change
   redrew Pen, Tani, the Golen and Witt in both buffers, more than a frame's work (the capture scene at 25 to 38 passes a second). Here a
   person is drawn again only if it changed, or if something that is put back or drawn again meets its rectangle (plan 12.2, the
   changed-area rule):
   1. A person is unchanged if the draw buffer's signature has it (the same person) with the same picture, place, depth and flags, and the
      unchanged persons come in the same order as there. Anything else (a person without a record, two pictures of one person, the
      z-buffer or a bank changed, too many persons, no valid signature) draws everything, as A7.1 does.
   2. The changed area is every rectangle of the draw buffer's clean-up queue except those of the unchanged persons (the backdrop's
      changes, the old places of the changed persons and of those that are gone) and the new rectangle of every changed person.
   3. An unchanged person whose rectangle meets the changed area is drawn again too, and its rectangle joins the area; again until no
      more join. A person drawn later that overlaps one drawn again is drawn again after it, and one drawn earlier is put back under it.
   4. The rectangles of the changed area that are in the queue are put back from the backdrop and leave it; the unchanged persons' stay
      for the next time. CstDrawPeople blits the marked persons in the recorded order and queues their new rectangles.
   5. (A7.6, 2026-12-07) If the changed area is at most CSTMAXDAMAGE rectangles once those that meet are merged, step 3 is not taken: a changed
      person is drawn whole, and an unchanged one only inside each of the rectangles it meets (cut at their words and rows), in the recorded
      order, and its rectangle stays in the queue. Everything that changed is inside the rectangles, and inside each of them every person that
      touches it is drawn again in order, so the result is the full redraw's (the lit fire next to Tani: two words by twelve rows of her
      instead of all of her, wiki/queries/cave-frame-rate.md).
   Rectangles are compared in whole words of 16 pixels (what the restore copies) and rows. The check build (-DDIRTYCHECK) compares the
   buffer with a full redraw after every pass, as for A7.1. */

static UBYTE CstJobRedraw[CSTMAXJOBS];  /* the person of this job is drawn again in this pass */

struct CstRect
{
  WORD x0, x1;                  /* the first and the last word of the bitmap's row */
  WORD y0, y1;                  /* the first row, and the row after the last */
};

/* The rectangle that CstQueueCleanup queues for a person drawn at this place. */
CSTINLINE void CstJobRect( struct CstPlacement *place, struct CstRect *r)
{
  int bx = place->x + CSTORIGIN;
  int first = (bx >> 4) + place->firstword;
  int last = first + place->lastword - place->firstword + ((bx & 15) ? 1 : 0);
  if( first < 0) first = 0;
  if( last > CSTSCREENWORDS - 1) last = CSTSCREENWORDS - 1;
  r->x0 = first;
  r->x1 = last;
  r->y0 = place->y + place->firstrow;
  r->y1 = place->y + place->endrow;
}

CSTINLINE BOOL CstRectsMeet( struct CstRect *a, struct CstRect *b)
{
  return a->x0 <= b->x1 && b->x0 <= a->x1 && a->y0 < b->y1 && b->y0 < a->y1;
}

CSTINLINE BOOL CstEntryMeets( struct CleanupQueue *e, struct CstRect *r)
{
  WORD x0 = e->startxinbytes >> 1;
  WORD y0 = e->starty;
  return x0 <= r->x1 && r->x0 <= x0 + (WORD) e->widthinwords - 1 && y0 < r->y1 && r->y0 < y0 + (WORD) e->height;
}

/* (A7.6) The changed area as a few rectangles: an unchanged person is drawn again only inside them (CstDrawPeople), and its own rectangle
   stays in the queue. CstDamageCount 0: A7.2's way, the persons that meet the area drawn whole. */
#define CSTMAXDAMAGE 16
static struct CstRect CstDamage[CSTMAXDAMAGE];
static int CstDamageCount = 0;

/* The part of a person's placement inside a rectangle of the bitmap (words and rows), FALSE if there is none. With a shift a word of the
   bitmap gets the bits of two words of the sprite: a cut on the left starts the blit a word early, at the sprite word whose low bits go
   into the first word of the rectangle, and draws only those bits (leftcut); a cut on the right leaves the extra word out (rightcut). */
CSTINLINE BOOL CstCutPlacement( struct CstPlacement *place, struct CstRect *r, struct CstPlacement *cut, BOOL *leftcut, BOOL *rightcut)
{
  struct CstRect own;
  CstJobRect( place, &own);
  int x0 = own.x0 > r->x0 ? own.x0 : r->x0;
  int x1 = own.x1 < r->x1 ? own.x1 : r->x1;
  int y0 = own.y0 > r->y0 ? own.y0 : r->y0;
  int y1 = own.y1 < r->y1 ? own.y1 : r->y1;
  if( x0 > x1 || y0 >= y1) return FALSE;
  int bx = place->x + CSTORIGIN;
  int base = bx >> 4;
  int shift = bx & 15;
  *cut = *place;
  cut->firstrow = y0 - place->y;
  cut->endrow = y1 - place->y;
  *leftcut = FALSE;
  *rightcut = FALSE;
  if( x0 > base + place->firstword) {                               /* the rectangle starts right of the sprite's first word */
    cut->firstword = x0 - base - (shift ? 1 : 0);
    *leftcut = shift != 0;
  }
  if( x1 < base + place->lastword + (shift ? 1 : 0)) {              /* it ends left of the sprite's last word (or its extra word) */
    cut->lastword = x1 - base;
    *rightcut = shift != 0;
  }
  return TRUE;
}

/* Is this clean-up entry the rectangle of a person that stays as it is? */
CSTINLINE BOOL CstEntryStays( struct CleanupQueue *e)
{
  if( !e->person) return FALSE;
  for(int i=0; i<CstJobCount; i++) {
    if( CstJobs[i].person == e->person) return !CstJobRedraw[i];
  }
  return FALSE;                 /* the person is gone */
}

/* A cut pass (CstHoldChanges): does anything that would be put back from the backdrop or drawn meet what the pass has changed so far? The
   backdrop is half-made there. Then the draw buffer is left as it is and not shown: the last whole picture stays until the pass is over
   or nothing is in the way. (all: everything is drawn; else only what CstPeoplePartly chose.) */
static struct CleanupQueue *CstHeldChanges = NULL;

static BOOL CstMeetsHeld( BOOL all)
{
  for(struct CleanupQueue *h = CstHeldChanges; h; h = h->next) {
    struct CstRect held, own;
    held.x0 = h->startxinbytes >> 1;
    held.x1 = held.x0 + (WORD) h->widthinwords - 1;
    held.y0 = h->starty;
    held.y1 = h->starty + (WORD) h->height;
    for(struct CleanupQueue *e = CstCleanupQueueDrawBuffer; e; e = e->next) {
      if( CstEntryMeets( e, &held) && (all || !CstEntryStays( e))) return TRUE;
    }
    for(int i=0; i<CstJobCount; i++) {
      if( !all && !CstJobRedraw[i]) continue;
      CstJobRect( &CstJobs[i].place, &own);
      if( CstRectsMeet( &own, &held)) return TRUE;
    }
  }
  return FALSE;
}

/* A room build queues the whole screen again and again, and all the copies come from the same backdrop: one that a later entry covers is
   not needed. */
static BOOL CstCoveredLater( struct CleanupQueue *e)
{
  for(struct CleanupQueue *l = e->next; l; l = l->next) {
    if( !l->person && l->startxinbytes <= e->startxinbytes && l->startxinbytes + l->widthinwords*2 >= e->startxinbytes + e->widthinwords*2
      && l->starty <= e->starty && l->starty + l->height >= e->starty + e->height) return TRUE;
  }
  return FALSE;
}

/* Decide what this pass draws again and put the backdrop back under it; FALSE: draw everything (CstRestoreScreen goes on as before). */
static BOOL CstPeoplePartly()
{
  struct CstSignature *sig = CstSigDraw;
  struct CstRect rect[CSTMAXJOBS];
#ifdef NOSKIP
  return FALSE;
#endif
  if( !sig->valid || CstJobsLost || sig->picture != CstPictureVersion) {
    return FALSE;
  }
  int last = -1;                /* the signature's place of the last unchanged person */
  for(int i=0; i<CstJobCount; i++) {
    struct CstJob *job = &CstJobs[i];
    if( !job->person) return FALSE;
    for(int j=0; j<i; j++) {
      if( CstJobs[j].person == job->person) return FALSE;
    }
    CstJobRedraw[i] = 1;
    for(int k=0; k<sig->count; k++) {
      struct CstSigEntry *was = &sig->entry[k];
      if( was->person != job->person) continue;
      if( was->single == job->single && was->x == job->place.x && was->y == job->place.y && was->depth == job->depth && was->extra == job->extra) {
        if( k < last) return FALSE;      /* the unchanged persons are drawn in another order */
        last = k;
        CstJobRedraw[i] = 0;
      }
      break;
    }
    CstJobRect( &job->place, &rect[i]);
  }

  /* A7.6: the changed area as rectangles (the queue's rectangles that go, the changed persons' new ones), those that meet merged into one;
     if they are few, the unchanged persons stay in the queue and are drawn again only inside them. */
  CstDamageCount = 0;
  int n = 0;
  for(struct CleanupQueue *e = CstCleanupQueueDrawBuffer; e && n <= CSTMAXDAMAGE; e = e->next) {
    if( CstEntryStays( e)) continue;
    if( n < CSTMAXDAMAGE) {
      CstDamage[n].x0 = e->startxinbytes >> 1;
      CstDamage[n].x1 = CstDamage[n].x0 + (WORD) e->widthinwords - 1;
      CstDamage[n].y0 = e->starty;
      CstDamage[n].y1 = e->starty + (WORD) e->height;
    }
    n++;
  }
  for(int i=0; i<CstJobCount && n <= CSTMAXDAMAGE; i++) {
    if( !CstJobRedraw[i]) continue;
    if( n < CSTMAXDAMAGE) CstDamage[n] = rect[i];
    n++;
  }
  if( n <= CSTMAXDAMAGE) {
    BOOL merged = TRUE;
    while( merged) {
      merged = FALSE;
      for(int a=0; a<n && !merged; a++) {
        for(int b=a+1; b<n; b++) {
          if( !CstRectsMeet( &CstDamage[a], &CstDamage[b])) continue;
          if( CstDamage[b].x0 < CstDamage[a].x0) CstDamage[a].x0 = CstDamage[b].x0;
          if( CstDamage[b].x1 > CstDamage[a].x1) CstDamage[a].x1 = CstDamage[b].x1;
          if( CstDamage[b].y0 < CstDamage[a].y0) CstDamage[a].y0 = CstDamage[b].y0;
          if( CstDamage[b].y1 > CstDamage[a].y1) CstDamage[a].y1 = CstDamage[b].y1;
          CstDamage[b] = CstDamage[--n];
          merged = TRUE;
          break;
        }
      }
    }
    CstDamageCount = n;
  }

  /* The persons that meet the changed area (A7.2's way, when the area is too many rectangles): first the queue's rectangles that go (a text box queues one a letter: each entry is looked
     at once), then the persons drawn again, until none joins. A person that joins here has its own entry go too; that entry is its
     rectangle, which the second step tests. */
  for(struct CleanupQueue *e = CstCleanupQueueDrawBuffer; e && !CstDamageCount; e = e->next) {
    if( CstEntryStays( e)) continue;
    for(int i=0; i<CstJobCount; i++) {
      if( !CstJobRedraw[i] && CstEntryMeets( e, &rect[i])) CstJobRedraw[i] = 2;
    }
  }
  BOOL joined = !CstDamageCount;
  while( joined) {
    joined = FALSE;
    for(int i=0; i<CstJobCount; i++) {
      if( CstJobRedraw[i]) continue;
      for(int j=0; j<CstJobCount; j++) {
        if( CstJobRedraw[j] && CstRectsMeet( &rect[i], &rect[j])) {
          CstJobRedraw[i] = 2;
          joined = TRUE;
          break;
        }
      }
    }
  }

  if( CstMeetsHeld( FALSE)) {
    CstPictureHeld = TRUE;
    return TRUE;
  }

  /* Put back the rectangles that go, and let them go. */
  volatile struct Custom *custom = (struct Custom*)0xdff000;
  WaitBlit();
  custom->bltafwm = 0xffff;
  custom->bltalwm = 0xffff;
  custom->bltcon0 = 0x9f0;
  custom->bltcon1 = 0;
  struct CleanupQueue **link = &CstCleanupQueueDrawBuffer;
  while( *link) {
    struct CleanupQueue *e = *link;
    if( CstEntryStays( e)) {
      link = &e->next;
      continue;
    }
    custom->bltamod = CSTROW - e->widthinwords * 2;
    custom->bltdmod = CSTROW - e->widthinwords * 2;
    ULONG bltapt = ((ULONG) CstBackDrop) + e->starty * CSTROW + e->startxinbytes;
    ULONG bltdpt = ((ULONG) CstDrawBuffer) + e->starty * CSTROW + e->startxinbytes;
    for(int plane = CstCoveredLater( e) ? 5 : 0; plane<5; plane++) {
      custom->bltapt = (APTR) bltapt;
      custom->bltdpt = (APTR) bltdpt;
      custom->bltsize = (e->height << 6) + e->widthinwords;
      bltapt += CSTPLANE;
      bltdpt += CSTPLANE;
      WaitBlit();
    }
    *link = e->next;
    CstFreeVec( e);
  }
  return TRUE;
}

#ifdef DIRTYCHECK
/* The check build (A7.4): after every pass, what the draw buffer holds is compared with what a full restore and draw gives, the backdrop
   with every person of this pass blitted over it, made in a spare buffer. A difference means that something changed a picture without
   changing the signature or queueing a rectangle. Chip RAM: one more screen buffer; time: the whole screen compared in every pass. */
static UBYTE *CstCheckBase = NULL;
static ULONG CstCheckPasses = 0, CstCheckWrong = 0, CstCheckSkipped = 0;     /* (the passes that left the buffer alone, all told: CstPassesSkipped is reset every 100 passes) */

static void CstDirtyCheck()
{
  if( !CstCheckArmed) return;
  if( !CstCheckBase) {
    CstCheckBase = CstAllocVec( CstBackdropSize + 2 * CSTROW, MEMF_CHIP);
    if( !CstCheckBase) {
      KPrintF("DCHK: no memory for the spare buffer");
      return;
    }
  }
  UWORD *fresh = (UWORD *) (CstCheckBase + CSTROW);       /* (a row of border on both sides, as the screen buffers have) */
  ULONG *to = (ULONG *) fresh;
  ULONG *from = (ULONG *) CstBackDrop;
  for(int i=0; i<CstBackdropSize / 4; i++) *to++ = *from++;
  for(int i=0; i<CstJobCount; i++) {
    struct CstJob *job = &CstJobs[i];
    UBYTE *mask = CstSpriteMask( job->single, job->person, &job->place);
    CstBlitSprite( job->single, mask, &job->place, fresh);
  }
  volatile struct Custom *custom = (struct Custom*)0xdff000;
  WaitBlit();

  ULONG *drawn = (ULONG *) CstDrawBuffer;
  ULONG *good = (ULONG *) fresh;
  ULONG wrong = 0;
  int firstplane = -1, minrow = 9999, maxrow = -1, minword = 9999, maxword = -1;
  ULONG firstdrawn = 0, firstgood = 0, firstback = 0;
  for(int i=0; i<CstBackdropSize / 4; i++) {
    if( drawn[i] != good[i]) {
      ULONG at = (ULONG) i * 4;
      int plane = at / CstBackdropSizePlane;
      int inplane = at % CstBackdropSizePlane;
      int row = inplane / CSTROW;
      int word = (inplane % CSTROW) / 2;
      if( firstplane < 0) {
        firstplane = plane;
        firstdrawn = drawn[i];
        firstgood = good[i];
        firstback = ((ULONG *) CstBackDrop)[i];
      }
      if( row < minrow) minrow = row;
      if( row > maxrow) maxrow = row;
      if( word < minword) minword = word;
      if( word + 1 > maxword) maxword = word + 1;
      wrong++;
    }
  }
  CstCheckPasses++;
  if( CstPeopleSkipped) CstCheckSkipped++;
  if( wrong) {
    CstCheckWrong++;
    if( CstCheckWrong <= 40 || CstCheckWrong % 50 == 0) {
      KPrintF("DCHK: pass %ld, %ld longs differ: rows %ld to %ld, words %ld to %ld, first in plane %ld; %ld persons, skipped %ld",
              (long) CstCheckPasses, (long) wrong, (long) minrow, (long) maxrow, (long) minword, (long) maxword, (long) firstplane,
              (long) CstJobCount, (long) CstPeopleSkipped);
      KPrintF("DCHK: the first long is %08lx in the buffer, %08lx in a fresh draw, %08lx in the backdrop", (long) firstdrawn, (long) firstgood, (long) firstback);
      if( CstCheckWrong <= 3) {
        for(int i=0; i<CstJobCount; i++) {
          struct CstJob *job = &CstJobs[i];
          KPrintF("DCHK: person %ld at x %ld, y %ld, %ld x %ld px, words %ld to %ld, rows %ld to %ld, depth %ld, extra %ld", (long) i, (long) job->place.x, (long) job->place.y,
                  (long) job->single->width, (long) job->single->height, (long) job->place.firstword, (long) job->place.lastword, (long) job->place.firstrow, (long) job->place.endrow,
                  (long) job->depth, (long) job->extra);
        }
        for(struct CleanupQueue *entry = CstCleanupQueueDrawBuffer; entry; entry = entry->next) {
          KPrintF("DCHK: queue x %ld y %ld, %ld words, %ld rows, from byte %ld row %ld, person %ld", (long) entry->x, (long) entry->y, (long) entry->widthinwords, (long) entry->height,
                  (long) entry->startxinbytes, (long) entry->starty, (long) (entry->person != NULL));
        }
      }
    }
  }
  if( CstCheckPasses % 500 == 0) {
    KPrintF("DCHK: %ld passes checked, %ld wrong, %ld of them left the buffer alone",
            (long) CstCheckPasses, (long) CstCheckWrong, (long) CstCheckSkipped);
  }
}
#endif

/* A script pass that was cut (sludger.c) has perhaps drawn half a text box, or pasted a person that is gone now. What it changed waits until
   the pass is over: the draw buffer's rectangles that belong to no person of this display are taken out of its queue before the restore,
   and go back into it after the drawing. The changes of the pass before, which this buffer has not had yet, are due and don't wait. */
static BOOL CstEntryShown( struct CleanupQueue *e)
{
  for(int i=0; e->person && i<CstJobCount; i++) {
    if( CstJobs[i].person == e->person) return TRUE;
  }
  return FALSE;
}

/* A new script pass starts: the changes that the other buffer still waits for are whole. (So are those of this buffer, when no picture was
   drawn since the script pass before: CstFrameStep.) */
void CstChangesDue()
{
  for(struct CleanupQueue *e = CstCleanupQueueViewBuffer; e; e = e->next) e->due = !CstEntryShown( e);
  if( CstFrameStep == 1) return;
  for(struct CleanupQueue *e = CstCleanupQueueDrawBuffer; e; e = e->next) e->due = !CstEntryShown( e);
}

void CstHoldChanges()
{
  struct CleanupQueue **link = &CstCleanupQueueDrawBuffer, **held = &CstHeldChanges;
  while( *link) {
    struct CleanupQueue *e = *link;
    if( e->due || CstEntryShown( e)) {
      link = &e->next;
    } else {
      *link = e->next;
      e->next = NULL;
      *held = e;
      held = &e->next;
    }
  }
}

void CstReleaseChanges()
{
  struct CleanupQueue **link = &CstHeldChanges;
  while( *link) link = &(*link)->next;
  *link = CstCleanupQueueDrawBuffer;
  CstCleanupQueueDrawBuffer = CstHeldChanges;
  CstHeldChanges = NULL;
}

/* The persons of this pass are blitted over the restored draw buffer, in the order recorded (back to front), each with the clean-up
   rectangle that the restore of the pass after next will need; or, when CstRestoreScreen found the buffer unchanged, nothing is. */
void CstDrawPeople()
{
  if( !CstDrawBuffer || CstPictureHeld) {
    return;
  }
  CstPersonsRecorded += CstJobCount;
  if( CstPeopleSkipped) {
    CstPassesSkipped++;
  } else {
    struct CstSignature *sig = CstSigDraw;
    if( CstPeoplePartial) CstPassesPartly++;
    for(int i=0; i<CstJobCount; i++) {
      struct CstJob *job = &CstJobs[i];
      /* (A7.2) a person that did not change, and that nothing changed under or over, stays as drawn; (A7.6) an unchanged person is drawn
         again inside the rectangles of the changed area that it meets, in the order drawn, and keeps its rectangle in the queue */
      BOOL whole = !CstPeoplePartial || CstJobRedraw[i];
      int pieces = whole ? 1 : CstDamageCount;
      for(int d=0; d<pieces; d++) {
        struct CstPlacement cut = job->place;
        BOOL leftcut = FALSE, rightcut = FALSE;
        if( !whole && !CstCutPlacement( &job->place, &CstDamage[d], &cut, &leftcut, &rightcut)) continue;
        UBYTE *mask = CstSpriteMask( job->single, job->person, &cut);
        CstBlitSpriteCut( job->single, mask, &cut, (UWORD *) CstDrawBuffer, leftcut, rightcut);
        if( whole) {
          CstQueueCleanup( job->person, &job->place, FALSE);
          CstPersonsBlitted++;
        } else {
          CstPersonsCut++;
        }
      }
      sig->entry[i].single = job->single;
      sig->entry[i].person = job->person;
      sig->entry[i].x = job->place.x;
      sig->entry[i].y = job->place.y;
      sig->entry[i].depth = job->depth;
      sig->entry[i].extra = job->extra;
    }
    sig->count = CstJobCount;
    sig->picture = CstPictureVersion;
    sig->valid = !CstJobsLost;
    if( CstJobCount) CstPassesDrawn++;
  }
#ifdef DIRTYCHECK
  CstDirtyCheck();
#endif
}

/* ---- The mask of a sprite, and the z-buffer -------------------------------------------------------------------------- */

/* The z-buffer is a list of panels, each a one-bit picture of what is in front of a character that stands behind it: the panel
   hides a sprite wherever its bit is set. A panel has a cut-off line: a character is in front of it if its y is greater than the
   cut-off, behind it if it isn't. */

/* To find the mask of a sprite: take its own, and for every panel that the sprite is behind and that overlaps it, take the panel's
   pixels out of it. A character with NOZBUFFER ignores the panels. The mask is the sprite's own if no panel touches it, and
   CstZBufferResult if one does. */
CSTINLINE UBYTE *CstSpriteMask( struct sprite *single, struct onScreenPerson *person, struct CstPlacement *place)
{
  UBYTE *own = (UBYTE *) single->data + (single->width >> 3) * single->height * 5;
  if( person && (person->extra & EXTRA_NOZB)) {
    return own;
  }

  if( !zBuffer) {
    return own;
  }
  if( !person && CstOnFrontPanel( single, place)) {
    return own;
  }
  int depth = person ? CstCharacterDepth( person) : 0;
  UBYTE *mask = own;
  for(struct zBufferData *panel = zBuffer; panel; panel = panel->nextPanel) {
    if( !CstBehindPanel( single, person, depth, place, panel)) continue;
    int firstrow = place->firstrow;
    int endrow = place->endrow;
    if( firstrow < panel->topy - place->y) firstrow = panel->topy - place->y;
    if( endrow > panel->topy + panel->height - place->y) endrow = panel->topy + panel->height - place->y;
    if( endrow <= firstrow) continue;
    mask = CstTakePanelOut( place, panel, firstrow, endrow, own, mask);
  }
  return mask;
}

/* The line that a character's depth is judged by: its y, rounded up (it is in front of a panel if y is greater than the cut-off). */
CSTINLINE int CstCharacterDepth( struct onScreenPerson *person)
{
  int depth = (int) person->y;
  if( person->y > depth) depth++;
  return depth;
}

/* A character is behind a panel unless its y is greater than the cut-off. A sprite pasted into the backdrop has no character;
   it is behind a panel if its bottom edge is above the cut-off, except for a front panel (cut-off CSTFRONTPANEL or more: the frame,
   the toolbar and the text boxes of the game): pictures pasted into the backdrop are the game's own interface, drawn on that
   panel's ground (the toolbar's buttons, a box's corners), and the panel must not hide them. Only panels as wide as the screen are
   supported. */
#define CSTFRONTPANEL 1000
CSTINLINE BOOL CstBehindPanel( struct sprite *single, struct onScreenPerson *person, int depth, struct CstPlacement *place, struct zBufferData *panel)
{
  if( panel->width != (int) winWidth || panel->topx != 0) return FALSE;
  if( person) return depth <= panel->yz;
  if( panel->yz >= CSTFRONTPANEL) return FALSE;
  return place->y + single->height < panel->yz;
}

/* A picture pasted into the backdrop is part of the game's interface (the corners of a narration box, the toolbar's buttons) when its
   centre is on a front panel: no panel of the room may hide it either. The corners of a narration box in the middle of Fork were missing
   wherever the oak and the rocks have a panel (3 of 4). A prop that the room pastes has its centre on the room's picture and is hidden by
   the room's panels as before (only a prop pasted while a box covers its centre, River's water under a long box, would ignore them). */
CSTINLINE BOOL CstOnFrontPanel( struct sprite *single, struct CstPlacement *place)
{
  int cx = place->x + (single->width >> 1);
  int cy = place->y + (single->height >> 1);
  if( cx < 0 || cx >= (int) winWidth) return FALSE;
  for(struct zBufferData *panel = zBuffer; panel; panel = panel->nextPanel) {
    if( panel->yz < CSTFRONTPANEL || panel->width != (int) winWidth || panel->topx != 0) continue;
    if( cy < panel->topy || cy >= panel->topy + panel->height) continue;
    if( panel->bitplane[(cy - panel->topy) * (panel->width >> 3) + (cx >> 3)] & (0x80 >> (cx & 7))) return TRUE;
  }
  return FALSE;
}

/* To take a panel out of a mask, in two blits. The first moves the panel's bits into the sprite's own column grid, which is
   shifted by x mod 16 against the screen's: it reads one word more than the sprite has, and the first word it writes is
   the one that has no word before it (the panel may lack one before the first, so what it reads there is not the panel's;
   those bits are off the screen anyway) and is skipped. The second clears the mask where the panel has a bit: D = B and not A.
   Only the words and rows of the sprite that are on the screen are touched. The first panel that touches a sprite copies the
   sprite's mask into CstZBufferResult, unless it covers all of what is on the screen. */
CSTINLINE UBYTE *CstTakePanelOut( struct CstPlacement *place, struct zBufferData *panel, int firstrow, int endrow, UBYTE *own, UBYTE *mask)
{
  volatile struct Custom *custom = (struct Custom*)0xdff000;
  int shift = place->x & 15;
  int words = place->lastword - place->firstword + 1;
  int read = shift ? words + 1 : words;
  int rows = endrow - firstrow;
  LONG spriterow = place->words * 2;
  LONG spriteoffset = firstrow * spriterow + place->firstword * 2;
  LONG panelrow = panel->width / 8;
  LONG paneloffset = (place->y + firstrow - panel->topy) * panelrow + ((place->x >> 4) + place->firstword) * 2;

  if( mask == own && (firstrow != place->firstrow || endrow != place->endrow)) {
    CstCopyMask( own, CstZBufferResult, place->firstrow * spriterow + place->firstword * 2, spriterow, words, place->endrow - place->firstrow);
    mask = CstZBufferResult;
  }

  WaitBlit();
  custom->bltafwm = 0xffff;
  custom->bltalwm = 0xffff;
  custom->bltcon0 = 0x9f0 + ((shift ? 16 - shift : 0) << 12);
  custom->bltcon1 = 0;
  custom->bltamod = panelrow - read * 2;
  custom->bltdmod = 0;
  custom->bltapt = (APTR) ((ULONG) panel->bitplane + paneloffset);
  custom->bltdpt = (APTR) CstZBufferWork;
  custom->bltsize = (rows << 6) | read;

  WaitBlit();
  custom->bltcon0 = 0xd0c;
  custom->bltamod = (read - words) * 2;
  custom->bltbmod = spriterow - words * 2;
  custom->bltdmod = spriterow - words * 2;
  custom->bltapt = (APTR) ((ULONG) CstZBufferWork + (shift ? 2 : 0));
  custom->bltbpt = (APTR) ((ULONG) mask + spriteoffset);
  custom->bltdpt = (APTR) ((ULONG) CstZBufferResult + spriteoffset);
  custom->bltsize = (rows << 6) | words;
  return CstZBufferResult;
}

/* To copy a rectangle of a sprite's mask. */
CSTINLINE void CstCopyMask( UBYTE *from, UBYTE *to, LONG offset, LONG row, int words, int rows)
{
  volatile struct Custom *custom = (struct Custom*)0xdff000;
  WaitBlit();
  custom->bltafwm = 0xffff;
  custom->bltalwm = 0xffff;
  custom->bltcon0 = 0x9f0;
  custom->bltcon1 = 0;
  custom->bltamod = row - words * 2;
  custom->bltdmod = row - words * 2;
  custom->bltapt = (APTR) ((ULONG) from + offset);
  custom->bltdpt = (APTR) ((ULONG) to + offset);
  custom->bltsize = (rows << 6) | words;
}

#pragma GCC pop_options

void CstSetCl(UWORD *copperlist)
{
  volatile struct Custom *custom = (struct Custom*)0xdff000;
  custom->cop1lc = (ULONG) copperlist;
}

#ifdef SWAPPROBE
/* A probe build (-DSWAPPROBE, wiki/queries/graves-flash-late-swap.md): the beam's line at the points of the game loop's work after its frame
   wait (main_sludge.c): 0 the wait over, 1 the swap done, 2 the fade tick done, 3 the splits and the shake's offsets done. The Copper reads
   the bitplane and sprite pointers, the colours and the tail (a shake's jump) at the top of the frame, line 0, and a shake block's first
   line of the hole at line 51: a swap that ends after line 0 leaves the buffer that the next pass draws on the screen for a frame, and its
   writes can meet the Copper's reads of the same words; the work must be done before line 51. A line is logged for every late pass. */
static ULONG CstProbeAt[4];
static ULONG CstProbePasses = 0, CstProbeLate = 0, CstProbeLateWork = 0;
static BOOL CstProbeBlocksLogged = FALSE;
static ULONG CstProbeBeamLine() { return ((*(volatile ULONG *) 0xdff004) >> 8) & 0x1ff; }
void CstProbeLine( int at) {
  CstProbeAt[at] = CstProbeBeamLine();
  if( at < 3) return;
  CstProbePasses++;
  BOOL late = CstProbeAt[1] < 300;                                  /* the swap ended in the next frame */
  BOOL lateWork = CstProbeAt[3] < 300 && CstProbeAt[3] >= 40;      /* the work after the swap came near the hole's first line */
  if( late) CstProbeLate++;
  if( lateWork) CstProbeLateWork++;
  if( late || lateWork)
    KPrintF("SWAP: late (%ld swaps, %ld work) of %ld: wait %ld, swap %ld, tick %ld, splits %ld, shake %ld", (long) CstProbeLate,
            (long) CstProbeLateWork, (long) CstProbePasses, (long) CstProbeAt[0], (long) CstProbeAt[1], (long) CstProbeAt[2],
            (long) CstProbeAt[3], (long) (CstShakeTailJump != NULL));
  if( CstProbePasses % 2500 == 0)
    KPrintF("SWAP: %ld passes, %ld swaps late, %ld with the work past line 40", (long) CstProbePasses, (long) CstProbeLate, (long) CstProbeLateWork);
  if( !CstProbeBlocksLogged && CstShakeBlock[0]) {
    CstProbeBlocksLogged = TRUE;
    KPrintF("SWAP: buffers $%lx $%lx, shake blocks $%lx $%lx, list $%lx", (ULONG) CstViewBuffer, (ULONG) CstDrawBuffer,
            (ULONG) CstShakeBlock[0], (ULONG) CstShakeBlock[1], (ULONG) CstCopperList);
  }
}
#endif

/* The buffer drawn in this pass goes on the screen: the Copper list's bitplane pointers, the persons' and a particle effect's sprite
   pointers and a shake's jump. Called by the game loop right after its wait for the end of the frame, before anything else (main_sludge.c):
   the Copper reads these words at the top of the next frame (line 0), about 12 lines later, and the work that follows the swap (the fade's
   colours, the splits, the shake's offsets) can take 20 lines while a fade runs and the picture shakes. Called at the start of the next pass
   (sludgeDisplay) until 2026-12-07, the swap was written at lines 5 to 9 of the next frame in 134 of the 150 passes of the Graves' white
   wash: the screen showed the buffer that the pass was drawing into, and a write that met the Copper's read of a pointer pair (a word of the
   old address and one of the new) could send a plane, a sprite or the Copper's jump into the shake block anywhere. */
void CstSwapBuffer( ) {
  if( CstPictureHeld) return;     /* nothing was drawn (CstMeetsHeld) */
  ULONG *tmp;
  tmp = CstViewBuffer;
  CstViewBuffer = CstDrawBuffer;
  CstDrawBuffer = tmp;

  struct CleanupQueue *tmp2 = CstCleanupQueueViewBuffer;
  CstCleanupQueueViewBuffer = CstCleanupQueueDrawBuffer;
  CstCleanupQueueDrawBuffer = tmp2;
  struct CstSignature *sigtmp = CstSigView;      /* what each buffer was drawn with goes with it (A7.1) */
  CstSigView = CstSigDraw;
  CstSigDraw = sigtmp;

  UWORD *copword = CstCopperList;
  ULONG ptr = (ULONG) CstViewBuffer;
  UWORD highword = ptr >> 16;
  UWORD lowword = ptr & 0xffff;

  copword[CSTBPL1LOW] = lowword;
  copword[CSTBPL1HIGH] = highword;

  ptr +=  CSTPLANE;
  highword = ptr >> 16;
  lowword = ptr & 0xffff;

  copword[CSTBPL2LOW] = lowword;
  copword[CSTBPL2HIGH] = highword;

  ptr +=  CSTPLANE;
  highword = ptr >> 16;
  lowword = ptr & 0xffff;

  copword[CSTBPL3LOW] = lowword;
  copword[CSTBPL3HIGH] = highword;

  ptr +=  CSTPLANE;
  highword = ptr >> 16;
  lowword = ptr & 0xffff;

  copword[CSTBPL4LOW] = lowword;
  copword[CSTBPL4HIGH] = highword;

  ptr +=  CSTPLANE;
  highword = ptr >> 16;
  lowword = ptr & 0xffff;

  copword[CSTBPL5LOW] = lowword;
  copword[CSTBPL5HIGH] = highword;

  CstHwSpriteSwap();    /* the sprites of the persons go to the screen with the picture they were drawn for (custom_hwsprite.c) */
  CstParticlesSwap();   /* (A11) and a particle effect's sprites with theirs */
  CstShakeSwap();       /* (A13) and a shake's block with its offset */
}

BOOL CstReserveBackdrop(int width, int height) {

  KPrintF("CstReserveBackdrop: Begin");
  KPrintF("CHIP: %ld bytes free at the start", (long) AvailMem( MEMF_CHIP));

  if( width < 320)
  {
    KPrintF("CstReserveBackdrop: Screens smaller than 320px not supported.");
    return FALSE;
  }
  if( width != 320 || height != CSTROWS) {
    KPrintF("CstReserveBackdrop: a scene of %ld x %ld: the screen is 320 x 256 (CSTROW, CSTROWS)", (long) width, (long) height);
  }
  KPrintF("CstReserveBackdrop: Screen Okay");

  /* (A13) The buffers' and the backdrop's rows are 42 bytes, the picture 8 pixels in (CSTROW, CSTORIGIN): the drawing code has
     always had a 320 x 256 screen in it (winWidth, winHeight), so the layout is fixed here too. */
  width = CSTROW;
  CstShakeForgetBuffers();
  height = CSTROWS;
  CstCopperList = CstCreateCopperlist( width);
  KPrintF("CstReserveBackdrop: Copperlist created");
  CstBackdropSizePlane = width*height;
  CstBackdropSize = CstBackdropSizePlane * 5; //Todo: Support other Bitplane Modes;


  CstBackDrop = CstAllocVec(CstBackdropSize,MEMF_CHIP);
  if( !CstBackDrop)
  {
    KPrintF("CstReserveBackdrop: Cannot allocate memory for Backdrop");
    return FALSE;
  }
  KPrintF("CstReserveBackdrop: Backdrop reserved");

  //Initialize Buffer
  ULONG *cursor = (ULONG *)CstBackDrop;
  for(int i=0;i<CstBackdropSize/4;i++)
  {
    *cursor++ = 0;
  }

  CstDrawBuffer = CstAllocVec(CstBackdropSize+width*2,MEMF_CHIP); //Some extra size for bob routine border area
  if( !CstDrawBuffer)
  {
    KPrintF("CstReserveBackdrop: Cannot allocate memory for DrawBuffer");
    return FALSE;
  }
  KPrintF("CstReserveBackdrop: DrawBuffer reserved");

  CstViewBuffer = CstAllocVec(CstBackdropSize+width*2,MEMF_CHIP); //Some extra size for bob routine border area
  if( !CstViewBuffer)
  {
    KPrintF("CstReserveBackdrop: Cannot allocate memory for ViewBuffer");
    return FALSE;
  }
  KPrintF("CstReserveBackdrop: ViewBuffer reserved");

  /* (A13) Both buffers cleared, borders included: the list shows the view buffer from now on, before the first room is drawn into
     it, and the room's fade-in darkens registers 0-15 only, so what the chip RAM held there showed through in 16-31 (stripes on the
     black before the Fork's fade-in, a4 fork-explore; the 42-byte rows had moved the buffers onto memory that was not zero). */
  for(int b=0;b<2;b++)
  {
    cursor = b ? CstViewBuffer : CstDrawBuffer;
    for(int i=0;i<(CstBackdropSize+width*2)/4;i++)
    {
      *cursor++ = 0;
    }
  }

  CstDrawBuffer = (ULONG *) ((UBYTE *) CstDrawBuffer + width); //a row of border before the picture (CstFreeBuffer frees from there)
  CstForgetSignatures();
  CstViewBuffer = (ULONG *) ((UBYTE *) CstViewBuffer + width);

  CstZBufferResult = CstAllocVec( CSTMAXWIDTHSPRITE/8*CSTMAXHEIGHTSPRITE,MEMF_CHIP);
  CstZBufferWork = CstAllocVec( (CSTMAXWIDTHSPRITE/8+2)*CSTMAXHEIGHTSPRITE,MEMF_CHIP);

#ifdef EMULATOR
  debug_register_bitmap(CstBackDrop, "CstBackDrop.bpl", CSTBITMAPWIDTH, CSTROWS, 5, 0);
  debug_register_bitmap(CstDrawBuffer, "drawbuffer.bpl", width*8, height, 5, 0);
  debug_register_bitmap(CstViewBuffer, "viewbuffer.bpl", width*8, height, 5, 0);
#endif



  if( !CstCopperList || ! CstDrawBuffer || !CstViewBuffer)
  {
    KPrintF("CstReserveBackdrop: Memory allocation failed");
    return FALSE;
  }

  KPrintF("CHIP: %ld bytes free with the screen buffers", (long) AvailMem( MEMF_CHIP));
  KPrintF("CstReserveBackdrop: Setting Copperlist");
  CstSetCl( CstCopperList);
  KPrintF("CstReserveBackdrop: Copperlist Set");
  return TRUE;

}

void CstUnfreeze() {
  KPrintF("CstUnfreeze: Unfreezing Background Started\n");

  UWORD size = CstBackdropSize;

  //Writing to Framebuffer
  volatile struct Custom *custom = (struct Custom*)0xdff000;

#ifdef EMULATOR
  debug_register_bitmap(CstBackDropBackup, "BackDropBackup", CSTBITMAPWIDTH, winHeight, 5, 0);
#endif

  if(!CstBackDrop) {
    KPrintF("CstUnfreeze: No Backdrop found, this should not happen!");
    return;
  }

  if(!CstBackDropBackup) {
    KPrintF("CstUnfreeze: No Backup Backdrop found, this should not happen!");
    return;
  }

  KPrintF("CstUnfreeze: Restoring Backdrop from Backup\n");
  ULONG *src = (ULONG *) CstBackDropBackup;
  ULONG *dst = (ULONG *) CstBackDrop;
  for(int i=0;i<size/4;i++)
  {
    *dst++ = *src++;
  }

  KPrintF("CstUnfreeze: Backdrop restored\n");

  struct CleanupQueue *next = CstCleanupQueueDrawBuffer;
  KPrintF("CstUnfreeze: Allocating memory to CstCleanupQueueDrawBuffer\n");
  CstCleanupQueueDrawBuffer = CstAllocVec( sizeof(struct CleanupQueue), MEMF_ANY | MEMF_CLEAR);
  if(!CstCleanupQueueDrawBuffer) {
    KPrintF("CstUnfreeze: Cannot allocate CleanupQueueDrawBuffer");
    return;
  } else
    KPrintF("CstUnfreeze: Memory allocated to CstCleanupQueueDrawBuffer\n");
  CstCleanupQueueDrawBuffer->next = next;
  CstCleanupQueueDrawBuffer->x = 0;
  CstCleanupQueueDrawBuffer->y = 0;
  CstCleanupQueueDrawBuffer->person = NULL;
  CstCleanupQueueDrawBuffer->widthinwords = CSTROWWORDS;
  CstCleanupQueueDrawBuffer->height = winHeight;
  CstCleanupQueueDrawBuffer->startxinbytes = 0;
  CstCleanupQueueDrawBuffer->starty = 0;
  next = CstCleanupQueueViewBuffer;
  KPrintF("CstUnfreeze: Allocating memory to CstCleanupQueueViewBuffer\n");
  CstCleanupQueueViewBuffer = CstAllocVec( sizeof(struct CleanupQueue), MEMF_ANY | MEMF_CLEAR);
  if(!CstCleanupQueueViewBuffer) {
    KPrintF("CstUnfreeze: Cannot allocate CstCleanupQueueViewBuffer");
    return;
  } else
  KPrintF("CstUnfreeze: Memory allocated to CstCleanupQueueViewBuffer\n");
  CstCleanupQueueViewBuffer->next = next;
  KPrintF("CstUnfreeze: Setting CstCleanupQueueViewBuffer x property\n");
  CstCleanupQueueViewBuffer->x = 0;
  KPrintF("CstUnfreeze: Setting CstCleanupQueueViewBuffer y property\n");
  CstCleanupQueueViewBuffer->y = 0;
  KPrintF("CstUnfreeze: Setting CstCleanupQueueViewBuffer person property\n");
  CstCleanupQueueViewBuffer->person = NULL;
  KPrintF("CstUnfreeze: Setting CstCleanupQueueViewBuffer widthinwords property\n");
  CstCleanupQueueViewBuffer->widthinwords = CSTROWWORDS;
  KPrintF("CstUnfreeze: Setting CstCleanupQueueViewBuffer height property\n");
  CstCleanupQueueViewBuffer->height = winHeight;
  KPrintF("CstUnfreeze: Setting CstCleanupQueueViewBuffer startxinbytes property\n");
  CstCleanupQueueViewBuffer->startxinbytes = 0;
  KPrintF("CstUnfreeze: Setting CstCleanupQueueViewBuffer starty property\n");
  CstCleanupQueueViewBuffer->starty = 0;
  KPrintF("CstUnfreeze: Freeing backdrop\n");

  if( CstBackDropBackup) {
    KPrintF("CstUnfreeze: Free CstBackdropBackup");
    CstFreeVec( CstBackDropBackup);
  }

  KPrintF("CstUnfreeze: Finished\n");

}

void CstSaveSnapshot(BPTR fp) {
    KPrintF("CstSaveSnapshot: Saving snapshot\n");
    UWORD size = CstBackdropSize;

    if (CstPalette) {
        FWrite(fp, CstPalette, 2, 32);
    } else {
        for (int i = 0; i < 32; i++) put2bytes(0, fp);
    }

    if (CstBackDrop) {
        FWrite(fp, CstBackDrop, 1, size);
    }
}

/* ---- Saved games: what the Amiga additions keep besides the backdrop (2026-12-15) -----------------------------------------------

   A saved game holds the backdrop and the palette (CstSaveSnapshot). The calls added for the Amiga (A2 and later) keep more of the
   picture's state in the engine, and the game holds numbers into it: the areas saveArea kept (the pixels under a text box, a pasted
   person, the toolbar's hover), the Copper splits, the fade mask and speed. None of it was in the file, so a loaded game's numbers named
   the areas of the game that was running when it was loaded, and its splits stayed on. loadGame forgets all of it first (CstLoadReset),
   then reads the saved game's (CstLoadAdditions, after the snapshot). The persons, the z-buffer's layers and the hit margins have their
   own parts of the file (people.c, zbuffer.c, objtypes.c). */

/* Before a saved game is read: what belongs to the picture that is going. No fade runs on in the loaded game (one was never saved:
   the game saves from the toolbar and the keys, when the picture is at rest), so the registers take the palette that is read. */
void CstLoadReset() {
  CstForgetSavedAreas();
  CstSplitCount = 0;
  CstRefreshSplits();
  CstFtCancel();
  CstFtRho = 0;
  varfadeIn = 0;
  varfadeOut = 0;
  CstFadedRegisters = 0;
  CstFadedMask = 0;
  CstLoadPalette = 1;
}

void CstSaveAdditions(BPTR fp) {
  for(int slot=0; slot<CSTMAXSAVES; slot++) {
    struct CstSavedArea *saved = &CstSaves[slot];
    if( !saved->planes) {
      FPutC( fp, 0);
      continue;
    }
    FPutC( fp, 1);
    put2bytes( saved->area.firstword, fp);
    put2bytes( saved->area.words, fp);
    put2bytes( saved->area.y, fp);
    put2bytes( saved->area.rows, fp);
    put2bytes( saved->area.firstmask, fp);
    put2bytes( saved->area.lastmask, fp);
    FWrite( fp, saved->planes, 1, 5 * saved->area.words * 2 * saved->area.rows);
  }
  put2bytes( CstSplitCount, fp);
  for(int i=0; i<CstSplitCount; i++) {
    put2bytes( CstSplits[i].y1, fp);
    put2bytes( CstSplits[i].y2, fp);
    put2bytes( CstSplits[i].reg, fp);
    put2bytes( CstSplits[i].colour, fp);
  }
  put2bytes( CstFadeMask, fp);
  put2bytes( CstFadeSpeed, fp);
}

BOOL CstLoadAdditions(BPTR fp) {
  for(int slot=0; slot<CSTMAXSAVES; slot++) {
    if( !FGetC( fp)) continue;
    struct CstSavedArea *saved = &CstSaves[slot];
    saved->area.firstword = get2bytes( fp);
    saved->area.words = get2bytes( fp);
    saved->area.y = get2bytes( fp);
    saved->area.rows = get2bytes( fp);
    saved->area.firstmask = get2bytes( fp);
    saved->area.lastmask = get2bytes( fp);
    ULONG bytes = 5 * saved->area.words * 2 * saved->area.rows;
    saved->planes = CstAllocVec( bytes, MEMF_CHIP);
    if( !saved->planes) return FALSE;
    FRead( fp, saved->planes, 1, bytes);
  }
  int count = get2bytes( fp);
  CstSplitCount = 0;
  for(int i=0; i<count; i++) {
    struct CstSplit split;
    split.y1 = get2bytes( fp);
    split.y2 = get2bytes( fp);
    split.reg = get2bytes( fp);
    split.colour = get2bytes( fp);
    if( CstSplitCount < CSTMAXSPLITS) CstSplits[CstSplitCount++] = split;
  }
  CstRefreshSplits();
  CstSetFadeMask( get2bytes( fp));
  CstSetFadeSpeed( get2bytes( fp));
  return TRUE;
}

BOOL CstRestoreSnapshot(BPTR fp) {
    KPrintF("CstRestoreSnapshot: Restoring snapshot\n");
    UWORD size = CstBackdropSize;

    if (CstPalette) {
        FRead(fp, CstPalette, 2, 32);
        CstLoadPalette = 1;
    } else {
        for (int i = 0; i < 32; i++) get2bytes(fp);
    }

    if (!CstBackDrop) return FALSE;
    FRead(fp, CstBackDrop, 1, size);

    struct CleanupQueue *next = CstCleanupQueueDrawBuffer;
    CstCleanupQueueDrawBuffer = CstAllocVec(sizeof(struct CleanupQueue), MEMF_ANY | MEMF_CLEAR);
    if (!CstCleanupQueueDrawBuffer) return FALSE;
    CstCleanupQueueDrawBuffer->next = next;
    CstCleanupQueueDrawBuffer->x = 0;
    CstCleanupQueueDrawBuffer->y = 0;
    CstCleanupQueueDrawBuffer->person = NULL;
    CstCleanupQueueDrawBuffer->widthinwords = CSTROWWORDS;
    CstCleanupQueueDrawBuffer->height = winHeight;
    CstCleanupQueueDrawBuffer->startxinbytes = 0;
    CstCleanupQueueDrawBuffer->starty = 0;

    next = CstCleanupQueueViewBuffer;
    CstCleanupQueueViewBuffer = CstAllocVec(sizeof(struct CleanupQueue), MEMF_ANY | MEMF_CLEAR);
    if (!CstCleanupQueueViewBuffer) return FALSE;
    CstCleanupQueueViewBuffer->next = next;
    CstCleanupQueueViewBuffer->x = 0;
    CstCleanupQueueViewBuffer->y = 0;
    CstCleanupQueueViewBuffer->person = NULL;
    CstCleanupQueueViewBuffer->widthinwords = CSTROWWORDS;
    CstCleanupQueueViewBuffer->height = winHeight;
    CstCleanupQueueViewBuffer->startxinbytes = 0;
    CstCleanupQueueViewBuffer->starty = 0;

    KPrintF("CstRestoreSnapshot: Done\n");
    return TRUE;
}