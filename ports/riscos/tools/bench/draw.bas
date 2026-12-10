REM 800 Bezier paths filled and stroked by Draw (ARM code)
MODE 28
DIM p% 4096,c% 16:!c%=0:c%!4=&A0000:c%!8=&1010:c%!12=&1010
FOR R%=1 TO 100
GCOL 128+63 TINT 255:CLG
FOR k%=0 TO 7
q%=p%
!q%=2:q%!4=(100+k%*60)*256:q%!8=(100+k%*20)*256:q%+=12
!q%=6:q%!4=(300+k%*60)*256:q%!8=(900)*256:q%!12=(700)*256:q%!16=(900-k%*30)*256:q%!20=(1100)*256:q%!24=(200+k%*30)*256:q%+=28
!q%=8:q%!4=(200)*256:q%!8=(150)*256:q%+=12
!q%=5:q%+=4:!q%=0
GCOL k%+1
SYS "Draw_Fill",p%,0,0,0
SYS "Draw_Stroke",p%,0,0,0,4*256,c%,0
NEXT
NEXT
PRINT "draw done"
