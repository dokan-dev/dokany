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
 * mirror_operations.h - DOKAN_OPERATIONS registration (Dokan contract layer)
 *
 * Layer: Dokan callback contracts.
 *
 * Exposes callback registration (MirrorInitOperations) and backend mount
 * lifecycle hooks (MirrorInitBackend / MirrorShutdownBackend) so mirror.c stays
 * decoupled from the NTFS storage plumbing.
 */

#ifndef MIRROR_OPERATIONS_H_
#define MIRROR_OPERATIONS_H_

#include <dokan/dokan.h>

// Zero-initializes Operations and registers all mirror DOKAN_OPERATIONS
// callbacks.
void MirrorInitOperations(_Out_ PDOKAN_OPERATIONS Operations);

// Initializes and tears down backend resources around DokanInit / DokanMain /
// DokanShutdown. Custom non-NTFS backends replace these hooks with their own
// startup and teardown logic.
NTSTATUS MirrorInitBackend(void);
void MirrorShutdownBackend(void);

#endif // MIRROR_OPERATIONS_H_
