/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors

  http://dokan-dev.github.io

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU Lesser General Public License as published by the Free
Software Foundation; either version 3 of the License, or (at your option) any
later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef DOKAN_CORE_TYPES_H_
#define DOKAN_CORE_TYPES_H_

#include <stdbool.h>
#include <stddef.h>

#ifdef _KERNEL_MODE
// WDK km\crt does not ship <stdint.h>; including MSVC's user-mode <stdint.h>
// pulls in <vcruntime.h> and collides with km\crt\crtdefs.h (C4083/C4005).
// Define the exact C11 fixed-width integer types directly for MSVC KM targets.
#ifndef _STDINT
typedef signed char int8_t;
typedef short int16_t;
typedef int int32_t;
typedef long long int64_t;
typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;
#endif

#ifndef UINT16_MAX
#define UINT16_MAX 0xffffu
#endif
#ifndef INT32_MAX
#define INT32_MAX 0x7fffffff
#endif
#ifndef UINT32_MAX
#define UINT32_MAX 0xffffffffu
#endif
#ifndef INT64_MAX
#define INT64_MAX 0x7fffffffffffffffll
#endif
#ifndef UINT64_MAX
#define UINT64_MAX 0xffffffffffffffffull
#endif
#ifndef SIZE_MAX
#ifdef _WIN64
#define SIZE_MAX 0xffffffffffffffffull
#else
#define SIZE_MAX 0xffffffffu
#endif
#endif
#else
#include <stdint.h>
#endif

// Shared WDK status mirrors used across sys/core/ modules; pinned via
// _Static_assert in sys/abi_static_asserts.c.
#define DOKAN_CORE_STATUS_SUCCESS 0x00000000u
#define DOKAN_CORE_STATUS_INVALID_PARAMETER 0xC000000Du

#endif  // DOKAN_CORE_TYPES_H_
