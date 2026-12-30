#include <proto/exec.h>

#ifndef __LANGUAGE_H__
#define __LANGUAGE_H__

struct settingsStruct
{
	unsigned int languageID;
	unsigned int numLanguages;
	BOOL userFullScreen;
	unsigned int refreshRate;
	int frameRate;	/* FRAMERATE: 50 or 25 pictures a second; 0, the default: by the processor (CstChooseFrameRate) */
	int antiAlias;
	BOOL fixedPixels;
	BOOL noStartWindow;
	BOOL debugMode;
};

extern struct settingsStruct gameSettings;

int getLanguageForFileB ();
unsigned int stringToInt (char * s);
extern struct settingsStruct gameSettings;
void makeLanguageTable (BPTR table);
void readIniFile (char * filename);
void readSettings (BPTR fp);


#endif