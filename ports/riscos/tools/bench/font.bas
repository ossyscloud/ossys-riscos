REM 2,400 lines of 12-point Trinity painted by the FontManager (ARM code)
MODE 28
GCOL 128+63 TINT 255:CLG
SYS "Font_FindFont",,"Trinity.Medium",12*16,12*16,0,0 TO f%
SYS "ColourTrans_SetFontColours",f%,&FFFFFF00,&00000000,14
FOR R%=1 TO 60
FOR L%=0 TO 39
SYS "Font_Paint",f%,"The quick brown fox jumps over the lazy dog, line "+STR$L%,&10,20,940-L%*23
NEXT
NEXT
SYS "Font_LoseFont",f%
PRINT "font done"
