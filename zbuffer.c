#include "zbuffer.h"
#include "backdrop.h"
#include "custom.h"
#include "fileset.h"
#include "gamefile.h"
#include "graphics.h"
#include "moreio.h"
#include "stringy.h"
#include "support/gcc8_c_support.h"

#define EMULATOR

struct zBufferData *zBuffer;
int zBufferNr;

static int lastLayerId = 0;

/* addZBufferLayer: a panel that hides the characters behind it, whose picture is the rectangle in front of them. Returns the
   number that removeZBufferLayer takes. */
int addZBufferLayer (int x, int y, int width, int height, int yz) {

	struct zBufferData *createthis = CstAllocVec(sizeof(struct zBufferData), MEMF_ANY);
	createthis->width = sceneWidth;
	createthis->height = sceneHeight;
	createthis->topx = 0;
	createthis->topy = 0;
	createthis->yz = yz;
	createthis->layerId = ++lastLayerId > 0 ? lastLayerId : (lastLayerId = 1);
	createthis->nextPanel = zBuffer;

	zBuffer = createthis;

	UWORD size = sceneWidth * sceneHeight / 8;
	createthis->bitplane = CstAllocVec( size, MEMF_CHIP);
	CstCreateZBufferLayer (createthis->bitplane, x, y, width, height);
	CstPictureChanged ();	// the persons' masks may be other ones now (A7.1)
	return createthis->layerId;
}

/* removeZBufferLayer: take a layer off again. Number 0 means the newest one that addZBufferLayer made. The panels of the room's
   z-buffer file are not touched. */
BOOL removeZBufferLayer (int layerId) {
	struct zBufferData **link = &zBuffer;
	while (*link) {
		struct zBufferData *panel = *link;
		if (panel->layerId != 0 && (layerId == 0 || panel->layerId == layerId)) {
			*link = panel->nextPanel;
			CstFreeVec(panel->bitplane);
			CstFreeVec(panel);
			CstPictureChanged ();
			return TRUE;
		}
		link = &panel->nextPanel;
	}
	return FALSE;
}

void killZBuffer () {
	struct zBufferData *zbuffercursor =  zBuffer;
    zBufferNr = 0;
	CstPictureChanged ();

	while(zbuffercursor) {
		struct zBufferData *deleteme = zbuffercursor;
		zbuffercursor = zbuffercursor->nextPanel;
		CstFreeVec(deleteme->bitplane);
		CstFreeVec(deleteme);
	}
	zBuffer = NULL;
}

BOOL setZBuffer (unsigned int y) {
	int x, n;
	ULONG stillToGo = 0;
	int yPalette[16], sorted[16], sortback[16];
    zBufferNr = y;

	killZBuffer ();

	if (! openFileFromNum (y)) return FALSE;

	if (GfGetC () != 'a' || GfGetC () != 's' || GfGetC () != 'z' || GfGetC () != 'b')
	{
		 KPrintF("Not a Z-buffer file");
		 return FALSE;
	}

	UWORD numelements = GfGetC();

	UWORD size;
	UWORD count;

	zBuffer = CstAllocVec(sizeof(struct zBufferData), MEMF_ANY);

	struct zBufferData *currentitem;
	currentitem = zBuffer;

	while(numelements--)
	{
		currentitem->width = get2bytes (bigDataFile);
		currentitem->height = get2bytes (bigDataFile);

		currentitem->topx = get2bytes (bigDataFile);
		currentitem->topy = get2bytes (bigDataFile);
		currentitem->yz = get2bytes (bigDataFile);
		currentitem->layerId = 0;

		UWORD size = currentitem->width * currentitem->height / 8;
		currentitem->bitplane = CstAllocVec( size, MEMF_CHIP);
		count = GfRead( currentitem->bitplane, size);

		if(numelements > 0) {
			currentitem->nextPanel = CstAllocVec(sizeof(struct zBufferData), MEMF_ANY);
			currentitem = currentitem->nextPanel;
		} else {
			currentitem->nextPanel = NULL;
		}
		#ifdef EMULATOR
  			debug_register_bitmap(currentitem->bitplane, "zBuffer.bpl", currentitem->width, currentitem->height , 1, 0);
		#endif

	}


	finishAccess ();

	CstPictureChanged ();
	return TRUE;
}

void saveZBuffer(BPTR fp) {
	if (zBuffer) {
		FPutC(fp, 1);
		UWORD count = 0;
		struct zBufferData *cursor = zBuffer;
		while (cursor) { count++; cursor = cursor->nextPanel; }
		put2bytes(count, fp);
		put4bytes(lastLayerId, fp);
		cursor = zBuffer;
		while (cursor) {
			put2bytes(cursor->width, fp);
			put2bytes(cursor->height, fp);
			put2bytes(cursor->topx, fp);
			put2bytes(cursor->topy, fp);
			put2bytes(cursor->yz, fp);
			put4bytes(cursor->layerId, fp);	// (the game keeps the number of a layer it added, for removeZBufferLayer)
			UWORD size = cursor->width * cursor->height / 8;
			FWrite(fp, cursor->bitplane, 1, size);
			cursor = cursor->nextPanel;
		}
	} else {
		FPutC(fp, 0);
	}
}

/* The panels of a saved game. The layers that addZBufferLayer made keep their numbers (a text box or a pasted person's panel is taken
   off by its number: with 0, as before 2026-12-15, they stayed for good), and the next number goes on from the saved game's. The file
   number of the room's z-buffer is not in the file (nothing reads zBufferNr). */
BOOL restoreZBuffer(BPTR fp) {
	killZBuffer();		// (it counts as a change of the picture)
	UWORD count = get2bytes(fp);
	lastLayerId = get4bytes(fp);
	if (count == 0) return TRUE;

	zBuffer = CstAllocVec(sizeof(struct zBufferData), MEMF_ANY);
	struct zBufferData *current = zBuffer;

	while (count--) {
		current->width  = get2bytes(fp);
		current->height = get2bytes(fp);
		current->topx   = get2bytes(fp);
		current->topy   = get2bytes(fp);
		current->yz     = get2bytes(fp);
		current->layerId = get4bytes(fp);
		UWORD size = current->width * current->height / 8;
		current->bitplane = CstAllocVec(size, MEMF_CHIP);
		FRead(fp, current->bitplane, 1, size);
		if (count > 0) {
			current->nextPanel = CstAllocVec(sizeof(struct zBufferData), MEMF_ANY);
			current = current->nextPanel;
		} else {
			current->nextPanel = NULL;
		}
	}
	return TRUE;
}

void sortZPal (int *oldpal, int *newpal, int size) {
	int i, tmp;

	for (i = 0; i < size; i ++) {
		newpal[i] = i;
	}

	if (size < 2) return;

	for (i = 1; i < size; i ++) {
		if (oldpal[newpal[i]] < oldpal[newpal[i-1]]) {
			tmp = newpal[i];
			newpal[i] = newpal[i-1];
			newpal[i-1] = tmp;
			i = 0;
		}
	}
}