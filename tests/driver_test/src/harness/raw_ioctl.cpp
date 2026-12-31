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
FOR A PARTICULAR PURPOSE. See the GNU Lesser General Public License for more
details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#include "harness/raw_ioctl.h"

#include "harness/dokan_loader.h"
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/test_config.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <ios>
#include <limits>
#include <memory>
#include <type_traits>
#include <vector>

namespace dokan_driver_test {

std::wstring KernelDeviceToNtPath(std::wstring_view kernel_name) {
  if (kernel_name.starts_with(L"\\Device\\") ||
      kernel_name.starts_with(L"\\??\\")) {
    return std::wstring(kernel_name);
  }
  if (kernel_name.starts_with(L"\\")) {
    return std::wstring(L"\\Device") + std::wstring(kernel_name);
  }
  return std::wstring(L"\\Device\\") + std::wstring(kernel_name);
}

namespace {

std::wstring ExtractFixedWide(const wchar_t *buf, size_t max_chars) {
  size_t len = 0;
  while (len < max_chars && buf[len] != L'\0') {
    ++len;
  }
  return std::wstring(buf, len);
}

bool CancelSingleAndDrain(HANDLE handle, LPOVERLAPPED target,
                          HANDLE event_handle) noexcept {
  ::CancelIoEx(handle, target);
  return ::WaitForSingleObject(event_handle, kCancelDrainTimeoutMs) ==
         WAIT_OBJECT_0;
}

struct AsyncFsctlState {
  fstest::core::UniqueHandle event;
  fstest::nt::IoStatusBlock iosb{};
  std::vector<uint8_t> in_copy;
  std::vector<uint8_t> out_copy;
};

struct AsyncIoctlState {
  fstest::core::UniqueHandle event;
  OVERLAPPED ov{};
  std::vector<uint8_t> in_copy;
  std::vector<uint8_t> out_copy;
};

using FnNtControlFile = fstest::core::NtdllApi::FnNtFsControlFile;

FnNtControlFile ResolveNtDeviceIoControlFile() noexcept {
  static const FnNtControlFile cached = []() noexcept -> FnNtControlFile {
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) {
      return nullptr;
    }
    const FARPROC proc = ::GetProcAddress(ntdll, "NtDeviceIoControlFile");
    if (proc == nullptr) {
      return nullptr;
    }
    FnNtControlFile fn = nullptr;
    static_assert(sizeof(fn) == sizeof(FARPROC));
    std::memcpy(&fn, &proc, sizeof(fn));
    return fn;
  }();
  return cached;
}

void RecordAbandonedControlRequest(const char *kind,
                                   ULONG control_code) noexcept {
  MarkHarnessLeaked();
  RecordFatalTeardownFailure();
  std::fprintf(stderr,
               "[raw_ioctl] %s 0x%08lX did not drain within %lu ms; "
               "abandoning async state to avoid late-completion UAF.\n",
               kind, control_code, kCancelDrainTimeoutMs);
  if (IsRunningGtestCase()) {
    try {
      ADD_FAILURE() << "[raw_ioctl] " << kind << " 0x" << std::hex
                    << control_code << std::dec << " did not drain within "
                    << kCancelDrainTimeoutMs << " ms; abandoning async state.";
    } catch (...) {
    }
  }
}

FsctlOutcome SendNtControlBounded(FnNtControlFile fn, const char *kind,
                                  HANDLE handle, ULONG control_code,
                                  const void *in_buffer, ULONG in_size,
                                  void *out_buffer, ULONG out_size,
                                  DWORD timeout_ms) {
  FsctlOutcome outcome;
  if (fn == nullptr) {
    outcome.status = STATUS_PROCEDURE_NOT_FOUND;
    return outcome;
  }
  auto state = std::make_unique<AsyncFsctlState>();
  state->event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                    /*bInitialState=*/FALSE, nullptr));
  if (!state->event.valid()) {
    outcome.status = STATUS_INSUFFICIENT_RESOURCES;
    return outcome;
  }
  void *in_ptr = nullptr;
  if (in_buffer != nullptr && in_size > 0) {
    state->in_copy.resize(in_size);
    std::memcpy(state->in_copy.data(), in_buffer, in_size);
    in_ptr = state->in_copy.data();
  }
  void *out_ptr = nullptr;
  if (out_buffer != nullptr && out_size > 0) {
    state->out_copy.resize(out_size);
    std::memcpy(state->out_copy.data(), out_buffer, out_size);
    out_ptr = state->out_copy.data();
  }
  const NTSTATUS st =
      fn(handle, state->event.get(), nullptr, &state->iosb, &state->iosb,
         control_code, in_ptr, in_size, out_ptr, out_size);
  if (st == STATUS_PENDING) {
    const DWORD wait_rc = ::WaitForSingleObject(state->event.get(), timeout_ms);
    if (wait_rc != WAIT_OBJECT_0) {
      if (!CancelSingleAndDrain(handle,
                                reinterpret_cast<LPOVERLAPPED>(&state->iosb),
                                state->event.get())) {
        RecordAbandonedControlRequest(kind, control_code);
        static_cast<void>(state.release());
      }
      outcome.timed_out = true;
      outcome.status = STATUS_IO_TIMEOUT;
      return outcome;
    }
    outcome.status = state->iosb.status;
    outcome.information = state->iosb.information;
  } else {
    outcome.status = st;
    outcome.information = state->iosb.information;
  }
  if (out_ptr != nullptr) {
    std::memcpy(out_buffer, out_ptr, out_size);
  }
  return outcome;
}

}  // namespace

fstest::core::Win32Result<fstest::core::UniqueHandle> OpenGlobalControlDevice(
    ACCESS_MASK desired_access) {
  fstest::core::Win32Result<fstest::core::UniqueHandle> result;
  HANDLE raw = ::CreateFileW(kDokanGlobalDevicePath, desired_access,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
  if (raw == INVALID_HANDLE_VALUE) {
    result.error = ::GetLastError();
    return result;
  }
  result.value.emplace(raw);
  return result;
}

fstest::core::NtResult<fstest::core::UniqueHandle> OpenNtObject(
    std::wstring_view nt_path, ACCESS_MASK desired_access, ULONG share_access,
    ULONG create_options) {
  fstest::core::NtResult<fstest::core::UniqueHandle> result;
  const auto &ntdll = fstest::core::Ntdll();
  if (ntdll.NtCreateFile == nullptr) {
    result.status = STATUS_PROCEDURE_NOT_FOUND;
    return result;
  }
  std::wstring storage(nt_path);
  if (storage.size() > fstest::nt::kMaxUnicodeStringChars) {
    result.status = STATUS_NAME_TOO_LONG;
    return result;
  }
  fstest::nt::UnicodeString us =
      fstest::nt::MakeUnicodeString(storage.data(), storage.size());
  fstest::nt::ObjectAttributes oa =
      fstest::nt::MakeObjectAttributes(&us, fstest::nt::kObjCaseInsensitive);
  fstest::nt::IoStatusBlock iosb{};
  HANDLE raw = nullptr;
  result.status = ntdll.NtCreateFile(&raw, desired_access, &oa, &iosb, nullptr,
                                     FILE_ATTRIBUTE_NORMAL, share_access,
                                     FILE_OPEN, create_options, nullptr, 0);
  result.information = iosb.information;
  if (fstest::nt::NtSuccess(result.status)) {
    result.value.emplace(raw);
  }
  return result;
}

FsctlOutcome SendFsctlBounded(HANDLE handle, ULONG fsctl_code,
                              const void *in_buffer, ULONG in_size,
                              void *out_buffer, ULONG out_size,
                              DWORD timeout_ms) {
  return SendNtControlBounded(fstest::core::Ntdll().NtFsControlFile, "FSCTL",
                              handle, fsctl_code, in_buffer, in_size,
                              out_buffer, out_size, timeout_ms);
}

FsctlOutcome SendNtDeviceIoctlBounded(HANDLE handle, ULONG ioctl_code,
                                      const void *in_buffer, ULONG in_size,
                                      void *out_buffer, ULONG out_size,
                                      DWORD timeout_ms) {
  return SendNtControlBounded(ResolveNtDeviceIoControlFile(), "IOCTL", handle,
                              ioctl_code, in_buffer, in_size, out_buffer,
                              out_size, timeout_ms);
}

IoctlOutcome SendIoctlBounded(HANDLE handle, ULONG ioctl_code,
                              const void *in_buffer, DWORD in_size,
                              void *out_buffer, DWORD out_size,
                              DWORD timeout_ms) {
  IoctlOutcome outcome;
  auto state = std::make_unique<AsyncIoctlState>();
  state->event.reset(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                    /*bInitialState=*/FALSE, nullptr));
  if (!state->event.valid()) {
    outcome.win32_error = ::GetLastError();
    return outcome;
  }
  void *in_ptr = nullptr;
  if (in_buffer != nullptr && in_size > 0) {
    state->in_copy.resize(in_size);
    std::memcpy(state->in_copy.data(), in_buffer, in_size);
    in_ptr = state->in_copy.data();
  }
  void *out_ptr = nullptr;
  if (out_buffer != nullptr && out_size > 0) {
    state->out_copy.resize(out_size);
    std::memcpy(state->out_copy.data(), out_buffer, out_size);
    out_ptr = state->out_copy.data();
  }
  state->ov.hEvent = state->event.get();
  DWORD returned = 0;
  const BOOL ok = ::DeviceIoControl(handle, ioctl_code, in_ptr, in_size,
                                    out_ptr, out_size, &returned, &state->ov);
  if (ok != FALSE) {
    outcome.succeeded = true;
    outcome.bytes_returned = returned;
    if (out_ptr != nullptr) {
      std::memcpy(out_buffer, out_ptr, out_size);
    }
    return outcome;
  }
  const DWORD err = ::GetLastError();
  if (err != ERROR_IO_PENDING) {
    outcome.win32_error = err;
    if (out_ptr != nullptr) {
      std::memcpy(out_buffer, out_ptr, out_size);
    }
    return outcome;
  }
  if (::WaitForSingleObject(state->event.get(), timeout_ms) != WAIT_OBJECT_0) {
    if (!CancelSingleAndDrain(handle, &state->ov, state->event.get())) {
      RecordAbandonedControlRequest("IOCTL", ioctl_code);
      static_cast<void>(state.release());
    }
    outcome.timed_out = true;
    outcome.win32_error = ERROR_TIMEOUT;
    return outcome;
  }
  if (::GetOverlappedResult(handle, &state->ov, &returned, /*bWait=*/FALSE) !=
      FALSE) {
    outcome.succeeded = true;
    outcome.bytes_returned = returned;
  } else {
    outcome.win32_error = ::GetLastError();
  }
  if (out_ptr != nullptr) {
    std::memcpy(out_buffer, out_ptr, out_size);
  }
  return outcome;
}

bool QueryDriverVersionRaw(ULONG *version_out, DWORD timeout_ms,
                           std::string *error_out) {
  auto global = OpenGlobalControlDevice(FILE_READ_ATTRIBUTES);
  if (!global.ok()) {
    *error_out = "Failed to open Dokan global device: " +
                 fstest::core::FormatWin32Error(global.error);
    return false;
  }
  ULONG version = 0;
  const FsctlOutcome res =
      SendFsctlBounded(global.value->get(), FSCTL_GET_VERSION, nullptr, 0,
                       &version, sizeof(version), timeout_ms);
  if (!res.succeeded_strict()) {
    *error_out =
        "FSCTL_GET_VERSION failed: " + fstest::core::FormatNtStatus(res.status);
    return false;
  }
  if (res.information != sizeof(version)) {
    *error_out = "FSCTL_GET_VERSION returned unexpected byte count " +
                 std::to_string(res.information) + " (expected " +
                 std::to_string(sizeof(version)) + ")";
    return false;
  }
  *version_out = version;
  return true;
}

bool QueryVolumeMetricsRaw(std::wstring_view kernel_device_name,
                           VolumeMetricsSnapshot *metrics_out, DWORD timeout_ms,
                           std::string *error_out) {
  const std::wstring nt_path = KernelDeviceToNtPath(kernel_device_name);
  auto handle = OpenNtObject(nt_path, FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  if (!handle.ok()) {
    *error_out = "Failed to open disk device '" +
                 fstest::core::WideToUtf8(nt_path) +
                 "': " + fstest::core::FormatNtStatus(handle.status);
    return false;
  }
  VOLUME_METRICS raw{};
  const FsctlOutcome res =
      SendFsctlBounded(handle.value->get(), FSCTL_GET_VOLUME_METRICS, nullptr,
                       0, &raw, sizeof(raw), timeout_ms);
  if (!res.succeeded_strict()) {
    *error_out = "FSCTL_GET_VOLUME_METRICS failed: " +
                 fstest::core::FormatNtStatus(res.status);
    return false;
  }
  if (res.information != sizeof(raw)) {
    *error_out = "FSCTL_GET_VOLUME_METRICS returned unexpected byte count " +
                 std::to_string(res.information) + " (expected " +
                 std::to_string(sizeof(raw)) + ")";
    return false;
  }
  if (raw.StructSize != sizeof(VOLUME_METRICS) || raw.Reserved != 0) {
    *error_out =
        "FSCTL_GET_VOLUME_METRICS returned unexpected header "
        "(StructSize=" +
        std::to_string(raw.StructSize) +
        ", Reserved=" + std::to_string(raw.Reserved) + ")";
    return false;
  }
  metrics_out->normal_gc_cycles = raw.NormalFcbGarbageCollectionCycles;
  metrics_out->normal_gc_passes = raw.NormalFcbGarbageCollectionPasses;
  metrics_out->forced_gc_passes = raw.ForcedFcbGarbageCollectionPasses;
  metrics_out->fcb_allocations = raw.FcbAllocations;
  metrics_out->fcb_deletions = raw.FcbDeletions;
  metrics_out->fcb_gc_cancellations = raw.FcbGarbageCollectionCancellations;
  metrics_out->large_irp_canceled = raw.LargeIRPRegistrationCanceled;
  metrics_out->fsctl_volume_label_count = raw.FsctlVolumeLabelCount;
  return true;
}

namespace {

constexpr uint8_t kMountListPoisonByte = 0xCCu;

bool DecodeMountPointWireSlice(const uint8_t *entry_base, size_t struct_size,
                               size_t limit, ULONG slice_offset,
                               ULONG slice_length, std::wstring *out) {
  out->clear();
  if (slice_length == 0u) {
    return slice_offset == 0u;
  }
  if ((slice_length % sizeof(WCHAR)) != 0u || slice_offset < struct_size ||
      slice_offset > limit || slice_length > limit - slice_offset ||
      sizeof(WCHAR) > limit - slice_offset - slice_length) {
    return false;
  }
  WCHAR trailing_nul = L'X';
  std::memcpy(&trailing_nul, entry_base + slice_offset + slice_length,
              sizeof(trailing_nul));
  if (trailing_nul != L'\0') {
    return false;
  }
  out->assign(slice_length / sizeof(WCHAR), L'\0');
  std::memcpy(out->data(), entry_base + slice_offset, slice_length);
  return true;
}

bool FetchRawMountPointListBytes(HANDLE global_handle, DWORD timeout_ms,
                                 std::vector<uint8_t> *raw_out,
                                 size_t *bytes_out) {
  ULONG cap = 16u * 1024u;
  for (;;) {
    raw_out->assign(cap, kMountListPoisonByte);
    const FsctlOutcome res =
        SendFsctlBounded(global_handle, FSCTL_EVENT_MOUNTPOINT_LIST, nullptr, 0,
                         raw_out->data(), cap, timeout_ms);
    if (res.timed_out) {
      return false;
    }
    if (res.status == STATUS_SUCCESS) {
      if (res.information > raw_out->size()) {
        return false;
      }
      *bytes_out = res.information;
      return true;
    }
    if (res.status != STATUS_BUFFER_OVERFLOW || cap >= (4u * 1024u * 1024u)) {
      return false;
    }
    cap *= 2u;
  }
}

}  // namespace

bool QueryDecodedMountPointListRaw(
    HANDLE global_handle, DWORD timeout_ms,
    std::vector<RawMountPointEntry> *entries_out) {
  entries_out->clear();
  std::vector<uint8_t> raw;
  size_t total = 0u;
  if (!FetchRawMountPointListBytes(global_handle, timeout_ms, &raw, &total)) {
    return false;
  }
  std::vector<RawMountPointEntry> decoded;
  size_t offset = 0u;
  while (offset < total) {
    const size_t remaining = total - offset;
    if (remaining < DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE) {
      return false;
    }
    const uint8_t *entry_base = raw.data() + offset;
    EVENT_MOUNT_POINT_INFO hdr{};
    std::memcpy(&hdr, entry_base, DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE);
    if (hdr.NextEntryOffset != 0u &&
        ((hdr.NextEntryOffset & 7u) != 0u ||
         hdr.NextEntryOffset >
             remaining - DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE)) {
      return false;
    }
    const size_t limit =
        hdr.NextEntryOffset != 0u ? hdr.NextEntryOffset : remaining;
    if (limit > remaining ||
        hdr.StructSize < DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE ||
        hdr.StructSize > limit) {
      return false;
    }
    RawMountPointEntry entry;
    entry.struct_size = hdr.StructSize;
    entry.type = hdr.Type;
    entry.session_id = hdr.SessionId;
    entry.mount_options = hdr.MountOptions;
    entry.mount_point_length = hdr.MountPointLength;
    entry.unc_name_length = hdr.UNCNameLength;
    entry.device_name_length = hdr.DeviceNameLength;
    if (!DecodeMountPointWireSlice(entry_base, hdr.StructSize, limit,
                                   hdr.MountPointOffset, hdr.MountPointLength,
                                   &entry.mount_point) ||
        !DecodeMountPointWireSlice(entry_base, hdr.StructSize, limit,
                                   hdr.UNCNameOffset, hdr.UNCNameLength,
                                   &entry.unc_name) ||
        !DecodeMountPointWireSlice(entry_base, hdr.StructSize, limit,
                                   hdr.DeviceNameOffset, hdr.DeviceNameLength,
                                   &entry.device_name)) {
      return false;
    }
    decoded.push_back(std::move(entry));
    if (hdr.NextEntryOffset == 0u) {
      break;
    }
    offset += hdr.NextEntryOffset;
  }
  *entries_out = std::move(decoded);
  return true;
}

bool FindDecodedMountPointRaw(
    HANDLE global_handle, DWORD timeout_ms,
    const std::function<bool(const RawMountPointEntry &)> &matches,
    bool *found_out, RawMountPointEntry *entry_out) {
  *found_out = false;
  std::vector<RawMountPointEntry> entries;
  if (!QueryDecodedMountPointListRaw(global_handle, timeout_ms, &entries)) {
    return false;
  }
  for (RawMountPointEntry &entry : entries) {
    if (matches(entry)) {
      *found_out = true;
      if (entry_out != nullptr) {
        *entry_out = std::move(entry);
      }
      return true;
    }
  }
  return true;
}

bool WaitUntilRawMountAbsent(
    HANDLE global_handle, DWORD timeout_ms,
    const std::function<bool(const RawMountPointEntry &)> &matches) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    const ULONGLONG now = ::GetTickCount64();
    const DWORD step_timeout =
        (now < deadline) ? static_cast<DWORD>(deadline - now) : 1u;
    bool found = true;
    if (FindDecodedMountPointRaw(global_handle, step_timeout, matches, &found,
                                 nullptr) &&
        !found) {
      return true;
    }
    const ULONGLONG after = ::GetTickCount64();
    if (after >= deadline) {
      return false;
    }
    const ULONGLONG rem = deadline - after;
    WaitBoundedMs(rem < 25u ? static_cast<DWORD>(rem) : 25u);
  }
}

FsctlOutcome ReleaseMountByNameRaw(HANDLE global_handle,
                                   std::wstring_view mount_point,
                                   DWORD timeout_ms) {
  const size_t max_chars =
      ((std::numeric_limits<USHORT>::max)() - sizeof(WCHAR)) / sizeof(WCHAR);
  if (mount_point.size() > max_chars) {
    FsctlOutcome outcome;
    outcome.status = STATUS_NAME_TOO_LONG;
    return outcome;
  }
  const ULONG byte_len = static_cast<ULONG>(mount_point.size() * sizeof(WCHAR));
  const size_t total_size =
      FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer) + byte_len +
      sizeof(WCHAR);
  std::vector<uint8_t> buf(total_size, 0);
  auto *header =
      reinterpret_cast<PDOKAN_UNICODE_STRING_INTERMEDIATE>(buf.data());
  header->Length = static_cast<USHORT>(byte_len);
  header->MaximumLength = static_cast<USHORT>(byte_len + sizeof(WCHAR));
  if (byte_len > 0) {
    std::memcpy(header->Buffer, mount_point.data(), byte_len);
  }
  return SendFsctlBounded(global_handle, FSCTL_EVENT_RELEASE, buf.data(),
                          static_cast<ULONG>(buf.size()), nullptr, 0,
                          timeout_ms);
}

std::vector<uint8_t> PackEventStart(const RawEventStartParams &params) {
  static_assert(kDefaultDriverVersion == DOKAN_DRIVER_VERSION);
  static_assert(DOKAN_DRIVER_MINOR_VERSION == 0u);
  static_assert(DOKAN_DISK_FILE_SYSTEM == 0);
  const size_t mp_bytes = params.mount_point.size() * sizeof(WCHAR);
  const size_t unc_bytes = params.unc_name.size() * sizeof(WCHAR);
  const size_t sd_bytes = params.volume_security_descriptor.size();
  size_t total = sizeof(EVENT_START);
  size_t mp_offset = 0;
  size_t unc_offset = 0;
  size_t sd_offset = 0;
  if (mp_bytes > 0) {
    mp_offset = total;
    total += mp_bytes;
  }
  if (unc_bytes > 0) {
    unc_offset = total;
    total += unc_bytes;
  }
  if (sd_bytes > 0) {
    total = (total + 7u) & ~size_t{7u};
    sd_offset = total;
    total += sd_bytes;
  }
  std::vector<uint8_t> buf(total, 0);
  auto *hdr = reinterpret_cast<PEVENT_START>(buf.data());
  hdr->StructSize = sizeof(EVENT_START);
  hdr->UserVersion = params.user_version;
  hdr->MinorVersion = params.minor_version;
  hdr->DeviceType = params.device_type;
  hdr->Flags = params.flags;
  hdr->RequestedFeatures = params.requested_features;
  hdr->IrpTimeout = params.irp_timeout;
  hdr->FcbGarbageCollectionIntervalMs = params.gc_interval_ms;
  hdr->BaseVolumeGuid = params.base_volume_guid;
  hdr->SectorSize = params.sector_size;
  hdr->AllocationUnitSize = params.allocation_unit_size;
  hdr->RequiredFeatures = params.required_features;
  if (mp_bytes > 0) {
    hdr->MountPointOffset = static_cast<ULONG>(mp_offset);
    hdr->MountPointLength = static_cast<ULONG>(mp_bytes);
    std::memcpy(buf.data() + mp_offset, params.mount_point.data(), mp_bytes);
  }
  if (unc_bytes > 0) {
    hdr->UNCNameOffset = static_cast<ULONG>(unc_offset);
    hdr->UNCNameLength = static_cast<ULONG>(unc_bytes);
    std::memcpy(buf.data() + unc_offset, params.unc_name.data(), unc_bytes);
  }
  if (sd_bytes > 0) {
    hdr->VolumeSecurityDescriptorOffset = static_cast<ULONG>(sd_offset);
    hdr->VolumeSecurityDescriptorLength = static_cast<ULONG>(sd_bytes);
    std::memcpy(buf.data() + sd_offset,
                params.volume_security_descriptor.data(), sd_bytes);
  }
  return buf;
}

RawDriverSession::~RawDriverSession() {
  if (!active_) {
    disk_handle_.reset();
    return;
  }
  try {
    const std::wstring mp = mount_point_;
    const DWORD timeout_ms = GetTestConfig().timeout_ms;
    std::string enum_err;
    if (!Release(timeout_ms) && IsRunningGtestCase() &&
        (mp.empty() || FindActiveMountPoint(mp, nullptr, &enum_err) ||
         !enum_err.empty())) {
      ADD_FAILURE() << "[RawDriverSession] teardown failed to release mount '"
                    << fstest::core::WideToUtf8(mp) << "'";
    }
  } catch (...) {
    MarkMountAbandoned();
    RecordFatalTeardownFailure();
  }
}

bool RawDriverSession::Start(std::wstring_view mount_point, ULONG64 event_flags,
                             ULONG gc_interval_ms, DWORD timeout_ms,
                             std::string *error_out) {
  Release(timeout_ms);
  auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
  if (!global.ok()) {
    *error_out = "Failed to open Dokan global device: " +
                 fstest::core::FormatWin32Error(global.error);
    RecordFatalSetupFailure();
    return false;
  }
  RawEventStartParams params;
  params.flags = event_flags;
  params.gc_interval_ms = gc_interval_ms;
  params.mount_point = std::wstring(mount_point);
  const std::vector<uint8_t> start_storage = PackEventStart(params);

  EVENT_DRIVER_INFO driver_info{};
  const FsctlOutcome res = SendFsctlBounded(
      global.value->get(), FSCTL_EVENT_START, start_storage.data(),
      static_cast<ULONG>(start_storage.size()), &driver_info,
      sizeof(driver_info), timeout_ms);
  const std::wstring extracted_name = ExtractFixedWide(
      driver_info.DeviceName, std::size(driver_info.DeviceName));
  auto cleanup_if_mounted = [&]() {
    if (res.ok() && driver_info.Status == DOKAN_MOUNTED) {
      mount_point_ = std::wstring(mount_point);
      info_.device_name = extracted_name;
      active_ = true;
      static_cast<void>(Release(timeout_ms));
    }
  };
  if (!res.succeeded_strict()) {
    cleanup_if_mounted();
    *error_out =
        "FSCTL_EVENT_START failed: " + fstest::core::FormatNtStatus(res.status);
    RecordFatalSetupFailure();
    return false;
  }
  if (res.information != sizeof(driver_info)) {
    cleanup_if_mounted();
    *error_out = "FSCTL_EVENT_START returned unexpected byte count " +
                 std::to_string(res.information) + " (expected " +
                 std::to_string(sizeof(driver_info)) + ")";
    RecordFatalSetupFailure();
    return false;
  }
  if (driver_info.StructSize != sizeof(driver_info)) {
    cleanup_if_mounted();
    *error_out = "FSCTL_EVENT_START returned unexpected StructSize " +
                 std::to_string(driver_info.StructSize) + " (expected " +
                 std::to_string(sizeof(driver_info)) + ")";
    RecordFatalSetupFailure();
    return false;
  }
  if (driver_info.DriverVersion != static_cast<ULONG>(DOKAN_DRIVER_VERSION)) {
    cleanup_if_mounted();
    *error_out = "FSCTL_EVENT_START returned unexpected DriverVersion " +
                 std::to_string(driver_info.DriverVersion) + " (expected " +
                 std::to_string(DOKAN_DRIVER_VERSION) + ")";
    RecordFatalSetupFailure();
    return false;
  }
  if (driver_info.Status != DOKAN_MOUNTED) {
    *error_out = "FSCTL_EVENT_START returned driver status " +
                 std::to_string(driver_info.Status) +
                 " (flags=" + std::to_string(driver_info.Flags) + ", detail=" +
                 fstest::core::FormatNtStatus(driver_info.DetailStatus) + ")";
    RecordFatalSetupFailure();
    return false;
  }
  if (extracted_name.empty()) {
    cleanup_if_mounted();
    *error_out = "FSCTL_EVENT_START returned empty DeviceName.";
    RecordFatalSetupFailure();
    return false;
  }
  mount_point_ = std::wstring(mount_point);
  info_.driver_version = driver_info.DriverVersion;
  info_.minor_version = driver_info.MinorVersion;
  info_.status = driver_info.Status;
  info_.flags = driver_info.Flags;
  info_.device_number = driver_info.DeviceNumber;
  info_.mount_id = driver_info.MountId;
  info_.supported_features = driver_info.SupportedFeatures;
  info_.active_features = driver_info.ActiveFeatures;
  info_.detail_status = driver_info.DetailStatus;
  info_.device_name = extracted_name;
  info_.actual_drive_letter = driver_info.ActualDriveLetter;
  active_ = true;
  return true;
}

bool RawDriverSession::OpenDiskDevice(std::string *error_out) {
  if (!active_ || info_.device_name.empty()) {
    *error_out = "RawDriverSession is not active.";
    return false;
  }
  const std::wstring nt_path = KernelDeviceToNtPath(info_.device_name);
  // Open the raw disk device with attribute-only access (matching Win32
  // CreateFileW(..., 0, ...) in dokan/dokan.c) so FSCTLs route to the DCB
  // (DokanDiskUserFsRequest) instead of traversing the VPB to the VCB.
  auto opened = OpenNtObject(nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
  if (!opened.ok()) {
    *error_out = "Failed to open raw disk device '" +
                 fstest::core::WideToUtf8(nt_path) +
                 "': " + fstest::core::FormatNtStatus(opened.status);
    return false;
  }
  disk_handle_ = std::move(*opened.value);
  return true;
}

bool RawDriverSession::Release(DWORD timeout_ms, bool *primary_succeeded_out) {
  if (primary_succeeded_out != nullptr) {
    *primary_succeeded_out = false;
  }
  if (!active_) {
    disk_handle_.reset();
    return true;
  }
  bool released = false;
  bool primary_ok = false;
  const bool had_disk_handle = disk_handle_.valid();
  if (had_disk_handle) {
    const FsctlOutcome res =
        SendFsctlBounded(disk_handle_.get(), FSCTL_EVENT_RELEASE, nullptr, 0,
                         nullptr, 0, timeout_ms);
    released = res.succeeded_strict();
    primary_ok = released && res.information == 0u;
    disk_handle_.reset();
  }
  if (!released && !info_.device_name.empty()) {
    const std::wstring nt_path = KernelDeviceToNtPath(info_.device_name);
    auto opened = OpenNtObject(nt_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
    if (opened.ok()) {
      const FsctlOutcome res =
          SendFsctlBounded(opened.value->get(), FSCTL_EVENT_RELEASE, nullptr, 0,
                           nullptr, 0, timeout_ms);
      released = res.succeeded_strict();
      if (!had_disk_handle) {
        primary_ok = released && res.information == 0u;
      }
    }
  }
  if (!released && !mount_point_.empty()) {
    auto global = OpenGlobalControlDevice(GENERIC_READ | GENERIC_WRITE);
    if (global.ok()) {
      const FsctlOutcome res =
          ReleaseMountByNameRaw(global.value->get(), mount_point_, timeout_ms);
      released = res.succeeded_strict();
    }
  }
  if (primary_succeeded_out != nullptr) {
    *primary_succeeded_out = primary_ok;
  }
  if (!released) {
    const bool still_active =
        mount_point_.empty() || !WaitUntilMountAbsent(mount_point_, timeout_ms);
    if (still_active) {
      RecordFatalTeardownFailure();
      MarkMountAbandoned();
      std::fprintf(stderr,
                   "[RawDriverSession] failed to release active mount '%s'.\n",
                   fstest::core::WideToUtf8(mount_point_).c_str());
    }
  }
  MarkReleased();
  return released;
}

void RawDriverSession::MarkReleased() noexcept {
  disk_handle_.reset();
  active_ = false;
  info_ = RawMountInfo{};
  mount_point_.clear();
}

void RawSessionStopGuard::ReleaseNow() noexcept {
  if (stop != nullptr) {
    stop->store(true, std::memory_order_release);
  }
  if (session != nullptr && !released) {
    try {
      released = session->Release(timeout_ms);
    } catch (...) {
      session->MarkReleased();
      MarkMountAbandoned();
      RecordFatalTeardownFailure();
    }
  }
}

}  // namespace dokan_driver_test
