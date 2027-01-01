; LSPlayer (Light Speed Player, Arnaud Carre, MIT licence: LightSpeedPlayer.LICENSE) for the C code of custom_sound.c. The player itself,
; LightSpeedPlayer.i, is LightSpeedPlayer.asm of https://github.com/arnaud-carre/LSPlayer at commit a6f9868b, unmodified.
; Arguments are on the stack, the result in d0, d2-d7 and a2-a6 stay: GCC's calling convention.

		section code,code

		xdef	LspInit
		xdef	LspTick
		xdef	CstSoundServer

; ULONG LspInit (void *score, void *bank, UBYTE *starts)
; The next LspTick plays the song's first tick. Returns the song's length in ticks. starts is the odd address where the player writes the
; channels whose note begins. Stops the machine on a score or a bank it doesn't know: check them first (sound.c).
LspInit:	movem.l	d2-d7/a2-a6,-(sp)		; 11 registers: 44 bytes
		movem.l	48(sp),a0-a2
		bsr	LSP_MusicInit
		movem.l	(sp)+,d2-d7/a2-a6
		rts

; void LspTick (void *registers)
; One tick. registers stands for $dff0a0, the first channel's registers; the player also writes 10 bytes before it (DMACON).
LspTick:	movem.l	d2-d7/a2-a6,-(sp)
		move.l	48(sp),a6
		bsr	LSP_MusicPlayTick
		movem.l	(sp)+,d2-d7/a2-a6
		rts

; The interrupt server: a1 is its is_Data, the C function to call. Exec goes on to the next server only with the Z flag set.
CstSoundServer:	jsr	(a1)
		moveq	#0,d0
		rts

		include	"support/LightSpeedPlayer.i"
