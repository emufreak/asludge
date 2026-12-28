#include <proto/dos.h>

#include "backdrop.h"
#include "custom.h"
#include "errors.h"
#include "fileset.h"
#include "floor.h"
#include "fonttext.h"
#include "language.h"
#include "moreio.h"
#include "loadsave.h"
#include "objtypes.h"
#include "people.h"
#include "region.h"
#include "sludger.h"
#include "sound_nosound.h"
#include "statusba.h"
#include "support/gcc8_c_support.h"
#include "talk.h"
#include "variable.h"
#include "version.h"
#include "zbuffer.h"

//----------------------------------------------------------------------
// From elsewhere
//----------------------------------------------------------------------

extern struct loadedFunction * allRunningFunctions;		// In sludger.cpp
extern BOOL allowAnyFilename;
extern unsigned char brightnessLevel;					// "	"	"
extern int cameraX, cameraY;
extern FLOAT cameraZoom;
extern BOOL captureAllKeys;
extern struct flor * currentFloor;						// In floor.cpp
extern unsigned char fadeMode;							// In transition.cpp
extern FILETIME fileTime;								// In sludger.cpp
extern short fontSpace;									// in fonttext.cpp
extern char * fontOrderString;							// "	"	"
extern struct variable * globalVars;					// In sludger.cpp
extern int languageNum;
extern int lightMapNumber;								// In backdrop.cpp
extern int loadedFontNum, fontHeight, fontTableSize;	// In fonttext.cpp
extern struct personaAnimation * mouseCursorAnim;		// In cursor.cpp
extern int mouseCursorFrameNum;							// "	"	"
extern int numGlobals;									// In sludger.cpp
extern struct parallaxLayer * parallaxStuff;				//		"
extern unsigned short saveEncoding;						// in savedata.cpp
extern struct speechStruct * speech;					// In talk.cpp
extern int speechMode;									// "	"	"
extern char * typeName[];								// In variable.cpp
extern struct zBufferData *zBuffer;						// In zbuffer.cpp
extern int zBufferNr;									// In zbuffer.cpp

//----------------------------------------------------------------------
// Globals (so we know what's saved already and what's a reference
//----------------------------------------------------------------------

struct stackLibrary {
	struct stackHandler * stack;
	struct stackLibrary * next;
};

int stackLibTotal = 0;
struct stackLibrary * stackLib = NULL;

void clearStackLib () {
	struct stackLibrary * k;
	while (stackLib) {
		k = stackLib;
		stackLib = stackLib -> next;
		CstFreeVec(k);
	}
	stackLibTotal = 0;
}

//----------------------------------------------------------------------
// For saving and loading functions
//----------------------------------------------------------------------

//----------------------------------------------------------------------
// Load everything
//----------------------------------------------------------------------

int ssgVersion;

/* A stack that the file holds once and refers to again by its number (saveStackRef numbers them 1, 2, ... in the order they were
   written, the newest at the head of the library). The walk must not move the head: the original moved stackLib itself, so every
   stack newer than the one found was lost to the references after it, which then got the wrong stack or ran off the end of the list
   (OpenSLUDGE 2.3.1 too: a game whose records share stacks, as the Telwynium's do, loaded wrong data or crashed; wiki/engine/
   opensludge-builtins-logic.md). */
struct stackHandler * getStackFromLibrary (int n) {
	struct stackLibrary * s = stackLib;
	n = stackLibTotal - n;
	while (n && s) {
		s = s -> next;
		n --;
	}
	if (! s) {
		KPrintF("getStackFromLibrary: no stack %ld in a library of %ld", (long) (stackLibTotal - n), (long) stackLibTotal);
		return NULL;
	}
	return s -> stack;
}

struct loadedFunction * loadFunction (BPTR fp) {
	int a;

	// Reserve memory...

	unsigned int originalNumber = get2bytes (fp);
	struct loadedFunction *buildFunc = loadFunctionCode (originalNumber);

	buildFunc -> originalNumber = originalNumber;
	buildFunc -> calledBy = NULL;
	if (FGetC (fp)) {
		buildFunc -> calledBy = loadFunction (fp);
		if (! buildFunc -> calledBy) return NULL;
	}

	buildFunc -> timeLeft = get4bytes (fp);
	buildFunc -> runThisLine = get2bytes (fp);
	buildFunc -> freezerLevel = 0;
	buildFunc -> cancelMe = FGetC (fp);
	buildFunc -> returnSomething = FGetC (fp);
	buildFunc -> isSpeech = FGetC (fp);
	buildFunc -> unloaded = 0;
	loadVariable (&buildFunc -> reg, fp);

	buildFunc -> stack = loadStack (fp, NULL);

	for (a = 0; a < buildFunc -> numLocals; a ++) {
		loadVariable (& (buildFunc -> localVars[a]), fp);
	}

	return buildFunc;
}

/* Is the file a saved game of this game file? Its header holds the time stamp of the game file it was saved from (the compiler's): a
   game file built since (another version of the game) numbers its functions, variables and objects otherwise, and the loaded game would
   run them crossed. OpenSLUDGE refuses such a file with a fatal error; ASludge read the stamp and never looked at it (2026-12-15). The
   built-in loadGame asks this before it loads: a file that does not fit loads nothing, and the game goes on. */
BOOL savedGameFits (char * fname) {
	int version;
	FILETIME saved;
	BPTR fp = openAndVerify (fname, 'S', 'A', ERROR_GAME_LOAD_NO, &version);
	if (fp == NULL) return FALSE;
	LONG got = FRead (fp, &saved, sizeof (FILETIME), 1);
	Close (fp);
	if (got != 1 || saved.dwLowDateTime != fileTime.dwLowDateTime || saved.dwHighDateTime != fileTime.dwHighDateTime) {
		KPrintF ("loadGame: %s was saved from another version of the game file: not loaded", fname);
		return FALSE;
	}
	return TRUE;
}

BOOL loadGame (char * fname) {
	BPTR fp;
	FILETIME savedGameTime;
	int a;

	/* Every thread of the game that goes, with the functions that called it: abortFunction takes the whole chain and empties a stack
	   that a paused expression left. finishFunction (before 2026-12-15) took only the innermost function and refused one with a stack:
	   the callers stayed with their variables, marked as running in the function cache for good (14 KB of chip RAM a load). */
	while (allRunningFunctions) abortFunction (allRunningFunctions);

	fp = openAndVerify (fname, 'S', 'A', ERROR_GAME_LOAD_NO, &ssgVersion);
	if (fp == NULL) return FALSE;

	CstLoadReset ();		// the saved areas, splits and fades of the picture that goes (custom.c)
	struct persona * costumesBefore = takeCostumeList ();	// freed once the loaded game holds its own (people.c)

	KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
		AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

	LONG bytes_read = FRead( fp, &savedGameTime, sizeof (FILETIME), 1);

	if (bytes_read != 1) {
		KPrintF("Reading error in loadGame.\n");
	}

	// DON'T ADD ANYTHING NEW BEFORE THIS POINT!

	allowAnyFilename = FGetC (fp);
	captureAllKeys = FGetC (fp);
	FGetC (fp); // updateDisplay (part of movie playing)

	BOOL fontLoaded = FGetC (fp);
	if (fontLoaded) {		// (without one the number and the order were never read: loadFont took what the stack held)
		int fontNum = get2bytes (fp);
		int h = get2bytes (fp);
		char * charOrder = readString(fp);
		loadFont (fontNum, charOrder, h);
		CstFreeVec(charOrder);
	}

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

	fontSpace = getSigned (fp);

	killAllPeople ();
	killAllRegions ();

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

	int camerX = get2bytes (fp);
	int camerY = get2bytes (fp);
	FLOAT camerZ;
	camerZ = getFloat(fp);

	brightnessLevel = FGetC (fp);

	loadHandlers (fp);

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

    loadRegions (fp);

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

	deleteAnim(mouseCursorAnim);
	mouseCursorAnim = CstAllocVec( sizeof( struct personaAnimation), MEMF_ANY | MEMF_CLEAR);	// cleared: the pointer is drawn while loadAnim reads the bank (CsiKeepPointer)
	if (! mouseCursorAnim) {
		KPrintF("loadGame: Cannot allocate memory");
		return FALSE;
    }

	if (! loadAnim (mouseCursorAnim, fp)) {
		KPrintF("loadGame: Cannot load anim");
		deleteAnim(mouseCursorAnim);
		mouseCursorAnim = NULL;
		return FALSE;
	}
	mouseCursorFrameNum = get2bytes (fp);

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));
    KPrintF("loadGame: Loading functions\n");

	struct loadedFunction * rFunc;
	struct loadedFunction * * buildList = &allRunningFunctions;

	int countFunctions = get2bytes (fp);
	while (countFunctions --) {
		rFunc = loadFunction (fp);
		rFunc -> next = NULL;
		(* buildList) = rFunc;
		buildList = & (rFunc -> next);
	}

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

    KPrintF("loadGame: Loading global variables\n");
	for (a = 0; a < numGlobals; a ++) {
		unlinkVar (&globalVars[a]);
		loadVariable (& globalVars[a], fp);
	}

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

    KPrintF("loadGame: Loading people\n");
	loadPeople (fp);

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

    KPrintF("loadGame: Loading floor\n");
	if (FGetC (fp)) {
		if (! setFloor (get2bytes (fp))) return FALSE;
	} else setFloorNull ();

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

    KPrintF("loadGame: Loading zbuffer\n");
	if (FGetC (fp)) {
		if (! restoreZBuffer (fp)) return FALSE;
	} else {
		killZBuffer ();		// (the saved game had none: the panels of the room that goes must not stay)
	}

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

    KPrintF("loadGame: Loading speech, status bars and sounds\n");
	speechMode = FGetC (fp);
	fadeMode = FGetC (fp);
	loadSpeech (speech, fp);
	loadStatusBars (fp);
	loadSounds (fp);

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

    KPrintF("loadGame: Loading save encoding\n");
	saveEncoding = get2bytes (fp);

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));
	// Read parallax layers
	while (FGetC (fp)) {
		int im = get2bytes (fp);
		int fx = get2bytes (fp);
		int fy = get2bytes (fp);

		//if (! loadParallax (im, fx, fy)) return FALSE; Todo Amigize this?
	}

    int selectedLanguage = FGetC (fp);
    if (selectedLanguage != languageNum) {
        // Load the saved language!
        languageNum = selectedLanguage;
        setFileIndices (NULL, gameSettings.numLanguages, languageNum);
    }

	nosnapshot ();
	if (FGetC (fp)) {
		if (! restoreSnapshot (fp)) return FALSE;
	}

	// The Amiga additions (2026-12-15): the saved areas, splits and fade settings, and the hit margins
	if (! CstLoadAdditions (fp)) return FALSE;
	loadHitMargins (fp);

    KPrintF("loadGame START - Chip: %ld  Fast: %ld  Largest: %ld\n",
	AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

	Close (fp);
	clearStackLib ();
	freeCostumeList (costumesBefore);
	CstPictureChanged ();		// (the persons are all new: none of the screen buffers holds them)

	cameraX = camerX;
	cameraY = camerY;
	cameraZoom = camerZ;

	KPrintF("loadGame END   - Chip: %ld  Fast: %ld  Largest: %ld\n",
		AvailMem(MEMF_CHIP), AvailMem(MEMF_FAST), AvailMem(MEMF_LARGEST));

	return TRUE;
}

void saveFunction (struct loadedFunction * fun, BPTR fp) {
	int a;
	put2bytes (fun -> originalNumber, fp);
	if (fun -> calledBy) {
		FPutC (fp, 1);
		saveFunction (fun -> calledBy, fp);
	} else {
		FPutC (fp, 0);
	}
	put4bytes (fun -> timeLeft, fp);
	put2bytes (fun -> runThisLine, fp);
	FPutC (fp, fun -> cancelMe);
	FPutC (fp, fun -> returnSomething);
	FPutC (fp, fun -> isSpeech);
	saveVariable (&fun -> reg, fp);

	if (fun -> freezerLevel) {
		KPrintF(ERROR_GAME_SAVE_FROZEN);
	}
	saveStack (fun -> stack, fp);
	for (a = 0; a < fun -> numLocals; a ++) {
		saveVariable (& (fun -> localVars[a]), fp);
	}
}

BOOL saveGame (char * fname) {
	int a;

	BPTR fp = Open( fname, MODE_NEWFILE);
	if (fp == NULL) {
		KPrintF("saveGame: Cannot create file");
		return FALSE;
	}

	FWrite( fp, &"SLUDSA", 1, 6);
	FPutC (fp, 0);
	FPutC (fp, 0);
	FPutC (fp, MAJOR_VERSION);
	FPutC (fp, MINOR_VERSION);

	FWrite( fp, &fileTime, sizeof(FILETIME), 1);
	// DON'T ADD ANYTHING NEW BEFORE THIS POINT!

	FPutC (fp, allowAnyFilename);
	FPutC (fp, captureAllKeys);
	FPutC (fp, TRUE); // updateDisplay
	FPutC (fp, fontTableSize>0);

	if (fontTableSize>0) {
		put2bytes (loadedFontNum, fp);
		put2bytes (fontHeight, fp);
		writeString(fontOrderString, fp);
	}
	putSigned (fontSpace, fp);

	// Save backdrop
	put2bytes (cameraX, fp);
	put2bytes (cameraY, fp);
	putFloat(cameraZoom, fp);

	FPutC (fp, brightnessLevel);

	// Save event handlers
	saveHandlers (fp);

	// Save regions
	saveRegions (fp);

	saveAnim (mouseCursorAnim, fp);
	put2bytes (mouseCursorFrameNum, fp);

	// Save functions
	struct loadedFunction * thisFunction = allRunningFunctions;
	int countFunctions = 0;
	while (thisFunction) {
		countFunctions ++;
		thisFunction = thisFunction -> next;
	}
	put2bytes (countFunctions, fp);

	thisFunction = allRunningFunctions;
	while (thisFunction) {
		saveFunction (thisFunction, fp);
		thisFunction = thisFunction -> next;
	}

	for (a = 0; a < numGlobals; a ++) {
		saveVariable (& globalVars[a], fp);
	}

	savePeople (fp);

	if (currentFloor -> numPolygons) {
		FPutC (fp, 1);
		put2bytes (currentFloor -> originalNum, fp);
	} else FPutC (fp, 0);

    saveZBuffer(fp);

	FPutC (fp, speechMode);
	FPutC (fp, fadeMode);
	saveSpeech (speech, fp);
	saveStatusBars (fp);
	saveSounds (fp);

	put2bytes (saveEncoding, fp);

	saveParallaxRecursive (parallaxStuff, fp);
	FPutC (fp, 0);

	FPutC(fp, languageNum);	// Selected language

    saveSnapshot(fp);

	// The Amiga additions (2026-12-15): loadGame reads them in this order
	CstSaveAdditions (fp);
	saveHitMargins (fp);

	Close(fp);
	clearStackLib ();
	return TRUE;
}

struct variableStack * loadStack (BPTR fp, struct variableStack ** last) {
	int elements = get2bytes (fp);
	int a;
	struct variableStack * first = NULL;
	struct variableStack * * changeMe = & first;

	for (a = 0; a < elements; a ++) {
		struct variableStack * nS = CstAllocVec(sizeof( struct variableStack),MEMF_ANY);
		if (!(nS)) {
			KPrintF("Cannot allocate memory for stackhandler");
			return NULL;
		}
		loadVariable (& (nS -> thisVar), fp);
		if (last && a == elements - 1)
		{
			*last = nS;
		}
		nS -> next = NULL;
		(* changeMe) = nS;
		changeMe = & (nS -> next);
	}

	return first;
}

struct stackHandler * loadStackRef (BPTR fp) {
	struct stackHandler * nsh;

	if (FGetC (fp)) {	// It's one we've loaded already...
		nsh = getStackFromLibrary (get2bytes (fp));
		if (! nsh) return NULL;
		nsh -> timesUsed ++;
	} else {

		// Load the new stack

		nsh = CstAllocVec( sizeof( struct stackHandler),MEMF_ANY);
		if (!nsh) {
			KPrintF("Cannot allocate memory for stackhandler");
			return NULL;
		}
		nsh -> last = NULL;
		nsh -> first = loadStack (fp, & nsh->last);
		nsh -> timesUsed = 1;
		// Add it to the library of loaded stacks

		struct stackLibrary * s = CstAllocVec(sizeof( struct stackLibrary),MEMF_ANY);
		if (!s) {
			KPrintF("Cannot allocate memory for stackhandler");
			return NULL;
		}
		s -> stack = nsh;
		s -> next = stackLib;
		stackLib = s;
		stackLibTotal ++;
	}
	return nsh;
}

//----------------------------------------------------------------------
// For saving and loading stacks...
//----------------------------------------------------------------------

void saveStack (struct variableStack * vs, BPTR fp) {
	int elements = 0;
	int a;

	struct variableStack * search = vs;
	while (search) {
		elements ++;
		search = search -> next;
	}

	put2bytes (elements, fp);
	search = vs;
	for (a = 0; a < elements; a ++) {
		saveVariable (& search -> thisVar, fp);
		search = search -> next;
	}
}


BOOL saveStackRef (struct stackHandler * vs, BPTR fp) {
	struct stackLibrary * s = stackLib;
	int a = 0;
	while (s) {
		if (s -> stack == vs) {
			FPutC (fp, 1);
			put2bytes (stackLibTotal - a, fp);
			return TRUE;
		}
		s = s -> next;
		a ++;
	}
	FPutC (fp, 0);
	saveStack (vs -> first, fp);
	s = CstAllocVec( sizeof(struct stackLibrary), MEMF_ANY);
	stackLibTotal ++;
	if (! s) {
		KPrintF("saveStackRef: Cannot allocate memory");
		return FALSE;
	}
	s -> next = stackLib;
	s -> stack = vs;
	stackLib = s;
	return TRUE;
}

BOOL saveVariable (struct variable * from, BPTR fp)
{
	FPutC (fp,from -> varType);
	switch (from -> varType) {
		case SVT_INT:
		case SVT_FUNC:
		case SVT_BUILT:
		case SVT_FILE:
		case SVT_OBJTYPE:
		put4bytes (from -> varData.intValue, fp);
		return TRUE;

		case SVT_STRING:
		writeString (from -> varData.theString, fp);
		return TRUE;

		case SVT_STACK:
		return saveStackRef (from -> varData.theStack, fp);

		case SVT_COSTUME:
		saveCostume (from -> varData.costumeHandler, fp);
		return FALSE;

		case SVT_ANIM:
		saveAnim (from -> varData.animHandler, fp);
		return FALSE;

		case SVT_NULL:
		return FALSE;

		default:
		KPrintF("Can't save variables of this type:",
					(from->varType < SVT_NUM_TYPES) ?
						typeName[from->varType] :
						"bad ID");
	}
	return TRUE;
}