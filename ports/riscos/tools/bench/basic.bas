REM Integer, floating-point and string loops: the interpreter alone
S%=0:FOR I%=1 TO 1500000:S%=S%+(I% AND 7)*3:NEXT
X=0:FOR I%=1 TO 300000:X=X+SQR(I%):NEXT
A$="":FOR I%=1 TO 20000:A$=LEFT$(A$+STR$(I%),200):NEXT
PRINT S%;" ";INT(X);" ";LEN(A$)
