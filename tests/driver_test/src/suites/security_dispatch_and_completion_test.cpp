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
#include "harness/gate.h"
#include "harness/mount_allocator.h"
#include "harness/raw_ioctl.h"
#include "harness/test_config.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/status.h"
#include "sys/public.h"

#include <sddl.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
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
  ULONG serial = 0;
  ULONG64 context = 0;
  SECURITY_INFORMATION security_info = 0;
  ULONG buffer_length = 0;
  ULONG buffer_offset = 0;
  std::vector<uint8_t> payload;
};

EVENT_INFORMATION MakeSimpleReply(ULONG serial, NTSTATUS status,
                                  ULONG64 context = 1, ULONG create_info = 0) {
  EVENT_INFORMATION reply{};
  reply.StructSize = sizeof(reply);
  reply.SerialNumber = serial;
  reply.Status = status;
  reply.Context = context;
  reply.Operation.Create.Information = create_info;
  return reply;
}

EVENT_INFORMATION MakeNonBlockingProbe() {
  EVENT_INFORMATION probe{};
  probe.StructSize = sizeof(probe);
  probe.SerialNumber = 0;
  probe.Flags = DOKAN_EVENT_INFO_NONBLOCKING;
  return probe;
}

FsctlOutcome ArmRawSession(HANDLE disk, DWORD timeout_ms) {
  const EVENT_INFORMATION probe = MakeNonBlockingProbe();
  return SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &probe,
                          sizeof(probe), nullptr, 0, timeout_ms);
}

std::vector<uint8_t> BuildReplyWithPayload(ULONG serial, NTSTATUS status,
                                           ULONG64 context,
                                           const uint8_t *payload,
                                           ULONG payload_len,
                                           ULONG reported_buffer_len) {
  const size_t total =
      (std::max)(sizeof(EVENT_INFORMATION),
                 offsetof(EVENT_INFORMATION, Buffer) + payload_len);
  std::vector<uint8_t> buf(total, 0u);
  auto *reply = reinterpret_cast<PEVENT_INFORMATION>(buf.data());
  reply->StructSize = static_cast<ULONG>(total);
  reply->SerialNumber = serial;
  reply->Status = status;
  reply->Context = context;
  reply->BufferLength = reported_buffer_len;
  if (payload != nullptr && payload_len > 0) {
    std::memcpy(buf.data() + offsetof(EVENT_INFORMATION, Buffer), payload,
                payload_len);
  }
  return buf;
}

void ReplyToIncidentalEvent(HANDLE disk, const EVENT_CONTEXT *ev,
                            DWORD timeout_ms) {
  if (ev->MajorFunction == kIrpMjClose) {
    return;
  }
  NTSTATUS status = STATUS_NOT_IMPLEMENTED;
  ULONG create_info = 0;
  if (ev->MajorFunction == kIrpMjCreate) {
    status = STATUS_SUCCESS;
    create_info = kFileOpened;
  } else if (ev->MajorFunction == kIrpMjCleanup) {
    status = STATUS_SUCCESS;
  }
  const EVENT_INFORMATION reply =
      MakeSimpleReply(ev->SerialNumber, status, ev->Context, create_info);
  static_cast<void>(SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &reply,
                                     sizeof(reply), nullptr, 0, timeout_ms));
}

bool CreateEventMatchesSuffix(const EVENT_CONTEXT *ev, ULONG ev_len,
                              std::wstring_view suffix) {
  if (ev->MajorFunction != kIrpMjCreate) {
    return false;
  }
  const ULONG name_len = ev->Operation.Create.FileNameLength;
  const ULONG rel_offset = ev->Operation.Create.FileNameOffset;
  const size_t create_offset = offsetof(EVENT_CONTEXT, Operation.Create);
  if ((name_len % sizeof(WCHAR)) != 0 || ev_len < create_offset ||
      rel_offset > ev_len - create_offset ||
      name_len > ev_len - create_offset - rel_offset) {
    return false;
  }
  std::wstring name(name_len / sizeof(WCHAR), L'\0');
  const auto *src =
      reinterpret_cast<const uint8_t *>(&ev->Operation.Create) + rel_offset;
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
    ASSERT_LE(static_cast<size_t>(off) + kMinSidHeaderBytes, payload.size());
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
    ASSERT_LE(static_cast<size_t>(off) + sizeof(ACL), payload.size());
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
                         fstest::core::UniqueHandle *handle_out) {
  struct OpenState {
    std::wstring path;
    ACCESS_MASK access = 0;
    NTSTATUS status = STATUS_UNSUCCESSFUL;
    fstest::core::UniqueHandle handle;
  };
  auto state = std::make_shared<OpenState>();
  state->path = std::wstring(nt_path);
  state->access = access;

  ScopedWorker worker;
  ReleaseSessionOnAbort abort_guard{stop_guard};
  if (!worker.Start([state] {
        auto r = OpenNtObject(state->path, state->access, kShareAll,
                              FILE_SYNCHRONOUS_IO_NONALERT);
        state->status = r.status;
        if (r.ok()) {
          state->handle = std::move(*r.value);
        }
      })) {
    return false;
  }
  CapturedSecurityEvent ev{};
  if (!PullMatchingEvent(
          disk, timeout_ms,
          [&](const EVENT_CONTEXT *c, ULONG len) {
            return CreateEventMatchesSuffix(c, len, suffix);
          },
          &ev)) {
    return false;
  }
  const EVENT_INFORMATION reply =
      MakeSimpleReply(ev.serial, STATUS_SUCCESS, context_id, kFileOpened);
  const FsctlOutcome send =
      SendFsctlBounded(disk, FSCTL_EVENT_PROCESS_N_PULL, &reply, sizeof(reply),
                       nullptr, 0, timeout_ms);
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
                         NTSTATUS *client_status_out, ULONG *needed_out) {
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
          ev.serial, reply_status, kFileCtx, reply_payload, reply_payload_len,
          reply_reported_len);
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

    // (b1) Explicit STATUS_BUFFER_OVERFLOW on a 0-byte probe reports required
    // length without mapping an output MDL.
    {
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      ULONG needed = 0;
      ASSERT_NO_FATAL_FAILURE(run_query(OWNER_SECURITY_INFORMATION, 0,
                                        STATUS_BUFFER_OVERFLOW, nullptr, 0,
                                        128u, nullptr, &st, &needed));
      EXPECT_EQ(st, STATUS_BUFFER_TOO_SMALL)
          << fstest::core::FormatNtStatus(st);
      EXPECT_EQ(needed, 128u);
    }

    // (b2) STATUS_SUCCESS with BufferLength > caller buffer length converts to
    // STATUS_BUFFER_OVERFLOW (NtQuerySecurityObject STATUS_BUFFER_TOO_SMALL)
    // without touching the caller buffer.
    {
      std::vector<uint8_t> small_buf;
      NTSTATUS st = STATUS_UNSUCCESSFUL;
      ULONG needed = 0;
      ASSERT_NO_FATAL_FAILURE(run_query(
          full_info, 16u, STATUS_SUCCESS, valid_sd.data(),
          static_cast<ULONG>(valid_sd.size()),
          static_cast<ULONG>(valid_sd.size()), &small_buf, &st, &needed));
      EXPECT_EQ(st, STATUS_BUFFER_TOO_SMALL)
          << fstest::core::FormatNtStatus(st);
      EXPECT_EQ(needed, valid_sd.size());
      EXPECT_TRUE(
          AllBytesEqual(small_buf.data(), small_buf.size(), kSentinelByte));
    }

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
          MakeSimpleReply(captured_out->serial, STATUS_SUCCESS, kFileCtx);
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
      std::vector<uint8_t> null_dacl_sd(sizeof(SECURITY_DESCRIPTOR), 0u);
      ASSERT_NE(::InitializeSecurityDescriptor(null_dacl_sd.data(),
                                               SECURITY_DESCRIPTOR_REVISION),
                FALSE);
      ASSERT_NE(::SetSecurityDescriptorDacl(null_dacl_sd.data(),
                                            /*bDaclPresent=*/TRUE,
                                            /*pDacl=*/nullptr,
                                            /*bDaclDefaulted=*/FALSE),
                FALSE);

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

}  // namespace
}  // namespace dokan_driver_test
