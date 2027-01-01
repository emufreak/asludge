// Songs and samples for the scripts: loads and frees their files, and asks the driver (custom_sound.c) to play them. The functions and
// their names are OpenSLUDGE's; what differs on the Amiga:
//   - There is one song at a time and no music channels: a new song replaces the one that plays (the channel argument is ignored).
//   - A file is made by the build (tools/amiga/soundfile.py) and has its settings in it: whether it loops, the speed of a sample, and the
//     one or two of Paula's channels that a song lends to sound effects.
//   - A sound that can't be played (missing, damaged, no memory) is silent, and the game goes on. The log says why.
//   - Volumes are 0 to 255 for the scripts, as in OpenSLUDGE, and 64 steps for Paula.

#include <exec/memory.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include "custom_sound.h"
#include "fileset.h"
#include "gamefile.h"
#include "moreio.h"
#include "sound.h"
#include "support/gcc8_c_support.h"

// The log of what is asked for, with the number of the driver's tick that does it: tools/amiga/soundcheck.py compares a recording with it
#define SOUNDLOG(text, ...) KPrintF ("SOUND: tick %ld: " text, (long) CstSoundAskedTick (), ## __VA_ARGS__)

// The head of a sound file. A song goes on with its score (LSPlayer's .lsmusic) and its samples (the .lsbank), a sample with its bytes.
struct soundHeader {
	ULONG magic;
	UBYTE version;
	UBYTE kind;
	UBYTE flags;
	UBYTE lends[2];			// a song: the channels for the first and for the second part of a sound effect
	UBYTE unused;
	UWORD period;			// a sample: Paula's period at its own pitch
	ULONG loopTick;			// a song that loops: the tick it goes back to
	ULONG scoreLength;
	ULONG dataLength;
};

#define SOUND_MAGIC 0x41534e44UL	// "ASND"
#define SOUND_VERSION 1
#define SOUND_MISSING 0			// the build had no file
#define SOUND_SONG 1
#define SOUND_SAMPLE 2
#define SOUND_LOOPS 1
#define SOUND_LENDS_NONE 255

#define SOUND_MAX_SAMPLE 131070UL	// what Paula plays at most
#define SOUND_MIN_PERIOD 124		// the shortest period that the audio DMA can serve
#define SOUND_MAX_PERIOD 3000		// slower, and Paula isn't done with the last two bytes when the Copper switches the channel on again
#define SOUND_CHIP_RESERVE 65536UL	// a sound doesn't take the last chip RAM: without a picture's or a costume's the engine stops

// A file in memory
struct soundFile {
	struct soundFile * next;
	int fileNumber;
	struct soundHeader head;
	UBYTE * score;			// any RAM
	UBYTE * data;			// chip RAM
};

static struct soundFile * soundFiles = NULL;
static struct soundFile * song = NULL;	// the song that was started last (CstSongOn says whether it still plays)

int defVol = 128;
int defSoundVol = 255;

static LONG paulaVolume (int v) {
	if (v <= 0) return 0;
	return v >= 255 ? CSTSOUNDFULL : (LONG) v << 14;
}

//----------------------------------------------------------------------
// Loading and freeing
//----------------------------------------------------------------------

static ULONG longAt (const UBYTE * p) {
	return ((ULONG) p[0] << 24) | ((ULONG) p[1] << 16) | ((ULONG) p[2] << 8) | p[3];
}

static ULONG wordAt (const UBYTE * p) {
	return ((ULONG) p[0] << 8) | p[1];
}

// LSPlayer runs into an illegal instruction on data it doesn't know and plays anything else, so a score is followed to its end here:
// every table fits, and every instrument lies in the bank. (The layout: LSPEncoder::ExportScore in LSPlayer's converter.)
static const char * scoreFault (const UBYTE * score, ULONG length, const UBYTE * bank, ULONG bankLength) {
	if (length < 48 || bankLength < 4) return "too short";
	if (longAt (score) != 0x4c535031UL) return "no LSPlayer song";
	if (longAt (score + 4) != longAt (bank)) return "the samples belong to another song";
	if (score[8] != 1 || score[9] < 30) return "made by another version of LSPConvert";
	if (score[10] || (score[11] & 4)) return "packed samples (-adpcm)";
	if (wordAt (score + 12) != 125) return "not converted with -fixed50hz";

	ULONG at = 24;
	ULONG instruments = wordAt (score + at);
	at += 2;
	if (! instruments || at + 12 * instruments + 2 > length) return "damaged (instruments)";
	while (instruments --) {
		if (longAt (score + at) + 2 * wordAt (score + at + 4) > bankLength) return "damaged (a sample)";
		if (longAt (score + at + 6) + 2 * wordAt (score + at + 10) > bankLength) return "damaged (a sample's loop)";
		at += 12;
	}
	at += 2 + 2 * wordAt (score + at);
	if (at + 2 > length) return "damaged (codes)";
	at += 2 + 8 * wordAt (score + at);
	if (at + 12 > length) return "damaged (positions)";
	ULONG words = longAt (score + at), byteLoop = longAt (score + at + 4), wordLoop = longAt (score + at + 8);
	at += 12;
	if ((words & 1) || words >= length - at || byteLoop >= length - at - words || (wordLoop & 1) || wordLoop > words) return "damaged (notes)";
	return NULL;
}

static const char * headerFault (const struct soundHeader * head, ULONG length) {
	if (head -> magic != SOUND_MAGIC || head -> version != SOUND_VERSION) return "no sound file of the build";
	if (head -> kind == SOUND_MISSING) return "missing in this build";
	if (head -> scoreLength > length || head -> dataLength > length
		|| sizeof (struct soundHeader) + head -> scoreLength + head -> dataLength != length) return "cut off";
	if (head -> kind == SOUND_SONG) {
		for (int i = 0; i < 2; i ++) {
			if (head -> lends[i] >= CSTSOUNDCHANNELS && head -> lends[i] != SOUND_LENDS_NONE) return "lends a channel that isn't there";
		}
		return NULL;
	}
	if (head -> kind != SOUND_SAMPLE) return "of an unknown kind";
	if (head -> dataLength < 2 || (head -> dataLength & 1) || head -> dataLength > SOUND_MAX_SAMPLE) return "too long or too short for Paula";
	if (head -> period < SOUND_MIN_PERIOD || head -> period > SOUND_MAX_PERIOD) return "too fast or too slow for Paula";
	return NULL;
}

static void freeSoundFile (struct soundFile * sound) {
	if (sound -> score) FreeVec (sound -> score);
	if (sound -> data) FreeVec (sound -> data);
	FreeVec (sound);
}

static UBYTE * soundMemory (ULONG length, ULONG kind) {
	if ((kind & MEMF_CHIP) && AvailMem (MEMF_CHIP) < length + SOUND_CHIP_RESERVE) return NULL;
	return AllocVec (length, kind);		// (not CstAllocVec, which ends the game when there is no memory)
}

// The open file's contents. Returns what is wrong with them, or NULL.
static const char * readSoundFile (struct soundFile * sound, ULONG length) {
	struct soundHeader * head = & sound -> head;
	if (length < sizeof (struct soundHeader) || GfRead (head, sizeof (struct soundHeader)) != sizeof (struct soundHeader)) return "no sound file of the build";
	const char * fault = headerFault (head, length);
	if (fault) return fault;

	if (head -> kind == SOUND_SONG) {
		sound -> score = soundMemory (head -> scoreLength, MEMF_ANY);
		if (! sound -> score) return "no memory";
		if (GfRead (sound -> score, head -> scoreLength) != head -> scoreLength) return "can't be read";
	}
	sound -> data = soundMemory (head -> dataLength, MEMF_CHIP);
	if (! sound -> data) return "no chip RAM";
	if (GfRead (sound -> data, head -> dataLength) != head -> dataLength) return "can't be read";
	return head -> kind == SOUND_SONG ? scoreFault (sound -> score, head -> scoreLength, sound -> data, head -> dataLength) : NULL;
}

static struct soundFile * findSound (int f) {
	struct soundFile * sound = soundFiles;
	while (sound && sound -> fileNumber != f) sound = sound -> next;
	return sound;
}

// The file in memory, loaded now if it isn't there. NULL (and a line in the log) if it can't be played.
static struct soundFile * getSound (int f) {
	struct soundFile * sound = findSound (f);
	if (sound) return sound;

	sound = AllocVec (sizeof (struct soundFile), MEMF_ANY | MEMF_CLEAR);
	if (! sound) return NULL;
	sound -> fileNumber = f;
	const char * fault = readSoundFile (sound, openFileFromNum (f));
	finishAccess ();
	if (fault) {
		KPrintF ("SOUND: file %ld stays silent: %s", (long) f, fault);
		freeSoundFile (sound);
		return NULL;
	}
	sound -> next = soundFiles;
	soundFiles = sound;
	KPrintF ("SOUND: file %ld loaded, %ld bytes of chip RAM", (long) f, (long) sound -> head.dataLength);
	return sound;
}

int cacheSound (int f) {
	getSound (f);
	return 0;
}

void stopMOD (int i) {
	if (! CstSongOn ()) return;
	CstSongStop ();
	SOUNDLOG ("the song stops");
}

// Stops a file wherever it plays
static void stopSoundFile (struct soundFile * sound) {
	if (sound -> head.kind == SOUND_SAMPLE) {
		if (CstVoiceStop ((UWORD *) sound -> data)) SOUNDLOG ("file %ld stops", (long) sound -> fileNumber);
	} else if (sound == song) {
		stopMOD (0);
	}
}

void huntKillFreeSound (int filenum) {
	struct soundFile ** link = & soundFiles;
	while (*link && (*link) -> fileNumber != filenum) link = & (*link) -> next;
	struct soundFile * sound = *link;
	if (! sound) return;

	*link = sound -> next;
	stopSoundFile (sound);
	CstSoundSettle ();		// (also when it has just been replaced or stopped: until the next tick Paula still reads it)
	if (sound == song) song = NULL;
	freeSoundFile (sound);
}

void huntKillSound (int filenum) {
	struct soundFile * sound = findSound (filenum);
	if (sound) stopSoundFile (sound);
}

//----------------------------------------------------------------------
// Songs
//----------------------------------------------------------------------

// fromTrack is the tick (1/50 s) the song starts at
BOOL playMOD (int f, int a, int fromTrack) {
	struct soundFile * sound = getSound (f);
	stopMOD (0);			// the old song is over in any case
	if (! sound || sound -> head.kind != SOUND_SONG) return FALSE;
	if (! CstSongStart (sound -> score, sound -> data, fromTrack < 0 ? 0 : fromTrack, sound -> head.flags & SOUND_LOOPS,
			sound -> head.loopTick, paulaVolume (defVol))) {
		KPrintF ("SOUND: song %ld is over at %ld", (long) f, (long) fromTrack);
		return FALSE;
	}
	song = sound;
	SOUNDLOG ("song %ld from %ld, volume %ld", (long) f, (long) fromTrack, (long) defVol);
	return TRUE;
}

BOOL musicIsPlaying () {
	return CstSongOn ();
}

// The song's volume slides to v; at 0 the song is over
void fadeMOD (int v, int ticks) {
	if (! CstSongOn ()) return;
	if (v <= 0 && ticks <= 0) {
		stopMOD (0);
		return;
	}
	CstSongFade (paulaVolume (v), ticks);
	SOUNDLOG ("the song slides to volume %ld in %ld", (long) v, (long) ticks);
}

// At 0 the song goes on, silently
void setMusicVolume (int a, int v) {
	CstSongFade (paulaVolume (v), 0);
	SOUNDLOG ("the song slides to volume %ld in 0", (long) v);
}

void setDefaultMusicVolume (int v) {
	defVol = v;
}

//----------------------------------------------------------------------
// Samples
//----------------------------------------------------------------------

// The channel for a part of a sound effect: the one the script names, or while a song plays the one the song lends. -1: none
static int channelFor (int part, int channel) {
	if (CstSongOn ()) {
		UBYTE lent = song -> head.lends[part == 2 ? 1 : 0];
		return lent == SOUND_LENDS_NONE ? -1 : lent;
	}
	return channel >= 0 && channel < CSTSOUNDCHANNELS ? channel : -1;
}

static UWORD periodAtPitch (UWORD period, int pitch) {
	ULONG p = pitch > 0 ? (ULONG) period * 100 / pitch : period;
	return p < SOUND_MIN_PERIOD ? SOUND_MIN_PERIOD : p > SOUND_MAX_PERIOD ? SOUND_MAX_PERIOD : p;
}

static BOOL playSample (int f, int part, int channel, int v, int pitch, BOOL loops) {
	struct soundFile * sound = getSound (f);
	if (! sound || sound -> head.kind != SOUND_SAMPLE) return FALSE;
	if (sound -> head.flags & SOUND_LOOPS) loops = TRUE;
	if (loops && CstSongOn ()) return FALSE;	// the song has all four channels, and a loop would never give one back
	channel = channelFor (part, channel);
	if (channel < 0) return FALSE;

	UWORD period = periodAtPitch (sound -> head.period, pitch);
	CstVoiceStart (channel, (UWORD *) sound -> data, sound -> head.dataLength, period, paulaVolume (v), loops);
	SOUNDLOG ("file %ld on channel %ld, volume %ld, period %ld", (long) f, (long) channel, (long) v, (long) period);
	return TRUE;
}

// part: 1, or 2 for the second of two sounds that belong together (a song may lend a channel for it, too); pitch in percent
BOOL playSoundOn (int f, int part, int channel, int v, int pitch) {
	return playSample (f, part, channel, v, pitch, FALSE);
}

// Without a channel an effect goes to channel 3 and a loop to channel 0 (the channel plan's layout without music)
BOOL startSound (int f, BOOL loopy) {
	return playSample (f, 1, loopy ? 0 : 3, defSoundVol, 100, loopy);
}

// A sample's volume slides to v wherever it plays. At 0 it goes on, silently
void fadeSound (int f, int v, int ticks) {
	struct soundFile * sound = findSound (f);
	if (! sound || sound -> head.kind != SOUND_SAMPLE) return;
	CstVoiceFade ((UWORD *) sound -> data, paulaVolume (v), ticks);
	SOUNDLOG ("file %ld slides to volume %ld in %ld", (long) f, (long) v, (long) ticks);
}

void setSoundVolume (int a, int v) {
	fadeSound (a, v, 0);
}

void setDefaultSoundVolume (int v) {
	defSoundVol = v;
}

// Not on the Amiga: a loop is the whole sample
void setSoundLoop (int a, int s, int e) {
}

void playSoundList(struct soundList *s) {
}

//----------------------------------------------------------------------
// Saved games (stage 5 of the audio plan: what plays)
//----------------------------------------------------------------------

void loadSounds (BPTR fp) {
	while (FGetC (fp)) {
		get2bytes (fp);
		get2bytes (fp);
	}

	defSoundVol = get2bytes (fp);
	defVol = get2bytes (fp);
}

void saveSounds (BPTR fp) {
	FPutC (fp,0);
	put2bytes (defSoundVol, fp);
	put2bytes (defVol, fp);
}
