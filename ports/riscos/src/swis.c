/* The kernel's SWI names (numbers as the PRMs and RISC OS 5's headers give them), for OS_SWINumberToString,
 * OS_SWINumberFromString and BASIC's SYS "name".
 * Copyright (c) 2026, the OSSys authors. BSD-3-Clause. */
#include "kernel.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>

static const char *const os_names[0x80] = {
  "WriteC", "WriteS", "Write0", "NewLine", "ReadC", "CLI", "Byte", "Word", "File", "Args", "BGet", "BPut", "GBPB",
  "Find", "ReadLine", "Control", "GetEnv", "Exit", "SetEnv", "IntOn", "IntOff", "CallBack", "EnterOS", "BreakPt",
  "BreakCtrl", "UnusedSWI", "UpdateMEMC", "SetCallBack", "Mouse", "Heap", "Module", "Claim", "Release",
  "ReadUnsigned", "GenerateEvent", "ReadVarVal", "SetVarVal", "GSInit", "GSRead", "GSTrans", "BinaryToDecimal",
  "FSControl", "ChangeDynamicArea", "GenerateError", "ReadEscapeState", "EvaluateExpression", "SpriteOp",
  "ReadPalette", "ServiceCall", "ReadVduVariables", "ReadPoint", "UpCall", "CallAVector", "ReadModeVariable",
  "RemoveCursors", "RestoreCursors", "SWINumberToString", "SWINumberFromString", "ValidateAddress", "CallAfter",
  "CallEvery", "RemoveTickerEvent", "InstallKeyHandler", "CheckModeValid",
  "ChangeEnvironment", "ClaimScreenMemory", "ReadMonotonicTime", "SubstituteArgs", "PrettyPrint", "Plot", "WriteN",
  "AddToVector", "WriteEnv", "ReadArgs", "ReadRAMFsLimits", "ClaimDeviceVector", "ReleaseDeviceVector",
  "DelinkApplication", "RelinkApplication", "HeapSort", "ExitAndDie", "ReadMemMapInfo", "ReadMemMapEntries",
  "SetMemMapEntries", "AddCallBack", "ReadDefaultHandler", "SetECFOrigin", "SerialOp", "ReadSysInfo", "Confirm",
  "ChangedBox", "CRC", "ReadDynamicArea", "PrintChar", "ChangeRedirection", "RemoveCallBack", "FindMemMapEntries",
  "SetColour", "ClaimSWI", "ReleaseSWI", "Pointer", "ScreenMode", "DynamicArea", "AbortTrap", "Memory",
  "ClaimProcessorVector", "Reset", "MMUControl", "ResyncTime", "PlatformFeatures", "SynchroniseCodeAreas",
  "CallASWI", "AMBControl", "CallASWIR12", "SpecialControl", "EnterUSR32", "EnterUSR26", "VIDCDivider",
  "NVMemory", 0, "TaskControl", 0, "Hardware", "IICOp", "LeaveOS", "ReadLine32", "SubstituteArgs32", "HeapSort32",
};
static const char *const conv_names[] = {
  /* &D0 */ "ConvertHex1", "ConvertHex2", "ConvertHex4", "ConvertHex6", "ConvertHex8", "ConvertCardinal1",
  "ConvertCardinal2", "ConvertCardinal3", "ConvertCardinal4", "ConvertInteger1", "ConvertInteger2",
  "ConvertInteger3", "ConvertInteger4", "ConvertBinary1", "ConvertBinary2", "ConvertBinary3", "ConvertBinary4",
  "ConvertSpacedCardinal1", "ConvertSpacedCardinal2", "ConvertSpacedCardinal3", "ConvertSpacedCardinal4",
  "ConvertSpacedInteger1", "ConvertSpacedInteger2", "ConvertSpacedInteger3", "ConvertSpacedInteger4",
  "ConvertFixedNetStation", "ConvertNetStation", "ConvertFixedFileSize", "ConvertFileSize",
};

static const char *os_name(uint32_t n) {
  if (n < 0x80) return os_names[n];
  if (n == 0xC0) return "ConvertStandardDateAndTime";
  if (n == 0xC1) return "ConvertDateAndTime";
  if (n >= 0xD0 && n < 0xD0 + sizeof conv_names / sizeof *conv_names) return conv_names[n - 0xD0];
  return 0;
}

const char *swi_name(uint32_t number, char *buf, int size) {
  const char *x = number & 0x20000 ? "X" : "";
  uint32_t n = number & ~0x20000u;
  const char *o = os_name(n);
  if (o) snprintf(buf, (size_t)size, "%sOS_%s", x, o);
  else if (n >= 0x100 && n < 0x200) snprintf(buf, (size_t)size, "%sOS_WriteI+%u", x, n - 0x100);
  else {
    char m[128];
    if (module_swi_name(n, m, sizeof m)) snprintf(buf, (size_t)size, "%s%s", x, m);
    else snprintf(buf, (size_t)size, "User");
  }
  return buf;
}

int swi_number(const char *name) {
  int x = 0;
  if (*name == 'X') { x = 1; name++; }
  if (!strncmp(name, "OS_", 3)) {
    const char *rest = name + 3;
    for (uint32_t n = 0; n < 0x200; n++) {
      const char *o = os_name(n);
      if (o && !strcmp(o, rest)) return (int)(n | (x ? 0x20000u : 0));
    }
    if (!strncmp(rest, "WriteI", 6)) {
      int k = 0; const char *p = rest + 6;
      if (*p == '+') { p++; if (*p == '"' && p[1]) k = (unsigned char)p[1]; else k = (int)strtol(p, 0, 0); }
      return (0x100 + (k & 0xFF)) | (x ? 0x20000 : 0);
    }
    return -1;
  }
  static const char *resfs[] = { "ResourceFS_RegisterFiles", "ResourceFS_DeregisterFiles", "ResourceFS_RegisterFilesExternal", "ResourceFS_DeregisterFilesExternal" };
  for (int i = 0; i < 4; i++) if (!strcmp(name, resfs[i])) return (int)((0x41B40u + (uint32_t)i) | (x ? 0x20000u : 0));
  uint32_t m = module_swi_number(name);
  if (m == ~0u) return -1;
  return (int)(m | (x ? 0x20000u : 0));
}
