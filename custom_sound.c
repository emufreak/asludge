/* The sound driver: everything that touches the sound hardware (wiki/plan-amiga-audio.md, stage 1).

   A tick runs 50 times a second in the engine's one interrupt server for the sound (CstSoundStart; the user, 2026-12-31: "Allow sound
   interrupt"), at the vertical blank. It calls the player, LSPlayer (support/LightSpeedPlayer.i), and looks after the samples that the
   scripts play. The scripts' side (sound.c) only changes the records below, with the interrupts held for a moment, and the next tick does
   what they say: an effect starts at most a frame late.

   - **The player writes to a copy of the sound registers** (CstSongRegisters), not to Paula. So a channel that is lent to a sample can be
     left out, the song's volume can be scaled, and the song goes on in the copy meanwhile: when the sample is over, the channel gets what
     the copy has. A held (looping) instrument sounds again at once, otherwise the channel is silent until the song's next note.
   - **The Copper switches the audio DMA on**, on line CSTSOUNDLINE (CstSoundCopper: two instructions of the list). A channel restarts
     only if its DMA was off for a while, and waiting for that in the interrupt would cost the time of several lines.
   - **A late tick must not lose a note.** While a room is entered a tick has ended on line 80, after the Copper's line. So a channel
     stays in CstWaiting until DMACONR says that the Copper has switched it on. Until then its start address and length stay as they are:
     the player replaces them with the loop's in the tick after the note, and the note would be skipped. */

#include <exec/memory.h>
#include <exec/interrupts.h>
#include <hardware/custom.h>
#include <hardware/intbits.h>
#include <proto/exec.h>

#include "custom_sound.h"
#include "support/gcc8_c_support.h"

#define CSTSOUNDLINE 36                 /* the Copper switches the channels on here: below the tick's usual end (line 5), above the picture (44) */
#define CSTSOUNDOFFLINES 10             /* the DMA has to be off for this long: a channel stops at the end of a word, two samples at the
                                           longest period of a song (907) are 8 lines */
#define CSTSOUNDTICKCLOCKS 71051UL      /* the colour clocks of a tick: 313 lines of 227 */
#define CSTSOUNDPRIORITY 5
#define CSTSOUNDMINPERIOD 113           /* B-3, a module's shortest. LSPConvert writes 0 before a channel's first note: Paula takes that as 65536,
                                           and holds a byte for a whole frame, in which the channel would not restart for the note */
#define CSTSETDMA 0x8000
#define CSTAUDIODMA 0x000f
#define CSTAUDIOINTS 0x0780             /* AUD0 to AUD3 in INTENA and INTREQ */
#define CSTMODULATION 0x00ff            /* ADKCON: a channel that modulates the next one */

extern ULONG LspInit( void *score, void *bank, UBYTE *starts);          /* support/lspwrap.asm */
extern void LspTick( void *registers);
extern void CstSoundServer( void);

/* A volume that can slide. */
struct CstSlide
{
  LONG now, step, target;
  UWORD ticks;                          /* how many are left; 0: it stands still */
};

/* A sample on a channel. */
enum CstVoiceState { CSTVOICE_FREE, CSTVOICE_START, CSTVOICE_ON, CSTVOICE_STOP };
struct CstVoice
{
  UWORD state;                          /* the scripts' side asks with START and STOP, the tick answers with ON and FREE */
  BOOL loops;
  BOOL begun;                           /* the Copper has switched it on, and what Paula plays next is set */
  UWORD *data;
  UWORD words, period;
  ULONG left;                           /* ticks until a sample that does not loop is over */
  struct CstSlide volume;
};

struct CstSong
{
  BOOL on;                              /* the tick calls the player; while it is off the scripts' side may */
  BOOL loops;
  ULONG left;                           /* ticks until the end of the song */
  ULONG looplength;                     /* ticks from where a song that loops goes back to, to its end */
  struct CstSlide volume;
  BOOL endswithfade;                    /* the slide goes to silence, and the song is over there */
};

/* The player's copy of the registers, from DMACON ($dff096) to the last channel's ($dff0dx). */
struct CstSongRegisters
{
  UWORD dmacon;
  UWORD gap[4];
  struct AudChannel channel[CSTSOUNDCHANNELS];
};

static volatile struct CstVoice CstVoices[CSTSOUNDCHANNELS];
static volatile struct CstSong CstSong;
static struct CstSongRegisters CstSongRegs;
static UWORD CstSongStarts;             /* the player writes the low byte: the channels whose note begins in this tick */
static volatile UWORD CstChanged;       /* channels that go back to the song, or fall silent when there is none, in the next tick */
static UWORD CstWaiting;                /* channels that the Copper still has to switch on */
static UWORD *volatile CstCopperStarts = NULL;  /* the data word of the Copper's MOVE to DMACON */
static UWORD *CstSilence = NULL;        /* a word of silence in chip RAM */
static struct Interrupt CstSoundInterrupt;
static BOOL CstSoundRuns = FALSE;
static UBYTE CstFilterBefore;
static UWORD CstIntsBefore;

static volatile ULONG CstSoundTicks = 0;
static ULONG CstSoundAsked = ~0UL;      /* CstSoundTicks when the scripts' side last asked for something: the tick that does it */

#define CSTFILTER (*(volatile UBYTE *) 0xbfe001)
#define CSTFILTEROFF 2

static void CstSoundTick( void);
static void CstSoundQuiet( void);

/* ---- The engine's start and exit, the Copper list ------------------------------------------------------------------------------ */

void CstSoundStart( void) {
  volatile struct Custom *custom = (struct Custom *) 0xdff000;
  CstSilence = AllocMem( 4, MEMF_CHIP | MEMF_CLEAR);
  if( !CstSilence) {
    KPrintF("SOUND: no chip RAM, no sound");
    return;
  }
  CstFilterBefore = CSTFILTER & CSTFILTEROFF;
  CstIntsBefore = custom->intenar & CSTAUDIOINTS;
  CSTFILTER |= CSTFILTEROFF;
  custom->intena = CSTAUDIOINTS;        /* Paula asks for an interrupt whenever a sample starts over; nobody here wants it */
  custom->adkcon = CSTMODULATION;       /* (main.c gives it back at the exit) */
  CstSoundQuiet();
  CstSoundInterrupt.is_Node.ln_Type = NT_INTERRUPT;
  CstSoundInterrupt.is_Node.ln_Pri = CSTSOUNDPRIORITY;
  CstSoundInterrupt.is_Node.ln_Name = (char *) "Asludge-Sound";
  CstSoundInterrupt.is_Data = (APTR) CstSoundTick;
  CstSoundInterrupt.is_Code = (void (*)()) CstSoundServer;
  AddIntServer( INTB_VERTB, &CstSoundInterrupt);
  CstSoundRuns = TRUE;
}

/* The exit: nothing may be left that runs or sounds, and the filter is as it was. */
void CstSoundStop( void) {
  volatile struct Custom *custom = (struct Custom *) 0xdff000;
  if( !CstSoundRuns) return;
  RemIntServer( INTB_VERTB, &CstSoundInterrupt);
  CstSoundRuns = FALSE;
  CstSoundCopperGone();
  CstSoundQuiet();
  custom->intreq = CSTAUDIOINTS;        /* what Paula asked for meanwhile would reach the system's audio.device as its own */
  if( CstIntsBefore) custom->intena = INTF_SETCLR | CstIntsBefore;
  CSTFILTER = (CSTFILTER & ~CSTFILTEROFF) | CstFilterBefore;
  FreeMem( CstSilence, 4);
  CstSilence = NULL;
}

static void CstSoundQuiet( void) {
  volatile struct Custom *custom = (struct Custom *) 0xdff000;
  custom->dmacon = CSTAUDIODMA;
  for(int c=0; c<CSTSOUNDCHANNELS; c++) custom->aud[c].ac_vol = 0;
}

/* The two instructions of the Copper list, before the part that the splits rewrite (CstCreateCopperlist). */
ULONG *CstSoundCopper( ULONG *cl) {
  *cl++ = ((ULONG) CSTSOUNDLINE << 24) | 0x0001ff00;
  *cl++ = (0x096UL << 16) | CSTSETDMA;
  CstCopperStarts = (UWORD *) cl - 1;
  return cl;
}

/* The Copper list is given up. */
void CstSoundCopperGone( void) {
  if( CstCopperStarts) *CstCopperStarts = CSTSETDMA;
  CstCopperStarts = NULL;
}

/* ---- The tick ------------------------------------------------------------------------------------------------------------------ */

static inline void CstSlideTick( volatile struct CstSlide *slide) {
  if( !slide->ticks) return;
  if( --slide->ticks) slide->now += slide->step;
  else slide->now = slide->target;
}

/* Paula's step of a volume, rounded up: whatever is not silent can be heard. */
static inline UWORD CstSlideStep( LONG volume) {
  return (UWORD) ((volume + 0xffff) >> 16);
}

/* The song's tick into the copy of the registers. Returns the channels whose note begins. */
static inline UWORD CstSongTick( void) {
  CstSlideTick( &CstSong.volume);
  if( CstSong.endswithfade && !CstSong.volume.ticks) CstSong.left = 0;
  if( !CstSong.left) {
    if( !CstSong.loops || CstSong.endswithfade) {
      CstSong.on = FALSE;
      CstChanged = CSTAUDIODMA;
      return 0;
    }
    CstSong.left = CstSong.looplength;
  }
  CstSong.left--;
  CstSongStarts = 0;
  LspTick( CstSongRegs.channel);
  return CstSongStarts & CSTAUDIODMA;
}

/* Which channels have a sample now, and which of them begin: a sample that is over, or that the scripts stop, gives its channel back. */
static inline UWORD CstVoicesTick( UWORD *begins) {
  UWORD held = 0;
  for(int c=0; c<CSTSOUNDCHANNELS; c++) {
    volatile struct CstVoice *voice = &CstVoices[c];
    UWORD bit = 1 << c;
    if( voice->state == CSTVOICE_FREE) continue;
    if( voice->state == CSTVOICE_START) {
      *begins |= bit;
    } else if( voice->state == CSTVOICE_STOP || (voice->begun && !voice->loops && !--voice->left)) {
      voice->state = CSTVOICE_FREE;
      CstChanged |= bit;
      continue;
    }
    held |= bit;
  }
  return held;
}

static inline void CstVoiceToPaula( volatile struct CstVoice *voice, volatile struct AudChannel *paula, UWORD bit) {
  if( voice->state == CSTVOICE_START) {
    voice->state = CSTVOICE_ON;
    voice->begun = FALSE;
    paula->ac_ptr = voice->data;
    paula->ac_len = voice->words;
    paula->ac_per = voice->period;
    CstWaiting |= bit;
  } else if( !voice->begun && !(CstWaiting & bit)) {
    voice->begun = TRUE;
    if( !voice->loops) {                /* Paula plays this when the sample has ended */
      paula->ac_ptr = CstSilence;
      paula->ac_len = 1;
    }
  }
  CstSlideTick( &voice->volume);
  paula->ac_vol = CstSlideStep( voice->volume.now);
}

static inline void CstSongToPaula( const struct AudChannel *song, volatile struct AudChannel *paula, UWORD bit, UWORD begins, ULONG volume) {
  if( begins & bit) CstWaiting |= bit;
  if( (begins & bit) || !(CstWaiting & bit)) {
    paula->ac_ptr = song->ac_ptr;
    paula->ac_len = song->ac_len;
  }
  paula->ac_per = song->ac_per < CSTSOUNDMINPERIOD ? CSTSOUNDMINPERIOD : song->ac_per;
  paula->ac_vol = volume > 0xffff ? song->ac_vol : (UWORD) (((ULONG) song->ac_vol * (UWORD) volume + 0xffff) >> 16);
}

/* The Copper may switch the waiting channels on, unless one of them was switched off just before the Copper's line: then it is the next
   frame's Copper, and the next tick leaves the channel's start as it is. */
static inline void CstTellCopper( UWORD switchedoff) {
  if( !CstWaiting || !CstCopperStarts) return;
  if( switchedoff) {
    UWORD line = (*(volatile ULONG *) 0xdff004 >> 8) & 0x1ff;
    if( line < CSTSOUNDLINE && line >= CSTSOUNDLINE - CSTSOUNDOFFLINES) return;
  }
  *CstCopperStarts = CSTSETDMA | CstWaiting;
}

#ifdef SOUNDLATE
/* A test build (-DSOUNDLATE): most ticks begin late, on the lines around the Copper's and far below it, and no note may be lost. */
static void CstSoundDelay( void) {
  static const UWORD lines[] = { 0, 27, 120, 0, 33, 35, 36, 250, 0, 30, 37, 290 };
  static UWORD at = 0;
  UWORD until = lines[at];
  at = at == sizeof( lines) / sizeof( lines[0]) - 1 ? 0 : at + 1;
  while( ((*(volatile ULONG *) 0xdff004 >> 8) & 0x1ff) < until) {
  }
}
#endif

static void CstSoundTick( void) {
  volatile struct Custom *custom = (struct Custom *) 0xdff000;
#ifdef SOUNDLATE
  CstSoundDelay();
#endif
  if( CstCopperStarts) *CstCopperStarts = CSTSETDMA;    /* the Copper switches nothing on while the registers are written */
  CstWaiting &= ~custom->dmaconr;

  UWORD notes = CstSong.on ? CstSongTick() : 0;
  UWORD begins = 0;
  UWORD held = CstVoicesTick( &begins);
  UWORD changed = CstChanged & ~held;
  BOOL song = CstSong.on;
  CstChanged = 0;
  if( song) notes = (notes | changed) & ~held;
  UWORD off = begins | changed | notes;
  if( off) custom->dmacon = off;
  CstWaiting &= ~off;

  ULONG volume = (ULONG) CstSong.volume.now >> 6;
  for(int c=0; c<CSTSOUNDCHANNELS; c++) {
    UWORD bit = 1 << c;
    volatile struct AudChannel *paula = &custom->aud[c];
    if( held & bit) CstVoiceToPaula( &CstVoices[c], paula, bit);
    else if( song) CstSongToPaula( &CstSongRegs.channel[c], paula, bit, notes, volume);
    else if( changed & bit) paula->ac_vol = 0;
  }
  CstTellCopper( off);
  CstSoundTicks++;
}

/* ---- What the scripts ask for (sound.c) ---------------------------------------------------------------------------------------- */

/* Around every change of the records: no tick comes in between. */
static void CstAsk( void) {
  Disable();
  CstSoundAsked = CstSoundTicks;
}

static void CstAsked( void) {
  Enable();
}

static void CstSlideTo( volatile struct CstSlide *slide, LONG volume, int ticks) {
  slide->target = volume;
  if( ticks <= 0) {
    slide->now = volume;
    slide->ticks = 0;
    return;
  }
  slide->step = (volume - slide->now) / ticks;
  slide->ticks = ticks;
}

BOOL CstSongOn( void) {
  return CstSong.on;
}

void CstSongStop( void) {
  CstAsk();
  if( CstSong.on) {
    CstSong.on = FALSE;
    CstChanged = CSTAUDIODMA;
  }
  CstAsked();
}

/* A song begins at a tick, in place of the one that plays: the player runs up to it here, silently. The samples that loop (the ambience)
   stop, the others keep their channels until they are over. FALSE: a song that does not loop is over by then. */
BOOL CstSongStart( void *score, void *bank, ULONG at, BOOL loops, ULONG looptick, LONG volume) {
  CstSongStop();
  if( !CstSoundRuns) return FALSE;
  for(int c=0; c<CSTSOUNDCHANNELS; c++) {
    CstSongRegs.channel[c].ac_ptr = CstSilence;
    CstSongRegs.channel[c].ac_len = 1;
    CstSongRegs.channel[c].ac_per = 428;
    CstSongRegs.channel[c].ac_vol = 0;
  }
  ULONG length = LspInit( score, bank, (UBYTE *) &CstSongStarts + 1);
  if( looptick >= length) looptick = 0;
  if( at >= length) {
    if( !loops || !length) return FALSE;
    at = looptick + (at - looptick) % (length - looptick);
  }
  for(ULONG t=0; t<at; t++) LspTick( CstSongRegs.channel);

  CstAsk();
  for(int c=0; c<CSTSOUNDCHANNELS; c++) {
    if( CstVoices[c].state != CSTVOICE_FREE && CstVoices[c].loops) CstVoices[c].state = CSTVOICE_STOP;
  }
  CstSong.loops = loops;
  CstSong.left = length - at;
  CstSong.looplength = length - looptick;
  CstSong.endswithfade = FALSE;
  CstSlideTo( &CstSong.volume, volume, 0);
  CstChanged = CSTAUDIODMA;
  CstSong.on = TRUE;
  CstAsked();
  return TRUE;
}

/* The song's volume slides; at silence the song is over. */
void CstSongFade( LONG volume, int ticks) {
  CstAsk();
  CstSlideTo( &CstSong.volume, volume, ticks);
  CstSong.endswithfade = volume == 0 && ticks > 0;
  CstAsked();
}

/* The ticks until a sample is over, counted from the second tick after the one that starts it: in the first the Copper has switched it on.
   (A sample has to last longer than a tick, or it is heard twice: Paula learns only then what comes after it. The build sees to it.) */
static ULONG CstVoiceTicks( ULONG bytes, UWORD period) {
  ULONG ticks = (bytes * period + CSTSOUNDLINE * 227) / CSTSOUNDTICKCLOCKS;
  return ticks ? ticks : 1;
}

/* A sample begins on a channel, in place of whatever plays there. */
void CstVoiceStart( int channel, UWORD *data, ULONG bytes, UWORD period, LONG volume, BOOL loops) {
  volatile struct CstVoice *voice = &CstVoices[channel];
  ULONG ticks = CstVoiceTicks( bytes, period);
  if( !CstSoundRuns) return;
  CstAsk();
  voice->data = data;
  voice->words = bytes >> 1;
  voice->period = period;
  voice->loops = loops;
  voice->left = ticks;
  CstSlideTo( &voice->volume, volume, 0);
  voice->state = CSTVOICE_START;
  CstAsked();
}

/* The volume of a sample slides wherever it plays. At silence it goes on: it can come back. */
void CstVoiceFade( const UWORD *data, LONG volume, int ticks) {
  CstAsk();
  for(int c=0; c<CSTSOUNDCHANNELS; c++) {
    volatile struct CstVoice *voice = &CstVoices[c];
    if( voice->state != CSTVOICE_FREE && voice->data == data) CstSlideTo( &voice->volume, volume, ticks);
  }
  CstAsked();
}

/* A sample stops wherever it plays. TRUE if it did play. */
BOOL CstVoiceStop( const UWORD *data) {
  BOOL played = FALSE;
  CstAsk();
  for(int c=0; c<CSTSOUNDCHANNELS; c++) {
    volatile struct CstVoice *voice = &CstVoices[c];
    if( voice->state == CSTVOICE_FREE || voice->data != data) continue;
    voice->state = CSTVOICE_STOP;
    played = TRUE;
  }
  CstAsked();
  return played;
}

/* The number of the tick that does (or did) what was asked for last, for the log: tools/amiga/soundcheck.py works out from it what has to
   be heard when. */
ULONG CstSoundAskedTick( void) {
  return CstSoundAsked;
}

/* To wait until a tick has done what was asked for last: then Paula does not read the memory of a sample or a song that was stopped or
   replaced. */
void CstSoundSettle( void) {
  while( CstSoundRuns && CstSoundTicks == CstSoundAsked) {
  }
}
