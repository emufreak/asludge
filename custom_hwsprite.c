/* Hardware sprites for persons (A6, E13): a person whose animation comes from a type 1 sprite bank is drawn by Denise, not by the
   blitter. The bank's frames are ready-made sprite blocks (two control words, one pair of words a row, two zero words), 16 pixels wide
   and two colours: the values 1 and 2 of the palette of whichever pair of sprites the person gets.

   Channels: sprite 0 is the mouse pointer (CstDisplayCursor) and sprite 1 is left free, sprites 2 to 6 are for persons. Sprite 7 has
   no picture: since A13 the display fetches 21 words a line from DDFSTRT $30 (for the camera shake, custom.c CSTROW), and that fetch
   takes sprite 7's DMA slots on every line of the picture; it gets an empty list.
   (A13, the user's "use the sharing") Five channels for the six wisps of the Graves' last wave: two persons share a channel when one
   of them ends at least one empty line above the other's top (the DMA reads the next control words on the line after a sprite's last
   one). A pass collects the persons' sprites (CstHwSprite) and gives them channels at its end (CstHwSpriteEnd): a person keeps the
   channel it had in the last pass while it still fits there; the others, in the order they are drawn, take an empty channel while
   there is one, and then, from the top of the picture down, a channel they fit in. One that fits nowhere is not shown for that pass
   (logged); as the shown ones keep their channels, it stays the same one, and no wisp blinks.

   A person's block is copied into its channel's list, because the frames of a bank are shared by every person that uses the bank
   (the six wisps of the Graves play one clip) and each has its own position in the control words; the copy also cuts the sprite to the
   picture (the frame below it is not for a sprite). The lists are copied at the end of the pass, while the persons' banks are as they
   were drawn. There are two sets of lists and the Copper list's pointers are switched to the
   finished set at the buffer swap (CstSwapBuffer, where the bitplane pointers change), so that a sprite is shown with the picture it
   was drawn for and a buffer is never written while the beam reads it. */

#include <exec/types.h>
#include <proto/exec.h>

#include "custom.h"
#include "zbuffer.h"
#include "support/gcc8_c_support.h"

#define CSTHWFIRST 2                    /* the first sprite for persons */
#define CSTHWCHANNELS 5                 /* sprites 2 to 6 (A13: sprite 7 is the display fetch's) */
#define CSTHWMAXROWS 64                 /* a frame taller than this is cut */
#define CSTHWMAXSPRITES 12              /* persons with a sprite in a pass: more are not shown */
#define CSTHWFULL 6                     /* a set's lists hold this many sprites of CSTHWMAXROWS at least (as the six buffers before A13) */
#define CSTHWSETWORDS (CSTHWFULL * (2 + 2 * CSTHWMAXROWS) + 2 * CSTHWCHANNELS)
#define CSTHWX0 128                     /* the horizontal start of the picture's first column (as the pointer, custom_input / CstDisplayCursor) */
#define CSTHWY0 44                      /* the vertical start of its first line (DIWSTRT) */
#define CSTHWBOTTOM 168                 /* the first picture line that sprites do not draw: the top of the picture frame */
#define CSTHWWIDTH 16
#define CSTSCREENWIDTH 320
#define CSTHWSPRITE7 7                  /* (A13) no picture: an empty list */

extern UWORD *CstClCursor;

extern struct zBufferData *zBuffer;
extern unsigned int winWidth;
#define CSTFRONTPANEL 1000              /* custom.c: a panel with this cut-off or more is the frame, the toolbar or a text box, which hide what is behind them */

/* A person's sprite in a pass: where its rows come from and where they go on the screen. */
struct CstHwImage
{
  const void *who;                      /* the person (only compared: to find its channel of the last pass) */
  ULONG *rows;                          /* its first row that lies on the picture in the bank's frame */
  WORD count;                           /* its rows on the picture */
  WORD vstart, vstop, hstart;           /* the beam's line of its first row and of the line after its last, its first column */
  WORD channel;                         /* -1: none yet */
};

static UWORD *CstHwSpriteSet[2];              /* a set's lists, one after another */
static UWORD *CstHwSpriteList[2][CSTHWCHANNELS];
static UWORD *CstHwSpriteNull = NULL;         /* a sprite that ends at once, for the channels that are not used */
static UWORD CstHwSpriteUsed[2];              /* the channels a set has a list in (bit k: sprite 2 + k) */
static int CstHwSpriteBack = 0;               /* the set that drawPeople fills; the other one is on the screen */
static BOOL CstHwSpriteReady = FALSE;
static struct CstHwImage CstHwImages[CSTHWMAXSPRITES];
static int CstHwImageCount = 0;
static int CstHwImageLost = 0;                /* sprites of this pass that did not fit in the image list */
static const void *CstHwLastWho[CSTHWMAXSPRITES];   /* the last pass's persons and their channels */
static WORD CstHwLastChannel[CSTHWMAXSPRITES];
static int CstHwLastCount = 0;
static int CstHwSpriteLogged = -1;            /* the number of sprites the last swap showed: a change is logged */
static int CstHwChannelsLogged = -1;
static int CstHwHiddenLogged = 0;             /* the number not shown in the last pass: a change is logged */
static ULONG CstHwHiddenPasses = 0;           /* passes in which a person's sprite had no place */
UWORD CstHwSpriteBlocked = 0;                 /* (A11) channels a particle effect owns (bit k: sprite 2 + k): no person gets them, the swap
                                                 leaves their pointers to the effect (custom.c CstParticlesSwap) */

static void CstHwSetPointer( int sprite, UWORD *list) {
  ULONG ptr = (ULONG) list;
  UWORD *entry = CstClCursor + 4 * sprite;
  entry[1] = (UWORD) (ptr >> 16);
  entry[3] = (UWORD) (ptr & 0xffff);
}

static BOOL CstHwSpriteInit() {
  if( CstHwSpriteReady) return TRUE;
  CstHwSpriteNull = CstAllocVec( 8, MEMF_CHIP | MEMF_CLEAR);
  if( !CstHwSpriteNull) return FALSE;
  for(int set=0; set<2; set++) {
    CstHwSpriteSet[set] = CstAllocVec( CSTHWSETWORDS * 2, MEMF_CHIP | MEMF_CLEAR);
    if( !CstHwSpriteSet[set]) return FALSE;
    CstHwSpriteUsed[set] = 0;
  }
  CstHwImageCount = 0;
  CstHwLastCount = 0;
  CstHwSpriteReady = TRUE;
  return TRUE;
}

/* Is the pixel (x, y) of the picture on a front panel that a script added (addZBufferLayer: a text box, the dialog panel)? */
static BOOL CstHwSpriteOnFrontPanel( int x, int y) {
  if( x < 0 || x >= (int) winWidth) return FALSE;
  for(struct zBufferData *panel = zBuffer; panel; panel = panel->nextPanel) {
    if( panel->layerId == 0 || panel->yz < CSTFRONTPANEL || panel->width != (int) winWidth || panel->topx != 0) continue;   /* (layer 0: the room's own panels, the foliage: a sprite is in front of them) */
    if( y < panel->topy || y >= panel->topy + panel->height) continue;
    if( panel->bitplane[(y - panel->topy) * (panel->width >> 3) + (x >> 3)] & (0x80 >> (x & 7))) return TRUE;
  }
  return FALSE;
}

/* A box is in front of a wisp as it is in front of a person (the z-buffer layer of the box): a sprite cannot be hidden by pixels, so it
   is hidden as a whole when the middle or a corner of its ink's rectangle (the window less 3 pixels all round) is under a box. The room's
   own panels (the foliage, the frame) do not count: the wisp is in front of the foliage (the user accepted it) and is cut at the frame's top. */
static BOOL CstHwSpriteCovered( int x, int y, int rows) {
  return CstHwSpriteOnFrontPanel( x + 8, y + rows / 2) || CstHwSpriteOnFrontPanel( x + 3, y + 3) || CstHwSpriteOnFrontPanel( x + 12, y + 3)
      || CstHwSpriteOnFrontPanel( x + 3, y + rows - 4) || CstHwSpriteOnFrontPanel( x + 12, y + rows - 4);
}

/* The pass begins: nobody has a channel in the set that is filled now. */
void CstHwSpriteBegin() {
  CstHwImageCount = 0;
  CstHwImageLost = 0;
  if( CstHwSpriteReady) CstHwSpriteUsed[CstHwSpriteBack] = 0;
}

/* The person `who` shows the sprite `single`, whose top left corner is at (x, y) on the picture: its rows that lie on the picture
   are noted for the end of the pass. Says whether it was noted or has nothing to show (off the picture or under a box); FALSE means
   that the pass has no room for it. */
BOOL CstHwSprite( const void *who, UWORD *block, int height, int x, int y) {
  if( !CstHwSpriteInit()) return FALSE;
  if( height > CSTHWMAXROWS) height = CSTHWMAXROWS;
  int dx, dy;
  CstShakeSpriteOffset( &dx, &dy);                                  /* (A13) a camera shake moves the hole: the sprite goes with it */
  int sy = y + dy;

  int first = sy < 0 ? -sy : 0;                                     /* the rows that lie on the picture (the frame does not move) */
  int last = height;
  if( sy + last > CSTHWBOTTOM) last = CSTHWBOTTOM - sy;
  if( first >= last || x + CSTHWWIDTH <= 0 || x >= CSTSCREENWIDTH) return TRUE;
  int rows = last - first;
  if( CstHwSpriteCovered( x, sy + first - dy, rows)) return TRUE;          /* a text box (or the frame) covers it: it is not shown (in the
                                                                       picture's own rows: a box moves with the hole too) */
  if( CstHwImageCount >= CSTHWMAXSPRITES) {
    CstHwImageLost++;
    return FALSE;
  }

  struct CstHwImage *image = &CstHwImages[CstHwImageCount++];
  image->who = who;
  image->rows = (ULONG *) (block + 2 + 2 * first);                  /* (a block is longword aligned: chip RAM from CstAllocVec, 4 + 4 * row bytes in) */
  image->count = rows;
  image->vstart = sy + first + CSTHWY0;
  image->vstop = image->vstart + rows;
  image->hstart = x + dx + CSTHWX0;
  image->channel = -1;
  return TRUE;
}

/* Can `image` go into `channel`: is it free for persons, and do the images there end an empty line above it or start one below it? */
static BOOL CstHwFits( struct CstHwImage *image, int channel) {
  if( CstHwSpriteBlocked & (1 << channel)) return FALSE;
  for(int i=0; i<CstHwImageCount; i++) {
    struct CstHwImage *other = &CstHwImages[i];
    if( other == image || other->channel != channel) continue;
    if( image->vstart <= other->vstop && other->vstart <= image->vstop) return FALSE;
  }
  return TRUE;
}

static BOOL CstHwEmpty( int channel) {
  if( CstHwSpriteBlocked & (1 << channel)) return FALSE;
  for(int i=0; i<CstHwImageCount; i++) {
    if( CstHwImages[i].channel == channel) return FALSE;
  }
  return TRUE;
}

/* The pass ends: the persons' sprites get their channels (see the top of the file), and each channel's list is written into the set
   that is filled now: for each of its images from the top down, the control words and the rows, then the two zero words. */
void CstHwSpriteEnd() {
  if( !CstHwSpriteReady) return;
  int n = CstHwImageCount;
  for(int i=0; i<n; i++) {                                          /* keep the channel of the last pass */
    struct CstHwImage *image = &CstHwImages[i];
    for(int j=0; j<CstHwLastCount; j++) {
      if( CstHwLastWho[j] != image->who) continue;
      if( CstHwFits( image, CstHwLastChannel[j])) image->channel = CstHwLastChannel[j];
      break;
    }
  }
  for(int i=0; i<n; i++) {                                          /* a channel of its own while there is one */
    if( CstHwImages[i].channel >= 0) continue;
    for(int k=0; k<CSTHWCHANNELS; k++) {
      if( CstHwEmpty( k)) {
        CstHwImages[i].channel = k;
        break;
      }
    }
  }
  int order[CSTHWMAXSPRITES];                                       /* the images from the top of the picture down */
  for(int i=0; i<n; i++) {
    int j = i;
    while( j > 0 && CstHwImages[order[j - 1]].vstart > CstHwImages[i].vstart) {
      order[j] = order[j - 1];
      j--;
    }
    order[j] = i;
  }
  int hidden = CstHwImageLost;
  for(int o=0; o<n; o++) {                                          /* then a channel it fits in, sharing */
    struct CstHwImage *image = &CstHwImages[order[o]];
    if( image->channel >= 0) continue;
    for(int k=0; k<CSTHWCHANNELS; k++) {
      if( CstHwFits( image, k)) {
        image->channel = k;
        break;
      }
    }
    if( image->channel < 0) hidden++;
  }

  int set = CstHwSpriteBack;
  UWORD *to = CstHwSpriteSet[set];
  UWORD *end = to + CSTHWSETWORDS;
  UWORD used = 0;
  int shown = 0;
  for(int k=0; k<CSTHWCHANNELS; k++) {
    UWORD *list = to;
    for(int o=0; o<n; o++) {
      struct CstHwImage *image = &CstHwImages[order[o]];
      if( image->channel != k) continue;
      if( to + 2 + 2 * image->count + 2 > end) {                    /* (cannot happen with CSTHWFULL sprites; the rest would) */
        image->channel = -1;
        hidden++;
        continue;
      }
      int vstart = image->vstart, vstop = image->vstop, hstart = image->hstart;
      to[0] = (UWORD) (((vstart & 0xff) << 8) | ((hstart >> 1) & 0xff));
      to[1] = (UWORD) (((vstop & 0xff) << 8) | (((vstart >> 8) & 1) << 2) | (((vstop >> 8) & 1) << 1) | (hstart & 1));
      ULONG *dest = (ULONG *) (to + 2);
      ULONG *source = image->rows;
      for(int i=0; i<image->count; i++) *dest++ = *source++;
      to = (UWORD *) dest;
      shown++;
    }
    if( to != list) {
      *(ULONG *) to = 0;                                            /* the end of the channel's list */
      to += 2;
      CstHwSpriteList[set][k] = list;
      used |= 1 << k;
    }
  }
  CstHwSpriteUsed[set] = used;

  CstHwLastCount = 0;
  for(int i=0; i<n; i++) {
    if( CstHwImages[i].channel < 0) continue;
    CstHwLastWho[CstHwLastCount] = CstHwImages[i].who;
    CstHwLastChannel[CstHwLastCount++] = CstHwImages[i].channel;
  }
  if( hidden) CstHwHiddenPasses++;
  if( hidden != CstHwHiddenLogged) {
    CstHwHiddenLogged = hidden;
    KPrintF("HW: %ld sprites without a place (%ld passes so far)", (long) hidden, (long) CstHwHiddenPasses);
  }
  int channels = 0;
  for(int k=0; k<CSTHWCHANNELS; k++) if( used & (1 << k)) channels++;
  if( shown != CstHwSpriteLogged || channels != CstHwChannelsLogged) {
    KPrintF("HW: %ld sprites in %ld channels", (long) shown, (long) channels);
    CstHwSpriteLogged = shown;
    CstHwChannelsLogged = channels;
  }
}

/* The buffer swap: the set that was filled in the last pass goes to the screen with the picture that was drawn with it. */
void CstHwSpriteSwap() {
  if( !CstHwSpriteReady) return;
  int shown = CstHwSpriteBack;
  CstHwSpriteBack ^= 1;
  for(int k=0; k<CSTHWCHANNELS; k++) {
    if( CstHwSpriteBlocked & (1 << k)) continue;                    /* (A11) a particle effect's channel */
    CstHwSetPointer( CSTHWFIRST + k, (CstHwSpriteUsed[shown] & (1 << k)) ? CstHwSpriteList[shown][k] : CstHwSpriteNull);
  }
  if( !(CstHwSpriteBlocked & (1 << (CSTHWSPRITE7 - CSTHWFIRST)))) CstHwSetPointer( CSTHWSPRITE7, CstHwSpriteNull);
}

/* (A11) Does a person have the hardware sprite `sprite` (2 to 6) in either set, the one on the screen or the one being filled? */
BOOL CstHwSpriteInUse( int sprite) {
  if( !CstHwSpriteReady || sprite < CSTHWFIRST || sprite >= CSTHWFIRST + CSTHWCHANNELS) return FALSE;
  int k = sprite - CSTHWFIRST;
  return ((CstHwSpriteUsed[0] | CstHwSpriteUsed[1]) & (1 << k)) != 0;
}
