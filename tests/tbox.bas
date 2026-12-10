REM The Toolbox and its object modules: a window, a menu and an icon-bar icon from templates made in memory.
ON ERROR PRINT "Error: ";REPORT$;" at ";ERL:END
DIM msgs% 4,ev% 4,fd% 16,id% 32,b% 256,w% 400,m% 300,i% 200,t% 64,s% 16
!msgs%=0:!ev%=0
SYS "Toolbox_Initialise",0,310,msgs%,ev%,"$.tb",fd%,id% TO ver%,task%
PRINT "Toolbox_Initialise: task &";~task%
SYS "Toolbox_GetSysInfo",0,b%,256:PRINT "GetSysInfo 0: ";FNs(b%)
REM A window object from a template in memory: the header, the Window body, a Wimp window block.
$t%="Hello"
w%!0=&82880:w%!4=0:w%!8=102:$(w%+12)="Win"+CHR$0:w%!24=36+76+88:w%!28=w%+36:w%!32=76+88
FOR k%=0 TO 18:w%!(36+4*k%)=0:NEXT:w%!(36+48)=-1
x%=w%+36+76
x%!0=100:x%!4=400:x%!8=700:x%!12=800:x%!16=0:x%!20=0:x%!24=-1:x%!28=&FF000002
x%?32=7:x%?33=2:x%?34=7:x%?35=0:x%?36=3:x%?37=1:x%?38=12:x%?39=0
x%!40=0:x%!44=-1000:x%!48=1000:x%!52=0:x%!56=&13D:x%!60=3<<12:x%!64=1:x%!68=0
x%!72=t%:x%!76=0:x%!80=64:x%!84=0
SYS "Toolbox_CreateObject",1,w% TO win%
SYS "Toolbox_ObjectMiscOp",0,win%,0 TO h%
PRINT "Window object &";~win%;": Wimp handle &";~h%
SYS "Toolbox_ObjectMiscOp",0,win%,12,b%,256:PRINT "Window_GetTitle: ";FNs(b%)
SYS "Toolbox_ShowObject",0,win%,0,0,0,-1
REM A menu object of two entries.
$(t%+16)="Fruit":$(t%+24)="Apple":$(t%+32)="Pear"
m%!0=&828C0:m%!4=0:m%!8=102:$(m%+12)="Menu"+CHR$0:m%!24=28+32+80:m%!28=m%+40:m%!32=32+80
e%=m%+40:e%!0=0:e%!4=t%+16:e%!8=16:e%!12=0:e%!16=0:e%!20=0:e%!24=0:e%!28=2
FOR k%=0 TO 1:f%=e%+32+40*k%:f%!0=0:f%!4=k%:f%!8=t%+24+8*k%:f%!12=8:f%!16=0:f%!20=0:f%!24=0:f%!28=0:f%!32=0:f%!36=0:NEXT
SYS "Toolbox_CreateObject",1,m% TO men%
SYS "Toolbox_ObjectMiscOp",0,men%,5,1,b%,256:PRINT "Menu_GetEntryText 1: ";FNs(b%)
SYS "Toolbox_ObjectMiscOp",0,men%,0,1,1
SYS "Toolbox_ObjectMiscOp",0,men%,1,1 TO tick%:PRINT "Menu_GetTick 1: ";tick%
SYS "Toolbox_ShowObject",0,men%,0,0,0,-1
REM An icon-bar icon with the menu.
$(t%+40)="!edit":$(t%+48)="Menu"
i%!0=&82900:i%!4=0:i%!8=100:$(i%+12)="Bar"+CHR$0:i%!24=28+56:i%!28=i%+40:i%!32=56
j%=i%+40:j%!0=0:j%!4=-1:j%!8=0:j%!12=t%+40:j%!16=12:j%!20=0:j%!24=0:j%!28=0
FOR k%=32 TO 52 STEP 4:j%!k%=0:NEXT
SYS "Toolbox_CreateObject",1,i% TO bar%
SYS "Toolbox_ShowObject",0,bar%,0,0,0,-1
SYS "Toolbox_ObjectMiscOp",0,bar%,0 TO ih%:PRINT "Iconbar_GetIconHandle: ";ih%
SYS "Toolbox_ObjectMiscOp",0,bar%,1,men%
SYS "Toolbox_ObjectMiscOp",0,bar%,2 TO mm%:PRINT "Iconbar_GetMenu is the menu: ";mm%=men%
PRINT "done"
END
DEF FNs(a%):LOCAL s$:WHILE ?a%>=32:s$+=CHR$?a%:a%+=1:ENDWHILE:=s$
