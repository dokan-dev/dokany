# `sys/core/` -- Portable Pure-C11 Kernel Logic

`sys/core/` contains **Layer 1** pure-C11 kernel helpers compiled both into
`dokan3.sys` (WDK `stdc11`) and into portable user-mode unit tests under
`tests/sys_core/` (ASan+UBSan on Clang/GCC, ASan on MSVC).

## Layering Contract

- **Layer 1 (`sys/core/`):** Pure C11 algorithms and bounds validation using
  only standard freestanding/C11 headers (`<stdint.h>` via `core_types.h`,
  `<stddef.h>`, `<stdbool.h>`).
  - **Forbidden headers:** `<ntifs.h>`, `<wdm.h>`, `<ntddk.h>`, `<windows.h>`,
    `public.h`, `dokan.h`, and `util/*`.
  - **UTF-16 representation:** Always use `uint16_t` (never `wchar_t` or
    `WCHAR`), because `wchar_t` is 4 bytes on Linux and 2 bytes on Windows.
  - **No kernel API mocking:** Do not mock `<ntifs.h>` primitives (`PIRP`,
    `ERESOURCE`, `KSPIN_LOCK`, `KQUEUE`, `Cc*`, `FsRtl*`). Code that depends on
    Windows kernel semantics belongs in Layer 3/4 and is tested on real Windows
    VMs under Driver Verifier (`tests/driver_test/` and `tests/fstest/`).
- **Layer 2 (`sys/abi_static_asserts.c`, outside `sys/core/`):** Compile-time
  `_Static_assert` checks on `sys/public.h` wire layouts, FSCTL codes, and
  mount flags, compiled in both kernel (`sys.vcxproj`) and user-mode
  (`dokan.vcxproj`) Windows targets.
- **Layer 3 (`sys/util/`, `sys/event.c`):** Thin WDK adapters delegating pure
  arithmetic, bounds checks, and UTF-16 parsing into `sys/core/`.
- **Layer 4 (`sys/*.c` IRP dispatchers):** Kernel locking, IRQL transitions,
  IRP cancellation, Cache Manager, and `IO_CSQ` pull-IRP transport verified on
  real Windows VMs.

## Building and Running Unit Tests

Configure and run `tests/sys_core/` with CMake and GoogleTest (version/SHA256
reused from `tests/fstest/deps.json`):

```bash
# Linux (Clang or GCC with ASan + UBSan)
cmake -S tests/sys_core -B tests/sys_core/build -DSYS_CORE_SANITIZERS=ON
cmake --build tests/sys_core/build
ctest --test-dir tests/sys_core/build --output-on-failure
```

```powershell
# Windows (MSVC with ASan; supports Release or Debug)
cmake -S tests/sys_core -B tests/sys_core/build -DSYS_CORE_SANITIZERS=ON
cmake --build tests/sys_core/build --config Release
ctest --test-dir tests/sys_core/build -C Release --output-on-failure
```

Key CMake options:

- `SYS_CORE_SANITIZERS` (`OFF`): enable ASan+UBSan on Clang/GCC or ASan on
  MSVC.
- `SYS_CORE_WERROR` (`ON`): treat compiler warnings as errors.
- `SYS_CORE_USE_SYSTEM_GTEST` (`OFF`): use `find_package(GTest REQUIRED)`
  instead of `FetchContent`.
- `SYS_CORE_GTEST_SOURCE_DIR` (`""`): point to a pre-fetched local GoogleTest
  source tree for offline builds.
