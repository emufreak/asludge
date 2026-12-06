#include <proto/dos.h>
#include <proto/exec.h>
#include <hardware/custom.h>

#include "backdrop.h"
#include "custom.h"
#include "custom_input.h"
#include "fileset.h"
#include "floor.h"
#include "language.h"
#include "support/gcc8_c_support.h"
#include "main_sludge.h"
#include "objtypes.h"
#include "people.h"
#include "statusba.h"
#include "graphics.h"
#include "stringy.h"
#include "helpers.h"
#include "moreio.h"
#include "sludger.h"
#include "talk.h"
#include "variable.h"
#include "profile.h"
#ifdef PROFILE
extern int numUserFunc;
#endif

#define PATHSLASH '/'
#define MAX_PATH        1024          // maximum size of a path name
int realWinWidth = 640, realWinHeight = 480;

extern struct settingsStruct gameSettings;
extern FLOAT cameraZoom;
extern int specialSettings;
extern struct variableStack ** noStack;
extern volatile UWORD FrameCounter;

int dialogValue = 0;

char * gameName = NULL;
char * gamePath = NULL;
char *bundleFolder;
int weAreDoneSoQuit;

int main_sludge(int argc, char *argv[])
{
#ifdef PROFILE
	KPrintF("PROF: code starts at %lx\n", (long) &main_sludge);
	ProfStackFill ();
#endif

	/* Dimensions of our window. */
	//AMIGA TODO: Maybe remove as there will be no windowed mode
    winWidth = 320;
    winHeight = 256;

	char * sludgeFile;

	if(argc == 0) {
		bundleFolder = copyString("game/");
	} else {
		bundleFolder = copyString(argv[0]);
	}

	int lastSlash = -1;
	for (int i = 0; bundleFolder[i]; i ++) {
		if (bundleFolder[i] == PATHSLASH) lastSlash = i;
	}
	bundleFolder[lastSlash+1] = NULL;

	if (argc > 1) {
		sludgeFile = argv[argc - 1];
	} else {
		sludgeFile = joinStrings (bundleFolder, "gamedata.slg");
		if (! ( fileExists (sludgeFile) ) ) {
			CstFreeVec(sludgeFile);
			sludgeFile = joinStrings (bundleFolder, "gamedata");
		}
	}



	//AMIGA TODO: Show arguments
	/*if (! parseCmdlineParameters(argc, argv) && !(sludgeFile) ) {
		printCmdlineUsage();
		return 0;
	}*/
	if (! fileExists(sludgeFile) ) {
		Write(Output(), (APTR)"Game file not found.\n", 21);
		KPrintF("Game file not found.\n");
		//AMIGA TODO: Show arguments
		//printCmdlineUsage();
		return 0;
	}

	KPrintF("Setgamefilepath\n");
	setGameFilePath (sludgeFile);
	if (! initSludge (sludgeFile)) return 0;

	if( winWidth != 320 || winHeight != 256) {
		KPrintF("This Screen Format is currently unsupported on Amiga. Only PAL Lowres supported atm. winWidth and winHeight will be reseted.");
		winWidth = 320;
		winHeight = 256;
	}

	KPrintF("Resizing Backdrop\n");
	if (! resizeBackdrop (winWidth, winHeight)) {
		KPrintF("Couldn't allocate memory for backdrop");
		return FALSE;
	}

	KPrintF("Init People\n");
	if (! initPeople ())
	{
		KPrintF("Couldn't initialise people stuff");
		return FALSE;
	}

	KPrintF("Init Floor\n");
	if (! initFloor ())
	{
		KPrintF("Couldn't initialise floor stuff");

		return FALSE;
	}

	KPrintF("Init Objecttype\n");
	if (! initObjectTypes ())
	{
		KPrintF("Couldn't initialise object type stuff");
		return FALSE;
	}

	KPrintF("Init speech\n");
	initSpeech ();
	KPrintF("Init status bar\n");
	initStatusBar ();

	KPrintF("Get numbered string\n");
	gameName = getNumberedString(1);
	//initSoundStuff (hMainWindow); Todo Amiga: Maybe move soundstuff here
	KPrintF("Start new function num\n");
	startNewFunctionNum (0, 0, NULL, noStack, TRUE);
#ifdef PROFILE
	ProfInit (numUserFunc);
#endif

	CsiOpenKeyboard ();
	KPrintF("Starting main loop");

	volatile struct Custom *custom = (struct Custom*)0xdff000;
	weAreDoneSoQuit = 0;
	//WaitVbl();
	FrameCounter = 0;

	while ( !weAreDoneSoQuit ) {
		//custom->color[0] = 0xf00;
		PROF_ENTER (PFC_DISPLAY);
		sludgeDisplay ();
		PROF_LEAVE ();
		CsiCheckInput();
		walkAllPeople();
		handleInput();
		//custom->color[0] = 0x000;
		//WaitVbl();
        CstFrameStats (FrameCounter > 0);
        CstCountFrame ();   // the frames per second that getFramesPerSecond () returns
        FrameCounter = 2;
		PROF_ENTER (PFC_WAIT);
		while( FrameCounter < gameSettings.refreshRate)
		{
		}
		if( FrameCounter > gameSettings.refreshRate)
		{
			KPrintF("Framerate too slow\n");
		}
		volatile ULONG vpos=*(volatile ULONG*)0xDFF004;
		vpos&=0x1ff00;

		/*if(vpos<(300<<8) || vpos>(301<<8)) {
			KPrintF("Waiting for VBlank\n");
			int test[1];
			test[0] = AvailMem(MEMF_PUBLIC);
			KPrintF("Other Mem available: %ld\n", test[0]);
			test[0] = AvailMem(MEMF_CHIP);
			KPrintF("Chip Mem available: %ld\n", test[0]);
			test[0] = AvailMem(MEMF_LARGEST);
			KPrintF("Largest Mem Block available: %ld\n", test[0]);
		} */
		/* Any line from 300 to the end of the frame will do. The interrupt is on line 301, and what the system does in it and behind it
		   can bring the CPU back after that line: a window of lines 300 and 301 alone made the loop wait a whole frame then. */
		while(vpos<(300<<8)) {
			vpos=*(volatile ULONG*)0xDFF004;
			vpos&=0x1ff00;
		}
		CstApplySplits ();   // the Copper splits that changed in this pass are written now, with the Copper done with its list (custom.c)

		PROF_LEAVE ();
		FrameCounter = 0;
	}
	//Amiga Cleanup
	CsiCloseKeyboard ();
	CstFreeVec(sludgeFile);
}

void setGameFilePath (char * f) {
	char currentDir[1000];

	if (!GetCurrentDirName( currentDir, 998)) {
		KPrintF("setGameFilePath:  current directory.\n");
	}

	int got = -1, a;

	for (a = 0; f[a]; a ++) {
		if (f[a] == PATHSLASH) got = a;
	}

	if (got != -1) {
		f[got] = 0;
		BPTR lock = Lock(f, ACCESS_READ);
		if (!CurrentDir(lock)) {
			KPrintF("setGameFilePath:: Failed changing to directory %s\n", f);
		}
		f[got] = PATHSLASH;
	}

	gamePath = CstAllocVec(400, MEMF_ANY);
	if (gamePath==0) {
		KPrintF("setGameFilePath: Can't reserve memory for game directory.\n");
		return;
	}

	BPTR lock = Lock(gamePath, ACCESS_READ);
	if (! CurrentDir(lock)) {
		KPrintF("setGameFilePath: Can't get game directory.\n");
	}

	lock = Lock(currentDir, ACCESS_READ);
	if (!CurrentDir(lock)) {
		KPrintF("setGameFilePath: Failed changing to directory %s\n", currentDir);
	}

	//Free Mem
	if (gamePath != 0) CstFreeVec(gamePath);
}

void amiga_quit()
{
	if( bundleFolder != 0) CstFreeVec(bundleFolder);
}