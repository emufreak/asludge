#include <proto/exec.h>
#include <proto/dos.h>
#include <hardware/custom.h>

#include "custom.h"
#include "custom_input.h"
#include "sludger.h"
#include "builtin.h"
#include "errors.h"
#include "fileset.h"
#include "gamefile.h"
#include "graphics.h"
#include "loadsave.h"
#include "language.h"
#include "moreio.h"
#include "people.h"
#include "region.h"
#include "statusba.h"
#include "stringy.h"
#include "support/gcc8_c_support.h"
#include "talk.h"
#include "variable.h"
#include "version.h"
#include "profile.h"

/* How many functions the script has run are kept for the next call (a list searched one by one). It was 10; the core calls a hundred
   different functions for one click, so most calls read the function again from the game file. 64 is where Road stops gaining: the
   hover, a take and a box are as quick as with 128 or 256, which cost 50 and 190 KB of chip RAM more (wiki/queries/a3e-speed-2.md). */
#ifndef CACHEFUNCTIONMAX
#define CACHEFUNCTIONMAX 64
#endif
#ifdef PROFILE
ULONG fnHits = 0, fnMisses = 0, fnEvictions = 0, fnCapacity = CACHEFUNCTIONMAX;
#endif

extern int varfadeIn;
extern int varfadeOut;
extern int desiredfps;
extern int dialogValue;
extern struct screenRegion * overRegion;
extern struct personaAnimation * mouseCursorAnim;

struct eventHandlers mainHandlers;

char * * allBIFNames = NULL;
#ifndef DISABLEFUNCTIONCACHE
struct cachedFunction *allCachedFunctions = NULL;
struct cachedFunction *lastCachedFunction = NULL;
int numCachedFunctions = 0;
#endif
char * * allResourceNames = NULL;
unsigned char brightnessLevel = 255;
struct loadedFunction * allRunningFunctions = NULL;
struct loadedFunction * cutFunction = NULL;		// the function that a long script pass was cut in, NULL when the pass ran to its end
extern volatile UWORD FrameCounter;
char * * allUserFunc = NULL;
BOOL captureAllKeys = FALSE;
struct eventHandlers * currentEvents = & mainHandlers;
FILETIME fileTime;
int gameVersion;
extern struct loadedFunction * saverFunc;
struct variable * globalVars;
struct inputType input;
int languageNum = -1;
int lastFramesPerSecond = -1;
struct screenRegion * lastRegion = NULL;
char * loadNow = NULL;
struct variableStack ** noStack = NULL;
int numBIFNames = 0;
int numGlobals;
int numResourceNames = 0;
int numUserFunc = 0;
int specialSettings;

void abortFunction (struct loadedFunction * fun) {
	KPrintF("abortFunction %d started\n", &fun->originalNumber);
	int a;

	pauseFunction (fun);
	while (fun -> stack) trimStack (&fun -> stack);
	//CstFreeVec( fun -> compiledLines);
	for (a = 0; a < fun -> numLocals; a ++) unlinkVar (&(fun -> localVars[a]));
	if( fun -> numLocals > 0) {
		CstFreeVec(fun -> localVars);
	}

	unlinkVar (&fun -> reg);
	if (fun -> calledBy) abortFunction (fun -> calledBy);
	fun->unloaded = 1;

	KPrintF("abortFunction finished\n");
}

int cancelAFunction (int funcNum, struct loadedFunction * myself, BOOL * killedMyself) {
	int n = 0;
	*killedMyself = FALSE;

	struct loadedFunction * fun = allRunningFunctions;
	while (fun) {
		if (fun -> originalNumber == funcNum) {
			fun -> cancelMe = TRUE;
			n++;
			if (fun == myself) *killedMyself = TRUE;
		}
		fun = fun -> next;
	}
	return n;
}


void completeTimers () {
	struct loadedFunction * thisFunction = allRunningFunctions;

	while (thisFunction) {
		if (thisFunction->freezerLevel == 0) thisFunction->timeLeft = 0;
		thisFunction = thisFunction->next;
	}
}

/* A script pass that builds a room or a dialog can take seconds. It is cut between two instructions near the end of its second frame, so
   that the game loop shows a picture (the pointer, the animations, the walkers), and runSludge goes on from there in the next pass. The beam
   lines leave the loop time to reach its wait for the end of this frame: a cut after it costs a frame, so that is only for a pass whose
   built-ins stepped over the lines twice. */
static inline BOOL passTooLong () {
	if (! FrameCounter) return FALSE;
	if (FrameCounter > 2) return TRUE;
	ULONG line = (*(volatile ULONG *) 0xDFF004 >> 8) & 0x1ff;
	return line >= 250 && line < 298;
}

BOOL continueFunction (struct loadedFunction * fun) {
	BOOL keepLooping = TRUE;
	BOOL advanceNow;
	unsigned int param;
	enum sludgeCommand com;

	if (fun -> cancelMe) {
		abortFunction (fun);
		return TRUE;
	}

 	while (keepLooping) {
		if (passTooLong ()) {
			cutFunction = fun;
			return TRUE;
		}
		advanceNow = TRUE;
		param = fun -> compiledLines[fun -> runThisLine].param;
		com = fun -> compiledLines[fun -> runThisLine].theCommand;
		PROF_FUNCTION (fun -> originalNumber);
		PROF_OP (com);
		//KPrintF("Processing Type %ld",com);

//		fprintf (stderr, "com: %d param: %d (%s)\n", com, param,
//				(com < numSludgeCommands) ? sludgeText[com] : ERROR_UNKNOWN_MCODE); fflush(stderr);


		switch (com) {
			case SLU_RETURN:
			if (fun -> calledBy) {
				struct loadedFunction * returnTo = fun -> calledBy;
				if (fun -> returnSomething) copyVariable (&fun -> reg, &returnTo -> reg);
				int tmptimeleft = fun -> timeLeft;
				finishFunction (fun);
				fun = returnTo;
				fun -> timeLeft += tmptimeleft;
				//KPrintF("Starting restartfuncion on SLU_RETURN\n");
				restartFunction (fun);
			} else {
				finishFunction (fun);
				advanceNow = FALSE;		// So we don't do anything else with "fun"
				keepLooping = FALSE;	// So we drop out of the loop
			}
			break;

			case SLU_CALLIT:
			switch (fun -> reg.varType) {
				case SVT_FUNC:
				pauseFunction (fun);
				if (! startNewFunctionNum (fun -> reg.varData.intValue, param, fun, &fun -> stack,TRUE)) return FALSE;
				fun = allRunningFunctions;
				advanceNow = FALSE;		// So we don't do anything else with "fun"
				break;

				case SVT_BUILT:
					{
					//KPrintF("Loading function %ld",fun -> reg.varData.intValue);
					enum builtReturn br = callBuiltIn (fun -> reg.varData.intValue, param, fun);

					switch (br) {
						case BR_ERROR:
							KPrintF("Unknown error. This shouldn't happen. Please notify the SLUDGE developers.");
							return FALSE;

						case BR_PAUSE:
						pauseFunction (fun);
						[[fallthrough]];
						// No break!

						case BR_KEEP_AND_PAUSE:
						keepLooping = FALSE;
						break;

						case BR_ALREADY_GONE:
						keepLooping = FALSE;
						advanceNow = FALSE;
						break;

						case BR_CALLAFUNC:
						{
							int i = fun -> reg.varData.intValue;
							setVariable (&fun -> reg, SVT_INT, 1);
							pauseFunction (fun);
							if (! startNewFunctionNum (i, 0, fun, noStack, FALSE)) return FALSE;
							fun = allRunningFunctions;
							advanceNow = FALSE;		// So we don't do anything else with "fun"
						}
						break;

						default:
						break;
					}
				}
				break;

				default:
				KPrintF(ERROR_CALL_NONFUNCTION);
				return FALSE;
			}
			break;

			// These all grab things and shove 'em into the register

			case SLU_LOAD_NULL:
			setVariable (&fun -> reg, SVT_NULL, 0);
			break;

			case SLU_LOAD_FILE:
			setVariable (&fun -> reg, SVT_FILE, param);
			break;

			case SLU_LOAD_VALUE:
			setVariable (&fun -> reg, SVT_INT, param);
			break;

			case SLU_LOAD_LOCAL:
			if (! copyVariable (&(fun -> localVars[param]), &fun -> reg)) return FALSE;
			break;

			case SLU_AND:
			setVariable (&fun -> reg, SVT_INT, getBoolean (&fun -> reg) && getBoolean(&(fun -> stack -> thisVar)));
			trimStack (&fun -> stack);
			break;

			case SLU_OR:
			setVariable (&fun -> reg, SVT_INT, getBoolean (&fun -> reg) || getBoolean (&(fun -> stack -> thisVar)));
			trimStack (&fun -> stack);
			break;

			case SLU_LOAD_FUNC:
    		setVariable (&fun -> reg, SVT_FUNC, param);
			break;

			case SLU_LOAD_BUILT:
			setVariable (&fun -> reg, SVT_BUILT, param);
			break;

			case SLU_LOAD_OBJTYPE:
			setVariable (&fun -> reg, SVT_OBJTYPE, param);
			break;

			case SLU_UNREG:
			if (dialogValue != 1) {
				KPrintF(ERROR_HACKER);
				return FALSE;
			}
			break;

			case SLU_LOAD_STRING:
				if (! loadStringToVar (&fun -> reg, param)) {
					return FALSE;
				}
			break;

			case SLU_INDEXGET:
			case SLU_INCREMENT_INDEX:
			case SLU_DECREMENT_INDEX:
			switch (fun -> stack -> thisVar.varType) {
				case SVT_NULL:
				if (com == SLU_INDEXGET) {
					setVariable (&fun -> reg, SVT_NULL, 0);
					trimStack (&fun -> stack);
				} else {
					KPrintF((ERROR_INCDEC_UNKNOWN));
					return FALSE;
				}
				break;

				case SVT_FASTARRAY:
				case SVT_STACK:
				if (fun -> stack -> thisVar.varData.theStack -> first == NULL) {
					KPrintF((ERROR_INDEX_EMPTY));
					return FALSE;
				} else {
					int ii;
					if (! getValueType(&ii, SVT_INT,&fun -> reg)) return FALSE;
					struct variable * grab = (fun -> stack -> thisVar.varType == SVT_FASTARRAY) ?
						fastArrayGetByIndex (fun -> stack -> thisVar.varData.fastArray, ii)
							:
						stackGetByIndex (fun -> stack -> thisVar.varData.theStack -> first, ii);

					trimStack (&fun -> stack);

					if (! grab) {
						setVariable (&fun -> reg, SVT_NULL, 0);
					} else {
						int ii;
						switch (com) {
							case SLU_INCREMENT_INDEX:
							if (! getValueType (&ii, SVT_INT, grab)) return FALSE;
							setVariable (&fun -> reg, SVT_INT, ii);
							grab -> varData.intValue = ii + 1;
							break;

							case SLU_DECREMENT_INDEX:
							if (! getValueType (&ii, SVT_INT, grab)) return FALSE;
							setVariable (&fun -> reg, SVT_INT, ii);
							grab -> varData.intValue = ii - 1;
							break;

							default:
							if (! copyVariable (grab, &fun -> reg)) return FALSE;
						}
					}
				}
				break;

				default:
				KPrintF((ERROR_INDEX_NONSTACK));
				return FALSE;
			}
			break;

			case SLU_INDEXSET:
			switch (fun -> stack -> thisVar.varType) {
				case SVT_STACK:
				if (fun -> stack -> thisVar.varData.theStack -> first == NULL) {
					KPrintF((ERROR_INDEX_EMPTY));
					return FALSE;
				} else {
					int ii;
					if (! getValueType(&ii, SVT_INT,&fun -> reg)) return FALSE;
					if (! stackSetByIndex (fun -> stack -> thisVar.varData.theStack -> first, ii, &fun -> stack -> next -> thisVar)) {
						return FALSE;
					}
					trimStack (&fun -> stack);
					trimStack (&fun -> stack);
				}
				break;

				case SVT_FASTARRAY:
				{
					int ii;
					if (! getValueType (&ii, SVT_INT, &fun->reg)) return FALSE;
					struct variable * v = fastArrayGetByIndex (fun -> stack -> thisVar.varData.fastArray, ii);
					if (v == NULL) KPrintF(("Not within bounds of fast array."));
					return FALSE;
					if (! copyVariable (&(fun -> stack -> next -> thisVar), v)) return FALSE;
					trimStack (&fun -> stack);
					trimStack (&fun -> stack);
				}
				break;

				default:
				KPrintF((ERROR_INDEX_NONSTACK));
				return FALSE;
			}
			break;

			// What can we do with the register? Well, we can copy it into a local
			// variable, a global or onto the stack...

			case SLU_INCREMENT_LOCAL:
			{
				int ii;
				if (! getValueType(&ii, SVT_INT,&fun -> localVars[param])) return FALSE;
				setVariable (&fun -> reg, SVT_INT, ii);
				setVariable (&(fun -> localVars[param]), SVT_INT, ii + 1);
			}
			break;

			case SLU_INCREMENT_GLOBAL:
			{
				int ii;
				if (! getValueType(&ii, SVT_INT,&globalVars[param])) return FALSE;
				setVariable (&fun -> reg, SVT_INT, ii);
				setVariable (&globalVars[param], SVT_INT, ii + 1);
			}
			break;

			case SLU_DECREMENT_LOCAL:
			{
				int ii;
				if (! getValueType(&ii, SVT_INT,&fun -> localVars[param])) return FALSE;
				setVariable (&fun -> reg, SVT_INT, ii);
				setVariable (&(fun -> localVars[param]), SVT_INT, ii - 1);
			}
			break;

			case SLU_DECREMENT_GLOBAL:
			{
				int ii;
				if (! getValueType(&ii, SVT_INT,&globalVars[param])) return FALSE;
				setVariable (&fun -> reg, SVT_INT, ii);
				setVariable (&globalVars[param], SVT_INT, ii - 1);
			}
			break;

			case SLU_SET_LOCAL:
			if (! copyVariable (&fun -> reg, &(fun -> localVars[param]))) return FALSE;
			break;

			case SLU_SET_GLOBAL:
//			newDebug ("  Copying TO global variable", param);
//			newDebug ("  Global type at the moment", globalVars[param].varType);
			if (! copyVariable (&fun -> reg, &globalVars[param])) return FALSE;
//			newDebug ("  New type", globalVars[param].varType);
			break;

			case SLU_LOAD_GLOBAL:
//			newDebug ("  Copying FROM global variable", param);
//			newDebug ("  Global type at the moment", globalVars[param].varType);
			if (! copyVariable (&globalVars[param], &fun -> reg)) return FALSE;
			break;

			case SLU_STACK_PUSH:
			if (! addVarToStack (&fun -> reg, &fun -> stack)) return FALSE;
			break;

			case SLU_QUICK_PUSH:
			if (! addVarToStackQuick (&fun -> reg, &fun -> stack)) return FALSE;
			break;

			case SLU_NOT:
			setVariable (&fun -> reg, SVT_INT, ! getBoolean (&fun -> reg));
			break;

			case SLU_BR_ZERO:
			if (! getBoolean (&fun -> reg)) {
				advanceNow = FALSE;
				fun -> runThisLine = param;
			}
			break;

			case SLU_BRANCH:
			advanceNow = FALSE;
			fun -> runThisLine = param;
			break;

			case SLU_NEGATIVE:
			{
				int i;
				if (! getValueType(&i, SVT_INT,&fun -> reg)) return FALSE;
				setVariable (&fun -> reg, SVT_INT, -i);
			}
			break;

			// All these things rely on there being somet' on the stack

			case SLU_MULT:
			case SLU_PLUS:
			case SLU_MINUS:
			case SLU_MODULUS:
			case SLU_DIVIDE:
			case SLU_EQUALS:
			case SLU_NOT_EQ:
			case SLU_LESSTHAN:
			case SLU_MORETHAN:
			case SLU_LESS_EQUAL:
			case SLU_MORE_EQUAL:
			if (fun -> stack) {
				int firstValue, secondValue;

				switch (com) {
					case SLU_PLUS:
					addVariablesInSecond (&fun -> stack -> thisVar, &fun -> reg);
					trimStack (&fun -> stack);
					break;

					case SLU_EQUALS:
					compareVariablesInSecond (&(fun -> stack -> thisVar), &fun -> reg);
					trimStack (&fun -> stack);
					break;

					case SLU_NOT_EQ:
					compareVariablesInSecond (&(fun -> stack -> thisVar), &fun -> reg);
					trimStack (&fun -> stack);
	               	fun -> reg.varData.intValue = ! fun -> reg.varData.intValue;
					break;

					default:
					if (! getValueType (&firstValue, SVT_INT, &fun->stack->thisVar)) return FALSE;
					if (! getValueType(&secondValue, SVT_INT,&fun -> reg)) return FALSE;
					trimStack (&fun -> stack);

					switch (com) {
						case SLU_MULT:
						setVariable (&fun -> reg, SVT_INT, firstValue * secondValue);
						break;

						case SLU_MINUS:
						setVariable (&fun -> reg, SVT_INT, firstValue - secondValue);
						break;

						case SLU_MODULUS:
						setVariable (&fun -> reg, SVT_INT, firstValue % secondValue);
						break;

						case SLU_DIVIDE:
						setVariable (&fun -> reg, SVT_INT, firstValue / secondValue);
						break;

						case SLU_LESSTHAN:
						setVariable (&fun -> reg, SVT_INT, firstValue < secondValue);
						break;

						case SLU_MORETHAN:
						setVariable (&fun -> reg, SVT_INT, firstValue > secondValue);
						break;

						case SLU_LESS_EQUAL:
						setVariable (&fun -> reg, SVT_INT, firstValue <= secondValue);
						break;

						case SLU_MORE_EQUAL:
						setVariable (&fun -> reg, SVT_INT, firstValue >= secondValue);
						break;

						default:
						break;
					}
				}
			} else {
				KPrintF((ERROR_NOSTACK));
				return FALSE;
			}
			break;

			default:
			KPrintF((ERROR_UNKNOWN_CODE));
			return FALSE;
		}

		if (advanceNow) fun -> runThisLine ++;

	}
	return TRUE;
}

void finishFunction (struct loadedFunction * fun) {
	//KPrintF("finishFunction started\n");

	pauseFunction (fun);
	unloadFunction (fun);
	//KPrintF("finishFunction finished\n");
}

void freezeSubs () {
	struct loadedFunction * thisFunction = allRunningFunctions;

	while (thisFunction) {
		if (thisFunction -> unfreezable) {
			//msgBox ("SLUDGE debugging bollocks!", "Trying to freeze an unfreezable function!");
		} else {
			thisFunction -> freezerLevel ++;
		}
		thisFunction = thisFunction -> next;
	}
}

BOOL handleInput () {
	//Amiga Todo: import more from orig code and adjust

	if (cutFunction) return runSludge ();	// the scripts are in the middle of a pass: no event starts until it is over

	if (! overRegion) getOverRegion ();

	if (input.justMoved) {
		if (currentEvents -> moveMouseFunction) {
			if (! startNewFunctionNum (currentEvents -> moveMouseFunction, 0, NULL, noStack, TRUE)) return FALSE;
		}
	}
	input.justMoved = FALSE;

	if (lastRegion != overRegion && currentEvents -> focusFunction) {
		struct variableStack * tempStack = CstAllocVec( sizeof(struct variableStack), MEMF_ANY);
		if(!tempStack) {
			KPrintF("handleInput: Cannot allocate memory for variablestack");
			return FALSE;
		}

		initVarNew (tempStack -> thisVar);
		if (overRegion) {
			setVariable (&tempStack -> thisVar, SVT_OBJTYPE, overRegion -> thisType -> objectNum);
		} else {
			setVariable (&tempStack -> thisVar, SVT_INT, 0);
		}
		tempStack -> next = NULL;
		if (! startNewFunctionNum (currentEvents -> focusFunction, 1, NULL, &tempStack, TRUE)) return FALSE;
	}
	if (input.leftRelease && currentEvents -> leftMouseUpFunction)  {
		if (! startNewFunctionNum (currentEvents -> leftMouseUpFunction, 0, NULL, noStack, TRUE)) return FALSE;
	}
	if (input.rightRelease && currentEvents -> rightMouseUpFunction) {
		if (! startNewFunctionNum (currentEvents -> rightMouseUpFunction, 0, NULL, noStack, TRUE)) return FALSE;
	}
	if (input.leftClick && currentEvents -> leftMouseFunction) {
		int test[1];
		test[0] = currentEvents -> leftMouseFunction;
		KPrintF("handleinput: Onleftmousefunction: %ld will be run\n", test[0]);
		if (! startNewFunctionNum (currentEvents -> leftMouseFunction, 0, NULL, noStack, TRUE)) return FALSE;
	}
	if (input.rightClick && currentEvents -> rightMouseFunction) {
		if (! startNewFunctionNum (currentEvents -> rightMouseFunction, 0, NULL, noStack, TRUE)) return FALSE;
	}

	if (currentEvents -> spaceFunction) {
		const char * keyName = CsiNextKeyName ();
		if (keyName) {
			struct variableStack * tempStack = CstAllocVec( sizeof(struct variableStack), MEMF_ANY);
			if(!tempStack) {
				KPrintF("handleInput: Cannot allocate memory for variablestack");
				return FALSE;
			}
			initVarNew (tempStack -> thisVar);
			makeTextVar (&tempStack -> thisVar, keyName);
			tempStack -> next = NULL;
			if (! startNewFunctionNum (currentEvents -> spaceFunction, 1, NULL, &tempStack, TRUE)) return FALSE;
		}
	} else {
		CsiNextKeyName ();		// nobody listens: the key is let go
	}

	lastRegion = overRegion;
	return runSludge ();
}

BOOL initSludge (char * filename) {
	int a = 0;
	mouseCursorAnim = makeNullAnim ();

	//Amiga: Attention. This was changed to a Nonpointer Type
	BPTR fp = openAndVerify (filename, 'G', 'E', ERROR_BAD_HEADER, &gameVersion);
	if (! fp) return FALSE;
	if (FGetC (fp)) {
		numBIFNames = get2bytes (fp);
		allBIFNames = CstAllocVec(sizeof (char *) * numBIFNames,MEMF_ANY);		// (this was numBIFNames bytes for numBIFNames pointers: the loop below wrote past the block)
		if(allBIFNames == 0) return FALSE;
		for (int fn = 0; fn < numBIFNames; fn ++) {
			allBIFNames[fn] = (char *) readString (fp);
		}
		numUserFunc = get2bytes (fp);
		allUserFunc = CstAllocVec(sizeof (char *) * numUserFunc,MEMF_ANY);		// (the same: numUserFunc bytes for numUserFunc pointers)
		if( allUserFunc == 0) return FALSE;

		for (int fn = 0; fn < numUserFunc; fn ++) {
			allUserFunc[fn] =   (char *) readString (fp);
		}
		if (gameVersion >= VERSION(1,3)) {
			numResourceNames = get2bytes (fp);
			allResourceNames = CstAllocVec(sizeof(char *) * numResourceNames,MEMF_ANY);
			if(allResourceNames == 0) return FALSE;

			for (int fn = 0; fn < numResourceNames; fn ++) {
				allResourceNames[fn] =  (char *) readString (fp);
			}
		}
	}

	input.mouseX = 129;
	input.mouseY = 100;
	winWidth = get2bytes (fp);
	winHeight = get2bytes (fp);
	specialSettings = FGetC (fp);

	desiredfps = 1000/FGetC (fp);

	readString(fp); //Need to keep reading to stay on track. But the comented line below looks wrong.
	//CstFreeVec(readString (fp));

	ULONG blocks_read = FRead( fp, &fileTime, sizeof (FILETIME), 1 );
	if (blocks_read != 1) {
		KPrintF("Reading error in initSludge.\n");
	}

	char * dataFol = (gameVersion >= VERSION(1,3)) ? readString(fp) : joinStrings ("", "");

	gameSettings.numLanguages = (gameVersion >= VERSION(1,3)) ? (FGetC (fp)) : 0;
	makeLanguageTable (fp);

	if (gameVersion >= VERSION(1,6))
	{
		FGetC(fp);
		// aaLoad
		FGetC (fp);
		getFloat (fp);
		getFloat (fp);
	}

	char * checker = readString (fp);

	if (strcmp (checker, "okSoFar")) {
		return FALSE;
	}
	CstFreeVec( checker);
	checker = NULL;

    unsigned char customIconLogo = FGetC (fp);

	if (customIconLogo & 1) {
		// There is an icon - read it!
		Write(Output(), (APTR)"initsludge:Game Icon not supported on this plattform.\n", 54);
		KPrintF("initsludge: Game Icon not supported on this plattform.\n");
		return FALSE;
	}

	numGlobals = get2bytes (fp);

	globalVars = CstAllocVec( sizeof(struct variable) * numGlobals,MEMF_ANY);
	if(globalVars == 0 && numGlobals > 0) {
		KPrintF("initsludge: Cannot allocate memory for globalvars\n");
		return FALSE;
	}
	for (a = 0; a < numGlobals; a ++) initVarNew (globalVars[a]);

	setFileIndices (fp, gameSettings.numLanguages, 0);

	char * gameNameOrig = getNumberedString(1);
	char * gameName = encodeFilename (gameNameOrig);

	CstFreeVec(gameNameOrig);

	BPTR lock = CreateDir( gameName );
	if(lock == 0) {
		//Directory does already exist
		lock = Lock(gameName, ACCESS_READ);
	}

	if (!CurrentDir(lock)) {
		KPrintF("initsludge: Failed changing to directory %s\n", gameName);
		Write(Output(), (APTR)"initsludge:Failed changing to directory\n", 40);
		return FALSE;
	}

	CstFreeVec(gameName);

	readIniFile (filename);

	// Now set file indices properly to the chosen language.
	languageNum = getLanguageForFileB ();
	if (languageNum < 0) KPrintF("Can't find the translation data specified!");
	setFileIndices (NULL, gameSettings.numLanguages, languageNum);

	if (dataFol[0]) {
		char *dataFolder = encodeFilename(dataFol);
		lock = CreateDir( dataFolder );
		if(lock == 0) {
			//Directory does already exist
			lock = Lock(dataFolder, ACCESS_READ);
		}


		if (!CurrentDir(lock)) {
			(Output(), (APTR)"initsludge:This game's data folder is inaccessible!\n", 52);
		}
		CstFreeVec(dataFolder);
	}

 	positionStatus (10, winHeight - 15);

	return TRUE;
}

void killSpeechTimers () {
	struct loadedFunction * thisFunction = allRunningFunctions;

	while (thisFunction) {
		if (thisFunction -> freezerLevel == 0 && thisFunction -> isSpeech && thisFunction -> timeLeft) {
			thisFunction -> timeLeft = 0;
			thisFunction -> isSpeech = FALSE;
		}
		thisFunction = thisFunction -> next;
	}

	killAllSpeech ();
}

struct loadedFunction *loadFunctionCode (unsigned int originalNumber) {
	unsigned int numLines, numLinesRead;
	struct loadedFunction * newFunc = NULL;
	int a;

#ifndef DISABLEFUNCTIONCACHE
	struct cachedFunction * current = allCachedFunctions;
	while( current) {
		if (current->theFunction->originalNumber == originalNumber)
		{
			if( current->theFunction->unloaded == 1)
			{
				newFunc = current->theFunction;
				//KPrintF("loadFunctionCode: Found in Cache\n");
				break;
			}
		}
		current = current->next;
	}

#ifdef PROFILE
	ProfCall (originalNumber, newFunc == NULL);
	if (newFunc) fnHits ++; else fnMisses ++;
#endif
	if( !newFunc)
	{
		//KPrintF("loadFunctionCode: Function not in cache. Loading new function\n");
		numCachedFunctions++;
#endif
		newFunc = CstAllocVec(sizeof(struct loadedFunction),MEMF_ANY);

		if(!newFunc) {
			KPrintF("loadFunctionCode: Cannot allocate memory");
			return 0;
		}

		newFunc -> originalNumber = originalNumber;

		if (! openSubSlice (originalNumber)) return FALSE;


		newFunc-> unfreezable	= GfGetC ();
		numLines				= GfGet2 ();
		newFunc -> numArgs		= GfGet2 ();
		newFunc -> numLocals	= GfGet2 ();

		newFunc -> compiledLines = CstAllocVec( sizeof(struct lineOfCode) * numLines,MEMF_ANY);
		if (! newFunc -> compiledLines) {
			KPrintF("loadFunctionCode: cannot allocate memory");
			return FALSE;
		}

		for (numLinesRead = 0; numLinesRead < numLines; numLinesRead ++) {
			newFunc -> compiledLines[numLinesRead].theCommand = (enum sludgeCommand) GfGetC();
			newFunc -> compiledLines[numLinesRead].param = GfGet2 ();
		}
		finishAccess ();

#ifndef DISABLEFUNCTIONCACHE
		struct cachedFunction  *next = allCachedFunctions;
		allCachedFunctions = CstAllocVec(sizeof(struct cachedFunction),MEMF_ANY);
		allCachedFunctions -> prev = NULL;
		if (! allCachedFunctions) {
			KPrintF("loadFunctionCode: cannot allocate memory for cached function");
			return NULL;
		}
		if( !next) {
			lastCachedFunction = allCachedFunctions;
		}

		if(next) next->prev = allCachedFunctions;

		allCachedFunctions->next = next;
		allCachedFunctions->theFunction = newFunc;
		allCachedFunctions->funcNum = originalNumber;

	}

	newFunc -> unloaded = 0;
#endif
	// Now we need to reserve memory for the local variables
	if(newFunc->numLocals > 0) {
		newFunc -> localVars = CstAllocVec( sizeof(struct variable) * newFunc->numLocals,MEMF_ANY);
		if (!newFunc -> localVars) {
			KPrintF("loadFunctionCode: cannot allocate memory");
			return FALSE;
		}

		for (a = 0; a < newFunc -> numLocals; a ++) {
			initVarNew (newFunc -> localVars[a]);
		}
	} else
	{
		newFunc->numLocals = NULL;
	}

#ifndef DISABLEFUNCTIONCACHE
	if( numCachedFunctions >= CACHEFUNCTIONMAX)
	{
		struct cachedFunction *huntanddestroy = lastCachedFunction;
		while (huntanddestroy)
		{
			if (huntanddestroy->theFunction->unloaded == 1)
			{
				if( huntanddestroy->prev)
					huntanddestroy->prev->next = huntanddestroy->next;
				else
				{
					allCachedFunctions = huntanddestroy->next;
					if( allCachedFunctions)
						allCachedFunctions->prev = NULL;
				}

				if (huntanddestroy == lastCachedFunction) {
					if( huntanddestroy->prev)
						lastCachedFunction = huntanddestroy->prev;
					else
					{
						lastCachedFunction = NULL;
						KPrintF("loadFunctionCode: Last cached function is NULL\n");
					}
				}
				else
				{
					if( huntanddestroy->next)
						huntanddestroy->next->prev = huntanddestroy->prev;
				}

				break;
			}

			huntanddestroy = huntanddestroy->prev;
		}

		if( huntanddestroy)
		{
			numCachedFunctions--;
#ifdef PROFILE
			fnEvictions ++;
#endif
			CstFreeVec(huntanddestroy->theFunction->compiledLines);
			CstFreeVec(huntanddestroy->theFunction);
			CstFreeVec(huntanddestroy);
		} else
		{
			//KPrintF("loadFunctionCode: Function is still in use\n");
		}
	}
#endif

	return newFunc;

}

void loadHandlers (BPTR fp) {
	currentEvents -> leftMouseFunction		= get2bytes (fp);
	currentEvents -> leftMouseUpFunction	= get2bytes (fp);
	currentEvents -> rightMouseFunction		= get2bytes (fp);
	currentEvents -> rightMouseUpFunction	= get2bytes (fp);
	currentEvents -> moveMouseFunction		= get2bytes (fp);
	currentEvents -> focusFunction			= get2bytes (fp);
	currentEvents -> spaceFunction			= get2bytes (fp);
}

/* The console lines (Write to Output ()) only for the game file at the start: once the engine has the display, a write to the CLI's window
   behind it does not come back (2026-12-15: a saved game that did not fit hung the game here, savedGameFits in loadsave.c). */
BPTR openAndVerify (char * filename, char extra1, char extra2, const char * er, int *fileVersion) {
	BPTR fp = Open(filename,MODE_OLDFILE);
	BOOL console = (extra1 == 'G');

	if (! fp) {
		if (console) Write(Output(), (APTR)"openAndVerify: Can't open file\n", 31);
		KPrintF("openAndVerify: Can't open file", filename);
		return NULL;
	}
	BOOL headerBad = FALSE;
	if (FGetC (fp) != 'S') headerBad = TRUE;
	if (FGetC (fp) != 'L') headerBad = TRUE;
	if (FGetC (fp) != 'U') headerBad = TRUE;
	if (FGetC (fp) != 'D') headerBad = TRUE;
	if (FGetC (fp) != extra1) headerBad = TRUE;
	if (FGetC (fp) != extra2) headerBad = TRUE;
	if (headerBad) {
		if (console) Write(Output(), (APTR)"openAndVerify: Bad Header\n", 26);
		KPrintF("openAndVerify: Bad Header\n");
		Close (fp);		// (it was left open)
		return NULL;
	}
	FGetC (fp);
	while (FGetC(fp)) {;}

	int majVersion = FGetC (fp);
	int minVersion = FGetC (fp);
	*fileVersion = majVersion * 256 + minVersion;

	char txtVer[120];

	if (*fileVersion > WHOLE_VERSION) {
		//sprintf (txtVer, ERROR_VERSION_TOO_LOW_2, majVersion, minVersion);
		if (console) Write(Output(), (APTR)ERROR_VERSION_TOO_LOW_1, 100);
		KPrintF(ERROR_VERSION_TOO_LOW_1);
		Close (fp);
		return NULL;
	} else if (*fileVersion < MINIM_VERSION) {
		if (console) Write(Output(), (APTR)ERROR_VERSION_TOO_HIGH_1, 100);
		KPrintF(ERROR_VERSION_TOO_HIGH_1);
		Close (fp);
		return NULL;
	}
	return fp;
}

void pauseFunction (struct loadedFunction * fun) {
	struct loadedFunction * * huntAndDestroy = & allRunningFunctions;
	while (* huntAndDestroy) {
		if (fun == * huntAndDestroy) {
			int test[1];
			test[0] = fun -> originalNumber;
			//KPrintF("Function %ld removed from running functions\n", test[0]);
			(* huntAndDestroy) = (* huntAndDestroy) -> next;
			fun->next = NULL;
		} else {
			huntAndDestroy = & (* huntAndDestroy) -> next;
		}
	}
}

struct loadedFunction *preloadNewFunctionNum (unsigned int funcNum) {

	return loadFunctionCode (funcNum);
}

void restartFunction (struct loadedFunction * fun) {

	int test[1];
	test[0] = fun -> originalNumber;

	//KPrintF("Function %ld restarted\n", test[0]);

	fun -> next = allRunningFunctions;
	fun -> unloaded = 0;
	allRunningFunctions = fun;
}

BOOL runSludge () {

	struct loadedFunction * thisFunction = allRunningFunctions;
	static struct loadedFunction * nextFunction;	// kept while a pass is cut

	if (cutFunction) {		// first the rest of the function that was cut, then the threads after it: the order of an uncut pass
		thisFunction = cutFunction;
		cutFunction = NULL;
		if (! continueFunction (thisFunction)) return FALSE;
		if (cutFunction) return TRUE;
		thisFunction = nextFunction;
	} else CstChangesDue ();

	while (thisFunction) {
		nextFunction = thisFunction -> next;

		if (! thisFunction -> freezerLevel) {
			if (thisFunction -> timeLeft) {
				if (thisFunction -> timeLeft < 0) {
					thisFunction -> timeLeft = 0;
				}
				else {
					/* A thread that waits counts down and the others go on (as in OpenSLUDGE). A break here stopped the pass at the first
					   waiting thread, so every older thread was held up for as long as a newer one waited: with a spawned thread that paused
					   ten frames at a time, a pause (100) in the first thread took 1000 frames. */
					thisFunction -> timeLeft--;
				}
			} else {
				if (thisFunction -> isSpeech) {
					thisFunction -> isSpeech = FALSE;
					killAllSpeech ();
				}
				if (! continueFunction (thisFunction))
					return FALSE;
				if (cutFunction) return TRUE;
			}
		}

		thisFunction = nextFunction;
	}

	if (loadNow) {
		if (loadNow[0] == ':') {
			saveGame (loadNow + 1);
			setVariable (&saverFunc->reg, SVT_INT, 1);
		} else {
			if (! loadGame (loadNow)) return FALSE;
		}
		CstFreeVec(loadNow);
		loadNow = NULL;
	}

	return TRUE;
}

void saveHandlers (BPTR fp) {
	put2bytes (currentEvents -> leftMouseFunction,		fp);
	put2bytes (currentEvents -> leftMouseUpFunction,	fp);
	put2bytes (currentEvents -> rightMouseFunction,		fp);
	put2bytes (currentEvents -> rightMouseUpFunction,	fp);
	put2bytes (currentEvents -> moveMouseFunction,		fp);
	put2bytes (currentEvents -> focusFunction,			fp);
	put2bytes (currentEvents -> spaceFunction,			fp);
}

/* A frame of game time that is not drawn (25 pictures a second: CstFrameStep in custom.c): what sludgeDisplay moves on, the walkers and the scripts */
void skipFrame () {
	if (cutFunction) return;	// the scripts are still in the frame that was drawn
	if (varfadeOut) CstFadeOut ();
	if (varfadeIn) CstFadeIn ();
	agePeople ();
	walkAllPeople ();
	runSludge ();
}

void sludgeDisplay () {
  	volatile struct Custom *custom = (struct Custom*)0xdff000;
	// (the swap of the buffers is the game loop's, right after its wait for the end of the frame: main_sludge.c)
	CstShakePass();		// (A13) the camera shake's offset for the buffer drawn now (its persons' sprites are placed with it)
	CstParticlesPass();	// (A11) the buffer to draw loses last time's particles, before anything is put back into it
	if (! cutFunction) CstBuildScaledSprites();		// (a cut pass may still be adding the room's persons)
    if( varfadeOut) CstFadeOut();
    if( varfadeIn) CstFadeIn();
	CstFadeTableLog();	// (A12) the line of a table fade that has ended
	displayCursor();
	drawPeople();		// works out the persons' pictures and places, and records the ones the blitter draws (A7.1)
	CstHwSpriteEnd();	// (A13) the persons' hardware sprites get their channels (shared when there are more than five)
	if (cutFunction) CstHoldChanges();	// half-made boxes and rooms are not shown
	CstRestoreScreen();	// puts the backdrop back under last time's persons, unless nothing changed
	CstDrawPeople();	// blits the recorded persons
	if (cutFunction) CstReleaseChanges();
	CstParticlesDraw();	// (A11) a particle effect's squares, in front of everything
}

BOOL stackSetByIndex (struct variableStack * vS, unsigned int theIndex, const struct variable * va) {
	while (theIndex--) {
		vS = vS->next;
		if (!vS) {
			KPrintF("Index past end of stack.");
			return FALSE;
		}
	}
	return copyVariable(va, &(vS->thisVar));
}

int startNewFunctionLoaded (struct loadedFunction * newFunc, unsigned int numParamsExpected,struct loadedFunction * calledBy, struct variableStack ** vStack, BOOL returnSommet) {

	//KPrintF("startNewFunctionLoaded: Starting function\n");
	if (newFunc -> numArgs != (int)numParamsExpected) {
		KPrintF("Wrong number of parameters!");
		return NULL;
	}
	if (newFunc -> numArgs > newFunc -> numLocals)  {
		KPrintF ("More arguments than local variable space!");
		return NULL;
	}

	// Now, lets copy the parameters from the calling function's stack...

	while (numParamsExpected) {
		struct variableStack *vStacksimpleptr = *vStack;
		numParamsExpected --;
		if (*vStack == NULL) {
			KPrintF("Corrupted file! The stack's empty and there were still parameters expected");
			return NULL;
		}
		copyVariable (&vStacksimpleptr -> thisVar, &newFunc->localVars[numParamsExpected]);
		trimStack ( vStack);
	}

	newFunc -> cancelMe = FALSE;
	newFunc -> timeLeft = 0;
	newFunc -> returnSomething = returnSommet;
	newFunc -> calledBy = calledBy;
	newFunc -> stack = NULL;
	newFunc -> freezerLevel = 0;
	newFunc -> runThisLine = 0;
	newFunc -> isSpeech = 0;
	newFunc -> reg.varType = SVT_NULL;

	restartFunction (newFunc);
	return 1;
}

int startNewFunctionNum (unsigned int funcNum, unsigned int numParamsExpected, struct loadedFunction * calledBy, struct variableStack ** vStack, BOOL returnSommet) {

	volatile struct Custom *custom = (struct Custom*)0xdff000;
	//custom->color[0] = 0x00f;

	struct loadedFunction *newFunc = loadFunctionCode (funcNum);
	//custom->color[0] = 0x000;
	return startNewFunctionLoaded (newFunc, numParamsExpected, calledBy, vStack, returnSommet);
}

void unloadFunction (struct loadedFunction * fun) {

	int a;

	if (fun -> stack)
	{
		KPrintF("unloadfunction: error non empty stack");
		return;
	}

	for (a = 0; a < fun -> numLocals; a ++) unlinkVar (&(fun -> localVars[a]));
	if( fun->numLocals > 0) {
		CstFreeVec(fun -> localVars);
	}
	unlinkVar (&fun -> reg);
	fun->unloaded = 1;



}

void unfreezeSubs () {
	struct loadedFunction * thisFunction = allRunningFunctions;

	while (thisFunction) {
		if (thisFunction -> freezerLevel) thisFunction -> freezerLevel--;
		thisFunction = thisFunction -> next;
	}
}
