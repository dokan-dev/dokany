/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors

  http://dokan-dev.github.io

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU Lesser General Public License as published by the Free
Software Foundation; either version 3 of the License, or (at your option) any
later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
A PARTICULAR PURPOSE. See the GNU Lesser General Public License for more
details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#include "harness/dokan_headers.h"
#include "harness/async_io.h"
#include "harness/controllable_fs.h"
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/notify_helpers.h"
#include "harness/raw_ioctl.h"
#include "harness/scoped_mount.h"
#include "harness/test_config.h"
#include "harness/token_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <sddl.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dokan_driver_test {
namespace {

using fstest::core::kShareAll;

constexpr UCHAR kIrpMjCreate = 0x00;
constexpr UCHAR kIrpMjClose = 0x02;
constexpr UCHAR kIrpMjCleanup = 0x12;
constexpr UCHAR kIrpMjQuerySecurity = 0x14;
constexpr UCHAR kIrpMjSetSecurity = 0x15;
constexpr ULONG kFileOpened = 1;
constexpr uint8_t kSentinelByte = 0xA5u;

constexpr NTSTATUS kStatusReparse = static_cast<NTSTATUS>(0x00000104L);

struct LocalFreeDeleter {
  void operator()(void *ptr) const noexcept {
    if (ptr != nullptr) {
      ::LocalFree(ptr);
    }
  }
};

using UniqueLocalMem = std::unique_ptr<void, LocalFreeDeleter>;

struct ReleaseSessionOnAbort {
  RawSessionStopGuard *guard = nullptr;
  bool armed = true;

  ~ReleaseSessionOnAbort() {
    if (armed && guard != nullptr) {
      guard->ReleaseNow();
    }
  }
};

struct CapturedSecurityEvent {
  ULONG64 serial = 0;
  ULONG64 context = 0;
  SECURITY_INFORMATION security_info = 0;
  ULONG buffer_length = 0;
  ULONG buffer_offset = 0;
  std::vector<uint8_t> payload;
};

EVENT_INFORMATION MakeSimpleReply(ULONG64 serial, NTSTATUS status,
                                  ULONG64 context = 0, ULONG create_info = 0,
                                  ULONG flags = 0) {
  EVENT_INFORMATION reply{};
  reply.Length = sizeof(reply);
  reply.Flags = flags;
  reply.SerialNumber = serial;
  reply.Status = status;
  reply.Context = context;
  reply.Operation.Create.Information = create_info;
  return reply;
}

FsctlOutcome SendCreateReplyNoPull(HANDLE disk, EVENT_INFORMATION reply,
                                   DWORD timeout_ms,
                                   EVENT_CONTEXT *orphan_out = nullptr) {
  reply.Flags |= DOKAN_EVENT_INFO_CREATE_REPLY | DOKAN_EVENT_INFO_NO_PULL;
  EVENT_CONTEXT local_orphan{};
  EVENT_CONTEXT *dst = orphan_out != nullptr ? orphan_out : &local_orphan;
  const bool needs_out = fstest::nt::NtSuccess(reply.Status);
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                          sizeof(reply), needs_out ? dst : nullptr,
                          needs_out ? DOKAN_EVENT_CONTEXT_V3_0_SIZE : 0u,
                          timeout_ms);
}

EVENT_INFORMATION MakeNonBlockingProbe() {
  EVENT_INFORMATION probe{};
  probe.Length = sizeof(probe);
  probe.SerialNumber = 0;
  probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  return probe;
}

FsctlOutcome ArmRawSession(HANDLE disk, DWORD timeout_ms) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &probe,
                          sizeof(probe), nullptr, 0, timeout_ms);
}

std::vector<uint8_t> BuildReplyWithPayload(
    ULONG64 serial, NTSTATUS status, ULONG64 context, const uint8_t *payload,
    ULONG payload_len, ULONG reported_buffer_len, ULONG length_needed = 0u,
    ULONG reserved0 = 0u) {
  const size_t total = (std::max)(sizeof(EVENT_INFORMATION),
                                  offsetof(EVENT_INFORMATION, Buffer) +
                                      static_cast<size_t>(payload_len));
  std::vector<uint8_t> buf(total, 0u);
  auto *reply = reinterpret_cast<PEVENT_INFORMATION>(buf.data());
  reply->Length = static_cast<ULONG>(total);
  reply->SerialNumber = serial;
  reply->Status = status;
  reply->Context = context;
  reply->BufferLength = reported_buffer_len;
  reply->Operation.Security.LengthNeeded = length_needed;
  reply->Operation.Security.Reserved0 = reserved0;
  if (payload != nullptr && payload_len > 0) {
    std::memcpy(buf.data() + offsetof(EVENT_INFORMATION, Buffer), payload,
                payload_len);
  }
  return buf;
}

void ReplyToIncidentalEvent(HANDLE disk, const EVENT_CONTEXT *ev,
                            DWORD timeout_ms) {
  if (ev->SerialNumber == 0u || ev->MajorFunction == kIrpMjClose ||
      ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
    return;
  }
  if (ev->MajorFunction == kIrpMjCreate) {
    const EVENT_INFORMATION reply =
        MakeSimpleReply(ev->SerialNumber, STATUS_SUCCESS, 0u, kFileOpened);
    static_cast<void>(SendCreateReplyNoPull(disk, reply, timeout_ms));
    return;
  }
  const NTSTATUS status = (ev->MajorFunction == kIrpMjCleanup)
                              ? STATUS_SUCCESS
                              : STATUS_NOT_IMPLEMENTED;
  const EVENT_INFORMATION reply = MakeSimpleReply(ev->SerialNumber, status, 0u);
  static_cast<void>(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                                     sizeof(reply), nullptr, 0, timeout_ms));
}

bool CreateEventMatchesSuffix(const EVENT_CONTEXT *ev, ULONG ev_len,
                              std::wstring_view suffix) {
  if (ev->MajorFunction != kIrpMjCreate) {
    return false;
  }
  const ULONG hdr_size = ev->HeaderSize;
  const ULONG name_len = ev->Operation.Create.FileNameLength;
  const ULONG name_off = ev->Operation.Create.FileNameOffset;
  if (hdr_size < DOKAN_EVENT_CONTEXT_V3_0_SIZE || hdr_size > ev_len ||
      (name_len % sizeof(WCHAR)) != 0) {
    return false;
  }
  if (name_len == 0) {
    return name_off == 0 && suffix.empty();
  }
  if (name_off < hdr_size || name_off > ev_len ||
      name_len > ev_len - name_off) {
    return false;
  }
  std::wstring name(name_len / sizeof(WCHAR), L'\0');
  const auto *src = reinterpret_cast<const uint8_t *>(ev) + name_off;
  std::memcpy(name.data(), src, name_len);
  return fstest::core::EndsWithIgnoreCase(name, suffix);
}

void CaptureSecurityEvent(const EVENT_CONTEXT *ev, ULONG ev_len,
                          CapturedSecurityEvent *captured_out) {
  captured_out->serial = ev->SerialNumber;
  captured_out->context = ev->Context;
  captured_out->security_info = 0;
  captured_out->buffer_length = 0;
  captured_out->buffer_offset = 0;
  captured_out->payload.clear();

  if (ev->MajorFunction == kIrpMjQuerySecurity) {
    captured_out->security_info = ev->Operation.Security.SecurityInformation;
    captured_out->buffer_length = ev->Operation.Security.BufferLength;
    return;
  }
  if (ev->MajorFunction != kIrpMjSetSecurity) {
    return;
  }
  captured_out->security_info = ev->Operation.SetSecurity.SecurityInformation;
  captured_out->buffer_length = ev->Operation.SetSecurity.BufferLength;
  captured_out->buffer_offset = ev->Operation.SetSecurity.BufferOffset;
  if (captured_out->buffer_offset <= ev_len &&
      captured_out->buffer_length <= ev_len - captured_out->buffer_offset) {
    const auto *raw =
        reinterpret_cast<const uint8_t *>(ev) + captured_out->buffer_offset;
    captured_out->payload.assign(raw, raw + captured_out->buffer_length);
  }
}

void ForEachPulledEvent(
    const std::vector<uint8_t> &buf, ULONG_PTR bytes,
    const std::function<void(const EVENT_CONTEXT *, ULONG)> &fn) {
  size_t off = 0;
  std::vector<uint8_t> aligned;
  while (off < bytes && bytes - off >= sizeof(EVENT_CONTEXT)) {
    ULONG ev_len = 0;
    std::memcpy(&ev_len, buf.data() + off + offsetof(EVENT_CONTEXT, Length),
                sizeof(ev_len));
    if (ev_len < sizeof(EVENT_CONTEXT) || ev_len > bytes - off) {
      break;
    }
    aligned.resize(ev_len);
    std::memcpy(aligned.data(), buf.data() + off, ev_len);
    fn(reinterpret_cast<const EVENT_CONTEXT *>(aligned.data()), ev_len);
    off += ev_len;
  }
}

bool PullMatchingEvent(
    HANDLE disk, DWORD timeout_ms,
    const std::function<bool(const EVENT_CONTEXT *, ULONG)> &predicate,
    CapturedSecurityEvent *captured_out) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE * 4, 0u);
  bool found = false;
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (!found && ::GetTickCount64() < deadline) {
    const FsctlOutcome res = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe), out_buf.data(),
        static_cast<ULONG>(out_buf.size()), timeout_ms);
    if (!res.ok()) {
      return false;
    }
    if (res.information == 0) {
      WaitBoundedMs(5);
      continue;
    }
    ForEachPulledEvent(out_buf, res.information,
                       [&](const EVENT_CONTEXT *ev, ULONG ev_len) {
                         if (!found && predicate(ev, ev_len)) {
                           CaptureSecurityEvent(ev, ev_len, captured_out);
                           found = true;
                           return;
                         }
                         ReplyToIncidentalEvent(disk, ev, timeout_ms);
                       });
  }
  return found;
}

bool JoinWhilePumping(HANDLE disk, ScopedWorker *worker, DWORD timeout_ms) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE * 4, 0u);
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  while (::GetTickCount64() < deadline) {
    if (worker->Join(0)) {
      return true;
    }
    const FsctlOutcome res = SendFsctlBounded(
        disk, FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe), out_buf.data(),
        static_cast<ULONG>(out_buf.size()), timeout_ms);
    if (res.ok() && res.information > 0) {
      ForEachPulledEvent(out_buf, res.information,
                         [&](const EVENT_CONTEXT *ev, ULONG) {
                           ReplyToIncidentalEvent(disk, ev, timeout_ms);
                         });
      continue;
    }
    if (worker->Join(5)) {
      return true;
    }
  }
  return worker->Join(0);
}

bool BuildSampleSelfRelativeSd(std::vector<uint8_t> *out) {
  PSECURITY_DESCRIPTOR raw_sd = nullptr;
  ULONG sd_len = 0;
  if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"O:BAG:BAD:(A;;GA;;;BA)", SDDL_REVISION_1, &raw_sd, &sd_len) ==
      FALSE) {
    return false;
  }
  UniqueLocalMem guard(raw_sd);
  if (sd_len == 0) {
    return false;
  }
  out->resize(sd_len);
  std::memcpy(out->data(), raw_sd, sd_len);
  return true;
}

bool AllBytesEqual(const uint8_t *buf, size_t len, uint8_t value) noexcept {
  for (size_t i = 0; i < len; ++i) {
    if (buf[i] != value) {
      return false;
    }
  }
  return true;
}

void VerifyCapturedSelfRelativeSd(const std::vector<uint8_t> &payload,
                                  ULONG reported_len) {
  ASSERT_GE(payload.size(), sizeof(SECURITY_DESCRIPTOR_RELATIVE));
  ASSERT_EQ(payload.size(), reported_len);

  SECURITY_DESCRIPTOR_RELATIVE hdr{};
  std::memcpy(&hdr, payload.data(), sizeof(hdr));
  EXPECT_EQ(hdr.Revision, SECURITY_DESCRIPTOR_REVISION);
  ASSERT_NE(hdr.Control & SE_SELF_RELATIVE, 0);

  auto check_sid_span = [&](DWORD off) {
    if (off == 0) {
      return;
    }
    constexpr size_t kMinSidHeaderBytes = 8u;
    ASSERT_GE(off, sizeof(SECURITY_DESCRIPTOR_RELATIVE));
    ASSERT_LE(off, payload.size());
    ASSERT_LE(kMinSidHeaderBytes, payload.size() - off);
    const uint8_t sub_count = payload[off + 1u];
    ASSERT_LE(sub_count, SID_MAX_SUB_AUTHORITIES);
    const size_t sid_len =
        kMinSidHeaderBytes + static_cast<size_t>(sub_count) * sizeof(DWORD);
    ASSERT_LE(sid_len, payload.size() - off);
  };
  auto check_acl_span = [&](DWORD off) {
    if (off == 0) {
      return;
    }
    ASSERT_GE(off, sizeof(SECURITY_DESCRIPTOR_RELATIVE));
    ASSERT_LE(off, payload.size());
    ASSERT_LE(sizeof(ACL), payload.size() - off);
    ACL acl_hdr{};
    std::memcpy(&acl_hdr, payload.data() + off, sizeof(acl_hdr));
    ASSERT_GE(acl_hdr.AclSize, sizeof(ACL));
    ASSERT_LE(acl_hdr.AclSize, payload.size() - off);
  };
  ASSERT_NO_FATAL_FAILURE(check_sid_span(hdr.Owner));
  ASSERT_NO_FATAL_FAILURE(check_sid_span(hdr.Group));
  ASSERT_NO_FATAL_FAILURE(check_acl_span(hdr.Sacl));
  ASSERT_NO_FATAL_FAILURE(check_acl_span(hdr.Dacl));

  auto *sd = const_cast<uint8_t *>(payload.data());
  ASSERT_NE(::IsValidSecurityDescriptor(sd), FALSE);
  EXPECT_EQ(::GetSecurityDescriptorLength(sd), payload.size());
}

void VerifyCapturedOwnerAndDaclMatch(const std::vector<uint8_t> &captured,
                                     const std::vector<uint8_t> &expected) {
  auto *cap_sd = const_cast<uint8_t *>(captured.data());
  auto *exp_sd = const_cast<uint8_t *>(expected.data());

  PSID cap_owner = nullptr;
  BOOL cap_owner_def = FALSE;
  PSID exp_owner = nullptr;
  BOOL exp_owner_def = FALSE;
  ASSERT_NE(::GetSecurityDescriptorOwner(cap_sd, &cap_owner, &cap_owner_def),
            FALSE);
  ASSERT_NE(::GetSecurityDescriptorOwner(exp_sd, &exp_owner, &exp_owner_def),
            FALSE);
  ASSERT_NE(cap_owner, nullptr);
  ASSERT_NE(exp_owner, nullptr);
  EXPECT_NE(::EqualSid(cap_owner, exp_owner), FALSE);

  BOOL cap_dacl_present = FALSE;
  PACL cap_dacl = nullptr;
  BOOL cap_dacl_def = FALSE;
  BOOL exp_dacl_present = FALSE;
  PACL exp_dacl = nullptr;
  BOOL exp_dacl_def = FALSE;
  ASSERT_NE(::GetSecurityDescriptorDacl(cap_sd, &cap_dacl_present, &cap_dacl,
                                        &cap_dacl_def),
            FALSE);
  ASSERT_NE(::GetSecurityDescriptorDacl(exp_sd, &exp_dacl_present, &exp_dacl,
                                        &exp_dacl_def),
            FALSE);
  ASSERT_NE(cap_dacl_present, FALSE);
  ASSERT_NE(cap_dacl, nullptr);
  ASSERT_NE(exp_dacl_present, FALSE);
  ASSERT_NE(exp_dacl, nullptr);

  ACL_SIZE_INFORMATION cap_acl_info{};
  ACL_SIZE_INFORMATION exp_acl_info{};
  ASSERT_NE(::GetAclInformation(cap_dacl, &cap_acl_info, sizeof(cap_acl_info),
                                AclSizeInformation),
            FALSE);
  ASSERT_NE(::GetAclInformation(exp_dacl, &exp_acl_info, sizeof(exp_acl_info),
                                AclSizeInformation),
            FALSE);
  ASSERT_EQ(cap_acl_info.AceCount, exp_acl_info.AceCount);
  ASSERT_EQ(cap_acl_info.AceCount, 1u);

  LPVOID cap_ace_raw = nullptr;
  LPVOID exp_ace_raw = nullptr;
  ASSERT_NE(::GetAce(cap_dacl, 0, &cap_ace_raw), FALSE);
  ASSERT_NE(::GetAce(exp_dacl, 0, &exp_ace_raw), FALSE);
  const auto *cap_hdr = static_cast<const ACE_HEADER *>(cap_ace_raw);
  const auto *exp_hdr = static_cast<const ACE_HEADER *>(exp_ace_raw);
  ASSERT_EQ(cap_hdr->AceType, ACCESS_ALLOWED_ACE_TYPE);
  ASSERT_EQ(cap_hdr->AceType, exp_hdr->AceType);
  ASSERT_GE(cap_hdr->AceSize, sizeof(ACCESS_ALLOWED_ACE));
  ASSERT_GE(exp_hdr->AceSize, sizeof(ACCESS_ALLOWED_ACE));
  const auto *cap_ace = static_cast<const ACCESS_ALLOWED_ACE *>(cap_ace_raw);
  const auto *exp_ace = static_cast<const ACCESS_ALLOWED_ACE *>(exp_ace_raw);
  EXPECT_EQ(cap_ace->Mask, exp_ace->Mask);
  EXPECT_NE(::EqualSid(const_cast<DWORD *>(&cap_ace->SidStart),
                       const_cast<DWORD *>(&exp_ace->SidStart)),
            FALSE);
}

bool OpenRawTargetHandle(HANDLE disk, RawSessionStopGuard *stop_guard,
                         std::wstring_view nt_path, std::wstring_view suffix,
                         ACCESS_MASK access, ULONG64 context_id,
                         DWORD timeout_ms,
                         fstest::core::UniqueHandle *handle_out,
                         ULONG create_options = FILE_SYNCHRONOUS_IO_NONALERT,
                         ULONG create_reply_flags = 0u) {
  struct OpenState {
    std::wstring path;
    ACCESS_MASK access = 0;
    ULONG create_options = 0;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    fstest::core::UniqueHandle handle;
  };
  auto state = std::make_shared<OpenState>();
  state->path = std::wstring(nt_path);
  state->access = access;
  state->create_options = create_options;

  ScopedWorker worker;
  ReleaseSessionOnAbort abort_guard{stop_guard};
  if (!worker.Start([state] {
        auto r = OpenNtObject(state->path, state->access, kShareAll,
                              state->create_options);
        state->status = r.status;
        if (r.ok()) {
          state->handle = std::move(*r.value);
        }
      })) {
    return false;
  }
  const DWORD self_pid = ::GetCurrentProcessId();
  constexpr ULONG kFilterProbeOpts = fstest::nt::kFileCompleteIfOplocked |
                                     fstest::nt::kFileOpenForBackupIntent;
  CapturedSecurityEvent ev{};
  if (!PullMatchingEvent(
          disk, timeout_ms,
          [&](const EVENT_CONTEXT *c, ULONG len) {
            return c->ProcessId == self_pid &&
                   CreateEventMatchesSuffix(c, len, suffix) &&
                   (c->Operation.Create.CreateOptions & kFilterProbeOpts) == 0u;
          },
          &ev)) {
    return false;
  }
  EVENT_INFORMATION reply =
      MakeSimpleReply(ev.serial, STATUS_SUCCESS, context_id, kFileOpened);
  reply.Operation.Create.Flags = create_reply_flags;
  const FsctlOutcome send = SendCreateReplyNoPull(disk, reply, timeout_ms);
  if (!send.succeeded_strict()) {
    return false;
  }
  if (!JoinWhilePumping(disk, &worker, timeout_ms)) {
    return false;
  }
  abort_guard.armed = false;
  if (state->status != STATUS_SUCCESS || !state->handle.valid()) {
    return false;
  }
  *handle_out = std::move(state->handle);
  return true;
}

void CloseHandleWhilePumping(HANDLE disk, RawSessionStopGuard *stop_guard,
                             fstest::core::UniqueHandle *handle,
                             DWORD timeout_ms) {
  if (!handle->valid()) {
    return;
  }
  auto owned = std::make_shared<fstest::core::UniqueHandle>(std::move(*handle));
  ScopedWorker worker;
  ReleaseSessionOnAbort abort_guard{stop_guard};
  ASSERT_TRUE(worker.Start([owned] { owned->reset(); }));
  const bool joined = JoinWhilePumping(disk, &worker, timeout_ms);
  if (joined) {
    abort_guard.armed = false;
  }
  EXPECT_TRUE(joined);
}

template <typename RunQueryFn>
void VerifyQuerySecurityOverflowAndArmValidation(
    const RunQueryFn &run_query, SECURITY_INFORMATION full_info,
    const std::vector<uint8_t> &valid_sd) {
  // (b1) Explicit STATUS_BUFFER_OVERFLOW with BufferLength == 0 and valid
  // Operation.Security.LengthNeeded in [20, DOKAN_MAX_SELF_RELATIVE_SD_BYTES]
  // (including > 16 KiB) and strictly greater than caller length reports the
  // required length without modifying the caller buffer.
  struct ValidOverflowCase {
    ULONG out_len;
    ULONG length_needed;
  };
  constexpr ValidOverflowCase kValidOverflows[] = {
      {0u, 20u},
      {19u, 20u},
      {64u, 65u},
      {0u, 128u},
      {0u, static_cast<ULONG>(VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE) + 1u},
      {static_cast<ULONG>(VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE),
       static_cast<ULONG>(VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE) + 1u},
      {0u, DOKAN_MAX_SELF_RELATIVE_SD_BYTES},
      {DOKAN_MAX_SELF_RELATIVE_SD_BYTES - 1u, DOKAN_MAX_SELF_RELATIVE_SD_BYTES},
  };
  for (const auto &tc : kValidOverflows) {
    SCOPED_TRACE("out_len=" + std::to_string(tc.out_len) +
                 " needed=" + std::to_string(tc.length_needed));
    std::vector<uint8_t> out;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ULONG needed = 0;
    ASSERT_NO_FATAL_FAILURE(run_query(
        OWNER_SECURITY_INFORMATION, tc.out_len, STATUS_BUFFER_OVERFLOW, nullptr,
        0u, /*reply_reported_len=*/0u, tc.out_len > 0u ? &out : nullptr, &st,
        &needed, tc.length_needed));
    EXPECT_EQ(st, STATUS_BUFFER_TOO_SMALL) << fstest::core::FormatNtStatus(st);
    EXPECT_EQ(needed, tc.length_needed);
    if (tc.out_len > 0u) {
      EXPECT_TRUE(AllBytesEqual(out.data(), out.size(), kSentinelByte));
    }
  }

  // (b2) Invalid STATUS_BUFFER_OVERFLOW replies (in-bounds BufferLength > 0,
  // Reserved0 != 0, LengthNeeded <= caller length, < 20, or > 131220) fail
  // with STATUS_INVALID_PARAMETER and needed == 0 without unmounting.
  struct InvalidOverflowCase {
    const char *name;
    ULONG out_len;
    ULONG inline_len;
    ULONG length_needed;
    ULONG reserved0;
  };
  constexpr InvalidOverflowCase kInvalidOverflows[] = {
      {"needed_zero", 0u, 0u, 0u, 0u},
      {"needed_19", 0u, 0u, 19u, 0u},
      {"needed_131221", 0u, 0u, DOKAN_MAX_SELF_RELATIVE_SD_BYTES + 1u, 0u},
      {"needed_u32max", 0u, 0u, 0xFFFFFFFFu, 0u},
      {"needed_eq_caller", 64u, 0u, 64u, 0u},
      {"needed_eq_max_caller", DOKAN_MAX_SELF_RELATIVE_SD_BYTES, 0u,
       DOKAN_MAX_SELF_RELATIVE_SD_BYTES, 0u},
      {"needed_gt_max_with_max_caller", DOKAN_MAX_SELF_RELATIVE_SD_BYTES, 0u,
       DOKAN_MAX_SELF_RELATIVE_SD_BYTES + 1u, 0u},
      {"needed_lt_caller", 64u, 0u, 32u, 0u},
      {"inline_buflen_nonzero", 0u, 4u, 128u, 0u},
      {"reserved0_nonzero", 0u, 0u, 128u, 1u},
  };
  constexpr uint8_t kInlineDummy[4] = {1u, 2u, 3u, 4u};
  for (const auto &tc : kInvalidOverflows) {
    SCOPED_TRACE(tc.name);
    std::vector<uint8_t> out;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ULONG needed = 0;
    ASSERT_NO_FATAL_FAILURE(run_query(
        OWNER_SECURITY_INFORMATION, tc.out_len, STATUS_BUFFER_OVERFLOW,
        tc.inline_len > 0u ? kInlineDummy : nullptr, tc.inline_len,
        tc.inline_len, tc.out_len > 0u ? &out : nullptr, &st, &needed,
        tc.length_needed, tc.reserved0));
    EXPECT_EQ(st, STATUS_INVALID_PARAMETER) << fstest::core::FormatNtStatus(st);
    EXPECT_EQ(needed, 0u);
    if (tc.out_len > 0u) {
      EXPECT_TRUE(AllBytesEqual(out.data(), out.size(), kSentinelByte));
    }
  }

  // (b3) STATUS_SUCCESS with BufferLength > caller buffer length is rejected
  // with STATUS_INVALID_PARAMETER (dokan/security.c converts short-buffer
  // results to STATUS_BUFFER_OVERFLOW before sending).
  {
    std::vector<uint8_t> small_buf;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ULONG needed = 0;
    ASSERT_NO_FATAL_FAILURE(run_query(
        full_info, 16u, STATUS_SUCCESS, valid_sd.data(),
        static_cast<ULONG>(valid_sd.size()),
        static_cast<ULONG>(valid_sd.size()), &small_buf, &st, &needed));
    EXPECT_EQ(st, STATUS_INVALID_PARAMETER) << fstest::core::FormatNtStatus(st);
    EXPECT_EQ(needed, 0u);
    EXPECT_TRUE(
        AllBytesEqual(small_buf.data(), small_buf.size(), kSentinelByte));
  }

  // (b4) STATUS_SUCCESS rejects non-zero LengthNeeded and non-zero Reserved0;
  // error replies also reject non-zero Reserved0.
  struct InvalidSuccessArmCase {
    const char *name;
    ULONG length_needed;
    ULONG reserved0;
  };
  constexpr InvalidSuccessArmCase kInvalidSuccessArms[] = {
      {"success_lengthneeded", 1u, 0u},
      {"success_reserved0", 0u, 1u},
  };
  for (const auto &tc : kInvalidSuccessArms) {
    SCOPED_TRACE(tc.name);
    std::vector<uint8_t> out;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ULONG needed = 0;
    ASSERT_NO_FATAL_FAILURE(run_query(
        full_info, static_cast<ULONG>(valid_sd.size() + 16u), STATUS_SUCCESS,
        valid_sd.data(), static_cast<ULONG>(valid_sd.size()),
        static_cast<ULONG>(valid_sd.size()), &out, &st, &needed,
        tc.length_needed, tc.reserved0));
    EXPECT_EQ(st, STATUS_INVALID_PARAMETER) << fstest::core::FormatNtStatus(st);
    EXPECT_EQ(needed, 0u);
    EXPECT_TRUE(AllBytesEqual(out.data(), out.size(), kSentinelByte));
  }
  {
    std::vector<uint8_t> out;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ULONG needed = 0;
    ASSERT_NO_FATAL_FAILURE(run_query(
        OWNER_SECURITY_INFORMATION, 64u, STATUS_ACCESS_DENIED, nullptr, 0u, 0u,
        &out, &st, &needed, /*reply_length_needed=*/0u,
        /*reply_reserved0=*/1u));
    EXPECT_EQ(st, STATUS_INVALID_PARAMETER) << fstest::core::FormatNtStatus(st);
    EXPECT_EQ(needed, 0u);
    EXPECT_TRUE(AllBytesEqual(out.data(), out.size(), kSentinelByte));
  }
}

TEST(SecurityDispatchAndCompletionSuite,
     QuerySecurityCompletionReplyValidation) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQuerySecurityObject, nullptr);

  std::vector<uint8_t> valid_sd;
  ASSERT_TRUE(BuildSampleSelfRelativeSd(&valid_sd));
  ASSERT_GT(valid_sd.size(), 16u);

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  ASSERT_TRUE(ArmRawSession(session.disk_handle(), timeout_ms).ok());

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.mount_point()[0]) + L":\\";
  constexpr ULONG64 kFileCtx = 0x101u;

  fstest::core::UniqueHandle h;
  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ASSERT_TRUE(OpenRawTargetHandle(
        session.disk_handle(), &stop_guard, prefix + L"qsec_probe.txt",
        L"\\qsec_probe.txt", READ_CONTROL | SYNCHRONIZE, kFileCtx, timeout_ms,
        &h));

    auto run_query = [&](SECURITY_INFORMATION sec_info, ULONG out_len,
                         NTSTATUS reply_status, const uint8_t *reply_payload,
                         ULONG reply_payload_len, ULONG reply_reported_len,
                         std::vector<uint8_t> *out_buf,
                         NTSTATUS *client_status_out, ULONG *needed_out,
                         ULONG reply_length_needed = 0u,
                         ULONG reply_reserved0 = 0u) {
      struct QueryState {
        HANDLE handle = INVALID_HANDLE_VALUE;
        SECURITY_INFORMATION sec_info = 0;
        std::vector<uint8_t> buf;
        bool use_null_buf = false;
        NTSTATUS status = STATUS_UNSUCCESSFUL;
        ULONG needed = 0xDEADBEEFu;
      };
      auto state = std::make_shared<QueryState>();
      state->handle = h.get();
      state->sec_info = sec_info;
      state->use_null_buf = (out_len == 0);
      if (out_len > 0) {
        state->buf.assign(out_len, kSentinelByte);
      }

      const auto query_fn = ntdll.NtQuerySecurityObject;
      ScopedWorker worker;
      ReleaseSessionOnAbort abort_guard{&stop_guard};
      ASSERT_TRUE(worker.Start([state, query_fn] {
        void *ptr = state->use_null_buf ? nullptr : state->buf.data();
        const ULONG len = static_cast<ULONG>(state->buf.size());
        state->status =
            query_fn(state->handle, state->sec_info, ptr, len, &state->needed);
      }));
      CapturedSecurityEvent ev{};
      ASSERT_TRUE(PullMatchingEvent(
          session.disk_handle(), timeout_ms,
          [](const EVENT_CONTEXT *c, ULONG) {
            return c->MajorFunction == kIrpMjQuerySecurity &&
                   c->Context == kFileCtx;
          },
          &ev));
      const std::vector<uint8_t> reply = BuildReplyWithPayload(
          ev.serial, reply_status, /*context=*/0u, reply_payload,
          reply_payload_len, reply_reported_len, reply_length_needed,
          reply_reserved0);
      ASSERT_EQ(
          SendFsctlBounded(session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL,
                           reply.data(), static_cast<ULONG>(reply.size()),
                           nullptr, 0, timeout_ms)
              .status,
          STATUS_SUCCESS);
      ASSERT_TRUE(JoinWhilePumping(session.disk_handle(), &worker, timeout_ms));
      abort_guard.armed = false;
      *client_status_out = state->status;
      *needed_out = state->needed;
      if (out_buf != nullptr) {
        *out_buf = std::move(state->buf);
      }
    };

    const SECURITY_INFORMATION full_info = OWNER_SECURITY_INFORMATION |
                                           GROUP_SECURITY_INFORMATION |
                                           DACL_SECURITY_INFORMATION;

    // (a) Valid self-relative SD reply copies exact bytes and returns success.
    {
      std::vector<uint8_t> out;
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      ULONG needed = 0;
      ASSERT_NO_FATAL_FAILURE(run_query(
          full_info, static_cast<ULONG>(valid_sd.size() + 32u), STATUS_SUCCESS,
          valid_sd.data(), static_cast<ULONG>(valid_sd.size()),
          static_cast<ULONG>(valid_sd.size()), &out, &st, &needed));
      EXPECT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
      EXPECT_EQ(needed, valid_sd.size());
      ASSERT_GE(out.size(), valid_sd.size());
      EXPECT_EQ(std::memcmp(out.data(), valid_sd.data(), valid_sd.size()), 0);
      EXPECT_NE(::IsValidSecurityDescriptor(out.data()), FALSE);
      EXPECT_TRUE(AllBytesEqual(out.data() + valid_sd.size(),
                                out.size() - valid_sd.size(), kSentinelByte));
    }

    ASSERT_NO_FATAL_FAILURE(VerifyQuerySecurityOverflowAndArmValidation(
        run_query, full_info, valid_sd));

    // (c1) 0-byte STATUS_SUCCESS with non-empty caller buffer must be rejected
    // with STATUS_INVALID_PARAMETER and 0 bytes returned.
    {
      std::vector<uint8_t> out;
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      ULONG needed = 0;
      ASSERT_NO_FATAL_FAILURE(run_query(OWNER_SECURITY_INFORMATION, 256u,
                                        STATUS_SUCCESS, nullptr, 0, 0, &out,
                                        &st, &needed));
      EXPECT_EQ(st, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(st);
      EXPECT_EQ(needed, 0u);
      EXPECT_TRUE(AllBytesEqual(out.data(), out.size(), kSentinelByte));
    }

    // (c2) 0-byte STATUS_SUCCESS with 0-byte caller buffer (MdlAddress == NULL)
    // must be rejected with STATUS_INVALID_PARAMETER, never STATUS_SUCCESS.
    {
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      ULONG needed = 0;
      ASSERT_NO_FATAL_FAILURE(run_query(OWNER_SECURITY_INFORMATION, 0,
                                        STATUS_SUCCESS, nullptr, 0, 0, nullptr,
                                        &st, &needed));
      EXPECT_EQ(st, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(st);
      EXPECT_EQ(needed, 0u);
    }

    // (d1) Non-zero NT_SUCCESS reply (STATUS_REPARSE) normalized to
    // STATUS_INVALID_PARAMETER with 0 bytes.
    {
      std::vector<uint8_t> out;
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      ULONG needed = 0;
      ASSERT_NO_FATAL_FAILURE(run_query(OWNER_SECURITY_INFORMATION, 256u,
                                        kStatusReparse, nullptr, 0, 0, &out,
                                        &st, &needed));
      EXPECT_EQ(st, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(st);
      EXPECT_EQ(needed, 0u);
      EXPECT_TRUE(AllBytesEqual(out.data(), out.size(), kSentinelByte));
    }

    // (d2) Non-zero NT_SUCCESS reply (STATUS_TIMEOUT) normalized to
    // STATUS_INVALID_PARAMETER with 0 bytes.
    {
      std::vector<uint8_t> out;
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      ULONG needed = 0;
      ASSERT_NO_FATAL_FAILURE(run_query(OWNER_SECURITY_INFORMATION, 256u,
                                        STATUS_TIMEOUT, nullptr, 0, 0, &out,
                                        &st, &needed));
      EXPECT_EQ(st, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(st);
      EXPECT_EQ(needed, 0u);
      EXPECT_TRUE(AllBytesEqual(out.data(), out.size(), kSentinelByte));
    }

    // (e) Malformed SD payload with STATUS_SUCCESS fails with
    // STATUS_INVALID_PARAMETER and does not overwrite caller buffer.
    {
      std::vector<uint8_t> bogus(32u, 0xCCu);
      std::vector<uint8_t> out;
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      ULONG needed = 0;
      ASSERT_NO_FATAL_FAILURE(
          run_query(OWNER_SECURITY_INFORMATION, 256u, STATUS_SUCCESS,
                    bogus.data(), static_cast<ULONG>(bogus.size()),
                    static_cast<ULONG>(bogus.size()), &out, &st, &needed));
      EXPECT_EQ(st, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(st);
      EXPECT_EQ(needed, 0u);
      EXPECT_TRUE(AllBytesEqual(out.data(), out.size(), kSentinelByte));
    }

    // (f) Ordinary error status propagates unchanged.
    {
      std::vector<uint8_t> out;
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      ULONG needed = 0;
      ASSERT_NO_FATAL_FAILURE(run_query(OWNER_SECURITY_INFORMATION, 256u,
                                        STATUS_ACCESS_DENIED, nullptr, 0, 0,
                                        &out, &st, &needed));
      EXPECT_EQ(st, STATUS_ACCESS_DENIED) << fstest::core::FormatNtStatus(st);
      EXPECT_EQ(needed, 0u);
      EXPECT_TRUE(AllBytesEqual(out.data(), out.size(), kSentinelByte));
    }

    CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &h, timeout_ms);
    stop_guard.ReleaseNow();
    EXPECT_TRUE(stop_guard.released);
  }
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

TEST(SecurityDispatchAndCompletionSuite, QuerySecurityBatchedOverflowReplies) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQuerySecurityObject, nullptr);

  std::vector<uint8_t> valid_sd;
  ASSERT_TRUE(BuildSampleSelfRelativeSd(&valid_sd));
  const SECURITY_INFORMATION full_info = OWNER_SECURITY_INFORMATION |
                                         GROUP_SECURITY_INFORMATION |
                                         DACL_SECURITY_INFORMATION;

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), DOKAN_EVENT_ALLOW_IPC_BATCHING,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  ASSERT_TRUE(ArmRawSession(session.disk_handle(), timeout_ms).ok());

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.mount_point()[0]) + L":\\";
  constexpr ULONG64 kCtx1 = 0x201u;
  constexpr ULONG64 kCtx2 = 0x202u;
  constexpr ULONG64 kCtx3 = 0x203u;

  fstest::core::UniqueHandle h1;
  fstest::core::UniqueHandle h2;
  fstest::core::UniqueHandle h3;
  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ASSERT_TRUE(OpenRawTargetHandle(
        session.disk_handle(), &stop_guard, prefix + L"qsec_b1.txt",
        L"\\qsec_b1.txt", READ_CONTROL | SYNCHRONIZE, kCtx1, timeout_ms, &h1));
    ASSERT_TRUE(OpenRawTargetHandle(
        session.disk_handle(), &stop_guard, prefix + L"qsec_b2.txt",
        L"\\qsec_b2.txt", READ_CONTROL | SYNCHRONIZE, kCtx2, timeout_ms, &h2));
    ASSERT_TRUE(OpenRawTargetHandle(
        session.disk_handle(), &stop_guard, prefix + L"qsec_b3.txt",
        L"\\qsec_b3.txt", READ_CONTROL | SYNCHRONIZE, kCtx3, timeout_ms, &h3));

    struct BatchQuery {
      HANDLE handle = INVALID_HANDLE_VALUE;
      SECURITY_INFORMATION sec_info = 0;
      std::vector<uint8_t> buf;
      NTSTATUS status = STATUS_UNSUCCESSFUL;
      ULONG needed = 0xDEADBEEFu;
    };
    auto q1 = std::make_shared<BatchQuery>();
    q1->handle = h1.get();
    q1->sec_info = OWNER_SECURITY_INFORMATION;
    auto q2 = std::make_shared<BatchQuery>();
    q2->handle = h2.get();
    q2->sec_info = full_info;
    q2->buf.assign(valid_sd.size() + 16u, kSentinelByte);
    auto q3 = std::make_shared<BatchQuery>();
    q3->handle = h3.get();
    q3->sec_info = OWNER_SECURITY_INFORMATION;

    const auto query_fn = ntdll.NtQuerySecurityObject;
    auto start_and_pull = [&](const std::shared_ptr<BatchQuery> &q, ULONG64 ctx,
                              ScopedWorker *worker, CapturedSecurityEvent *ev) {
      ASSERT_TRUE(worker->Start([q, query_fn] {
        void *ptr = q->buf.empty() ? nullptr : q->buf.data();
        q->status = query_fn(q->handle, q->sec_info, ptr,
                             static_cast<ULONG>(q->buf.size()), &q->needed);
      }));
      ASSERT_TRUE(PullMatchingEvent(
          session.disk_handle(), timeout_ms,
          [ctx](const EVENT_CONTEXT *c, ULONG) {
            return c->MajorFunction == kIrpMjQuerySecurity && c->Context == ctx;
          },
          ev));
    };

    {
      ScopedWorker w1;
      ScopedWorker w2;
      ScopedWorker w3;
      ReleaseSessionOnAbort abort_guard{&stop_guard};
      CapturedSecurityEvent ev1{};
      CapturedSecurityEvent ev2{};
      CapturedSecurityEvent ev3{};
      ASSERT_NO_FATAL_FAILURE(start_and_pull(q1, kCtx1, &w1, &ev1));
      ASSERT_NO_FATAL_FAILURE(start_and_pull(q2, kCtx2, &w2, &ev2));
      ASSERT_NO_FATAL_FAILURE(start_and_pull(q3, kCtx3, &w3, &ev3));
      ASSERT_LT(ev1.serial, ev2.serial);
      ASSERT_LT(ev2.serial, ev3.serial);

      // Pack [128 B overflow (131220), padded inline SD success, 128 B overflow
      // (20)] into a single FSCTL_EVENT_PROCESS_N_PULL reply batch.
      constexpr size_t kHdr = DOKAN_EVENT_INFO_HEADER_SIZE;
      const size_t f2_raw = kHdr + valid_sd.size();
      const size_t f2_padded = (f2_raw + 7u) & ~size_t{7u};
      const size_t total = kHdr + f2_padded + kHdr;
      std::vector<uint64_t> words((total + 7u) / 8u, 0u);
      auto *raw = reinterpret_cast<uint8_t *>(words.data());

      EVENT_INFORMATION f1{};
      f1.Length = static_cast<ULONG>(kHdr);
      f1.SerialNumber = ev1.serial;
      f1.Status = STATUS_BUFFER_OVERFLOW;
      f1.Operation.Security.LengthNeeded = DOKAN_MAX_SELF_RELATIVE_SD_BYTES;
      std::memcpy(raw, &f1, kHdr);

      EVENT_INFORMATION f2{};
      f2.Length = static_cast<ULONG>(f2_raw);
      f2.SerialNumber = ev2.serial;
      f2.Status = STATUS_SUCCESS;
      f2.BufferLength = static_cast<ULONG>(valid_sd.size());
      std::memcpy(raw + kHdr, &f2, kHdr);
      std::memcpy(raw + kHdr + kHdr, valid_sd.data(), valid_sd.size());

      EVENT_INFORMATION f3{};
      f3.Length = static_cast<ULONG>(kHdr);
      f3.SerialNumber = ev3.serial;
      f3.Status = STATUS_BUFFER_OVERFLOW;
      f3.Operation.Security.LengthNeeded = 20u;
      std::memcpy(raw + kHdr + f2_padded, &f3, kHdr);

      const FsctlOutcome sent = SendFsctlBounded(
          session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL, raw,
          static_cast<ULONG>(total), nullptr, 0, timeout_ms);
      ASSERT_EQ(sent.status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(sent.status);
      ASSERT_TRUE(JoinWhilePumping(session.disk_handle(), &w1, timeout_ms));
      ASSERT_TRUE(JoinWhilePumping(session.disk_handle(), &w2, timeout_ms));
      ASSERT_TRUE(JoinWhilePumping(session.disk_handle(), &w3, timeout_ms));
      abort_guard.armed = false;
    }

    EXPECT_EQ(q1->status, STATUS_BUFFER_TOO_SMALL)
        << fstest::core::FormatNtStatus(q1->status);
    EXPECT_EQ(q1->needed, DOKAN_MAX_SELF_RELATIVE_SD_BYTES);

    EXPECT_EQ(q2->status, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(q2->status);
    EXPECT_EQ(q2->needed, valid_sd.size());
    EXPECT_EQ(std::memcmp(q2->buf.data(), valid_sd.data(), valid_sd.size()), 0);
    EXPECT_TRUE(
        AllBytesEqual(q2->buf.data() + valid_sd.size(), 16u, kSentinelByte));

    EXPECT_EQ(q3->status, STATUS_BUFFER_TOO_SMALL)
        << fstest::core::FormatNtStatus(q3->status);
    EXPECT_EQ(q3->needed, 20u);

    CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &h3,
                            timeout_ms);
    CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &h2,
                            timeout_ms);
    CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &h1,
                            timeout_ms);
    stop_guard.ReleaseNow();
    EXPECT_TRUE(stop_guard.released);
  }
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

TEST(SecurityDispatchAndCompletionSuite,
     SetSecurityForwardsValidSelfRelativeAndNullDacl) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtSetSecurityObject, nullptr);

  std::vector<uint8_t> valid_sd;
  ASSERT_TRUE(BuildSampleSelfRelativeSd(&valid_sd));

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  ASSERT_TRUE(ArmRawSession(session.disk_handle(), timeout_ms).ok());

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.mount_point()[0]) + L":\\";
  constexpr ULONG64 kFileCtx = 0x202u;

  fstest::core::UniqueHandle h;
  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ASSERT_TRUE(OpenRawTargetHandle(
        session.disk_handle(), &stop_guard, prefix + L"ssec_probe.txt",
        L"\\ssec_probe.txt",
        WRITE_DAC | WRITE_OWNER | READ_CONTROL | SYNCHRONIZE, kFileCtx,
        timeout_ms, &h));

    auto run_set = [&](SECURITY_INFORMATION sec_info,
                       std::vector<uint8_t> sd_bytes,
                       CapturedSecurityEvent *captured_out,
                       NTSTATUS *client_status_out) {
      struct SetState {
        HANDLE handle = INVALID_HANDLE_VALUE;
        SECURITY_INFORMATION sec_info = 0;
        std::vector<uint8_t> sd;
        NTSTATUS status = STATUS_UNSUCCESSFUL;
      };
      auto state = std::make_shared<SetState>();
      state->handle = h.get();
      state->sec_info = sec_info;
      state->sd = std::move(sd_bytes);

      const auto set_fn = ntdll.NtSetSecurityObject;
      ScopedWorker worker;
      ReleaseSessionOnAbort abort_guard{&stop_guard};
      ASSERT_TRUE(worker.Start([state, set_fn] {
        state->status =
            set_fn(state->handle, state->sec_info, state->sd.data());
      }));
      ASSERT_TRUE(PullMatchingEvent(
          session.disk_handle(), timeout_ms,
          [](const EVENT_CONTEXT *c, ULONG) {
            return c->MajorFunction == kIrpMjSetSecurity &&
                   c->Context == kFileCtx;
          },
          captured_out));
      const EVENT_INFORMATION reply =
          MakeSimpleReply(captured_out->serial, STATUS_SUCCESS, /*context=*/0u);
      ASSERT_EQ(
          SendFsctlBounded(session.disk_handle(), FSCTL_EVENT_PROCESS_N_PULL,
                           &reply, sizeof(reply), nullptr, 0, timeout_ms)
              .status,
          STATUS_SUCCESS);
      ASSERT_TRUE(JoinWhilePumping(session.disk_handle(), &worker, timeout_ms));
      abort_guard.armed = false;
      *client_status_out = state->status;
    };

    // (a) Valid self-relative SD with owner + DACL arrives intact and
    // self-relative in user mode with matching owner SID and allow ACE.
    {
      CapturedSecurityEvent ev{};
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      const SECURITY_INFORMATION info =
          OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
      ASSERT_NO_FATAL_FAILURE(run_set(info, valid_sd, &ev, &st));
      EXPECT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
      EXPECT_EQ(ev.security_info, info);
      EXPECT_EQ(ev.buffer_offset, sizeof(EVENT_CONTEXT));
      ASSERT_NO_FATAL_FAILURE(
          VerifyCapturedSelfRelativeSd(ev.payload, ev.buffer_length));
      ASSERT_NO_FATAL_FAILURE(
          VerifyCapturedOwnerAndDaclMatch(ev.payload, valid_sd));
    }

    // (b) NULL-DACL DACL_SECURITY_INFORMATION: NtSetSecurityObject captures the
    // caller's SD into a self-relative kernel copy before IRP dispatch, so this
    // exercises the self-relative NULL-DACL path (RequiredInformation=0). The
    // absolute-SD branch in DokanDispatchSetSecurity handles kernel/minifilter
    // callers directly.
    {
      std::vector<uint8_t> null_dacl_sd(sizeof(SECURITY_DESCRIPTOR_RELATIVE),
                                        0u);
      auto *rel_sd =
          reinterpret_cast<SECURITY_DESCRIPTOR_RELATIVE *>(null_dacl_sd.data());
      rel_sd->Revision = SECURITY_DESCRIPTOR_REVISION;
      rel_sd->Control = SE_SELF_RELATIVE | SE_DACL_PRESENT;

      CapturedSecurityEvent ev{};
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      ASSERT_NO_FATAL_FAILURE(run_set(DACL_SECURITY_INFORMATION,
                                      std::move(null_dacl_sd), &ev, &st));
      EXPECT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
      EXPECT_EQ(ev.security_info, DACL_SECURITY_INFORMATION);
      EXPECT_EQ(ev.buffer_offset, sizeof(EVENT_CONTEXT));
      ASSERT_NO_FATAL_FAILURE(
          VerifyCapturedSelfRelativeSd(ev.payload, ev.buffer_length));

      BOOL dacl_present = FALSE;
      PACL dacl = nullptr;
      BOOL dacl_defaulted = FALSE;
      ASSERT_NE(::GetSecurityDescriptorDacl(ev.payload.data(), &dacl_present,
                                            &dacl, &dacl_defaulted),
                FALSE);
      EXPECT_NE(dacl_present, FALSE);
      EXPECT_EQ(dacl, nullptr);
    }

    CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &h, timeout_ms);
    stop_guard.ReleaseNow();
    EXPECT_TRUE(stop_guard.released);
  }
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

void ArmSecurityNotify(HANDLE dir_handle, AsyncRequestGuard *guard) {
  guard->req->Reset();
  DWORD ignored = 0;
  const BOOL ok = ::ReadDirectoryChangesW(
      dir_handle, guard->req->bytes(), guard->req->size(),
      /*bWatchSubtree=*/FALSE, FILE_NOTIFY_CHANGE_SECURITY, &ignored,
      &guard->req->ov, nullptr);
  ASSERT_TRUE(ok) << fstest::core::FormatWin32Error(::GetLastError());
  guard->req->pending = true;
}

void CollectSecurityNotifyUntil(HANDLE dir_handle, AsyncRequestGuard *guard,
                                std::wstring_view stop_name, DWORD timeout_ms,
                                std::vector<NotifyRecord> *seen_out) {
  seen_out->clear();
  for (int attempt = 0; attempt < 16; ++attempt) {
    DWORD err = ERROR_SUCCESS;
    DWORD bytes = 0;
    ASSERT_TRUE(WaitOverlappedError(dir_handle, guard->req.get(), timeout_ms,
                                    &err, &bytes));
    ASSERT_EQ(err, static_cast<DWORD>(ERROR_SUCCESS))
        << fstest::core::FormatWin32Error(err);
    std::vector<NotifyRecord> records;
    std::string parse_err;
    ASSERT_TRUE(TryParseNotifyRecords(guard->req->bytes(), bytes, &records,
                                      &parse_err, EmptyNotifyBehavior::kReject))
        << parse_err;
    bool found = false;
    for (const NotifyRecord &rec : records) {
      seen_out->push_back(rec);
      if (fstest::core::EqualsIgnoreCase(rec.name, stop_name)) {
        found = true;
      }
    }
    if (found) {
      return;
    }
    ASSERT_NO_FATAL_FAILURE(ArmSecurityNotify(dir_handle, guard));
  }
  FAIL() << "Did not observe expected FILE_NOTIFY_CHANGE_SECURITY record";
}

void RunRawSetSecurityWithReply(HANDLE disk, RawSessionStopGuard *stop_guard,
                                HANDLE target, ULONG64 target_ctx,
                                SECURITY_INFORMATION sec_info,
                                const std::vector<uint8_t> &sd_bytes,
                                NTSTATUS reply_status, DWORD timeout_ms,
                                NTSTATUS *client_status_out) {
  struct SetState {
    HANDLE handle = INVALID_HANDLE_VALUE;
    SECURITY_INFORMATION sec_info = 0;
    std::vector<uint8_t> sd;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
  };
  auto state = std::make_shared<SetState>();
  state->handle = target;
  state->sec_info = sec_info;
  state->sd = sd_bytes;

  const auto set_fn = fstest::core::Ntdll().NtSetSecurityObject;
  ScopedWorker worker;
  ReleaseSessionOnAbort abort_guard{stop_guard};
  ASSERT_TRUE(worker.Start([state, set_fn] {
    state->status = set_fn(state->handle, state->sec_info, state->sd.data());
  }));
  CapturedSecurityEvent ev{};
  ASSERT_TRUE(PullMatchingEvent(
      disk, timeout_ms,
      [target_ctx](const EVENT_CONTEXT *c, ULONG) {
        return c->MajorFunction == kIrpMjSetSecurity &&
               c->Context == target_ctx;
      },
      &ev));
  const EVENT_INFORMATION reply =
      MakeSimpleReply(ev.serial, reply_status, /*context=*/0u);
  const FsctlOutcome sent =
      SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &reply, sizeof(reply),
                       nullptr, 0, timeout_ms);
  ASSERT_TRUE(sent.succeeded_strict())
      << fstest::core::FormatNtStatus(sent.status);
  ASSERT_TRUE(JoinWhilePumping(disk, &worker, timeout_ms));
  abort_guard.armed = false;
  *client_status_out = state->status;
}

TEST(SecurityDispatchAndCompletionSuite,
     SetSecurityRejectsNonZeroNtSuccessWithoutNotification) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtSetSecurityObject, nullptr);

  std::vector<uint8_t> valid_sd;
  ASSERT_TRUE(BuildSampleSelfRelativeSd(&valid_sd));

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  ASSERT_TRUE(ArmRawSession(session.disk_handle(), timeout_ms).ok());

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.mount_point()[0]) + L":\\";
  constexpr ULONG64 kDirCtx = 0x301u;
  constexpr ULONG64 kTargetCtx = 0x302u;
  constexpr ULONG64 kSentinelCtx = 0x303u;
  constexpr wchar_t kTargetName[] = L"ssec_target.txt";
  constexpr wchar_t kSentinelName[] = L"ssec_sentinel.txt";

  fstest::core::UniqueHandle dir_h;
  fstest::core::UniqueHandle target_h;
  fstest::core::UniqueHandle sentinel_h;
  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ASSERT_TRUE(OpenRawTargetHandle(
        session.disk_handle(), &stop_guard, prefix + L"ssec_dir", L"\\ssec_dir",
        FILE_LIST_DIRECTORY | SYNCHRONIZE, kDirCtx, timeout_ms, &dir_h,
        FILE_DIRECTORY_FILE, DOKAN_CREATE_REPLY_DIRECTORY));
    ASSERT_TRUE(OpenRawTargetHandle(session.disk_handle(), &stop_guard,
                                    prefix + L"ssec_dir\\" + kTargetName,
                                    std::wstring(L"\\ssec_dir\\") + kTargetName,
                                    WRITE_DAC | READ_CONTROL | SYNCHRONIZE,
                                    kTargetCtx, timeout_ms, &target_h));
    ASSERT_TRUE(
        OpenRawTargetHandle(session.disk_handle(), &stop_guard,
                            prefix + L"ssec_dir\\" + kSentinelName,
                            std::wstring(L"\\ssec_dir\\") + kSentinelName,
                            WRITE_DAC | READ_CONTROL | SYNCHRONIZE,
                            kSentinelCtx, timeout_ms, &sentinel_h));

    AsyncRequestGuard notify_guard;
    notify_guard.handle = dir_h.get();
    notify_guard.req = std::make_unique<AsyncRequest>(4096u);
    ASSERT_TRUE(notify_guard.req->valid());
    ASSERT_NO_FATAL_FAILURE(ArmSecurityNotify(dir_h.get(), &notify_guard));

    struct StatusCase {
      const char *name;
      NTSTATUS reply_status;
      NTSTATUS expected_status;
    };
    constexpr StatusCase kCases[] = {
        {"status_wait_1", static_cast<NTSTATUS>(0x00000001L),
         STATUS_INVALID_PARAMETER},
        {"status_timeout", STATUS_TIMEOUT, STATUS_INVALID_PARAMETER},
        {"status_pending", STATUS_PENDING, STATUS_INVALID_PARAMETER},
        {"status_reparse", kStatusReparse, STATUS_INVALID_PARAMETER},
        {"status_info_name_exists", static_cast<NTSTATUS>(0x40000000L),
         STATUS_INVALID_PARAMETER},
        {"status_max_positive", static_cast<NTSTATUS>(0x7FFFFFFFL),
         STATUS_INVALID_PARAMETER},
        {"status_warning_overflow", STATUS_BUFFER_OVERFLOW,
         STATUS_BUFFER_OVERFLOW},
        {"status_access_denied", STATUS_ACCESS_DENIED, STATUS_ACCESS_DENIED},
    };
    for (const auto &tc : kCases) {
      SCOPED_TRACE(tc.name);
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      ASSERT_NO_FATAL_FAILURE(RunRawSetSecurityWithReply(
          session.disk_handle(), &stop_guard, target_h.get(), kTargetCtx,
          DACL_SECURITY_INFORMATION, valid_sd, tc.reply_status, timeout_ms,
          &st));
      EXPECT_EQ(st, tc.expected_status) << fstest::core::FormatNtStatus(st);
    }

    EXPECT_EQ(::WaitForSingleObject(notify_guard.req->event.get(), 0),
              WAIT_TIMEOUT);

    // Emit a synchronous STATUS_SUCCESS fence notification on a sibling file so
    // any suppressed or unexpected target notification would precede it.
    NTSTATUS sentinel_st = STATUS_UNSUCCESSFUL;
    ASSERT_NO_FATAL_FAILURE(RunRawSetSecurityWithReply(
        session.disk_handle(), &stop_guard, sentinel_h.get(), kSentinelCtx,
        DACL_SECURITY_INFORMATION, valid_sd, STATUS_SUCCESS, timeout_ms,
        &sentinel_st));
    EXPECT_EQ(sentinel_st, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(sentinel_st);

    std::vector<NotifyRecord> seen;
    ASSERT_NO_FATAL_FAILURE(CollectSecurityNotifyUntil(
        dir_h.get(), &notify_guard, kSentinelName, timeout_ms, &seen));
    bool saw_sentinel_modified = false;
    for (const NotifyRecord &rec : seen) {
      EXPECT_FALSE(fstest::core::EqualsIgnoreCase(rec.name, kTargetName))
          << "Unexpected FILE_NOTIFY_CHANGE_SECURITY for rejected/failed reply";
      if (fstest::core::EqualsIgnoreCase(rec.name, kSentinelName) &&
          rec.action == FILE_ACTION_MODIFIED) {
        saw_sentinel_modified = true;
      }
    }
    EXPECT_TRUE(saw_sentinel_modified);

    // Positive control: STATUS_SUCCESS on target itself emits
    // FILE_NOTIFY_CHANGE_SECURITY (FILE_ACTION_MODIFIED).
    ASSERT_NO_FATAL_FAILURE(ArmSecurityNotify(dir_h.get(), &notify_guard));
    NTSTATUS target_ok_st = STATUS_UNSUCCESSFUL;
    ASSERT_NO_FATAL_FAILURE(RunRawSetSecurityWithReply(
        session.disk_handle(), &stop_guard, target_h.get(), kTargetCtx,
        DACL_SECURITY_INFORMATION, valid_sd, STATUS_SUCCESS, timeout_ms,
        &target_ok_st));
    EXPECT_EQ(target_ok_st, STATUS_SUCCESS)
        << fstest::core::FormatNtStatus(target_ok_st);

    ASSERT_NO_FATAL_FAILURE(CollectSecurityNotifyUntil(
        dir_h.get(), &notify_guard, kTargetName, timeout_ms, &seen));
    bool saw_target_modified = false;
    for (const NotifyRecord &rec : seen) {
      if (fstest::core::EqualsIgnoreCase(rec.name, kTargetName) &&
          rec.action == FILE_ACTION_MODIFIED) {
        saw_target_modified = true;
      }
    }
    EXPECT_TRUE(saw_target_modified);

    notify_guard.CancelAndDrain();
    CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &sentinel_h,
                            timeout_ms);
    CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &target_h,
                            timeout_ms);
    CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &dir_h,
                            timeout_ms);
    stop_guard.ReleaseNow();
    EXPECT_TRUE(stop_guard.released);
  }
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

constexpr ACCESS_MASK kRawCreateSdAccess = FILE_READ_DATA | FILE_WRITE_DATA |
                                           FILE_READ_ATTRIBUTES | DELETE |
                                           SYNCHRONIZE;

struct RawCreateSdRequest {
  std::wstring nt_path;
  std::wstring suffix;
  ULONG disposition = 0;
  ULONG create_options = 0;
  ACCESS_MASK desired_access = kRawCreateSdAccess;
  ACCESS_MASK match_access = kRawCreateSdAccess;
  ULONG share_access = kShareAll;
  std::shared_ptr<fstest::core::UniqueLocalMem<void>> sd;
  std::shared_ptr<fstest::core::UniqueHandle> impersonate_token;
  NTSTATUS reply_status = STATUS_SUCCESS;
  ULONG reply_create_info = 0;
  ULONG reply_create_flags = 0;
  ACCESS_MASK reply_granted_access = 0;
  ULONG reply_reserved0 = 0;
  ULONG64 context_id = 0;
};

struct RawCreateSdOutcome {
  bool impersonate_ok = true;
  DWORD impersonate_err = ERROR_SUCCESS;
  NTSTATUS client_status = STATUS_UNSUCCESSFUL;
  ULONG_PTR client_info = 0;
  std::vector<std::vector<uint8_t>> frames;
  std::vector<EVENT_CONTEXT> orphan_frames;
  ULONG64 context_id = 0;
  fstest::core::UniqueHandle handle;
};

struct RawCreateSdWorkerState {
  RawCreateSdRequest req;
  bool impersonate_ok = true;
  DWORD impersonate_err = ERROR_SUCCESS;
  NTSTATUS status = STATUS_UNSUCCESSFUL;
  ULONG_PTR info = 0;
  fstest::core::UniqueHandle handle;
};

void ExecuteRawCreateWithSdWorker(
    const std::shared_ptr<RawCreateSdWorkerState> &ws) {
  fstest::core::ScopedImpersonation imp;
  if (ws->req.impersonate_token != nullptr &&
      ws->req.impersonate_token->valid()) {
    imp = fstest::core::ScopedImpersonation(ws->req.impersonate_token->get());
    if (!imp.active()) {
      ws->impersonate_ok = false;
      ws->impersonate_err = imp.error();
      return;
    }
  }
  void *sd_ptr = (ws->req.sd != nullptr) ? ws->req.sd->get() : nullptr;
  auto res = fstest::core::NtCreateFilePath(
      ws->req.nt_path, ws->req.desired_access, FILE_ATTRIBUTE_NORMAL,
      ws->req.share_access, ws->req.disposition, ws->req.create_options,
      /*root_directory=*/nullptr, /*ea_buffer=*/nullptr, /*ea_length=*/0u,
      /*allocation_size=*/nullptr, fstest::nt::kObjCaseInsensitive, sd_ptr);
  ws->status = res.status;
  ws->info = res.information;
  if (res.ok()) {
    ws->handle = std::move(*res.value);
  }
}

bool IsMatchingRawCreateSdEvent(const EVENT_CONTEXT *ev, ULONG ev_len,
                                const RawCreateSdRequest &req, DWORD self_pid) {
  if (ev->ProcessId != self_pid ||
      !CreateEventMatchesSuffix(ev, ev_len, req.suffix)) {
    return false;
  }
  // Skip synchronous minifilter metadata probes (such as fileinfo.sys's
  // FILE_OPEN carrying FILE_COMPLETE_IF_OPLOCKED | FILE_OPEN_FOR_BACKUP_INTENT
  // before FltReissueSynchronousIo, #1703).
  constexpr ULONG kFilterProbeOpts = fstest::nt::kFileCompleteIfOplocked |
                                     fstest::nt::kFileOpenForBackupIntent;
  const ULONG create_opts = ev->Operation.Create.CreateOptions;
  const ULONG disposition = (create_opts >> 24) & 0xFFu;
  const ACCESS_MASK desired =
      ev->Operation.Create.SecurityContext.DesiredAccess;
  return disposition == req.disposition &&
         (desired & req.match_access) == req.match_access &&
         (create_opts & kFilterProbeOpts) == 0u;
}

bool DrainRawCreateSdEventsOnce(HANDLE disk, const RawCreateSdRequest &req,
                                DWORD self_pid, DWORD timeout_ms,
                                std::vector<uint8_t> *out_buf,
                                RawCreateSdOutcome *out, bool *had_events) {
  *had_events = false;
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  const FsctlOutcome res = SendFsctlBounded(
      disk, FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe), out_buf->data(),
      static_cast<ULONG>(out_buf->size()), timeout_ms);
  if (!res.ok()) {
    return false;
  }
  if (res.information == 0u) {
    return true;
  }
  *had_events = true;
  bool reply_failed = false;
  ForEachPulledEvent(
      *out_buf, res.information, [&](const EVENT_CONTEXT *ev, ULONG ev_len) {
        if (ev->SerialNumber == 0u) {
          return;
        }
        if (!IsMatchingRawCreateSdEvent(ev, ev_len, req, self_pid)) {
          ReplyToIncidentalEvent(disk, ev, timeout_ms);
          return;
        }
        const auto *raw = reinterpret_cast<const uint8_t *>(ev);
        out->frames.emplace_back(raw, raw + ev_len);
        const ULONG64 reply_ctx =
            fstest::nt::NtSuccess(req.reply_status) ? req.context_id : 0u;
        EVENT_INFORMATION reply =
            MakeSimpleReply(ev->SerialNumber, req.reply_status, reply_ctx,
                            req.reply_create_info);
        reply.Operation.Create.Flags = req.reply_create_flags;
        reply.Operation.Create.GrantedAccess = req.reply_granted_access;
        reply.Operation.Create.Reserved0 = req.reply_reserved0;
        EVENT_CONTEXT orphan_out{};
        const FsctlOutcome send =
            SendCreateReplyNoPull(disk, reply, timeout_ms, &orphan_out);
        if (!send.succeeded_strict()) {
          reply_failed = true;
        } else if (send.information == DOKAN_EVENT_CONTEXT_V3_0_SIZE) {
          out->orphan_frames.push_back(orphan_out);
        } else if (send.information != 0u) {
          reply_failed = true;
        }
      });
  return !reply_failed;
}

bool RunRawCreateWithSd(HANDLE disk, RawSessionStopGuard *stop_guard,
                        const RawCreateSdRequest &req, DWORD timeout_ms,
                        RawCreateSdOutcome *out) {
  *out = RawCreateSdOutcome{};
  out->context_id = req.context_id;
  auto ws = std::make_shared<RawCreateSdWorkerState>();
  ws->req = req;

  ScopedWorker worker(timeout_ms);
  ReleaseSessionOnAbort abort_guard{stop_guard};
  if (!worker.Start([ws] { ExecuteRawCreateWithSdWorker(ws); })) {
    return false;
  }

  const DWORD self_pid = ::GetCurrentProcessId();
  std::vector<uint8_t> out_buf(EVENT_CONTEXT_MAX_SIZE * 4u, 0u);
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  bool joined = false;
  while (::GetTickCount64() < deadline) {
    if (worker.Join(0)) {
      joined = true;
      break;
    }
    bool had_events = false;
    if (!DrainRawCreateSdEventsOnce(disk, req, self_pid, timeout_ms, &out_buf,
                                    out, &had_events)) {
      return false;
    }
    if (!had_events && worker.Join(5)) {
      joined = true;
      break;
    }
  }
  if (!joined) {
    return false;
  }
  // One trailing non-blocking drain ensures a dispatch-time failure did not
  // leave a matching create frame sitting in NotifyEvent.
  bool had_events = false;
  if (out->frames.empty() &&
      !DrainRawCreateSdEventsOnce(disk, req, self_pid, timeout_ms, &out_buf,
                                  out, &had_events)) {
    return false;
  }
  abort_guard.armed = false;
  out->impersonate_ok = ws->impersonate_ok;
  out->impersonate_err = ws->impersonate_err;
  out->client_status = ws->status;
  out->client_info = ws->info;
  out->handle = std::move(ws->handle);
  return true;
}

void VerifyCreateFrameSlicesDisjoint(const std::vector<uint8_t> &frame,
                                     const EVENT_CONTEXT &ev,
                                     std::vector<uint8_t> *sd_out) {
  ASSERT_GE(frame.size(), sizeof(EVENT_CONTEXT));
  ASSERT_EQ(ev.HeaderSize, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  ASSERT_EQ(ev.Length, frame.size());
  EXPECT_EQ(ev.FileFlags & ~DOKAN_EVENT_FILE_FLAGS_MASK, 0u);
  EXPECT_EQ(ev.Operation.Create.Reserved0, 0u);

  struct Span {
    ULONG off;
    ULONG len;
  };
  std::vector<Span> spans;
  const auto &as = ev.Operation.Create.SecurityContext.AccessState;
  const ULONG sd_off = as.SecurityDescriptorOffset;
  const ULONG sd_len = ev.Operation.Create.SecurityDescriptorLength;
  ASSERT_GT(sd_len, 0u);
  ASSERT_GE(sd_off, ev.HeaderSize);
  EXPECT_EQ(sd_off % 8u, 0u);
  ASSERT_LE(sd_off, frame.size());
  ASSERT_LE(sd_len, frame.size() - sd_off);
  sd_out->assign(frame.data() + sd_off, frame.data() + sd_off + sd_len);
  spans.push_back({sd_off, sd_len});

  constexpr ULONG kUsHdr =
      static_cast<ULONG>(offsetof(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer));
  for (const ULONG us_off :
       {as.UnicodeStringObjectNameOffset, as.UnicodeStringObjectTypeOffset}) {
    if (us_off == 0u) {
      continue;
    }
    ASSERT_GE(us_off, ev.HeaderSize);
    EXPECT_EQ(us_off % 8u, 0u);
    ASSERT_LE(us_off, frame.size());
    ASSERT_LE(kUsHdr, frame.size() - us_off);
    USHORT len = 0;
    USHORT max_len = 0;
    std::memcpy(&len, frame.data() + us_off, sizeof(len));
    std::memcpy(&max_len, frame.data() + us_off + sizeof(len), sizeof(max_len));
    EXPECT_GT(len, 0u);
    EXPECT_EQ(len % sizeof(WCHAR), 0u);
    EXPECT_EQ(max_len % sizeof(WCHAR), 0u);
    EXPECT_LE(static_cast<ULONG>(len) + sizeof(WCHAR), max_len);
    ASSERT_LE(max_len, frame.size() - us_off - kUsHdr);
    spans.push_back({us_off, kUsHdr + max_len});
  }

  const ULONG name_off = ev.Operation.Create.FileNameOffset;
  const ULONG name_len = ev.Operation.Create.FileNameLength;
  ASSERT_GT(name_len, 0u);
  ASSERT_EQ(name_len % sizeof(WCHAR), 0u);
  ASSERT_GE(name_off, ev.HeaderSize);
  EXPECT_EQ(name_off % 8u, 0u);
  ASSERT_LE(name_off, frame.size());
  ASSERT_LE(name_len + sizeof(WCHAR), frame.size() - name_off);
  WCHAR nul = L'X';
  std::memcpy(&nul, frame.data() + name_off + name_len, sizeof(nul));
  EXPECT_EQ(nul, L'\0');
  spans.push_back({name_off, name_len + static_cast<ULONG>(sizeof(WCHAR))});

  for (size_t i = 0; i < spans.size(); ++i) {
    for (size_t j = i + 1u; j < spans.size(); ++j) {
      const bool disjoint = (spans[i].off + spans[i].len <= spans[j].off) ||
                            (spans[j].off + spans[j].len <= spans[i].off);
      EXPECT_TRUE(disjoint)
          << "Overlapping create slices " << i << " and " << j;
    }
  }
}

void MakeUnassignableOwnerSdAndToken(
    std::shared_ptr<fstest::core::UniqueLocalMem<void>> *bad_sd_out,
    std::shared_ptr<fstest::core::UniqueHandle> *no_restore_out) {
  auto user_sid = fstest::core::GetCurrentUserSidString();
  ASSERT_TRUE(user_sid.ok()) << fstest::core::FormatWin32Error(user_sid.error);
  const wchar_t *unassignable_sid =
      (*user_sid.value == L"S-1-5-19") ? L"S-1-5-20" : L"S-1-5-19";
  auto bad_sd_res = fstest::core::SddlToSecurityDescriptor(
      std::wstring(L"O:") + unassignable_sid + L"D:P(A;;FA;;;WD)");
  ASSERT_TRUE(bad_sd_res.ok())
      << fstest::core::FormatWin32Error(bad_sd_res.error);
  *bad_sd_out = std::make_shared<fstest::core::UniqueLocalMem<void>>(
      std::move(*bad_sd_res.value));

  auto no_restore_res =
      fstest::core::CreateTokenWithoutPrivilege(SE_RESTORE_NAME);
  ASSERT_TRUE(no_restore_res.ok())
      << fstest::core::FormatWin32Error(no_restore_res.error);
  *no_restore_out = std::make_shared<fstest::core::UniqueHandle>(
      std::move(*no_restore_res.value));
}

void ExpectSdAssignFailedCreateEvents(const RawCreateSdOutcome &out,
                                      bool allow_destructive_reissue,
                                      EVENT_CONTEXT *first_ev_out) {
  if (allow_destructive_reissue) {
    // On non-removable local disk volumes, inbox fileinfo.sys can reissue a
    // failed FILE_OVERWRITE_IF or FILE_SUPERSEDE via FltReissueSynchronousIo
    // (#1703). Every emitted attempt must carry the same SD-failure metadata.
    ASSERT_GE(out.frames.size(), 1u);
  } else {
    ASSERT_EQ(out.frames.size(), 1u);
  }
  for (size_t i = 0; i < out.frames.size(); ++i) {
    SCOPED_TRACE(i);
    ASSERT_GE(out.frames[i].size(), sizeof(EVENT_CONTEXT));
    EVENT_CONTEXT ev{};
    std::memcpy(&ev, out.frames[i].data(), sizeof(ev));
    EXPECT_EQ(ev.Operation.Create.CreateFlags,
              DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED);
    EXPECT_EQ(ev.Operation.Create.SdAssignStatus, STATUS_INVALID_OWNER);
    EXPECT_EQ(ev.Operation.Create.SecurityDescriptorLength, 0u);
    EXPECT_EQ(ev.Operation.Create.SecurityContext.AccessState
                  .SecurityDescriptorOffset,
              0u);
    EXPECT_EQ(ev.Operation.Create.Reserved0, 0u);
    if (i == 0u) {
      *first_ev_out = ev;
    }
  }
}

// Verifies SeAssignSecurity failure handling across create dispositions:
// FILE_CREATE fails at dispatch without emitting an event; FILE_OPEN and
// FILE_OVERWRITE skip SeAssignSecurity; FILE_OPEN_IF, FILE_OVERWRITE_IF, and
// FILE_SUPERSEDE carry DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED + SdAssignStatus and
// reject raw FILE_CREATED replies while accepting FILE_OPENED/FILE_OVERWRITTEN;
// and a valid SD on FILE_CREATE forwards an 8-byte-aligned
// EVENT_CONTEXT-relative self-relative descriptor disjoint from sibling slices.
TEST(SecurityDispatchAndCompletionSuite,
     CreateSecurityDescriptorAssignFailureByDisposition) {
  namespace nt = fstest::nt;
  std::shared_ptr<fstest::core::UniqueLocalMem<void>> bad_sd;
  std::shared_ptr<fstest::core::UniqueHandle> no_restore;
  ASSERT_NO_FATAL_FAILURE(
      MakeUnassignableOwnerSdAndToken(&bad_sd, &no_restore));

  auto good_sd_res =
      fstest::core::SddlToSecurityDescriptor(L"D:P(A;;FA;;;SY)(A;;FA;;;BA)");
  ASSERT_TRUE(good_sd_res.ok())
      << fstest::core::FormatWin32Error(good_sd_res.error);
  auto good_sd = std::make_shared<fstest::core::UniqueLocalMem<void>>(
      std::move(*good_sd_res.value));

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  ASSERT_TRUE(ArmRawSession(session.disk_handle(), timeout_ms).ok());

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.mount_point()[0]) + L":";
  constexpr ULONG kSyncFileOpts =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ULONG64 next_ctx = 0x300u;

    auto run_case =
        [&](std::wstring_view suffix, ULONG disposition, ULONG create_options,
            std::shared_ptr<fstest::core::UniqueLocalMem<void>> sd,
            std::shared_ptr<fstest::core::UniqueHandle> token, ULONG reply_info,
            ULONG reply_flags, RawCreateSdOutcome *out) {
          RawCreateSdRequest req;
          req.nt_path = prefix + std::wstring(suffix);
          req.suffix = std::wstring(suffix);
          req.disposition = disposition;
          req.create_options = create_options;
          req.sd = std::move(sd);
          req.impersonate_token = std::move(token);
          req.reply_create_info = reply_info;
          req.reply_create_flags = reply_flags;
          req.context_id = ++next_ctx;
          ASSERT_TRUE(RunRawCreateWithSd(session.disk_handle(), &stop_guard,
                                         req, timeout_ms, out));
          ASSERT_TRUE(out->impersonate_ok)
              << fstest::core::FormatWin32Error(out->impersonate_err);
        };

    // (1) FILE_CREATE fails at dispatch with STATUS_INVALID_OWNER and 0 events.
    {
      RawCreateSdOutcome out;
      ReleaseSessionOnAbort out_abort{&stop_guard};
      ASSERT_NO_FATAL_FAILURE(run_case(
          L"\\sd_file_create.bin", nt::kFileCreate, kSyncFileOpts, bad_sd,
          no_restore, static_cast<ULONG>(nt::kFileCreated), 0u, &out));
      EXPECT_EQ(out.client_status, STATUS_INVALID_OWNER)
          << fstest::core::FormatNtStatus(out.client_status);
      EXPECT_EQ(out.frames.size(), 0u);
      EXPECT_FALSE(out.handle.valid());
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &out.handle,
                              timeout_ms);
      out_abort.armed = false;
    }

    // (2) FILE_OPEN and FILE_OVERWRITE skip SeAssignSecurity entirely.
    struct SkipCase {
      const wchar_t *suffix;
      ULONG disposition;
      ULONG reply_info;
    };
    const SkipCase kSkipCases[] = {
        {L"\\sd_file_open.bin", nt::kFileOpen,
         static_cast<ULONG>(nt::kFileOpened)},
        {L"\\sd_file_overwrite.bin", nt::kFileOverwrite,
         static_cast<ULONG>(nt::kFileOverwritten)},
    };
    for (const SkipCase &tc : kSkipCases) {
      SCOPED_TRACE(fstest::core::WideToUtf8(tc.suffix));
      RawCreateSdOutcome out;
      ReleaseSessionOnAbort out_abort{&stop_guard};
      ASSERT_NO_FATAL_FAILURE(run_case(tc.suffix, tc.disposition, kSyncFileOpts,
                                       bad_sd, no_restore, tc.reply_info, 0u,
                                       &out));
      EXPECT_EQ(out.client_status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(out.client_status);
      EXPECT_EQ(out.client_info, tc.reply_info);
      ASSERT_EQ(out.frames.size(), 1u);
      ASSERT_GE(out.frames[0].size(), sizeof(EVENT_CONTEXT));
      EVENT_CONTEXT ev{};
      std::memcpy(&ev, out.frames[0].data(), sizeof(ev));
      EXPECT_EQ(ev.Operation.Create.CreateFlags, 0u);
      EXPECT_EQ(ev.Operation.Create.SdAssignStatus, STATUS_SUCCESS);
      EXPECT_EQ(ev.Operation.Create.SecurityDescriptorLength, 0u);
      EXPECT_EQ(ev.Operation.Create.SecurityContext.AccessState
                    .SecurityDescriptorOffset,
                0u);
      EXPECT_EQ(ev.Operation.Create.Reserved0, 0u);
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &out.handle,
                              timeout_ms);
      out_abort.armed = false;
    }

    // (3) Conditional-create dispositions report SD_ASSIGN_FAILED and reject
    // raw FILE_CREATED replies, while FILE_OPENED / FILE_OVERWRITTEN /
    // FILE_SUPERSEDED replies succeed (matching live NTFS).
    struct CondCase {
      const wchar_t *suffix;
      ULONG disposition;
      ULONG reply_info;
      NTSTATUS expected_status;
      bool allow_destructive_reissue;
    };
    const CondCase kCondCases[] = {
        {L"\\sd_open_if_created.bin", nt::kFileOpenIf,
         static_cast<ULONG>(nt::kFileCreated), STATUS_INVALID_OWNER, false},
        {L"\\sd_overwrite_if_created.bin", nt::kFileOverwriteIf,
         static_cast<ULONG>(nt::kFileCreated), STATUS_INVALID_OWNER, true},
        {L"\\sd_supersede_created.bin", nt::kFileSupersede,
         static_cast<ULONG>(nt::kFileCreated), STATUS_INVALID_OWNER, true},
        {L"\\sd_open_if_opened.bin", nt::kFileOpenIf,
         static_cast<ULONG>(nt::kFileOpened), STATUS_SUCCESS, false},
        {L"\\sd_overwrite_if_overwritten.bin", nt::kFileOverwriteIf,
         static_cast<ULONG>(nt::kFileOverwritten), STATUS_SUCCESS, false},
        {L"\\sd_supersede_superseded.bin", nt::kFileSupersede,
         static_cast<ULONG>(nt::kFileSuperseded), STATUS_SUCCESS, false},
    };
    for (const CondCase &tc : kCondCases) {
      SCOPED_TRACE(fstest::core::WideToUtf8(tc.suffix));
      RawCreateSdOutcome out;
      ReleaseSessionOnAbort out_abort{&stop_guard};
      ASSERT_NO_FATAL_FAILURE(run_case(tc.suffix, tc.disposition, kSyncFileOpts,
                                       bad_sd, no_restore, tc.reply_info, 0u,
                                       &out));
      EVENT_CONTEXT ev{};
      ASSERT_NO_FATAL_FAILURE(ExpectSdAssignFailedCreateEvents(
          out, tc.allow_destructive_reissue, &ev));
      EXPECT_EQ(out.client_status, tc.expected_status)
          << fstest::core::FormatNtStatus(out.client_status);
      if (tc.expected_status == STATUS_SUCCESS) {
        EXPECT_EQ(out.client_info, tc.reply_info);
        EXPECT_TRUE(out.handle.valid());
        EXPECT_TRUE(out.orphan_frames.empty());
      } else {
        EXPECT_EQ(out.client_info, 0u);
        EXPECT_FALSE(out.handle.valid());
        ASSERT_EQ(out.orphan_frames.size(), out.frames.size());
        for (size_t i = 0; i < out.frames.size(); ++i) {
          EVENT_CONTEXT req_ev{};
          std::memcpy(&req_ev, out.frames[i].data(), sizeof(req_ev));
          const EVENT_CONTEXT &orphan = out.orphan_frames[i];
          EXPECT_EQ(orphan.Length, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
          EXPECT_EQ(orphan.HeaderSize, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
          EXPECT_EQ(orphan.MountId, session.info().mount_id);
          EXPECT_EQ(orphan.SerialNumber, 0u);
          EXPECT_EQ(orphan.MajorFunction, DOKAN_IRP_ORPHAN_CREATE);
          EXPECT_EQ(orphan.Context, out.context_id);
          EXPECT_EQ(orphan.Operation.OrphanCreate.OriginalSerialNumber,
                    req_ev.SerialNumber);
          EXPECT_EQ(orphan.Operation.OrphanCreate.Reason, tc.expected_status);
          EXPECT_EQ(orphan.Operation.OrphanCreate.Reserved0, 0u);
        }
      }
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &out.handle,
                              timeout_ms);
      out_abort.armed = false;
    }

    // (3b) Hold a shared regular-file handle open across a rejected
    // FILE_OPEN_IF + FILE_CREATED + DOKAN_CREATE_REPLY_DIRECTORY reply so
    // OpenCount stays >= 1 (preventing DokanResetFcbOpenLifetimeFlags from
    // clearing DOKAN_FILE_DIRECTORY on reopen), then confirm on the same live
    // FCB that DokanCompleteCreate did not mark it as a directory.
    {
      auto held_handle = std::make_shared<fstest::core::UniqueHandle>();
      RawCreateSdOutcome held;
      ReleaseSessionOnAbort held_abort{&stop_guard};
      ASSERT_NO_FATAL_FAILURE(run_case(
          L"\\sd_open_if_created_dir.bin", nt::kFileOpen, kSyncFileOpts,
          nullptr, nullptr, static_cast<ULONG>(nt::kFileOpened), 0u, &held));
      ASSERT_EQ(held.client_status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(held.client_status);
      ASSERT_TRUE(held.handle.valid());
      ASSERT_EQ(held.frames.size(), 1u);
      ASSERT_GE(held.frames[0].size(), sizeof(EVENT_CONTEXT));
      EVENT_CONTEXT held_ev{};
      std::memcpy(&held_ev, held.frames[0].data(), sizeof(held_ev));
      ASSERT_NE(held_ev.Operation.Create.FcbId, 0u);
      *held_handle = std::move(held.handle);

      {
        RawCreateSdOutcome rej;
        ReleaseSessionOnAbort rej_abort{&stop_guard};
        ASSERT_NO_FATAL_FAILURE(
            run_case(L"\\sd_open_if_created_dir.bin", nt::kFileOpenIf,
                     nt::kFileSynchronousIoNonalert, bad_sd, no_restore,
                     static_cast<ULONG>(nt::kFileCreated),
                     DOKAN_CREATE_REPLY_DIRECTORY, &rej));
        EVENT_CONTEXT rej_ev{};
        ASSERT_NO_FATAL_FAILURE(ExpectSdAssignFailedCreateEvents(
            rej, /*allow_destructive_reissue=*/false, &rej_ev));
        EXPECT_EQ(rej_ev.Operation.Create.FcbId,
                  held_ev.Operation.Create.FcbId);
        EXPECT_EQ(rej.client_status, STATUS_INVALID_OWNER)
            << fstest::core::FormatNtStatus(rej.client_status);
        EXPECT_EQ(rej.client_info, 0u);
        EXPECT_FALSE(rej.handle.valid());
        CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &rej.handle,
                                timeout_ms);
        rej_abort.armed = false;
      }

      if (fstest::core::Ntdll().NtQueryDirectoryFile != nullptr) {
        auto q_status = std::make_shared<NTSTATUS>(STATUS_UNSUCCESSFUL);
        {
          ScopedWorker q_worker(timeout_ms);
          ReleaseSessionOnAbort q_abort{&stop_guard};
          ASSERT_TRUE(q_worker.Start([held_handle, q_status] {
            nt::IoStatusBlock iosb{};
            std::vector<uint64_t> buf(32u, 0u);
            *q_status = fstest::core::Ntdll().NtQueryDirectoryFile(
                held_handle->get(), nullptr, nullptr, nullptr, &iosb,
                buf.data(), static_cast<ULONG>(buf.size() * sizeof(uint64_t)),
                nt::FileInfoClass::FileBothDirectoryInformation, TRUE, nullptr,
                TRUE);
          }));
          ASSERT_TRUE(
              JoinWhilePumping(session.disk_handle(), &q_worker, timeout_ms));
          q_abort.armed = false;
        }
        // A leaked DOKAN_FILE_DIRECTORY would reach ReplyToIncidentalEvent and
        // return STATUS_NOT_IMPLEMENTED instead of STATUS_INVALID_PARAMETER.
        EXPECT_EQ(*q_status, STATUS_INVALID_PARAMETER)
            << fstest::core::FormatNtStatus(*q_status);
      }

      CloseHandleWhilePumping(session.disk_handle(), &stop_guard,
                              held_handle.get(), timeout_ms);
      held_abort.armed = false;
    }

    // (4) Valid SD on FILE_CREATE forwards an 8-byte-aligned
    // EVENT_CONTEXT-relative self-relative SD disjoint from sibling slices.
    {
      RawCreateSdOutcome out;
      ReleaseSessionOnAbort out_abort{&stop_guard};
      ASSERT_NO_FATAL_FAILURE(run_case(
          L"\\sd_valid_create.bin", nt::kFileCreate, kSyncFileOpts, good_sd,
          nullptr, static_cast<ULONG>(nt::kFileCreated), 0u, &out));
      EXPECT_EQ(out.client_status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(out.client_status);
      ASSERT_EQ(out.frames.size(), 1u);
      ASSERT_GE(out.frames[0].size(), sizeof(EVENT_CONTEXT));
      EVENT_CONTEXT ev{};
      std::memcpy(&ev, out.frames[0].data(), sizeof(ev));
      EXPECT_EQ(ev.Operation.Create.CreateFlags, 0u);
      EXPECT_EQ(ev.Operation.Create.SdAssignStatus, STATUS_SUCCESS);
      std::vector<uint8_t> captured_sd;
      ASSERT_NO_FATAL_FAILURE(
          VerifyCreateFrameSlicesDisjoint(out.frames[0], ev, &captured_sd));
      ASSERT_NO_FATAL_FAILURE(VerifyCapturedSelfRelativeSd(
          captured_sd, ev.Operation.Create.SecurityDescriptorLength));
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &out.handle,
                              timeout_ms);
      out_abort.armed = false;
    }

    stop_guard.ReleaseNow();
    EXPECT_TRUE(stop_guard.released);
  }
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

struct DllSdObservedCreate {
  std::wstring path;
  ULONG disposition = 0u;
  ULONG param_flags = 0u;
  NTSTATUS sd_assign_status = STATUS_SUCCESS;
  bool sd_is_null = false;
  ULONG file_info_flags = 0u;
};

struct DllSdForcedCreateAttempt {
  std::wstring path;
  ULONG64 sentinel = 0u;
  ULONG64 fcb_id = 0u;
  int cleanups = 0;
  int closes = 0;
  DOKAN_FILE_INFO cleanup_info{};
  DOKAN_FILE_INFO close_info{};
};

struct DllSdAssignStats {
  std::atomic<int> file_create_seen{0};
  std::atomic<int> missing_post_creates{0};
  std::atomic<int> nested_creates_seen{0};
  std::mutex mu;
  ULONG64 next_sentinel = 0x5DA5000000000001ULL;
  std::vector<DllSdObservedCreate> observed;
  std::vector<DllSdForcedCreateAttempt> forced;
};

void ExpectFreshRetiredFileInfo(const DOKAN_FILE_INFO &info,
                                ULONG64 expected_fcb_id, ULONG expected_flags,
                                DWORD expected_pid) {
  EXPECT_EQ(info.StructSize, sizeof(DOKAN_FILE_INFO));
  EXPECT_EQ(info.Flags, expected_flags);
  EXPECT_EQ(info.DokanContext, 0u);
  EXPECT_EQ(info.FcbId, expected_fcb_id);
  EXPECT_EQ(info.ProcessId, expected_pid);
  EXPECT_EQ(info.LockKey, 0u);
  EXPECT_EQ(info.DeletePending, FALSE);
  EXPECT_EQ(info.CaseSensitive, FALSE);
  EXPECT_EQ(info.Reserved0, 0u);
  EXPECT_EQ(info.ReservedPtr, nullptr);
  EXPECT_NE(info.DokanOptions, nullptr);
}

void RecordDllSdAssignTeardown(const OpContext &ctx, DllSdAssignStats *stats,
                               DWORD self_pid, bool is_cleanup) {
  if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
      ctx.file_info->Context == 0u) {
    return;
  }
  std::lock_guard<std::mutex> lock(stats->mu);
  for (DllSdForcedCreateAttempt &att : stats->forced) {
    if (att.sentinel != ctx.file_info->Context) {
      continue;
    }
    if (is_cleanup) {
      ++att.cleanups;
      att.cleanup_info = *ctx.file_info;
    } else {
      ++att.closes;
      att.close_info = *ctx.file_info;
    }
    return;
  }
}

bool HandleDllSdAssignCreateHook(const OpContext &ctx, DllSdAssignStats *stats,
                                 DWORD self_pid, NTSTATUS *status_out) {
  if (ctx.file_info == nullptr || ctx.file_info->ProcessId != self_pid ||
      ctx.create_params == nullptr) {
    return false;
  }
  if ((ctx.file_info->Flags & DOKAN_FILE_INFO_FLAG_NESTED) != 0u) {
    stats->nested_creates_seen.fetch_add(1, std::memory_order_relaxed);
  }
  if (ctx.normalized_path == L"\\DLL_SD_MISS_CREATE.BIN") {
    stats->file_create_seen.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  const bool is_cond = ctx.create_disposition == fstest::nt::kFileOpenIf ||
                       ctx.create_disposition == fstest::nt::kFileOverwriteIf ||
                       ctx.create_disposition == fstest::nt::kFileSupersede;
  if (!is_cond || ctx.normalized_path.rfind(L"\\DLL_SD_", 0) != 0) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(stats->mu);
    stats->observed.push_back(DllSdObservedCreate{
        ctx.normalized_path,
        ctx.create_disposition,
        ctx.create_params->Flags,
        ctx.create_params->SdAssignStatus,
        ctx.security_context != nullptr &&
            ctx.security_context->AccessState.SecurityDescriptor == nullptr,
        ctx.file_info->Flags,
    });
  }
  if (ctx.normalized_path.rfind(L"\\DLL_SD_FORCE_", 0) != 0) {
    return false;
  }
  // Simulate a callback ignoring DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED and
  // returning STATUS_SUCCESS + FILE_CREATED on every attempt (including any
  // synchronous fileinfo.sys FltReissueSynchronousIo retry, #1703).
  ULONG64 sentinel = 0u;
  {
    std::lock_guard<std::mutex> lock(stats->mu);
    sentinel = stats->next_sentinel++;
    DllSdForcedCreateAttempt att;
    att.path = ctx.normalized_path;
    att.sentinel = sentinel;
    att.fcb_id = ctx.file_info->FcbId;
    stats->forced.push_back(std::move(att));
  }
  ctx.mutable_file_info->Context = sentinel;
  ctx.create_result->Flags = DOKAN_CREATE_RESULT_HAS_INFORMATION;
  ctx.create_result->Information = FILE_CREATED;
  *status_out = STATUS_SUCCESS;
  return true;
}

void InstallDllSdAssignHooks(const std::shared_ptr<ControllableFs> &fs,
                             const std::shared_ptr<DllSdAssignStats> &stats,
                             DWORD self_pid) {
  fs->SetHook(FsOp::kCreate, [stats, self_pid](const OpContext &ctx,
                                               NTSTATUS *status_out) {
    return HandleDllSdAssignCreateHook(ctx, stats.get(), self_pid, status_out);
  });
  fs->SetHook(
      FsOp::kPostCreate, [stats, self_pid](const OpContext &ctx, NTSTATUS *) {
        if (ctx.file_info != nullptr && ctx.file_info->ProcessId == self_pid &&
            ctx.normalized_path.rfind(L"\\DLL_SD_MISS_", 0) == 0) {
          stats->missing_post_creates.fetch_add(1, std::memory_order_relaxed);
        }
        return false;
      });
  fs->SetHook(FsOp::kCleanup,
              [stats, self_pid](const OpContext &ctx, NTSTATUS *) {
                RecordDllSdAssignTeardown(ctx, stats.get(), self_pid,
                                          /*is_cleanup=*/true);
                return false;
              });
  fs->SetHook(FsOp::kClose,
              [stats, self_pid](const OpContext &ctx, NTSTATUS *) {
                RecordDllSdAssignTeardown(ctx, stats.get(), self_pid,
                                          /*is_cleanup=*/false);
                return false;
              });
}

bool HasObservedDllSdCreate(const std::vector<DllSdObservedCreate> &observed,
                            std::wstring_view path, ULONG disposition) {
  for (const DllSdObservedCreate &obs : observed) {
    if (obs.path == path && obs.disposition == disposition) {
      return true;
    }
  }
  return false;
}

// Verifies direct DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED delivery through
// dokan3.dll DispatchCreate (no interim nested existence probe): original
// conditional dispositions are preserved with SdAssignStatus and NULL
// SecurityDescriptor, missing targets fail with STATUS_INVALID_OWNER without
// creating orphans, missing parents fail with STATUS_OBJECT_PATH_NOT_FOUND,
// existing targets (including FILE_SUPERSEDE, matching live NTFS) succeed, and
// a callback returning FILE_CREATED anyway is rejected locally with
// STATUS_INVALID_OWNER and retired once with OPEN_CANCELLED.
TEST(SecurityDispatchAndCompletionSuite,
     CreateSecurityDescriptorAssignFailureViaDllLeavesNoOrphan) {
  namespace nt = fstest::nt;
  std::shared_ptr<fstest::core::UniqueLocalMem<void>> bad_sd;
  std::shared_ptr<fstest::core::UniqueHandle> no_restore;
  ASSERT_NO_FATAL_FAILURE(
      MakeUnassignableOwnerSdAndToken(&bad_sd, &no_restore));

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  auto fs = ControllableFs::Create(L"DokanSdAssignDll");
  const std::vector<uint8_t> kKeep = {'k', 'e', 'e', 'p'};
  fs->SeedFile(L"\\dll_sd_exist_open_if.bin", kKeep);
  fs->SeedFile(L"\\dll_sd_exist_overwrite_if.bin", {'o', 'l', 'd', '1'});
  fs->SeedFile(L"\\dll_sd_exist_supersede.bin", {'o', 'l', 'd', '2'});

  ScopedMount mount;
  std::string error;
  ASSERT_TRUE(mount.Mount(fs, MountConfig{}, &error)) << error;
  ASSERT_TRUE(WaitForDispatchReady(fs, mount, timeout_ms, &error)) << error;

  auto stats = std::make_shared<DllSdAssignStats>();
  const DWORD self_pid = ::GetCurrentProcessId();
  InstallDllSdAssignHooks(fs, stats, self_pid);

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, mount.mount_point()[0]) + L":";
  constexpr ULONG kSyncFileOpts =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;
  auto open_with_bad_sd = [&](std::wstring_view suffix, ULONG disposition,
                              NTSTATUS *status_out, ULONG_PTR *info_out,
                              fstest::core::UniqueHandle *handle_out) {
    fstest::core::ScopedImpersonation imp(no_restore->get());
    ASSERT_TRUE(imp.active()) << fstest::core::FormatWin32Error(imp.error());
    auto res = fstest::core::NtCreateFilePath(
        prefix + std::wstring(suffix),
        FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | DELETE |
            SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, kShareAll, disposition, kSyncFileOpts,
        /*root_directory=*/nullptr, /*ea_buffer=*/nullptr, /*ea_length=*/0u,
        /*allocation_size=*/nullptr, nt::kObjCaseInsensitive, bad_sd->get());
    *status_out = res.status;
    *info_out = res.information;
    if (res.ok()) {
      *handle_out = std::move(*res.value);
    }
  };

  struct FailCase {
    const wchar_t *suffix;
    ULONG disposition;
    NTSTATUS expected_status;
  };
  const FailCase kFailCases[] = {
      {L"\\dll_sd_miss_create.bin", nt::kFileCreate, STATUS_INVALID_OWNER},
      {L"\\dll_sd_miss_open_if.bin", nt::kFileOpenIf, STATUS_INVALID_OWNER},
      {L"\\dll_sd_miss_overwrite_if.bin", nt::kFileOverwriteIf,
       STATUS_INVALID_OWNER},
      {L"\\dll_sd_miss_supersede.bin", nt::kFileSupersede,
       STATUS_INVALID_OWNER},
      {L"\\dll_sd_no_parent\\child_open_if.bin", nt::kFileOpenIf,
       STATUS_OBJECT_PATH_NOT_FOUND},
      {L"\\dll_sd_no_parent\\child_supersede.bin", nt::kFileSupersede,
       STATUS_OBJECT_PATH_NOT_FOUND},
      {L"\\dll_sd_force_open_if.bin", nt::kFileOpenIf, STATUS_INVALID_OWNER},
      {L"\\dll_sd_force_overwrite_if.bin", nt::kFileOverwriteIf,
       STATUS_INVALID_OWNER},
      {L"\\dll_sd_force_supersede.bin", nt::kFileSupersede,
       STATUS_INVALID_OWNER},
  };
  for (const FailCase &tc : kFailCases) {
    SCOPED_TRACE(fstest::core::WideToUtf8(tc.suffix));
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ULONG_PTR info = 0;
    fstest::core::UniqueHandle handle;
    ASSERT_NO_FATAL_FAILURE(
        open_with_bad_sd(tc.suffix, tc.disposition, &st, &info, &handle));
    EXPECT_EQ(st, tc.expected_status) << fstest::core::FormatNtStatus(st);
    EXPECT_FALSE(handle.valid());
    std::vector<uint8_t> bytes;
    EXPECT_FALSE(fs->ReadNodeBytes(tc.suffix, &bytes));
  }
  EXPECT_EQ(stats->file_create_seen.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(stats->missing_post_creates.load(std::memory_order_relaxed), 0);

  struct ExistingCase {
    const wchar_t *suffix;
    ULONG disposition;
    ULONG_PTR expected_info;
    std::vector<uint8_t> expected_bytes;
  };
  const ExistingCase kExistingCases[] = {
      {L"\\dll_sd_exist_open_if.bin", nt::kFileOpenIf, nt::kFileOpened, kKeep},
      {L"\\dll_sd_exist_overwrite_if.bin",
       nt::kFileOverwriteIf,
       nt::kFileOverwritten,
       {}},
      {L"\\dll_sd_exist_supersede.bin",
       nt::kFileSupersede,
       nt::kFileSuperseded,
       {}},
  };
  for (const ExistingCase &tc : kExistingCases) {
    SCOPED_TRACE(fstest::core::WideToUtf8(tc.suffix));
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ULONG_PTR info = 0;
    fstest::core::UniqueHandle handle;
    ASSERT_NO_FATAL_FAILURE(
        open_with_bad_sd(tc.suffix, tc.disposition, &st, &info, &handle));
    EXPECT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
    EXPECT_EQ(info, tc.expected_info);
    EXPECT_TRUE(handle.valid());
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(fs->ReadNodeBytes(tc.suffix, &bytes));
    EXPECT_EQ(bytes, tc.expected_bytes);
  }

  EXPECT_EQ(stats->nested_creates_seen.load(std::memory_order_relaxed), 0);
  {
    std::lock_guard<std::mutex> lock(stats->mu);
    struct ExpectedObserved {
      const wchar_t *path;
      ULONG disposition;
    };
    const ExpectedObserved kExpectedObserved[] = {
        {L"\\DLL_SD_MISS_OPEN_IF.BIN", nt::kFileOpenIf},
        {L"\\DLL_SD_MISS_OVERWRITE_IF.BIN", nt::kFileOverwriteIf},
        {L"\\DLL_SD_MISS_SUPERSEDE.BIN", nt::kFileSupersede},
        {L"\\DLL_SD_NO_PARENT\\CHILD_OPEN_IF.BIN", nt::kFileOpenIf},
        {L"\\DLL_SD_NO_PARENT\\CHILD_SUPERSEDE.BIN", nt::kFileSupersede},
        {L"\\DLL_SD_FORCE_OPEN_IF.BIN", nt::kFileOpenIf},
        {L"\\DLL_SD_FORCE_OVERWRITE_IF.BIN", nt::kFileOverwriteIf},
        {L"\\DLL_SD_FORCE_SUPERSEDE.BIN", nt::kFileSupersede},
        {L"\\DLL_SD_EXIST_OPEN_IF.BIN", nt::kFileOpenIf},
        {L"\\DLL_SD_EXIST_OVERWRITE_IF.BIN", nt::kFileOverwriteIf},
        {L"\\DLL_SD_EXIST_SUPERSEDE.BIN", nt::kFileSupersede},
    };
    EXPECT_GE(stats->observed.size(), std::size(kExpectedObserved));
    for (const ExpectedObserved &exp : kExpectedObserved) {
      EXPECT_TRUE(
          HasObservedDllSdCreate(stats->observed, exp.path, exp.disposition))
          << fstest::core::WideToUtf8(exp.path) << " disp=" << exp.disposition;
    }
    for (const DllSdObservedCreate &obs : stats->observed) {
      SCOPED_TRACE(fstest::core::WideToUtf8(obs.path));
      EXPECT_EQ(obs.param_flags, DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED);
      EXPECT_EQ(obs.sd_assign_status, STATUS_INVALID_OWNER);
      EXPECT_TRUE(obs.sd_is_null);
      EXPECT_EQ(obs.file_info_flags, 0u);
    }
    for (const wchar_t *forced_key :
         {L"\\DLL_SD_FORCE_OPEN_IF.BIN", L"\\DLL_SD_FORCE_OVERWRITE_IF.BIN",
          L"\\DLL_SD_FORCE_SUPERSEDE.BIN"}) {
      SCOPED_TRACE(fstest::core::WideToUtf8(forced_key));
      int count = 0;
      for (const DllSdForcedCreateAttempt &att : stats->forced) {
        if (att.path != forced_key) {
          continue;
        }
        ++count;
        EXPECT_NE(att.fcb_id, 0u);
        EXPECT_EQ(att.cleanups, 1);
        EXPECT_EQ(att.closes, 1);
        ExpectFreshRetiredFileInfo(att.cleanup_info, att.fcb_id,
                                   DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED,
                                   self_pid);
        ExpectFreshRetiredFileInfo(att.close_info, att.fcb_id,
                                   DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED,
                                   self_pid);
      }
      EXPECT_GE(count, 1);
    }
  }

  fs->ClearHooks();
  EXPECT_TRUE(mount.Unmount(timeout_ms, &error)) << error;
}

void ExpectOrphanCreateFrame(const EVENT_CONTEXT &orphan, ULONG mount_id,
                             ULONG64 original_serial, ULONG64 expected_context,
                             NTSTATUS expected_reason) {
  EXPECT_EQ(orphan.Length, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  EXPECT_EQ(orphan.HeaderSize, DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  EXPECT_EQ(orphan.MountId, mount_id);
  EXPECT_EQ(orphan.SerialNumber, 0u);
  EXPECT_EQ(orphan.MajorFunction, DOKAN_IRP_ORPHAN_CREATE);
  EXPECT_EQ(orphan.Context, expected_context);
  EXPECT_EQ(orphan.Operation.OrphanCreate.OriginalSerialNumber,
            original_serial);
  EXPECT_EQ(orphan.Operation.OrphanCreate.Reason, expected_reason)
      << fstest::core::FormatNtStatus(orphan.Operation.OrphanCreate.Reason);
  EXPECT_EQ(orphan.Operation.OrphanCreate.Reserved0, 0u);
}

void ExpectRejectedCreateWithOrphan(const RawCreateSdOutcome &out,
                                    ULONG mount_id, NTSTATUS expected_status) {
  EXPECT_EQ(out.client_status, expected_status)
      << fstest::core::FormatNtStatus(out.client_status);
  EXPECT_EQ(out.client_info, 0u);
  EXPECT_FALSE(out.handle.valid());
  ASSERT_FALSE(out.frames.empty());
  ASSERT_EQ(out.orphan_frames.size(), out.frames.size());
  for (size_t i = 0; i < out.frames.size(); ++i) {
    ASSERT_GE(out.frames[i].size(), sizeof(EVENT_CONTEXT));
    EVENT_CONTEXT req_ev{};
    std::memcpy(&req_ev, out.frames[i].data(), sizeof(req_ev));
    ExpectOrphanCreateFrame(out.orphan_frames[i], mount_id, req_ev.SerialNumber,
                            out.context_id, expected_status);
  }
}

void ExpectHandleGrantedAccess(HANDLE handle, ACCESS_MASK expected) {
  const auto &ntdll = fstest::core::Ntdll();
  ASSERT_NE(ntdll.NtQueryInformationFile, nullptr);
  fstest::nt::IoStatusBlock iosb{};
  fstest::nt::FileAccessInfo info{};
  const NTSTATUS st = ntdll.NtQueryInformationFile(
      handle, &iosb, &info, static_cast<ULONG>(sizeof(info)),
      fstest::nt::FileInfoClass::FileAccessInformation);
  ASSERT_EQ(st, STATUS_SUCCESS) << fstest::core::FormatNtStatus(st);
  EXPECT_EQ(info.access_flags, expected);

  const auto obj_access = QueryObjectGrantedAccess(handle);
  ASSERT_TRUE(obj_access.ok())
      << fstest::core::FormatNtStatus(obj_access.status);
  EXPECT_EQ(*obj_access.value, expected);
}

RawCreateSdRequest MakeGrantedAccessCreateReq(
    const std::wstring &prefix, std::wstring_view suffix,
    ACCESS_MASK desired_access, ULONG share_access, ULONG reply_flags,
    ACCESS_MASK reply_granted, ULONG64 context_id) {
  RawCreateSdRequest req;
  req.nt_path = prefix + std::wstring(suffix);
  req.suffix = std::wstring(suffix);
  req.disposition = fstest::nt::kFileOpen;
  // Omit FILE_SYNCHRONOUS_IO_NONALERT so pure MAXIMUM_ALLOWED opens do not
  // require an explicit SYNCHRONIZE bit in DesiredAccess.
  req.create_options = fstest::nt::kFileNonDirectoryFile;
  req.desired_access = desired_access;
  req.match_access = desired_access;
  req.share_access = share_access;
  req.reply_status = STATUS_SUCCESS;
  req.reply_create_info = static_cast<ULONG>(fstest::nt::kFileOpened);
  req.reply_create_flags = reply_flags;
  req.reply_granted_access = reply_granted;
  req.context_id = context_id;
  return req;
}

TEST(SecurityDispatchAndCompletionSuite,
     CreateGrantedAccessNarrowsHandleAndReconcilesShareAccess) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  ASSERT_TRUE(ArmRawSession(session.disk_handle(), timeout_ms).ok());

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.mount_point()[0]) + L":";
  const ULONG mount_id = session.info().mount_id;
  constexpr ULONG kHasGranted = DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS;
  constexpr ACCESS_MASK kFileGenericRead = FILE_GENERIC_READ;

  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ULONG64 next_ctx = 0x500u;

    // (1) MAXIMUM_ALLOWED narrowed to FILE_GENERIC_READ narrows the handle,
    // rejects writable NtCreateSection, allows a peer reader without
    // FILE_SHARE_WRITE, and blocks a peer reader with share == 0.
    {
      constexpr wchar_t kPath[] = L"\\ga_narrow.bin";
      RawCreateSdOutcome main_out;
      RawCreateSdOutcome peer_ok;
      RawCreateSdOutcome peer_excl;
      ReleaseSessionOnAbort abort_guard{&stop_guard};
      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, kPath, MAXIMUM_ALLOWED, kShareAll,
                                     kHasGranted, kFileGenericRead, ++next_ctx),
          timeout_ms, &main_out));
      ASSERT_EQ(main_out.client_status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(main_out.client_status);
      ASSERT_TRUE(main_out.handle.valid());
      EXPECT_TRUE(main_out.orphan_frames.empty());
      ASSERT_NO_FATAL_FAILURE(
          ExpectHandleGrantedAccess(main_out.handle.get(), kFileGenericRead));

      const auto &ntdll = fstest::core::Ntdll();
      ASSERT_NE(ntdll.NtCreateSection, nullptr);
      auto sec_status = std::make_shared<NTSTATUS>(STATUS_UNSUCCESSFUL);
      const HANDLE main_h = main_out.handle.get();
      {
        ScopedWorker sec_worker(timeout_ms);
        ReleaseSessionOnAbort sec_abort{&stop_guard};
        ASSERT_TRUE(sec_worker.Start([main_h, sec_status, &ntdll] {
          HANDLE raw_sec = nullptr;
          *sec_status = ntdll.NtCreateSection(&raw_sec, SECTION_MAP_WRITE,
                                              nullptr, nullptr, PAGE_READWRITE,
                                              SEC_COMMIT, main_h);
          if (raw_sec != nullptr) {
            ::CloseHandle(raw_sec);
          }
        }));
        ASSERT_TRUE(
            JoinWhilePumping(session.disk_handle(), &sec_worker, timeout_ms));
        sec_abort.armed = false;
      }
      EXPECT_EQ(*sec_status, STATUS_ACCESS_DENIED)
          << fstest::core::FormatNtStatus(*sec_status);

      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, kPath, FILE_READ_DATA,
                                     FILE_SHARE_READ | FILE_SHARE_DELETE, 0u,
                                     0u, ++next_ctx),
          timeout_ms, &peer_ok));
      EXPECT_EQ(peer_ok.client_status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(peer_ok.client_status);
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard,
                              &peer_ok.handle, timeout_ms);

      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, kPath, FILE_READ_DATA, 0u, 0u, 0u,
                                     ++next_ctx),
          timeout_ms, &peer_excl));
      EXPECT_EQ(peer_excl.client_status, STATUS_SHARING_VIOLATION)
          << fstest::core::FormatNtStatus(peer_excl.client_status);
      EXPECT_FALSE(peer_excl.handle.valid());
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard,
                              &peer_excl.handle, timeout_ms);

      CloseHandleWhilePumping(session.disk_handle(), &stop_guard,
                              &main_out.handle, timeout_ms);
      abort_guard.armed = false;
    }

    // (2) MAXIMUM_ALLOWED completing with FILE_GENERIC_READ against an existing
    // share == 0 reader fails STATUS_SHARING_VIOLATION + 0x21 without leaving
    // stale ShareAccess counts (anchored on the same live FCB via a
    // metadata-only handle). Metadata-only GrantedAccess succeeds.
    {
      constexpr wchar_t kPath[] = L"\\ga_share_conflict.bin";
      RawCreateSdOutcome anchor;
      RawCreateSdOutcome excl;
      RawCreateSdOutcome conflict;
      RawCreateSdOutcome meta;
      RawCreateSdOutcome reopen_excl;
      ReleaseSessionOnAbort abort_guard{&stop_guard};
      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, kPath, FILE_READ_ATTRIBUTES,
                                     kShareAll, 0u, 0u, ++next_ctx),
          timeout_ms, &anchor));
      ASSERT_EQ(anchor.client_status, STATUS_SUCCESS);

      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, kPath, FILE_READ_DATA, 0u, 0u, 0u,
                                     ++next_ctx),
          timeout_ms, &excl));
      ASSERT_EQ(excl.client_status, STATUS_SUCCESS);

      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, kPath, MAXIMUM_ALLOWED, kShareAll,
                                     kHasGranted, kFileGenericRead, ++next_ctx),
          timeout_ms, &conflict));
      ASSERT_NO_FATAL_FAILURE(ExpectRejectedCreateWithOrphan(
          conflict, mount_id, STATUS_SHARING_VIOLATION));

      constexpr ACCESS_MASK kMetaAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, kPath, MAXIMUM_ALLOWED, kShareAll,
                                     kHasGranted, kMetaAccess, ++next_ctx),
          timeout_ms, &meta));
      ASSERT_EQ(meta.client_status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(meta.client_status);
      EXPECT_TRUE(meta.orphan_frames.empty());
      ASSERT_NO_FATAL_FAILURE(
          ExpectHandleGrantedAccess(meta.handle.get(), kMetaAccess));
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &meta.handle,
                              timeout_ms);

      CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &excl.handle,
                              timeout_ms);

      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, kPath, FILE_READ_DATA, 0u, 0u, 0u,
                                     ++next_ctx),
          timeout_ms, &reopen_excl));
      EXPECT_EQ(reopen_excl.client_status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(reopen_excl.client_status);
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard,
                              &reopen_excl.handle, timeout_ms);
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard,
                              &anchor.handle, timeout_ms);
      abort_guard.armed = false;
    }

    // (3) Mixed MAXIMUM_ALLOWED | FILE_WRITE_DATA missing FILE_WRITE_DATA fails
    // STATUS_ACCESS_DENIED + 0x21 without leaving stale ShareAccess.Writers;
    // MAXIMUM_ALLOWED | FILE_READ_DATA returning FILE_GENERIC_READ succeeds
    // without double-counting ShareAccess.Readers.
    {
      constexpr wchar_t kPath[] = L"\\ga_mixed.bin";
      RawCreateSdOutcome anchor;
      RawCreateSdOutcome missing_write;
      RawCreateSdOutcome no_write_share;
      RawCreateSdOutcome mixed_ok;
      RawCreateSdOutcome excl_after;
      ReleaseSessionOnAbort abort_guard{&stop_guard};
      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, kPath, FILE_READ_ATTRIBUTES,
                                     kShareAll, 0u, 0u, ++next_ctx),
          timeout_ms, &anchor));
      ASSERT_EQ(anchor.client_status, STATUS_SUCCESS);

      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(
              prefix, kPath, MAXIMUM_ALLOWED | FILE_WRITE_DATA, kShareAll,
              kHasGranted, kFileGenericRead, ++next_ctx),
          timeout_ms, &missing_write));
      ASSERT_NO_FATAL_FAILURE(ExpectRejectedCreateWithOrphan(
          missing_write, mount_id, STATUS_ACCESS_DENIED));

      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, kPath, FILE_READ_DATA,
                                     FILE_SHARE_READ | FILE_SHARE_DELETE, 0u,
                                     0u, ++next_ctx),
          timeout_ms, &no_write_share));
      EXPECT_EQ(no_write_share.client_status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(no_write_share.client_status);
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard,
                              &no_write_share.handle, timeout_ms);

      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(
              prefix, kPath, MAXIMUM_ALLOWED | FILE_READ_DATA, kShareAll,
              kHasGranted, kFileGenericRead, ++next_ctx),
          timeout_ms, &mixed_ok));
      ASSERT_EQ(mixed_ok.client_status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(mixed_ok.client_status);
      EXPECT_TRUE(mixed_ok.orphan_frames.empty());
      ASSERT_NO_FATAL_FAILURE(
          ExpectHandleGrantedAccess(mixed_ok.handle.get(), kFileGenericRead));
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard,
                              &mixed_ok.handle, timeout_ms);

      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, kPath, FILE_READ_DATA, 0u, 0u, 0u,
                                     ++next_ctx),
          timeout_ms, &excl_after));
      EXPECT_EQ(excl_after.client_status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(excl_after.client_status);
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard,
                              &excl_after.handle, timeout_ms);
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard,
                              &anchor.handle, timeout_ms);
      abort_guard.armed = false;
    }

    stop_guard.ReleaseNow();
    EXPECT_TRUE(stop_guard.released);
  }

  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

TEST(SecurityDispatchAndCompletionSuite,
     CreateGrantedAccessValidationFlagsAndSecurityPrivilege) {
  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  std::string error;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  ASSERT_TRUE(session.OpenDiskDevice(&error)) << error;
  ASSERT_TRUE(ArmRawSession(session.disk_handle(), timeout_ms).ok());

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.mount_point()[0]) + L":";
  const ULONG mount_id = session.info().mount_id;
  constexpr ULONG kHasGranted = DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS;

  struct RejectCase {
    const char *label;
    ACCESS_MASK desired;
    ULONG flags;
    ACCESS_MASK granted;
    ULONG reserved0;
    NTSTATUS expected;
  };
  constexpr RejectCase kRejectCases[] = {
      {"non_max_widen_all", FILE_READ_DATA, kHasGranted, FILE_ALL_ACCESS, 0u,
       STATUS_INVALID_PARAMETER},
      {"non_max_exact_read", FILE_READ_DATA, kHasGranted, FILE_READ_DATA, 0u,
       STATUS_INVALID_PARAMETER},
      {"flag_clear_nonzero_explicit", FILE_READ_DATA, 0u, FILE_READ_DATA, 0u,
       STATUS_INVALID_PARAMETER},
      {"flag_clear_nonzero_max", MAXIMUM_ALLOWED, 0u, FILE_GENERIC_READ, 0u,
       STATUS_INVALID_PARAMETER},
      {"generic_all", MAXIMUM_ALLOWED, kHasGranted, GENERIC_ALL, 0u,
       STATUS_INVALID_PARAMETER},
      {"generic_read", MAXIMUM_ALLOWED, kHasGranted, GENERIC_READ, 0u,
       STATUS_INVALID_PARAMETER},
      {"max_allowed_echo", MAXIMUM_ALLOWED, kHasGranted, MAXIMUM_ALLOWED, 0u,
       STATUS_INVALID_PARAMETER},
      {"unrequested_sacl", MAXIMUM_ALLOWED, kHasGranted,
       FILE_GENERIC_READ | ACCESS_SYSTEM_SECURITY, 0u,
       STATUS_INVALID_PARAMETER},
      {"out_of_mask_bit9", MAXIMUM_ALLOWED, kHasGranted,
       FILE_READ_DATA | 0x00000200u, 0u, STATUS_INVALID_PARAMETER},
      {"zero_granted", MAXIMUM_ALLOWED, kHasGranted, 0u, 0u,
       STATUS_ACCESS_DENIED},
      {"unknown_flag_bit3", FILE_READ_DATA, 0x8u, 0u, 0u,
       STATUS_INVALID_PARAMETER},
      {"reserved0_nonzero", FILE_READ_DATA, 0u, 0u, 1u,
       STATUS_INVALID_PARAMETER},
  };

  {
    RawSessionStopGuard stop_guard(&session, nullptr, timeout_ms);
    ULONG64 next_ctx = 0x700u;

    for (const RejectCase &tc : kRejectCases) {
      SCOPED_TRACE(tc.label);
      RawCreateSdRequest req = MakeGrantedAccessCreateReq(
          prefix, L"\\ga_reject.bin", tc.desired, kShareAll, tc.flags,
          tc.granted, ++next_ctx);
      req.reply_reserved0 = tc.reserved0;
      RawCreateSdOutcome out;
      ReleaseSessionOnAbort abort_guard{&stop_guard};
      ASSERT_TRUE(RunRawCreateWithSd(session.disk_handle(), &stop_guard, req,
                                     timeout_ms, &out));
      ASSERT_NO_FATAL_FAILURE(
          ExpectRejectedCreateWithOrphan(out, mount_id, tc.expected));
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &out.handle,
                              timeout_ms);
      abort_guard.armed = false;
    }

    // With require_on_max_allowed enabled (#1424), MAXIMUM_ALLOWED (bare or
    // mixed) omitting DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS is rejected with
    // STATUS_INVALID_PARAMETER and emits DOKAN_IRP_ORPHAN_CREATE (0x21).
    for (const ACCESS_MASK desired :
         {static_cast<ACCESS_MASK>(MAXIMUM_ALLOWED),
          static_cast<ACCESS_MASK>(MAXIMUM_ALLOWED | FILE_READ_DATA)}) {
      SCOPED_TRACE(desired);
      RawCreateSdOutcome out;
      ReleaseSessionOnAbort abort_guard{&stop_guard};
      ASSERT_TRUE(RunRawCreateWithSd(
          session.disk_handle(), &stop_guard,
          MakeGrantedAccessCreateReq(prefix, L"\\ga_missing_max.bin", desired,
                                     kShareAll, 0u, 0u, ++next_ctx),
          timeout_ms, &out));
      ASSERT_NO_FATAL_FAILURE(ExpectRejectedCreateWithOrphan(
          out, mount_id, STATUS_INVALID_PARAMETER));
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &out.handle,
                              timeout_ms);
      abort_guard.armed = false;
    }

    // Unknown Flags and non-zero Reserved0 are also rejected on failure replies
    // (rewritten to STATUS_INVALID_PARAMETER without emitting 0x21).
    for (const bool bad_reserved : {false, true}) {
      SCOPED_TRACE(bad_reserved ? "fail_reserved0" : "fail_unknown_flag");
      RawCreateSdRequest req = MakeGrantedAccessCreateReq(
          prefix, L"\\ga_fail_hdr.bin", FILE_READ_DATA, kShareAll,
          bad_reserved ? 0u : 0x8u, 0u, 0u);
      req.reply_status = STATUS_OBJECT_NAME_NOT_FOUND;
      req.reply_create_info = 0u;
      req.reply_reserved0 = bad_reserved ? 1u : 0u;
      RawCreateSdOutcome out;
      ReleaseSessionOnAbort abort_guard{&stop_guard};
      ASSERT_TRUE(RunRawCreateWithSd(session.disk_handle(), &stop_guard, req,
                                     timeout_ms, &out));
      EXPECT_EQ(out.client_status, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(out.client_status);
      EXPECT_EQ(out.client_info, 0u);
      EXPECT_FALSE(out.handle.valid());
      EXPECT_FALSE(out.frames.empty());
      EXPECT_TRUE(out.orphan_frames.empty());
      abort_guard.armed = false;
    }

    // MAXIMUM_ALLOWED | ACCESS_SYSTEM_SECURITY without SeSecurityPrivilege must
    // fail with STATUS_PRIVILEGE_NOT_HELD. On Windows, IopParseDevice /
    // SeCreateAccessState may reject the user-mode open before IRP_MJ_CREATE
    // reaches the FSD; when it does reach dokan3.sys, verify the 0x21 orphan
    // frame carries STATUS_PRIVILEGE_NOT_HELD.
    {
      auto no_sec_res =
          fstest::core::CreateTokenWithoutPrivilege(SE_SECURITY_NAME);
      ASSERT_TRUE(no_sec_res.ok())
          << fstest::core::FormatWin32Error(no_sec_res.error);
      auto no_sec = std::make_shared<fstest::core::UniqueHandle>(
          std::move(*no_sec_res.value));

      RawCreateSdRequest req = MakeGrantedAccessCreateReq(
          prefix, L"\\ga_sacl_unpriv.bin",
          MAXIMUM_ALLOWED | ACCESS_SYSTEM_SECURITY, kShareAll, kHasGranted,
          FILE_GENERIC_READ | ACCESS_SYSTEM_SECURITY, ++next_ctx);
      req.match_access = MAXIMUM_ALLOWED;
      req.impersonate_token = no_sec;
      RawCreateSdOutcome out;
      ReleaseSessionOnAbort abort_guard{&stop_guard};
      ASSERT_TRUE(RunRawCreateWithSd(session.disk_handle(), &stop_guard, req,
                                     timeout_ms, &out));
      ASSERT_TRUE(out.impersonate_ok)
          << fstest::core::FormatWin32Error(out.impersonate_err);
      ::testing::Test::RecordProperty("unpriv_sacl_reached_driver",
                                      out.frames.empty() ? "false" : "true");
      if (out.frames.empty()) {
        EXPECT_EQ(out.client_status, STATUS_PRIVILEGE_NOT_HELD)
            << fstest::core::FormatNtStatus(out.client_status);
        EXPECT_FALSE(out.handle.valid());
        EXPECT_TRUE(out.orphan_frames.empty());
      } else {
        ASSERT_NO_FATAL_FAILURE(ExpectRejectedCreateWithOrphan(
            out, mount_id, STATUS_PRIVILEGE_NOT_HELD));
      }
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &out.handle,
                              timeout_ms);
      abort_guard.armed = false;
    }

    // With SeSecurityPrivilege enabled, MAXIMUM_ALLOWED |
    // ACCESS_SYSTEM_SECURITY succeeds when GrantedAccess retains
    // ACCESS_SYSTEM_SECURITY (matching only MAXIMUM_ALLOWED because the I/O
    // manager may move ACCESS_SYSTEM_SECURITY into PreviouslyGrantedAccess).
    const auto has_sec = fstest::core::HasPrivilegeInToken(SE_SECURITY_NAME);
    ASSERT_TRUE(has_sec.ok()) << fstest::core::FormatWin32Error(has_sec.error);
    if (*has_sec.value) {
      auto with_sec_res =
          fstest::core::CreateTokenWithPrivilege(SE_SECURITY_NAME);
      ASSERT_TRUE(with_sec_res.ok())
          << fstest::core::FormatWin32Error(with_sec_res.error);
      auto with_sec = std::make_shared<fstest::core::UniqueHandle>(
          std::move(*with_sec_res.value));

      constexpr ACCESS_MASK kExpected =
          FILE_GENERIC_READ | ACCESS_SYSTEM_SECURITY;
      RawCreateSdRequest req = MakeGrantedAccessCreateReq(
          prefix, L"\\ga_sacl_priv.bin",
          MAXIMUM_ALLOWED | ACCESS_SYSTEM_SECURITY, kShareAll, kHasGranted,
          kExpected, ++next_ctx);
      req.match_access = MAXIMUM_ALLOWED;
      req.impersonate_token = with_sec;
      RawCreateSdOutcome out;
      ReleaseSessionOnAbort abort_guard{&stop_guard};
      ASSERT_TRUE(RunRawCreateWithSd(session.disk_handle(), &stop_guard, req,
                                     timeout_ms, &out));
      ASSERT_TRUE(out.impersonate_ok)
          << fstest::core::FormatWin32Error(out.impersonate_err);
      ASSERT_EQ(out.client_status, STATUS_SUCCESS)
          << fstest::core::FormatNtStatus(out.client_status);
      ASSERT_TRUE(out.handle.valid());
      EXPECT_TRUE(out.orphan_frames.empty());
      if (!out.frames.empty() &&
          out.frames[0].size() >= sizeof(EVENT_CONTEXT)) {
        EVENT_CONTEXT ev{};
        std::memcpy(&ev, out.frames[0].data(), sizeof(ev));
        const bool in_prev = (ev.Operation.Create.SecurityContext.AccessState
                                  .PreviouslyGrantedAccess &
                              ACCESS_SYSTEM_SECURITY) != 0u;
        ::testing::Test::RecordProperty("priv_sacl_in_prev",
                                        in_prev ? "true" : "false");
      }
      ASSERT_NO_FATAL_FAILURE(
          ExpectHandleGrantedAccess(out.handle.get(), kExpected));
      CloseHandleWhilePumping(session.disk_handle(), &stop_guard, &out.handle,
                              timeout_ms);
      abort_guard.armed = false;
    }

    stop_guard.ReleaseNow();
    EXPECT_TRUE(stop_guard.released);
  }

  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

bool LoadSystemVersionDllBytes(std::vector<uint8_t> *out, std::string *error) {
  std::array<wchar_t, MAX_PATH> sys_dir{};
  const UINT dir_len =
      ::GetSystemDirectoryW(sys_dir.data(), static_cast<UINT>(sys_dir.size()));
  if (dir_len == 0u || dir_len >= sys_dir.size()) {
    *error = "GetSystemDirectoryW failed: " +
             fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  const std::wstring dll_path =
      std::wstring(sys_dir.data(), dir_len) + L"\\version.dll";
  fstest::core::UniqueHandle file(::CreateFileW(
      dll_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (!file.valid()) {
    *error = "CreateFileW(version.dll) failed: " +
             fstest::core::FormatWin32Error(::GetLastError());
    return false;
  }
  LARGE_INTEGER size{};
  constexpr LONGLONG kMaxDllBytes = 4LL * 1024LL * 1024LL;
  if (::GetFileSizeEx(file.get(), &size) == FALSE || size.QuadPart <= 0 ||
      size.QuadPart > kMaxDllBytes) {
    *error = "Unexpected version.dll size";
    return false;
  }
  out->resize(static_cast<size_t>(size.QuadPart));
  size_t off = 0;
  while (off < out->size()) {
    DWORD got = 0;
    const DWORD chunk = static_cast<DWORD>(out->size() - off);
    if (::ReadFile(file.get(), out->data() + off, chunk, &got, nullptr) ==
            FALSE ||
        got == 0u) {
      *error = "ReadFile(version.dll) failed: " +
               fstest::core::FormatWin32Error(::GetLastError());
      return false;
    }
    off += got;
  }
  return true;
}

struct SectionCreatePlan {
  bool armed = false;
  bool defer = false;
  std::wstring suffix;
  ACCESS_MASK match_access = 0;
  ULONG reply_flags = 0;
  ACCESS_MASK reply_granted = 0;
  ULONG64 context_id = 0;
};

struct RawSectionPumpState {
  static constexpr ULONG64 kRootCtx = 1u;
  static constexpr ULONG64 kImageCtx = 2u;
  static constexpr ULONG64 kRwCtx = 3u;
  static constexpr LONGLONG kRwFileSize = 8192;

  fstest::core::UniqueHandle disk;
  fstest::core::UniqueHandle reply_disk;
  fstest::core::UniqueHandle deferred_event;
  fstest::core::UniqueHandle reply_done_event;
  std::vector<uint8_t> image_bytes;
  DWORD self_pid = 0;
  DWORD timeout_ms = 15000;
  std::atomic<bool> stop{false};
  std::atomic<NTSTATUS> last_status{STATUS_SUCCESS};
  std::mutex mu;
  SectionCreatePlan plan{};
  bool deferred_captured = false;
  ULONG64 deferred_serial = 0;
  ULONG64 deferred_ctx = 0;
  ULONG64 last_matched_serial = 0;
  std::vector<EVENT_CONTEXT> orphans;
};

std::vector<uint64_t> MakeAlignedSectionReply(ULONG64 serial, NTSTATUS status,
                                              ULONG64 context,
                                              const void *payload,
                                              ULONG payload_len,
                                              ULONG *byte_size_out) {
  constexpr size_t kBufOff = offsetof(EVENT_INFORMATION, Buffer);
  const size_t total = (std::max)(sizeof(EVENT_INFORMATION),
                                  kBufOff + static_cast<size_t>(payload_len));
  const size_t words = (total + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
  std::vector<uint64_t> buf(words, 0u);
  auto *hdr = reinterpret_cast<EVENT_INFORMATION *>(buf.data());
  hdr->Length = static_cast<ULONG>(total);
  hdr->Flags = DOKAN_EVENT_INFO_NO_PULL;
  hdr->SerialNumber = serial;
  hdr->Status = status;
  hdr->Context = context;
  hdr->BufferLength = payload_len;
  if (payload != nullptr && payload_len > 0u) {
    std::memcpy(reinterpret_cast<uint8_t *>(buf.data()) + kBufOff, payload,
                payload_len);
  }
  *byte_size_out = static_cast<ULONG>(total);
  return buf;
}

bool TryMatchSectionCreatePlan(RawSectionPumpState *st, const EVENT_CONTEXT *ev,
                               ULONG ev_len, SectionCreatePlan *matched_out,
                               bool *deferred_out) {
  *deferred_out = false;
  constexpr ULONG kFilterProbeOpts = fstest::nt::kFileCompleteIfOplocked |
                                     fstest::nt::kFileOpenForBackupIntent;
  const ULONG opts = ev->Operation.Create.CreateOptions;
  if (ev->ProcessId != st->self_pid || (opts & kFilterProbeOpts) != 0u) {
    return false;
  }
  const ACCESS_MASK desired =
      ev->Operation.Create.SecurityContext.DesiredAccess;
  std::lock_guard<std::mutex> lock(st->mu);
  if (!st->plan.armed ||
      !CreateEventMatchesSuffix(ev, ev_len, st->plan.suffix) ||
      (desired & st->plan.match_access) != st->plan.match_access) {
    return false;
  }
  *matched_out = st->plan;
  st->plan = SectionCreatePlan{};
  st->last_matched_serial = ev->SerialNumber;
  if (matched_out->defer) {
    st->deferred_captured = true;
    st->deferred_serial = ev->SerialNumber;
    st->deferred_ctx = matched_out->context_id;
    ::SetEvent(st->deferred_event.get());
    *deferred_out = true;
  }
  return true;
}

bool HandleSectionCreateEvent(RawSectionPumpState *st, const EVENT_CONTEXT *ev,
                              ULONG ev_len) {
  const bool is_root = ev->Operation.Create.FileNameLength == 0u ||
                       (ev->Operation.Create.FileNameLength == sizeof(WCHAR) &&
                        CreateEventMatchesSuffix(ev, ev_len, L"\\"));
  const bool is_img = CreateEventMatchesSuffix(ev, ev_len, L"\\image.dll");
  const bool is_rw = CreateEventMatchesSuffix(ev, ev_len, L"\\rw_map.bin");
  if (!is_root && !is_img && !is_rw) {
    const EVENT_INFORMATION reply =
        MakeSimpleReply(ev->SerialNumber, STATUS_OBJECT_NAME_NOT_FOUND);
    return SendCreateReplyNoPull(st->disk.get(), reply, st->timeout_ms).ok();
  }
  // Reject external-PID opens on tracked files so background scanners cannot
  // block the single-threaded pump on cleanup while CreateFileMappingW holds
  // Fcb->MainResource RW, or perturb ShareAccess.OpenCount == 0 / share == 0.
  if ((is_img || is_rw) && ev->ProcessId != st->self_pid) {
    const EVENT_INFORMATION reply =
        MakeSimpleReply(ev->SerialNumber, STATUS_ACCESS_DENIED);
    return SendCreateReplyNoPull(st->disk.get(), reply, st->timeout_ms).ok();
  }

  SectionCreatePlan matched{};
  bool deferred = false;
  const bool has_match =
      TryMatchSectionCreatePlan(st, ev, ev_len, &matched, &deferred);
  if (deferred) {
    return true;
  }

  ULONG64 ctx = RawSectionPumpState::kRootCtx;
  if (is_img) {
    ctx = RawSectionPumpState::kImageCtx;
  } else if (is_rw) {
    ctx = RawSectionPumpState::kRwCtx;
  }
  if (has_match && matched.context_id != 0u) {
    ctx = matched.context_id;
  }

  EVENT_INFORMATION reply =
      MakeSimpleReply(ev->SerialNumber, STATUS_SUCCESS, ctx, kFileOpened);
  if (is_root) {
    reply.Operation.Create.Flags = DOKAN_CREATE_REPLY_DIRECTORY;
  } else if (has_match) {
    reply.Operation.Create.Flags = matched.reply_flags;
    reply.Operation.Create.GrantedAccess = matched.reply_granted;
  }
  EVENT_CONTEXT orphan{};
  const FsctlOutcome res =
      SendCreateReplyNoPull(st->disk.get(), reply, st->timeout_ms, &orphan);
  const bool ok = res.succeeded_strict() &&
                  (res.information == 0u ||
                   res.information == DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  if (ok && has_match && res.information == DOKAN_EVENT_CONTEXT_V3_0_SIZE) {
    std::lock_guard<std::mutex> lock(st->mu);
    st->orphans.push_back(orphan);
  }
  if (has_match) {
    ::SetEvent(st->reply_done_event.get());
  }
  return ok;
}

bool SendSectionPayloadReply(const RawSectionPumpState *st, ULONG64 serial,
                             NTSTATUS status, const void *payload,
                             ULONG payload_len) {
  ULONG byte_size = 0;
  const auto buf = MakeAlignedSectionReply(serial, status, 0u, payload,
                                           payload_len, &byte_size);
  return SendFsctlBounded(st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL,
                          buf.data(), byte_size, nullptr, 0u, st->timeout_ms)
      .ok();
}

bool HandleSectionQueryInfo(const RawSectionPumpState *st,
                            const EVENT_CONTEXT *ev) {
  namespace nt = fstest::nt;
  const bool is_dir = (ev->Context == RawSectionPumpState::kRootCtx);
  const ULONG attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
  const ULONG cls = ev->Operation.File.FileInformationClass;
  const ULONG cap = ev->Operation.File.BufferLength;
  if (cls == static_cast<ULONG>(nt::FileInfoClass::FileBasicInformation)) {
    nt::FileBasicInfo info{};
    info.file_attributes = attrs;
    if (cap < sizeof(info)) {
      return SendSectionPayloadReply(st, ev->SerialNumber,
                                     STATUS_INFO_LENGTH_MISMATCH, nullptr, 0u);
    }
    return SendSectionPayloadReply(st, ev->SerialNumber, STATUS_SUCCESS, &info,
                                   static_cast<ULONG>(sizeof(info)));
  }
  if (cls == static_cast<ULONG>(nt::FileInfoClass::FileStandardInformation)) {
    nt::FileStandardInfo info{};
    info.number_of_links = 1;
    info.directory = static_cast<BOOLEAN>(is_dir);
    if (!is_dir) {
      const LONGLONG sz = (ev->Context == RawSectionPumpState::kRwCtx)
                              ? RawSectionPumpState::kRwFileSize
                              : static_cast<LONGLONG>(st->image_bytes.size());
      info.end_of_file.QuadPart = sz;
      info.allocation_size.QuadPart = (sz + 4095LL) & ~4095LL;
    }
    if (cap < sizeof(info)) {
      return SendSectionPayloadReply(st, ev->SerialNumber,
                                     STATUS_INFO_LENGTH_MISMATCH, nullptr, 0u);
    }
    return SendSectionPayloadReply(st, ev->SerialNumber, STATUS_SUCCESS, &info,
                                   static_cast<ULONG>(sizeof(info)));
  }
  if (cls ==
      static_cast<ULONG>(nt::FileInfoClass::FileAttributeTagInformation)) {
    nt::FileAttributeTagInfo info{};
    info.file_attributes = attrs;
    if (cap < sizeof(info)) {
      return SendSectionPayloadReply(st, ev->SerialNumber,
                                     STATUS_INFO_LENGTH_MISMATCH, nullptr, 0u);
    }
    return SendSectionPayloadReply(st, ev->SerialNumber, STATUS_SUCCESS, &info,
                                   static_cast<ULONG>(sizeof(info)));
  }
  return SendSectionPayloadReply(st, ev->SerialNumber, STATUS_NOT_IMPLEMENTED,
                                 nullptr, 0u);
}

bool HandleSectionQueryVolume(const RawSectionPumpState *st,
                              const EVENT_CONTEXT *ev) {
  namespace nt = fstest::nt;
  if (ev->Operation.Volume.FsInformationClass !=
      static_cast<ULONG>(nt::FsInfoClass::FileFsAttributeInformation)) {
    return SendSectionPayloadReply(st, ev->SerialNumber, STATUS_NOT_IMPLEMENTED,
                                   nullptr, 0u);
  }
  constexpr wchar_t kFsName[] = L"NTFS";
  constexpr ULONG kNameBytes =
      static_cast<ULONG>((std::size(kFsName) - 1u) * sizeof(wchar_t));
  constexpr size_t kNameOff =
      offsetof(nt::FileFsAttributeInfo, file_system_name);
  constexpr ULONG kReq = static_cast<ULONG>(kNameOff + kNameBytes);
  if (ev->Operation.Volume.BufferLength < kReq) {
    return SendSectionPayloadReply(st, ev->SerialNumber,
                                   STATUS_BUFFER_TOO_SMALL, nullptr, 0u);
  }
  std::array<uint8_t, kNameOff + kNameBytes> raw{};
  nt::FileFsAttributeInfo hdr{};
  hdr.file_system_attributes =
      FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES;
  hdr.maximum_component_name_length = 255;
  hdr.file_system_name_length = kNameBytes;
  std::memcpy(raw.data(), &hdr, kNameOff);
  std::memcpy(raw.data() + kNameOff, kFsName, kNameBytes);
  return SendSectionPayloadReply(st, ev->SerialNumber, STATUS_SUCCESS,
                                 raw.data(), kReq);
}

bool HandleSectionRead(const RawSectionPumpState *st, const EVENT_CONTEXT *ev) {
  const bool is_rw = (ev->Context == RawSectionPumpState::kRwCtx);
  const LONGLONG file_size =
      is_rw ? RawSectionPumpState::kRwFileSize
            : static_cast<LONGLONG>(st->image_bytes.size());
  const LONGLONG off = ev->Operation.Read.ByteOffset.QuadPart;
  if (off < 0 || off >= file_size) {
    return SendSectionPayloadReply(st, ev->SerialNumber, STATUS_END_OF_FILE,
                                   nullptr, 0u);
  }
  const LONGLONG avail = file_size - off;
  ULONG to_read = ev->Operation.Read.BufferLength;
  if (static_cast<LONGLONG>(to_read) > avail) {
    to_read = static_cast<ULONG>(avail);
  }
  if (is_rw) {
    // MakeAlignedSectionReply zero-initializes the payload when payload==null.
    return SendSectionPayloadReply(st, ev->SerialNumber, STATUS_SUCCESS,
                                   nullptr, to_read);
  }
  return SendSectionPayloadReply(
      st, ev->SerialNumber, STATUS_SUCCESS,
      st->image_bytes.data() + static_cast<size_t>(off), to_read);
}

bool DispatchSectionEvent(RawSectionPumpState *st, const EVENT_CONTEXT *ev,
                          ULONG ev_len) {
  constexpr UCHAR kIrpMjRead = 0x03;
  constexpr UCHAR kIrpMjWrite = 0x04;
  constexpr UCHAR kIrpMjQueryInfo = 0x05;
  constexpr UCHAR kIrpMjQueryVol = 0x0A;
  if (ev->MajorFunction == kIrpMjCreate) {
    return HandleSectionCreateEvent(st, ev, ev_len);
  }
  if (ev->MajorFunction == kIrpMjCleanup) {
    return SendSectionPayloadReply(st, ev->SerialNumber, STATUS_SUCCESS,
                                   nullptr, 0u);
  }
  if (ev->MajorFunction == kIrpMjQueryInfo) {
    return HandleSectionQueryInfo(st, ev);
  }
  if (ev->MajorFunction == kIrpMjQueryVol) {
    return HandleSectionQueryVolume(st, ev);
  }
  if (ev->MajorFunction == kIrpMjRead) {
    return HandleSectionRead(st, ev);
  }
  if (ev->MajorFunction == kIrpMjWrite) {
    EVENT_INFORMATION reply = MakeSimpleReply(ev->SerialNumber, STATUS_SUCCESS);
    reply.Flags = DOKAN_EVENT_INFO_NO_PULL;
    reply.Operation.Write.BytesWritten = ev->Operation.Write.BufferLength;
    return SendFsctlBounded(st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &reply,
                            sizeof(reply), nullptr, 0u, st->timeout_ms)
        .ok();
  }
  return SendSectionPayloadReply(st, ev->SerialNumber, STATUS_NOT_IMPLEMENTED,
                                 nullptr, 0u);
}

bool ProcessSectionBatch(RawSectionPumpState *st, const uint8_t *raw,
                         ULONG_PTR bytes, std::vector<uint64_t> *aligned) {
  size_t off = 0;
  while (off < bytes && bytes - off >= sizeof(EVENT_CONTEXT)) {
    ULONG ev_len = 0;
    std::memcpy(&ev_len, raw + off + offsetof(EVENT_CONTEXT, Length),
                sizeof(ev_len));
    if (ev_len < sizeof(EVENT_CONTEXT) || ev_len > bytes - off) {
      break;
    }
    aligned->resize((static_cast<size_t>(ev_len) + sizeof(uint64_t) - 1u) /
                    sizeof(uint64_t));
    std::memcpy(aligned->data(), raw + off, ev_len);
    off += ev_len;
    const auto *ev = reinterpret_cast<const EVENT_CONTEXT *>(aligned->data());
    if (ev->SerialNumber == 0u || ev->MajorFunction == kIrpMjClose ||
        ev->MajorFunction == DOKAN_IRP_ORPHAN_CREATE) {
      continue;
    }
    if (!DispatchSectionEvent(st, ev, ev_len)) {
      return false;
    }
  }
  return true;
}

void RunRawSectionPump(const std::shared_ptr<RawSectionPumpState> &st) {
  constexpr size_t kOutWords = (EVENT_CONTEXT_MAX_SIZE * 2u) / sizeof(uint64_t);
  std::vector<uint64_t> out_words(kOutWords, 0u);
  std::vector<uint64_t> aligned;
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  while (!st->stop.load(std::memory_order_acquire)) {
    const FsctlOutcome res = SendFsctlBounded(
        st->disk.get(), FSCTL_EVENT_PROCESS_N_PULL, &probe, sizeof(probe),
        out_words.data(),
        static_cast<ULONG>(out_words.size() * sizeof(uint64_t)),
        st->timeout_ms);
    if (!res.ok()) {
      if (!st->stop.load(std::memory_order_acquire)) {
        st->last_status.store(res.status, std::memory_order_release);
      }
      return;
    }
    if (res.information == 0u) {
      ::Sleep(2);
      continue;
    }
    const auto *raw = reinterpret_cast<const uint8_t *>(out_words.data());
    if (!ProcessSectionBatch(st.get(), raw, res.information, &aligned)) {
      if (!st->stop.load(std::memory_order_acquire)) {
        st->last_status.store(STATUS_UNSUCCESSFUL, std::memory_order_release);
      }
      return;
    }
  }
}

bool CompleteDeferredSectionCreate(RawSectionPumpState *st, NTSTATUS status,
                                   ULONG reply_flags, ACCESS_MASK granted,
                                   ULONG64 *serial_out,
                                   EVENT_CONTEXT *orphan_out,
                                   bool *got_orphan) {
  ULONG64 serial = 0;
  ULONG64 ctx = 0;
  {
    std::lock_guard<std::mutex> lock(st->mu);
    if (!st->deferred_captured) {
      st->plan = SectionCreatePlan{};
      return false;
    }
    serial = st->deferred_serial;
    ctx = st->deferred_ctx;
    st->deferred_captured = false;
    st->deferred_serial = 0;
    st->deferred_ctx = 0;
  }
  const ULONG64 reply_ctx = fstest::nt::NtSuccess(status) ? ctx : 0u;
  EVENT_INFORMATION reply =
      MakeSimpleReply(serial, status, reply_ctx, kFileOpened);
  reply.Operation.Create.Flags = reply_flags;
  reply.Operation.Create.GrantedAccess = granted;
  EVENT_CONTEXT local_orphan{};
  const FsctlOutcome res = SendCreateReplyNoPull(st->reply_disk.get(), reply,
                                                 st->timeout_ms, &local_orphan);
  if (serial_out != nullptr) {
    *serial_out = serial;
  }
  if (got_orphan != nullptr) {
    *got_orphan = (res.information == DOKAN_EVENT_CONTEXT_V3_0_SIZE);
  }
  if (orphan_out != nullptr) {
    *orphan_out = local_orphan;
  }
  return res.succeeded_strict();
}

struct DeferredSectionCreateGuard {
  RawSectionPumpState *st = nullptr;
  ~DeferredSectionCreateGuard() {
    if (st != nullptr) {
      static_cast<void>(CompleteDeferredSectionCreate(
          st, STATUS_CANCELLED, 0u, 0u, nullptr, nullptr, nullptr));
    }
  }
};

void RunImageSectionMaxAllowedCase(
    RawSectionPumpState *st, const std::wstring &img_nt, ULONG mount_id,
    ULONG reply_flags, ACCESS_MASK granted, ULONG64 ctx_id,
    NTSTATUS expected_status,
    ULONG create_options = fstest::nt::kFileNonDirectoryFile) {
  {
    std::lock_guard<std::mutex> lock(st->mu);
    st->orphans.clear();
    st->last_matched_serial = 0;
    ::ResetEvent(st->reply_done_event.get());
    st->plan = SectionCreatePlan{/*armed=*/true,
                                 /*defer=*/false, L"\\image.dll",
                                 MAXIMUM_ALLOWED, reply_flags,
                                 granted,         ctx_id};
  }
  auto res = fstest::core::NtCreateFilePath(
      img_nt, MAXIMUM_ALLOWED, FILE_ATTRIBUTE_NORMAL, kShareAll,
      fstest::nt::kFileOpen, create_options);
  EXPECT_EQ(res.status, expected_status)
      << fstest::core::FormatNtStatus(res.status);
  // Wait for the pump thread to finish recording any inline 0x21 frame after
  // FSCTL_EVENT_PROCESS_N_PULL returns (the IRP itself completes before that).
  ASSERT_EQ(::WaitForSingleObject(st->reply_done_event.get(), st->timeout_ms),
            WAIT_OBJECT_0);
  std::lock_guard<std::mutex> lock(st->mu);
  EXPECT_FALSE(st->plan.armed);
  if (expected_status == STATUS_SUCCESS) {
    EXPECT_TRUE(res.ok());
    EXPECT_TRUE(st->orphans.empty());
    return;
  }
  EXPECT_FALSE(res.ok());
  ASSERT_EQ(st->orphans.size(), 1u);
  ExpectOrphanCreateFrame(st->orphans[0], mount_id, st->last_matched_serial,
                          ctx_id, expected_status);
}

TEST(SecurityDispatchAndCompletionSuite,
     CreateGrantedAccessRejectsActiveImageAndWritableUserSections) {
  namespace nt = fstest::nt;
  std::vector<uint8_t> pe_bytes;
  std::string error;
  ASSERT_TRUE(LoadSystemVersionDllBytes(&pe_bytes, &error)) << error;

  const DWORD timeout_ms = GetTestConfig().timeout_ms;
  MountSlot slot;
  ASSERT_TRUE(MountSlot::ReserveDriveLetter(&slot, &error)) << error;
  SlotAbandonGuard slot_guard(&slot);

  RawDriverSession session;
  ASSERT_TRUE(session.Start(slot.mount_point(), /*event_flags=*/0,
                            /*gc_interval_ms=*/2000, timeout_ms, &error))
      << error;
  const std::wstring disk_nt = KernelDeviceToNtPath(session.info().device_name);
  auto disk =
      OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(disk.ok()) << fstest::core::FormatNtStatus(disk.status);
  auto reply_disk =
      OpenNtObject(disk_nt, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, /*create_options=*/0);
  ASSERT_TRUE(reply_disk.ok())
      << fstest::core::FormatNtStatus(reply_disk.status);
  ASSERT_TRUE(ArmRawSession(disk.value->get(), timeout_ms).ok());

  auto st = std::make_shared<RawSectionPumpState>();
  st->disk = std::move(*disk.value);
  st->reply_disk = std::move(*reply_disk.value);
  st->deferred_event.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  st->reply_done_event.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  ASSERT_TRUE(st->deferred_event.valid() && st->reply_done_event.valid());
  st->image_bytes = std::move(pe_bytes);
  st->self_pid = ::GetCurrentProcessId();
  st->timeout_ms = timeout_ms;

  ScopedWorker pump(timeout_ms);
  RawSessionStopGuard stop_guard(
      &session, std::shared_ptr<std::atomic<bool>>(st, &st->stop), timeout_ms);
  ASSERT_TRUE(pump.Start([st] { RunRawSectionPump(st); }))
      << fstest::core::FormatWin32Error(pump.last_error());

  const std::wstring prefix =
      L"\\??\\" + std::wstring(1, slot.mount_point()[0]) + L":";
  const std::wstring img_nt = prefix + L"\\image.dll";
  const std::wstring rw_nt = prefix + L"\\rw_map.bin";
  const ULONG mount_id = session.info().mount_id;
  constexpr ULONG kHasGranted = DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS;
  constexpr ULONG kSyncFile =
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert;

  // (1) Active SEC_IMAGE mapping rejects MAXIMUM_ALLOWED replies granting
  // FILE_WRITE_DATA or FILE_APPEND_DATA with STATUS_SHARING_VIOLATION, and
  // rejects a mismatched DOKAN_CREATE_REPLY_DIRECTORY flag earlier with
  // STATUS_INVALID_PARAMETER (before access/share reconciliation), emitting
  // 0x21 without leaking ShareAccess.Writers or DOKAN_FILE_DIRECTORY.
  {
    auto h_img = fstest::core::NtCreateFilePath(
        img_nt,
        FILE_READ_DATA | FILE_EXECUTE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, kShareAll, nt::kFileOpen, kSyncFile);
    ASSERT_TRUE(h_img.ok()) << fstest::core::FormatNtStatus(h_img.status);

    fstest::core::UniqueHandle sec(::CreateFileMappingW(
        h_img.value->get(), nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr));
    ASSERT_TRUE(sec.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    fstest::core::UniqueViewOfFile view(
        ::MapViewOfFile(sec.get(), FILE_MAP_READ, 0, 0, 0));
    ASSERT_TRUE(view.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    EXPECT_EQ(static_cast<const uint8_t *>(view.get())[0],
              static_cast<uint8_t>('M'));

    {
      SCOPED_TRACE("sec_image_write_data");
      ASSERT_NO_FATAL_FAILURE(RunImageSectionMaxAllowedCase(
          st.get(), img_nt, mount_id, kHasGranted, FILE_WRITE_DATA, 0x901u,
          STATUS_SHARING_VIOLATION));
    }
    {
      SCOPED_TRACE("sec_image_append_data");
      ASSERT_NO_FATAL_FAILURE(RunImageSectionMaxAllowedCase(
          st.get(), img_nt, mount_id, kHasGranted, FILE_APPEND_DATA, 0x902u,
          STATUS_SHARING_VIOLATION));
    }
    {
      SCOPED_TRACE("sec_image_mismatched_directory");
      ASSERT_NO_FATAL_FAILURE(RunImageSectionMaxAllowedCase(
          st.get(), img_nt, mount_id,
          kHasGranted | DOKAN_CREATE_REPLY_DIRECTORY, FILE_WRITE_DATA, 0x903u,
          STATUS_INVALID_PARAMETER));
    }

    if (fstest::core::Ntdll().NtQueryDirectoryFile != nullptr) {
      nt::IoStatusBlock iosb{};
      std::vector<uint64_t> buf(32u, 0u);
      const NTSTATUS qst = fstest::core::Ntdll().NtQueryDirectoryFile(
          h_img.value->get(), nullptr, nullptr, nullptr, &iosb, buf.data(),
          static_cast<ULONG>(buf.size() * sizeof(uint64_t)),
          nt::FileInfoClass::FileBothDirectoryInformation, TRUE, nullptr, TRUE);
      EXPECT_EQ(qst, STATUS_INVALID_PARAMETER)
          << fstest::core::FormatNtStatus(qst);
    }

    {
      SCOPED_TRACE("sec_image_read_ok");
      ASSERT_NO_FATAL_FAILURE(RunImageSectionMaxAllowedCase(
          st.get(), img_nt, mount_id, kHasGranted, FILE_GENERIC_READ, 0x904u,
          STATUS_SUCCESS));
    }

    // No stale ShareAccess.Writers while h_img and SEC_IMAGE are active.
    auto peer_no_write = fstest::core::NtCreateFilePath(
        img_nt, FILE_READ_DATA, FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_DELETE, nt::kFileOpen,
        nt::kFileNonDirectoryFile);
    EXPECT_TRUE(peer_no_write.ok())
        << fstest::core::FormatNtStatus(peer_no_write.status);
    peer_no_write.value.reset();

    // Close h_img before opening img_anchor so UncleanCount == 0 while the
    // active SEC_IMAGE view keeps ImageSectionObject != NULL (and Fcb alive),
    // then verify a directory reply with neutral options and read-only granted
    // access is rejected solely by the ImageSectionObject check.
    h_img.value.reset();
    {
      SCOPED_TRACE("sec_image_closed_handle_mismatched_directory");
      ASSERT_NO_FATAL_FAILURE(RunImageSectionMaxAllowedCase(
          st.get(), img_nt, mount_id,
          kHasGranted | DOKAN_CREATE_REPLY_DIRECTORY, FILE_GENERIC_READ, 0x907u,
          STATUS_INVALID_PARAMETER, /*create_options=*/0u));
    }

    // Anchor the FCB with a metadata-only handle (leaving
    // ShareAccess.OpenCount == 0 while keeping Fcb->OpenCount >= 1) so
    // post-rejection and post-unmap opens always run DokanCheckShareAccess.
    auto img_anchor = fstest::core::NtCreateFilePath(
        img_nt, FILE_READ_ATTRIBUTES, FILE_ATTRIBUTE_NORMAL, kShareAll,
        nt::kFileOpen, nt::kFileNonDirectoryFile);
    ASSERT_TRUE(img_anchor.ok())
        << fstest::core::FormatNtStatus(img_anchor.status);

    // Even with h_img closed (ShareAccess.OpenCount == 0), the active
    // SEC_IMAGE view alone still blocks FILE_WRITE_DATA.
    {
      SCOPED_TRACE("sec_image_no_open_handle");
      ASSERT_NO_FATAL_FAILURE(RunImageSectionMaxAllowedCase(
          st.get(), img_nt, mount_id, kHasGranted, FILE_WRITE_DATA, 0x905u,
          STATUS_SHARING_VIOLATION));
    }

    // Probe for stale ShareAccess.Writers before unmapping so closing
    // after_no_write does not flush the standby ImageSectionObject ahead of
    // sec_image_unmapped_write_ok (which exercises MmFlushImageSection ==
    // TRUE).
    auto after_no_write = fstest::core::NtCreateFilePath(
        img_nt, FILE_READ_DATA, FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_DELETE, nt::kFileOpen,
        nt::kFileNonDirectoryFile);
    EXPECT_TRUE(after_no_write.ok())
        << fstest::core::FormatNtStatus(after_no_write.status);
    after_no_write.value.reset();

    view.reset();
    sec.reset();

    {
      SCOPED_TRACE("sec_image_unmapped_write_ok");
      ASSERT_NO_FATAL_FAILURE(RunImageSectionMaxAllowedCase(
          st.get(), img_nt, mount_id, kHasGranted, FILE_WRITE_DATA, 0x906u,
          STATUS_SUCCESS));
    }
    img_anchor.value.reset();
  }

  // (2) Completion-time writable-user-section guard: hold a MAXIMUM_ALLOWED
  // open without FILE_SHARE_WRITE pending while a peer creates a PAGE_READWRITE
  // mapping and closes its handle, then complete with FILE_GENERIC_READ.
  {
    auto create_status =
        std::make_shared<std::atomic<NTSTATUS>>(STATUS_PENDING);
    ScopedWorker create_worker(timeout_ms);
    DeferredSectionCreateGuard defer_guard{st.get()};
    {
      std::lock_guard<std::mutex> lock(st->mu);
      ::ResetEvent(st->deferred_event.get());
      st->plan = SectionCreatePlan{
          /*armed=*/true,
          /*defer=*/true, L"\\rw_map.bin", MAXIMUM_ALLOWED, 0u, 0u,
          0x910u};
    }
    ASSERT_TRUE(create_worker.Start([rw_nt, create_status] {
      auto res = fstest::core::NtCreateFilePath(
          rw_nt, MAXIMUM_ALLOWED, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
          nt::kFileOpen, nt::kFileNonDirectoryFile);
      create_status->store(res.status, std::memory_order_release);
    })) << fstest::core::FormatWin32Error(create_worker.last_error());
    ASSERT_EQ(::WaitForSingleObject(st->deferred_event.get(), timeout_ms),
              WAIT_OBJECT_0);

    auto h_rw = fstest::core::NtCreateFilePath(
        rw_nt,
        FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, kShareAll, nt::kFileOpen, kSyncFile);
    ASSERT_TRUE(h_rw.ok()) << fstest::core::FormatNtStatus(h_rw.status);
    fstest::core::UniqueHandle rw_sec(::CreateFileMappingW(
        h_rw.value->get(), nullptr, PAGE_READWRITE, 0, 4096, nullptr));
    ASSERT_TRUE(rw_sec.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    fstest::core::UniqueViewOfFile rw_view(
        ::MapViewOfFile(rw_sec.get(), FILE_MAP_WRITE, 0, 0, 4096));
    ASSERT_TRUE(rw_view.valid())
        << fstest::core::FormatWin32Error(::GetLastError());
    h_rw.value.reset();

    ULONG64 serial = 0;
    EVENT_CONTEXT orphan{};
    bool got_orphan = false;
    ASSERT_TRUE(CompleteDeferredSectionCreate(st.get(), STATUS_SUCCESS,
                                              kHasGranted, FILE_GENERIC_READ,
                                              &serial, &orphan, &got_orphan));
    ASSERT_TRUE(create_worker.Join(timeout_ms))
        << fstest::core::FormatWin32Error(create_worker.last_error());
    EXPECT_EQ(create_status->load(std::memory_order_acquire),
              STATUS_SHARING_VIOLATION)
        << fstest::core::FormatNtStatus(
               create_status->load(std::memory_order_acquire));
    ASSERT_TRUE(got_orphan);
    ExpectOrphanCreateFrame(orphan, mount_id, serial, 0x910u,
                            STATUS_SHARING_VIOLATION);

    // Keep a metadata-only anchor open across unmap so Fcb->OpenCount stays
    // >= 1 and excl exercises DokanCheckShareAccess instead of
    // IoSetShareAccess.
    auto rw_anchor = fstest::core::NtCreateFilePath(
        rw_nt, FILE_READ_ATTRIBUTES, FILE_ATTRIBUTE_NORMAL, kShareAll,
        nt::kFileOpen, nt::kFileNonDirectoryFile);
    ASSERT_TRUE(rw_anchor.ok())
        << fstest::core::FormatNtStatus(rw_anchor.status);
    rw_view.reset();
    rw_sec.reset();
    auto excl = fstest::core::NtCreateFilePath(
        rw_nt, FILE_READ_DATA, FILE_ATTRIBUTE_NORMAL, 0u, nt::kFileOpen,
        nt::kFileNonDirectoryFile);
    EXPECT_TRUE(excl.ok()) << fstest::core::FormatNtStatus(excl.status);
    excl.value.reset();
    rw_anchor.value.reset();
  }

  stop_guard.ReleaseNow();
  ASSERT_TRUE(pump.Join(timeout_ms))
      << fstest::core::FormatWin32Error(pump.last_error());
  EXPECT_EQ(st->last_status.load(std::memory_order_acquire), STATUS_SUCCESS)
      << fstest::core::FormatNtStatus(
             st->last_status.load(std::memory_order_acquire));
  EXPECT_TRUE(stop_guard.released);
  ASSERT_TRUE(WaitUntilMountAbsent(slot.mount_point(), timeout_ms));
  slot_guard.Disarm();
}

}  // namespace
}  // namespace dokan_driver_test
