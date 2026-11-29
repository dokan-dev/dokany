/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.
  Copyright (C) 2015 - 2019 Adrien J. <liryna.stark@gmail.com> and Maxime C. <maxime@islog.com>
  Copyright (C) 2007 - 2011 Hiroki Asakawa <info@dokan-dev.net>

  http://dokan-dev.github.io

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
*/

/*
 * mirror.h - Mount configuration and diagnostic logging (Dokan entry layer)
 *
 * Layer: Dokan entry point and shared mount configuration.
 *
 * Declares process-wide mount options configured by CLI parsing in mirror.c
 * and lightweight diagnostic logging helpers shared across the sample modules.
 */

#ifndef MIRROR_H_
#define MIRROR_H_

#include "../../dokan/dokan.h"

#define MIRROR_VOLUME_NAME_CAPACITY (MAX_PATH + 1)

extern BOOL g_UseStdErr;
extern BOOL g_DebugMode;
extern BOOL g_CaseSensitive;
extern BOOL g_HasSeSecurityPrivilege;
extern BOOL g_ImpersonateCallerUser;
extern WCHAR g_VolumeName[MIRROR_VOLUME_NAME_CAPACITY];

// Emits formatted diagnostic output when g_DebugMode is enabled (to stderr
// when g_UseStdErr is set, or to the attached debugger otherwise).
void MirrorDbgPrint(_In_ LPCWSTR Format, ...);

// Logs the requesting user's account and domain when g_DebugMode is enabled.
void MirrorPrintUserName(_In_ PDOKAN_FILE_INFO DokanFileInfo);

#define MirrorCheckFlag(val, flag)                                             \
  do {                                                                         \
    if ((val) & (flag)) {                                                      \
      MirrorDbgPrint(L"\t" L#flag L"\n");                                      \
    }                                                                          \
  } while (0)

#endif // MIRROR_H_
