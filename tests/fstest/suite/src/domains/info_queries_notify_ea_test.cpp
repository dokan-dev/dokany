// SPDX-License-Identifier: MIT

#include "assertions.h"
#include "domain_fixtures.h"
#include "domain_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/os_info.h"
#include "fstest/core/path.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "fstest/suite/register_suites.h"
#include "fstest/suite/test_fixture.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ios>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace fstest {
namespace {

// Alternate-data-stream notify filters and actions. <winnt.h> only defines the
// file/directory values (the stream ones live in the WDK's <ntifs.h>); the
// values below are those of [MS-FSCC] FILE_NOTIFY_INFORMATION and the
// CompletionFilter of change-notify requests.
constexpr DWORD kFileNotifyChangeStreamName = 0x00000200UL;
constexpr DWORD kFileNotifyChangeStreamSize = 0x00000400UL;
constexpr DWORD kFileNotifyChangeStreamWrite = 0x00000800UL;
constexpr DWORD kFileActionAddedStream = 0x00000006UL;
constexpr DWORD kFileActionModifiedStream = 0x00000008UL;

// FILE_NOTIFY_FULL_INFORMATION::FileNameFlags values (<winnt.h>, gated on
// _WIN32_WINNT_WIN10_NI, so defined locally for the Win8 portability build).
constexpr UCHAR kFileNameFlagHardlink = 0x00;
constexpr UCHAR kFileNameFlagNtfs = 0x01;
constexpr UCHAR kFileNameFlagBoth = 0x03;

using FnReadDirectoryChangesExW = BOOL(WINAPI *)(
    HANDLE hDirectory, LPVOID lpBuffer, DWORD nBufferLength, BOOL bWatchSubtree,
    DWORD dwNotifyFilter, LPDWORD lpBytesReturned, LPOVERLAPPED lpOverlapped,
    LPOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine,
    ULONG read_directory_notify_information_class);

struct NotifyRecord {
  DWORD action = 0;
  std::wstring filename;
  int64_t creation_time = 0;
  int64_t last_modification_time = 0;
  int64_t last_change_time = 0;
  int64_t last_access_time = 0;
  int64_t allocated_length = 0;
  int64_t file_size = 0;
  ULONG file_attributes = 0;
  ULONG reparse_tag_or_ea_size = 0;
  int64_t file_id = 0;
  int64_t parent_file_id = 0;
  UCHAR file_name_flags = 0;
  UCHAR reserved = 0;
  bool has_extended_info = false;
  bool has_full_info = false;
};

// Overlapped ReadDirectoryChangesW watcher bound to one directory handle.
//
// The kernel latches the notify filter and the bWatchSubtree flag of the
// FIRST request issued on a directory handle and keeps queueing matching
// events on that handle between requests. Tests must therefore use one watcher
// (one handle) per filter, and a fresh watcher whenever events queued by an
// earlier phase must not be observable.
class AsyncDirWatcher {
 public:
  AsyncDirWatcher() = default;
  ~AsyncDirWatcher() { CancelIfPending(); }

  AsyncDirWatcher(const AsyncDirWatcher &) = delete;
  AsyncDirWatcher &operator=(const AsyncDirWatcher &) = delete;

  void EnableExtendedInfo(FnReadDirectoryChangesExW fn) noexcept {
    read_dir_changes_ex_ = fn;
    notify_info_class_ = nt::kReadDirectoryNotifyExtendedInformation;
  }

  void EnableFullInfo(FnReadDirectoryChangesExW fn) noexcept {
    read_dir_changes_ex_ = fn;
    notify_info_class_ = nt::kReadDirectoryNotifyFullInformation;
  }

  DWORD Open(std::wstring_view dir_path, size_t buffer_size = 8192) {
    CancelIfPending();
    auto h = core::CreateWin32File(
        dir_path, FILE_LIST_DIRECTORY, core::kShareAll, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED);
    if (!h) {
      return h.error;
    }
    core::UniqueHandle ev(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                         /*bInitialState=*/FALSE, nullptr));
    if (!ev) {
      return ::GetLastError();
    }
    // 8-byte aligned storage satisfies FILE_NOTIFY_INFORMATION,
    // nt::FileNotifyExtendedInfo, and nt::FileNotifyFullInfo.
    const size_t qwords =
        (buffer_size + sizeof(uint64_t) - 1) / sizeof(uint64_t);
    auto io = std::make_unique<IoState>();
    io->buf.assign(qwords, 0ULL);
    dir_handle_ = std::move(*h.value);
    event_ = std::move(ev);
    buf_bytes_ = buffer_size;
    io_ = std::move(io);
    return ERROR_SUCCESS;
  }

  DWORD Arm(DWORD notify_filter, bool watch_subtree) {
    CancelIfPending();
    if (!dir_handle_ || !io_) {
      return ERROR_INVALID_HANDLE;
    }
    if (::ResetEvent(event_.get()) == FALSE) {
      return ::GetLastError();
    }
    std::memset(&io_->ov, 0, sizeof(io_->ov));
    io_->ov.hEvent = event_.get();
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok =
        (read_dir_changes_ex_ != nullptr)
            ? read_dir_changes_ex_(
                  dir_handle_.get(), io_->buf.data(),
                  static_cast<DWORD>(buf_bytes_), watch_subtree ? TRUE : FALSE,
                  notify_filter, nullptr, &io_->ov, nullptr, notify_info_class_)
            : ::ReadDirectoryChangesW(
                  dir_handle_.get(), io_->buf.data(),
                  static_cast<DWORD>(buf_bytes_), watch_subtree ? TRUE : FALSE,
                  notify_filter, nullptr, &io_->ov, nullptr);
    if (ok == FALSE) {
      const DWORD err = ::GetLastError();
      return (err != ERROR_SUCCESS) ? err
                                    : static_cast<DWORD>(ERROR_GEN_FAILURE);
    }
    pending_ = true;
    return ERROR_SUCCESS;
  }

  DWORD Wait(DWORD timeout_ms, std::vector<NotifyRecord> *out,
             DWORD *bytes_out = nullptr, NTSTATUS *nt_status_out = nullptr) {
    if (!pending_) {
      return ERROR_INVALID_PARAMETER;
    }
    ::SetLastError(ERROR_SUCCESS);
    const DWORD wait_rc = ::WaitForSingleObject(event_.get(), timeout_ms);
    if (wait_rc != static_cast<DWORD>(WAIT_OBJECT_0)) {
      const DWORD wait_err = (wait_rc == static_cast<DWORD>(WAIT_TIMEOUT))
                                 ? static_cast<DWORD>(ERROR_TIMEOUT)
                                 : ::GetLastError();
      CancelIfPending();
      return (wait_err != ERROR_SUCCESS)
                 ? wait_err
                 : static_cast<DWORD>(ERROR_GEN_FAILURE);
    }
    DWORD transferred = 0;
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok =
        ::GetOverlappedResult(dir_handle_.get(), &io_->ov, &transferred,
                              /*bWait=*/FALSE);
    const DWORD err = ok ? ERROR_SUCCESS : ::GetLastError();
    const NTSTATUS raw_status = static_cast<NTSTATUS>(io_->ov.Internal);
    pending_ = false;
    if (bytes_out != nullptr) {
      *bytes_out = ReadOverlappedBytes(io_->ov, ok, transferred);
    }
    if (nt_status_out != nullptr) {
      *nt_status_out = raw_status;
    }
    if (ok == FALSE) {
      return (err != ERROR_SUCCESS) ? err
                                    : static_cast<DWORD>(ERROR_GEN_FAILURE);
    }
    if (static_cast<size_t>(transferred) > buf_bytes_) {
      ADD_FAILURE() << "ReadDirectoryChanges reported transferred="
                    << transferred << " exceeding buffer size " << buf_bytes_;
      return ERROR_INVALID_DATA;
    }
    if (transferred == 0 && raw_status == STATUS_SUCCESS) {
      ADD_FAILURE() << "ReadDirectoryChanges completed with STATUS_SUCCESS and "
                       "0 bytes transferred";
      return ERROR_INVALID_DATA;
    }
    if (out != nullptr && transferred > 0) {
      DispatchNotifyBuffer(reinterpret_cast<const uint8_t *>(io_->buf.data()),
                           transferred, out);
    }
    return ERROR_SUCCESS;
  }

  core::Win32Result<DWORD> CancelAndAwaitResult() noexcept {
    core::Win32Result<DWORD> res{};
    if (!pending_ || !dir_handle_) {
      res.error = ERROR_INVALID_PARAMETER;
      return res;
    }
    ::SetLastError(ERROR_SUCCESS);
    if (::CancelIoEx(dir_handle_.get(), &io_->ov) == FALSE) {
      const DWORD err = ::GetLastError();
      res.error =
          (err != ERROR_SUCCESS) ? err : static_cast<DWORD>(ERROR_GEN_FAILURE);
      return res;
    }
    DWORD transferred = 0;
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok =
        ::GetOverlappedResult(dir_handle_.get(), &io_->ov, &transferred,
                              /*bWait=*/TRUE);
    const DWORD err = ok ? ERROR_SUCCESS : ::GetLastError();
    pending_ = false;
    if (ok != FALSE) {
      res.error = ERROR_SUCCESS;
      res.value = transferred;
    } else {
      res.error =
          (err != ERROR_SUCCESS) ? err : static_cast<DWORD>(ERROR_GEN_FAILURE);
    }
    return res;
  }

  // Closes the directory handle while a request is pending and waits for the
  // filesystem to complete that request. On ERROR_SUCCESS, `*status_out` and
  // `*bytes_out` receive the raw completion NTSTATUS and byte count stored in
  // the OVERLAPPED (GetOverlappedResult cannot be used: the handle is closed,
  // and it reports success-severity statuses such as STATUS_NOTIFY_CLEANUP as
  // plain success).
  //
  // If the request does not complete in time it can no longer be cancelled
  // (the handle is gone), so the OVERLAPPED and notify buffer are deliberately
  // leaked instead of being freed under a request the kernel may still
  // complete.
  DWORD CloseHandleAndAwaitCompletion(DWORD timeout_ms, NTSTATUS *status_out,
                                      ULONG_PTR *bytes_out) noexcept {
    if (!pending_ || !dir_handle_ || !io_ || status_out == nullptr ||
        bytes_out == nullptr) {
      return ERROR_INVALID_PARAMETER;
    }
    dir_handle_.reset();
    pending_ = false;
    ::SetLastError(ERROR_SUCCESS);
    const DWORD wait_rc = ::WaitForSingleObject(event_.get(), timeout_ms);
    if (wait_rc != static_cast<DWORD>(WAIT_OBJECT_0)) {
      const DWORD wait_err = (wait_rc == static_cast<DWORD>(WAIT_TIMEOUT))
                                 ? static_cast<DWORD>(ERROR_TIMEOUT)
                                 : ::GetLastError();
      (void)io_.release();
      return (wait_err != ERROR_SUCCESS)
                 ? wait_err
                 : static_cast<DWORD>(ERROR_GEN_FAILURE);
    }
    *status_out = static_cast<NTSTATUS>(io_->ov.Internal);
    *bytes_out = io_->ov.InternalHigh;
    return ERROR_SUCCESS;
  }

  void CancelIfPending() noexcept {
    if (pending_ && dir_handle_) {
      ::CancelIoEx(dir_handle_.get(), &io_->ov);
      DWORD ignored = 0;
      ::GetOverlappedResult(dir_handle_.get(), &io_->ov, &ignored,
                            /*bWait=*/TRUE);
      pending_ = false;
    }
  }

 private:
  static DWORD ReadOverlappedBytes(const OVERLAPPED &ov, BOOL ok,
                                   DWORD transferred) noexcept {
    if (ok != FALSE) {
      return transferred;
    }
    // GetOverlappedResult may leave `transferred` untouched on NT_ERROR
    // completions; surface IoStatus.Information from OVERLAPPED directly.
    constexpr ULONG_PTR kMaxDword =
        static_cast<ULONG_PTR>((std::numeric_limits<DWORD>::max)());
    return static_cast<DWORD>((std::min)(ov.InternalHigh, kMaxDword));
  }

  void DispatchNotifyBuffer(const uint8_t *raw, DWORD transferred,
                            std::vector<NotifyRecord> *out) const {
    if (read_dir_changes_ex_ == nullptr) {
      ParseStandardNotifyBuffer(raw, transferred, buf_bytes_, out);
      return;
    }
    if (notify_info_class_ == nt::kReadDirectoryNotifyFullInformation) {
      ParseFullNotifyBuffer(raw, transferred, buf_bytes_, out);
    } else {
      ParseExtendedNotifyBuffer(raw, transferred, buf_bytes_, out);
    }
  }

  static void ParseStandardNotifyBuffer(const uint8_t *data, DWORD bytes,
                                        size_t buf_len,
                                        std::vector<NotifyRecord> *out) {
    EXPECT_LE(static_cast<size_t>(bytes), buf_len);
    if (static_cast<size_t>(bytes) > buf_len) {
      return;
    }
    constexpr size_t kHeaderBytes = offsetof(FILE_NOTIFY_INFORMATION, FileName);
    size_t offset = 0;
    const size_t total = static_cast<size_t>(bytes);
    if (total < kHeaderBytes) {
      ADD_FAILURE() << "FILE_NOTIFY_INFORMATION buffer truncated: " << total
                    << " < " << kHeaderBytes;
      return;
    }
    while (offset + kHeaderBytes <= total) {
      const uint8_t *base = data + offset;
      DWORD next_entry_offset = 0;
      DWORD action = 0;
      DWORD file_name_length = 0;
      std::memcpy(&next_entry_offset,
                  base + offsetof(FILE_NOTIFY_INFORMATION, NextEntryOffset),
                  sizeof(next_entry_offset));
      std::memcpy(&action, base + offsetof(FILE_NOTIFY_INFORMATION, Action),
                  sizeof(action));
      std::memcpy(&file_name_length,
                  base + offsetof(FILE_NOTIFY_INFORMATION, FileNameLength),
                  sizeof(file_name_length));
      const size_t name_start = offset + kHeaderBytes;
      const size_t max_bytes = total - name_start;
      const size_t name_bytes = static_cast<size_t>(file_name_length);
      EXPECT_EQ(name_bytes % sizeof(wchar_t), size_t{0});
      EXPECT_LE(name_bytes, max_bytes);
      if (name_bytes > max_bytes) {
        break;
      }
      NotifyRecord rec{};
      rec.action = action;
      const size_t char_count = name_bytes / sizeof(wchar_t);
      rec.filename.assign(char_count, L'\0');
      if (char_count > 0) {
        std::memcpy(rec.filename.data(), base + kHeaderBytes,
                    char_count * sizeof(wchar_t));
      }
      out->push_back(std::move(rec));
      if (next_entry_offset == 0) {
        break;
      }
      if ((next_entry_offset % 4u) != 0u) {
        ADD_FAILURE() << "FILE_NOTIFY_INFORMATION.NextEntryOffset "
                      << next_entry_offset << " is not 4-byte aligned";
        break;
      }
      if (static_cast<size_t>(next_entry_offset) < kHeaderBytes + name_bytes ||
          static_cast<size_t>(next_entry_offset) > total - offset ||
          total - offset - static_cast<size_t>(next_entry_offset) <
              kHeaderBytes) {
        ADD_FAILURE() << "FILE_NOTIFY_INFORMATION.NextEntryOffset "
                      << next_entry_offset << " out of bounds for entry size "
                      << (kHeaderBytes + name_bytes) << " and remaining bytes "
                      << (total - offset);
        break;
      }
      offset += next_entry_offset;
    }
  }

  template <typename EntryT>
  static void ParseNotifyExBuffer(const uint8_t *data, DWORD bytes,
                                  size_t buf_len, const char *type_name,
                                  std::vector<NotifyRecord> *out) {
    EXPECT_LE(static_cast<size_t>(bytes), buf_len);
    if (static_cast<size_t>(bytes) > buf_len) {
      return;
    }
    constexpr size_t kHeaderBytes = offsetof(EntryT, file_name);
    size_t offset = 0;
    const size_t total = static_cast<size_t>(bytes);
    if (total < kHeaderBytes) {
      ADD_FAILURE() << type_name << " buffer truncated: " << total << " < "
                    << kHeaderBytes;
      return;
    }
    while (offset + kHeaderBytes <= total) {
      // Extended and full notify entries are 4-byte aligned while LARGE_INTEGER
      // fields have 8-byte C++ alignment; load via std::memcpy.
      const uint8_t *base = data + offset;
      ULONG next_entry_offset = 0;
      ULONG action = 0;
      LARGE_INTEGER creation_time{};
      LARGE_INTEGER last_modification_time{};
      LARGE_INTEGER last_change_time{};
      LARGE_INTEGER last_access_time{};
      LARGE_INTEGER allocated_length{};
      LARGE_INTEGER file_size{};
      ULONG file_attributes = 0;
      ULONG reparse_tag_or_ea_size = 0;
      LARGE_INTEGER file_id{};
      LARGE_INTEGER parent_file_id{};
      decltype(EntryT::file_name_length) file_name_length = 0;
      std::memcpy(&next_entry_offset,
                  base + offsetof(EntryT, next_entry_offset),
                  sizeof(next_entry_offset));
      std::memcpy(&action, base + offsetof(EntryT, action), sizeof(action));
      std::memcpy(&creation_time, base + offsetof(EntryT, creation_time),
                  sizeof(creation_time));
      std::memcpy(&last_modification_time,
                  base + offsetof(EntryT, last_modification_time),
                  sizeof(last_modification_time));
      std::memcpy(&last_change_time, base + offsetof(EntryT, last_change_time),
                  sizeof(last_change_time));
      std::memcpy(&last_access_time, base + offsetof(EntryT, last_access_time),
                  sizeof(last_access_time));
      std::memcpy(&allocated_length, base + offsetof(EntryT, allocated_length),
                  sizeof(allocated_length));
      std::memcpy(&file_size, base + offsetof(EntryT, file_size),
                  sizeof(file_size));
      std::memcpy(&file_attributes, base + offsetof(EntryT, file_attributes),
                  sizeof(file_attributes));
      std::memcpy(&reparse_tag_or_ea_size,
                  base + offsetof(EntryT, reparse_point_tag),
                  sizeof(reparse_tag_or_ea_size));
      std::memcpy(&file_id, base + offsetof(EntryT, file_id), sizeof(file_id));
      std::memcpy(&parent_file_id, base + offsetof(EntryT, parent_file_id),
                  sizeof(parent_file_id));
      std::memcpy(&file_name_length, base + offsetof(EntryT, file_name_length),
                  sizeof(file_name_length));
      const size_t max_bytes = total - (offset + kHeaderBytes);
      const size_t name_bytes = static_cast<size_t>(file_name_length);
      EXPECT_EQ(name_bytes % sizeof(wchar_t), size_t{0});
      EXPECT_LE(name_bytes, max_bytes);
      if (name_bytes > max_bytes) {
        break;
      }
      NotifyRecord rec{};
      rec.action = action;
      const size_t char_count = name_bytes / sizeof(wchar_t);
      rec.filename.assign(char_count, L'\0');
      if (char_count > 0) {
        std::memcpy(rec.filename.data(), base + kHeaderBytes,
                    char_count * sizeof(wchar_t));
      }
      rec.creation_time = creation_time.QuadPart;
      rec.last_modification_time = last_modification_time.QuadPart;
      rec.last_change_time = last_change_time.QuadPart;
      rec.last_access_time = last_access_time.QuadPart;
      rec.allocated_length = allocated_length.QuadPart;
      rec.file_size = file_size.QuadPart;
      rec.file_attributes = file_attributes;
      rec.reparse_tag_or_ea_size = reparse_tag_or_ea_size;
      rec.file_id = file_id.QuadPart;
      rec.parent_file_id = parent_file_id.QuadPart;
      rec.has_extended_info = true;
      if constexpr (std::is_same_v<EntryT, nt::FileNotifyFullInfo>) {
        std::memcpy(&rec.file_name_flags,
                    base + offsetof(EntryT, file_name_flags),
                    sizeof(rec.file_name_flags));
        std::memcpy(&rec.reserved, base + offsetof(EntryT, reserved),
                    sizeof(rec.reserved));
        rec.has_full_info = true;
      }
      out->push_back(std::move(rec));
      if (next_entry_offset == 0) {
        break;
      }
      if ((next_entry_offset % 4u) != 0u) {
        ADD_FAILURE() << type_name << ".next_entry_offset " << next_entry_offset
                      << " is not 4-byte aligned";
        break;
      }
      if (static_cast<size_t>(next_entry_offset) < kHeaderBytes + name_bytes ||
          static_cast<size_t>(next_entry_offset) > total - offset ||
          total - offset - static_cast<size_t>(next_entry_offset) <
              kHeaderBytes) {
        ADD_FAILURE() << type_name << ".next_entry_offset " << next_entry_offset
                      << " out of bounds for entry size "
                      << (kHeaderBytes + name_bytes) << " and remaining bytes "
                      << (total - offset);
        break;
      }
      offset += next_entry_offset;
    }
  }

  static void ParseExtendedNotifyBuffer(const uint8_t *data, DWORD bytes,
                                        size_t buf_len,
                                        std::vector<NotifyRecord> *out) {
    ParseNotifyExBuffer<nt::FileNotifyExtendedInfo>(
        data, bytes, buf_len, "FileNotifyExtendedInfo", out);
  }

  static void ParseFullNotifyBuffer(const uint8_t *data, DWORD bytes,
                                    size_t buf_len,
                                    std::vector<NotifyRecord> *out) {
    ParseNotifyExBuffer<nt::FileNotifyFullInfo>(data, bytes, buf_len,
                                                "FileNotifyFullInfo", out);
  }

  // Memory the kernel writes to while a request is in flight. Heap-allocated
  // so CloseHandleAndAwaitCompletion() can leak it when a request can neither
  // be cancelled nor observed to complete.
  struct IoState {
    OVERLAPPED ov{};
    std::vector<uint64_t> buf;
  };

  core::UniqueHandle dir_handle_;
  core::UniqueHandle event_;
  std::unique_ptr<IoState> io_;
  size_t buf_bytes_ = 0;
  FnReadDirectoryChangesExW read_dir_changes_ex_ = nullptr;
  ULONG notify_info_class_ = nt::kReadDirectoryNotifyExtendedInformation;
  bool pending_ = false;
};

std::optional<size_t> FindNotifyEventIndex(
    const std::vector<NotifyRecord> &records, DWORD action,
    std::wstring_view filename, bool exact_case = false) {
  for (size_t i = 0; i < records.size(); ++i) {
    if (records[i].action != action) {
      continue;
    }
    const bool match =
        exact_case ? (records[i].filename == filename)
                   : core::EqualsIgnoreCase(records[i].filename, filename);
    if (match) {
      return i;
    }
  }
  return std::nullopt;
}

const NotifyRecord *FindNotifyEvent(const std::vector<NotifyRecord> &records,
                                    DWORD action, std::wstring_view filename) {
  const auto idx =
      FindNotifyEventIndex(records, action, filename, /*exact_case=*/false);
  return idx.has_value() ? &records[*idx] : nullptr;
}

bool HasNotifyEvent(const std::vector<NotifyRecord> &records, DWORD action,
                    std::wstring_view filename) {
  return FindNotifyEvent(records, action, filename) != nullptr;
}

bool HasExactCaseNotifyEvent(const std::vector<NotifyRecord> &records,
                             DWORD action, std::wstring_view filename) {
  return FindNotifyEventIndex(records, action, filename, /*exact_case=*/true)
      .has_value();
}

void ExpectAddedNotifyMetadata(const NotifyRecord &rec,
                               const nt::FileBasicInfo &basic,
                               uint64_t expected_file_id,
                               uint64_t expected_parent_id) {
  EXPECT_TRUE(rec.has_extended_info);
  EXPECT_GT(rec.creation_time, 0LL);
  EXPECT_EQ(rec.creation_time, basic.creation_time.QuadPart);
  EXPECT_GT(rec.last_modification_time, 0LL);
  EXPECT_GT(rec.last_change_time, 0LL);
  EXPECT_GT(rec.last_access_time, 0LL);
  EXPECT_GE(rec.allocated_length, 0LL);
  EXPECT_GE(rec.file_size, 0LL);
  EXPECT_EQ(MaskPolicyAttributes(rec.file_attributes),
            MaskPolicyAttributes(basic.file_attributes));
  EXPECT_EQ(rec.reparse_tag_or_ea_size, 0u);
  EXPECT_NE(rec.file_id, 0LL);
  EXPECT_EQ(static_cast<uint64_t>(rec.file_id), expected_file_id);
  EXPECT_EQ(static_cast<uint64_t>(rec.parent_file_id), expected_parent_id);
}

void ExpectOrderedRenamePair(const std::vector<NotifyRecord> &records,
                             std::wstring_view old_name,
                             std::wstring_view new_name,
                             bool exact_case = false,
                             bool allow_removed_target = false) {
  const auto idx_old = FindNotifyEventIndex(
      records, FILE_ACTION_RENAMED_OLD_NAME, old_name, exact_case);
  const auto idx_new = FindNotifyEventIndex(
      records, FILE_ACTION_RENAMED_NEW_NAME, new_name, exact_case);
  if (idx_old.has_value() && idx_new.has_value()) {
    EXPECT_LT(*idx_old, *idx_new)
        << "Expected RENAMED_OLD_NAME before RENAMED_NEW_NAME";
  }
  EXPECT_FALSE(HasNotifyEvent(records, FILE_ACTION_ADDED, old_name));
  EXPECT_FALSE(HasNotifyEvent(records, FILE_ACTION_ADDED, new_name));
  // Case-only renames fold old_name and new_name to the same target name under
  // case-insensitive lookup, and NTFS emits FILE_ACTION_REMOVED on the
  // displaced entry for both replace renames and case-only renames.
  if (!allow_removed_target || !core::EqualsIgnoreCase(old_name, new_name)) {
    EXPECT_FALSE(HasNotifyEvent(records, FILE_ACTION_REMOVED, old_name));
  }
  if (!allow_removed_target) {
    EXPECT_FALSE(HasNotifyEvent(records, FILE_ACTION_REMOVED, new_name));
  }
}

FnReadDirectoryChangesExW ResolveReadDirectoryChangesExW() noexcept {
  HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll");
  FARPROC proc = (kernel32 != nullptr)
                     ? ::GetProcAddress(kernel32, "ReadDirectoryChangesExW")
                     : nullptr;
  if (proc == nullptr) {
    return nullptr;
  }
  FnReadDirectoryChangesExW fn = nullptr;
  static_assert(sizeof(fn) == sizeof(proc));
  std::memcpy(&fn, &proc, sizeof(fn));
  return fn;
}

class ScopedFindChangeHandle {
 public:
  explicit ScopedFindChangeHandle(HANDLE h = INVALID_HANDLE_VALUE) noexcept
      : handle_(h) {}
  ~ScopedFindChangeHandle() {
    if (valid()) {
      ::FindCloseChangeNotification(handle_);
    }
  }

  ScopedFindChangeHandle(const ScopedFindChangeHandle &) = delete;
  ScopedFindChangeHandle &operator=(const ScopedFindChangeHandle &) = delete;

  bool valid() const noexcept {
    return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
  }
  HANDLE get() const noexcept { return handle_; }

 private:
  HANDLE handle_ = INVALID_HANDLE_VALUE;
};

class ScopedFileDelete {
 public:
  explicit ScopedFileDelete(std::wstring path) : path_(std::move(path)) {}
  ~ScopedFileDelete() {
    if (!path_.empty()) {
      ::SetLastError(ERROR_SUCCESS);
      if (::DeleteFileW(path_.c_str()) == FALSE) {
        const DWORD err = ::GetLastError();
        EXPECT_EQ(err, static_cast<DWORD>(ERROR_FILE_NOT_FOUND))
            << "ScopedFileDelete('" << core::WideToUtf8(path_)
            << "') failed: " << core::FormatWin32Error(err);
      }
    }
  }

  ScopedFileDelete(const ScopedFileDelete &) = delete;
  ScopedFileDelete &operator=(const ScopedFileDelete &) = delete;

 private:
  std::wstring path_;
};

void AssertNoNotifyEvent(AsyncDirWatcher *watcher, DWORD quiet_ms,
                         const char *context) {
  std::vector<NotifyRecord> unexpected;
  EXPECT_WIN32_ERROR_CODE(watcher->Wait(quiet_ms, &unexpected), ERROR_TIMEOUT)
      << context;
  EXPECT_TRUE(unexpected.empty()) << context;
}

// True iff `records` holds `action` for the exact named alternate data stream
// `base_name:stream_name` (case-insensitive). Real NTFS (Windows 10 and 11)
// omits the `:$DATA` type suffix in FILE_NOTIFY_INFORMATION records.
bool HasStreamNotifyEvent(const std::vector<NotifyRecord> &records,
                          DWORD action, std::wstring_view base_name,
                          std::wstring_view stream_name) {
  std::wstring expected;
  expected.reserve(base_name.size() + 1 + stream_name.size());
  expected.append(base_name);
  expected.push_back(L':');
  expected.append(stream_name);
  return HasNotifyEvent(records, action, expected);
}

std::string FormatNotifyRecords(const std::vector<NotifyRecord> &records) {
  std::string out = "[";
  for (size_t i = 0; i < records.size(); ++i) {
    if (i > 0) {
      out += ", ";
    }
    out += "action=" + std::to_string(records[i].action) + " name='" +
           core::WideToUtf8(records[i].filename) + "'";
  }
  out += "]";
  return out;
}

void AwaitSeedAdd(AsyncDirWatcher *watcher, DWORD timeout_ms,
                  std::wstring_view seed_name) {
  std::vector<NotifyRecord> seed_events;
  NTSTATUS nt_status = STATUS_UNSUCCESSFUL;
  ASSERT_WIN32_ERROR_CODE(watcher->Wait(timeout_ms, &seed_events,
                                        /*bytes_out=*/nullptr, &nt_status),
                          ERROR_SUCCESS);
  ASSERT_NT_STATUS(nt_status, STATUS_SUCCESS);
  ASSERT_TRUE(HasNotifyEvent(seed_events, FILE_ACTION_ADDED, seed_name))
      << "Expected seed FILE_ACTION_ADDED for '" << core::WideToUtf8(seed_name)
      << "', got " << FormatNotifyRecords(seed_events);
}

template <typename Predicate>
core::Win32Result<bool> CollectUntil(AsyncDirWatcher *watcher, DWORD filter,
                                     bool watch_subtree, DWORD timeout_ms,
                                     std::vector<NotifyRecord> *accum,
                                     Predicate &&done_pred) {
  core::Win32Result<bool> result{};
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  for (;;) {
    const ULONGLONG now = ::GetTickCount64();
    const DWORD remaining =
        (now < deadline) ? static_cast<DWORD>(deadline - now) : 0u;
    DWORD bytes = 0;
    NTSTATUS nt_status = STATUS_UNSUCCESSFUL;
    const DWORD rc = watcher->Wait(remaining, accum, &bytes, &nt_status);
    if (rc != ERROR_SUCCESS) {
      result.error = rc;
      return result;
    }
    if (nt_status == STATUS_NOTIFY_ENUM_DIR) {
      ADD_FAILURE() << "Unexpected STATUS_NOTIFY_ENUM_DIR in CollectUntil";
      result.error = ERROR_NOTIFY_ENUM_DIR;
      return result;
    }
    if (nt_status != STATUS_SUCCESS) {
      ADD_FAILURE() << "Unexpected notify completion in CollectUntil: status=0x"
                    << std::hex << static_cast<uint32_t>(nt_status)
                    << ", bytes=" << std::dec << bytes;
      result.error = ERROR_INVALID_DATA;
      return result;
    }
    if (done_pred(*accum)) {
      result.error = ERROR_SUCCESS;
      result.value = true;
      return result;
    }
    if (::GetTickCount64() >= deadline) {
      result.error = ERROR_TIMEOUT;
      return result;
    }
    const DWORD arm_err = watcher->Arm(filter, watch_subtree);
    if (arm_err != ERROR_SUCCESS) {
      result.error = arm_err;
      return result;
    }
  }
}

void WriteAndFlushExistingFile(const std::wstring &path,
                               std::string_view payload) {
  auto fh = core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);
  ASSERT_WIN32_OK(
      core::WriteAllBytes(fh.value->get(), payload.data(), payload.size()));
  ASSERT_WIN32_TRUE(::FlushFileBuffers(fh.value->get()));
}

core::Win32Result<bool> WaitForModifiedNotify(
    AsyncDirWatcher *watcher, DWORD filter, DWORD timeout_ms,
    std::wstring_view file_name, std::vector<NotifyRecord> *events_out) {
  return CollectUntil(
      watcher, filter, /*watch_subtree=*/false, timeout_ms, events_out,
      [file_name](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_MODIFIED, file_name);
      });
}

void AssertSetFileTimeNotifies(const std::wstring &watch_dir,
                               const std::wstring &target, DWORD filter,
                               const FILETIME *creation,
                               const FILETIME *last_access,
                               const FILETIME *last_write, DWORD timeout_ms,
                               const char *label) {
  SCOPED_TRACE(label);
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(watcher.Arm(filter, /*watch_subtree=*/false),
                          ERROR_SUCCESS);
  {
    auto fh = core::CreateWin32File(target, FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
                                    core::kShareAll, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
    ASSERT_WIN32_TRUE(
        ::SetFileTime(fh.value->get(), creation, last_access, last_write));
  }
  const size_t sep = target.find_last_of(L"\\/");
  const std::wstring_view file_name =
      (sep == std::wstring::npos) ? std::wstring_view(target)
                                  : std::wstring_view(target).substr(sep + 1);
  ASSERT_FALSE(file_name.empty());
  std::vector<NotifyRecord> events;
  EXPECT_WIN32_OK(
      WaitForModifiedNotify(&watcher, filter, timeout_ms, file_name, &events))
      << "Waiting for " << label;
}

std::vector<uint8_t> BuildGetEaListBuffer(
    const std::vector<std::string> &names) {
  std::vector<uint8_t> out;
  for (size_t i = 0; i < names.size(); ++i) {
    const size_t name_len = std::min<size_t>(names[i].size(), 255u);
    const size_t raw_size = offsetof(nt::FileGetEaInfo, ea_name) + name_len + 1;
    const bool is_last = (i + 1 == names.size());
    const size_t padded_size =
        is_last ? raw_size : ((raw_size + size_t{3}) & ~size_t{3});
    const size_t base = out.size();
    out.resize(base + padded_size, 0);
    auto *hdr = reinterpret_cast<nt::FileGetEaInfo *>(out.data() + base);
    hdr->next_entry_offset = is_last ? 0UL : static_cast<ULONG>(padded_size);
    hdr->ea_name_length = static_cast<UCHAR>(name_len);
    std::memcpy(hdr->ea_name, names[i].data(), name_len);
    hdr->ea_name[name_len] = '\0';
  }
  return out;
}

const core::EaEntry *FindEa(const std::vector<core::EaEntry> &entries,
                            std::string_view name) {
  for (const auto &e : entries) {
    if (e.name == name) {
      return &e;
    }
  }
  return nullptr;
}

NTSTATUS SetEaEntries(HANDLE handle,
                      const std::vector<core::EaEntry> &entries) {
  const auto &ntdll = core::Ntdll();
  if (ntdll.NtSetEaFile == nullptr) {
    return STATUS_NOT_IMPLEMENTED;
  }
  std::vector<uint8_t> ea_buf = core::BuildEaBuffer(entries);
  nt::IoStatusBlock iosb{};
  return ntdll.NtSetEaFile(handle, &iosb, ea_buf.data(),
                           static_cast<ULONG>(ea_buf.size()));
}

core::NtResult<ULONG> QueryEaSize(HANDLE handle) {
  auto info = core::QueryFixedFileInfo<nt::FileEaInfo>(
      handle, nt::FileInfoClass::FileEaInformation);
  core::NtResult<ULONG> result{};
  result.status = info.status;
  result.information = info.information;
  if (info) {
    result.value = info.value->ea_size;
  }
  return result;
}

core::NtResult<std::vector<core::EaEntry>> QueryAllEas(HANDLE handle,
                                                       size_t buf_size = 4096) {
  core::NtResult<std::vector<core::EaEntry>> result{};
  const auto &ntdll = core::Ntdll();
  if (ntdll.NtQueryEaFile == nullptr) {
    result.status = STATUS_NOT_IMPLEMENTED;
    return result;
  }
  std::vector<uint8_t> out_buf(buf_size, 0);
  nt::IoStatusBlock iosb{};
  result.status = ntdll.NtQueryEaFile(handle, &iosb, out_buf.data(),
                                      static_cast<ULONG>(out_buf.size()),
                                      /*return_single_entry=*/FALSE, nullptr, 0,
                                      nullptr, /*restart_scan=*/TRUE);
  result.information = iosb.information;
  if (nt::NtSuccess(result.status)) {
    if (result.status != STATUS_SUCCESS) {
      result.status = STATUS_DATA_ERROR;
      return result;
    }
    if (static_cast<size_t>(iosb.information) > out_buf.size()) {
      result.status = STATUS_INFO_LENGTH_MISMATCH;
      return result;
    }
    std::string parse_err;
    auto parsed = core::ParseEaBuffer(
        out_buf.data(), static_cast<size_t>(iosb.information), &parse_err);
    if (!parse_err.empty()) {
      result.status = STATUS_DATA_ERROR;
      return result;
    }
    result.value = std::move(parsed);
  }
  return result;
}

}  // namespace

// Spec: ReadDirectoryChangesW delivers FILE_ACTION_ADDED, MODIFIED, and REMOVED
// notifications matching filename, write, and size filters.
TEST_F(InfoQueriesTest, ReadDirectoryChangesFileCreateModifyDelete) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_crud");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring target = core::JoinPath(watch_dir, L"note.txt");

  constexpr DWORD kFilter = FILE_NOTIFY_CHANGE_FILE_NAME |
                            FILE_NOTIFY_CHANGE_LAST_WRITE |
                            FILE_NOTIFY_CHANGE_SIZE;
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  // Each phase watches through its own directory handle, opened only after
  // the previous phase's mutation has completed and its file handle is closed.
  // Events are queued per directory handle, so records still queued by an
  // earlier phase (for example a FILE_ACTION_MODIFIED trailing the create)
  // can never satisfy a later phase's expectation.

  // 1. Create -> FILE_ACTION_ADDED
  {
    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(watcher.Arm(kFilter, /*watch_subtree=*/false),
                            ERROR_SUCCESS);
    {
      auto fh = core::CreateWin32File(target, GENERIC_WRITE, core::kShareAll,
                                      CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(fh);
    }
    std::vector<NotifyRecord> added_events;
    auto added_res = CollectUntil(
        &watcher, kFilter, /*watch_subtree=*/false, timeout_ms, &added_events,
        [](const std::vector<NotifyRecord> &recs) {
          return HasNotifyEvent(recs, FILE_ACTION_ADDED, L"note.txt");
        });
    EXPECT_WIN32_OK(added_res) << "Waiting for FILE_ACTION_ADDED on note.txt";
  }

  // 2. Modify -> FILE_ACTION_MODIFIED
  {
    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(watcher.Arm(kFilter, /*watch_subtree=*/false),
                            ERROR_SUCCESS);
    {
      auto fh = core::CreateWin32File(target, GENERIC_WRITE, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(fh);
      ASSERT_WIN32_OK(core::WriteAllBytes(fh.value->get(), "updated-body", 12));
      ASSERT_WIN32_TRUE(::FlushFileBuffers(fh.value->get()));
    }
    std::vector<NotifyRecord> mod_events;
    auto mod_res = CollectUntil(
        &watcher, kFilter, /*watch_subtree=*/false, timeout_ms, &mod_events,
        [](const std::vector<NotifyRecord> &recs) {
          return HasNotifyEvent(recs, FILE_ACTION_MODIFIED, L"note.txt");
        });
    EXPECT_WIN32_OK(mod_res) << "Waiting for FILE_ACTION_MODIFIED on note.txt";
  }

  // 3. Delete -> FILE_ACTION_REMOVED
  {
    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(watcher.Arm(kFilter, /*watch_subtree=*/false),
                            ERROR_SUCCESS);
    ASSERT_WIN32_TRUE(::DeleteFileW(target.c_str()));
    std::vector<NotifyRecord> rem_events;
    auto rem_res = CollectUntil(
        &watcher, kFilter, /*watch_subtree=*/false, timeout_ms, &rem_events,
        [](const std::vector<NotifyRecord> &recs) {
          return HasNotifyEvent(recs, FILE_ACTION_REMOVED, L"note.txt");
        });
    EXPECT_WIN32_OK(rem_res) << "Waiting for FILE_ACTION_REMOVED on note.txt";
  }
}

// Spec: ReadDirectoryChangesW emits paired FILE_ACTION_RENAMED_OLD_NAME and
// FILE_ACTION_RENAMED_NEW_NAME records for an in-directory file rename.
TEST_F(InfoQueriesTest, ReadDirectoryChangesRenameOldAndNewName) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_rename");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring before = core::JoinPath(watch_dir, L"before.txt");
  const std::wstring after = core::JoinPath(watch_dir, L"after.txt");
  ASSERT_WIN32_OK(core::WriteFileContents(before, "rename-me"));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::MoveFileExW(before.c_str(), after.c_str(), 0));

  std::vector<NotifyRecord> events;
  auto rename_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &events, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_RENAMED_OLD_NAME,
                              L"before.txt") &&
               HasNotifyEvent(recs, FILE_ACTION_RENAMED_NEW_NAME, L"after.txt");
      });
  EXPECT_WIN32_OK(rename_res)
      << "Waiting for RENAMED_OLD_NAME/RENAMED_NEW_NAME pair";
  ExpectOrderedRenamePair(events, L"before.txt", L"after.txt");
}

// Spec: [MS-FSA] 2.1.5.15.12 / Win32 ReadDirectoryChangesW -- on a
// case-insensitive mount, renaming a file within the same directory while
// passing different casing for the parent directory emits RENAMED_OLD_NAME and
// RENAMED_NEW_NAME (not REMOVED and ADDED).
TEST_F(InfoQueriesTest, ReadDirectoryChangesSameDirRenameDifferentParentCase) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring upper_dir = TestPath(L"WatchCaseParent");
  const std::wstring lower_dir = TestPath(L"watchcaseparent");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(upper_dir.c_str(), nullptr));
  const auto lower_attrs = core::QueryWin32Attributes(lower_dir);
  if (!lower_attrs && lower_attrs.error == ERROR_FILE_NOT_FOUND) {
    RecordSkipCategory("volume_policy");
    GTEST_SKIP() << "Requires a case-insensitive test directory.";
  }
  ASSERT_WIN32_OK(lower_attrs);

  const std::wstring before = core::JoinPath(upper_dir, L"before.txt");
  const std::wstring after = core::JoinPath(lower_dir, L"after.txt");
  ASSERT_WIN32_OK(core::WriteFileContents(before, "rename-case"));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(upper_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::MoveFileExW(before.c_str(), after.c_str(), 0));

  std::vector<NotifyRecord> events;
  auto rename_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &events, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_RENAMED_OLD_NAME,
                              L"before.txt") &&
               HasNotifyEvent(recs, FILE_ACTION_RENAMED_NEW_NAME, L"after.txt");
      });
  EXPECT_WIN32_OK(rename_res)
      << "Waiting for RENAMED_OLD_NAME/RENAMED_NEW_NAME pair";
  ExpectOrderedRenamePair(events, L"before.txt", L"after.txt");
}

// Spec: ReadDirectoryChangesW with bWatchSubtree=TRUE reports relative nested
// paths ("sub\\nested.txt") for adds and deletes in child directories.
TEST_F(InfoQueriesTest, ReadDirectoryChangesSubtreeRecursive) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_tree");
  const std::wstring sub = core::JoinPath(watch_dir, L"sub");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));
  const std::wstring nested = core::JoinPath(sub, L"nested.txt");

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);

  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true),
      ERROR_SUCCESS);
  ASSERT_WIN32_OK(core::WriteFileContents(nested, "deep-notify"));

  std::vector<NotifyRecord> add_events;
  auto add_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true,
      timeout_ms, &add_events, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_ADDED, L"sub\\nested.txt");
      });
  EXPECT_WIN32_OK(add_res)
      << "Waiting for recursive FILE_ACTION_ADDED on sub\\nested.txt";

  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true),
      ERROR_SUCCESS);
  ASSERT_WIN32_TRUE(::DeleteFileW(nested.c_str()));

  std::vector<NotifyRecord> del_events;
  auto del_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true,
      timeout_ms, &del_events, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_REMOVED, L"sub\\nested.txt");
      });
  EXPECT_WIN32_OK(del_res)
      << "Waiting for recursive FILE_ACTION_REMOVED on sub\\nested.txt";
}

// Spec: ReadDirectoryChangesW with FILE_NOTIFY_CHANGE_ATTRIBUTES reports
// FILE_ACTION_MODIFIED when a direct child's attributes change.
TEST_F(InfoQueriesTest, ReadDirectoryChangesAttributesFilter) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring watch_dir = TestPath(L"watch_attributes");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring target = core::JoinPath(watch_dir, L"target.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(target, "abc"));

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_ATTRIBUTES, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_HIDDEN));

  std::vector<NotifyRecord> attr_events;
  auto attr_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_ATTRIBUTES, /*watch_subtree=*/false,
      timeout_ms, &attr_events, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_MODIFIED, L"target.dat");
      });
  EXPECT_WIN32_OK(attr_res) << "Waiting for FILE_NOTIFY_CHANGE_ATTRIBUTES";
}

// Spec: ReadDirectoryChangesW with FILE_NOTIFY_CHANGE_SIZE alone reports
// FILE_ACTION_MODIFIED when a direct child grows by less than one cluster
// (the attribute-only negative control is covered by
// ReadDirectoryChangesFilterExclusionAndSubtreeFlag).
TEST_F(InfoQueriesTest, ReadDirectoryChangesSizeFilter) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring watch_dir = TestPath(L"watch_size");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring target = core::JoinPath(watch_dir, L"target.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(target, "abc"));

  // A data write sets FILE_ATTRIBUTE_ARCHIVE on NTFS. Set it up front so the
  // write below changes no attribute and FILE_NOTIFY_CHANGE_SIZE is the only
  // reason a FILE_ACTION_MODIFIED record can be produced for it.
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_ARCHIVE));
  auto attrs = core::QueryWin32Attributes(target);
  ASSERT_WIN32_OK(attrs);
  ASSERT_NE(*attrs.value & FILE_ATTRIBUTE_ARCHIVE, 0u);

  // This directory handle only ever carries the SIZE filter: the kernel
  // latches the filter of the first request issued on a handle.
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);

  // Positive: grow the file from 3 to 512 bytes.
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  {
    auto fh = core::CreateWin32File(target, GENERIC_WRITE, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
    const std::string grown(512, 'Z');
    ASSERT_WIN32_OK(
        core::WriteAllBytes(fh.value->get(), grown.data(), grown.size()));
    ASSERT_WIN32_TRUE(::FlushFileBuffers(fh.value->get()));
  }
  std::vector<NotifyRecord> size_events;
  auto size_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false, timeout_ms,
      &size_events, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_MODIFIED, L"target.dat");
      });
  EXPECT_WIN32_OK(size_res) << "Waiting for FILE_NOTIFY_CHANGE_SIZE";
}

// Spec: when more changes occur between two ReadDirectoryChangesW calls than
// the notify buffer can hold, the next call reports the overflow instead of
// records: ERROR_NOTIFY_ENUM_DIR, surfaced through overlapped completion as a
// successful result with zero bytes transferred.
TEST_F(InfoQueriesTest, ReadDirectoryChangesSmallBufferOverflow) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const std::wstring ovf_dir = TestPath(L"watch_overflow");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(ovf_dir.c_str(), nullptr));

  // Establish the handle's 64-byte notify buffer with a first completed call.
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(ovf_dir, /*buffer_size=*/64),
                          ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(ovf_dir, L"seed.txt"), "seed"));
  ASSERT_NO_FATAL_FAILURE(AwaitSeedAdd(&watcher, timeout_ms, L"seed.txt"));

  // Burst creations while no ReadDirectoryChangesW call is active so the
  // 64-byte kernel queue overflows deterministically.
  for (int i = 0; i < 50; ++i) {
    wchar_t name_buf[48];
    std::swprintf(name_buf, sizeof(name_buf) / sizeof(name_buf[0]),
                  L"overflow_trigger_entry_%04d.dat", i);
    auto fh = core::CreateWin32File(core::JoinPath(ovf_dir, name_buf),
                                    GENERIC_WRITE, core::kShareAll, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
  }

  const DWORD arm_err =
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false);
  if (arm_err == ERROR_NOTIFY_ENUM_DIR) {
    // The overflow was reported synchronously by the call itself.
    SUCCEED();
  } else {
    ASSERT_WIN32_ERROR_CODE(arm_err, ERROR_SUCCESS);
    DWORD bytes_returned = 0xFFFFFFFFu;
    NTSTATUS completion_status = STATUS_UNSUCCESSFUL;
    std::vector<NotifyRecord> ovf_events;
    const DWORD wait_err = watcher.Wait(timeout_ms, &ovf_events,
                                        &bytes_returned, &completion_status);
    if (wait_err == ERROR_NOTIFY_ENUM_DIR) {
      EXPECT_EQ(bytes_returned, 0u);
      EXPECT_TRUE(ovf_events.empty());
    } else {
      // STATUS_NOTIFY_ENUM_DIR has success severity, so GetOverlappedResult
      // reports ERROR_SUCCESS with 0 bytes transferred. Verify the raw
      // OVERLAPPED.Internal status so STATUS_SUCCESS or STATUS_NOTIFY_CLEANUP
      // cannot pass falsely.
      EXPECT_WIN32_ERROR_CODE(wait_err, ERROR_SUCCESS);
      EXPECT_EQ(bytes_returned, 0u);
      EXPECT_TRUE(ovf_events.empty());
      EXPECT_NT_STATUS(completion_status, STATUS_NOTIFY_ENUM_DIR);
    }
  }

  // Re-arming the watcher after overflow must resume normal event delivery.
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(ovf_dir, L"post.txt"), "ok"));
  std::vector<NotifyRecord> resumed_events;
  auto resumed_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &resumed_events, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_ADDED, L"post.txt");
      });
  EXPECT_WIN32_OK(resumed_res)
      << "Watcher failed to deliver post.txt after overflow recovery";
}

// Spec: Windows 10 1709+ ReadDirectoryChangesExW with ExtendedInformation
// delivers FileNotifyExtendedInfo carrying matching 64-bit FileId and attrs.
TEST_F(InfoQueriesTest, ReadDirectoryChangesExExtendedInfo) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);

  FnReadDirectoryChangesExW read_dir_changes_ex =
      ResolveReadDirectoryChangesExW();
  ASSERT_NE(read_dir_changes_ex, nullptr)
      << "ReadDirectoryChangesExW must be exported on Windows 10 1709+";

  const std::wstring watch_dir = TestPath(L"watch_ext");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring file_path = core::JoinPath(watch_dir, L"ext_notify.dat");

  constexpr DWORD kFilter =
      FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES |
      FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  watcher.EnableExtendedInfo(read_dir_changes_ex);
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(watcher.Arm(kFilter, /*watch_subtree=*/false),
                          ERROR_SUCCESS);

  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "hello-ext-notify"));

  auto expected_dir_id =
      core::QueryPathFileIndex(watch_dir, /*backup_semantics=*/true);
  ASSERT_WIN32_OK(expected_dir_id);
  auto fh = core::CreateWin32File(file_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  core::kShareAll, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);
  auto basic = core::QueryBasicInfo(fh.value->get());
  ASSERT_NT_SUCCESS(basic.status);
  auto expected_id = core::GetFileIndex(fh.value->get());
  ASSERT_WIN32_OK(expected_id);
  ASSERT_NE(*expected_id.value, 0ULL);
  fh.value->reset();

  std::vector<NotifyRecord> events;
  auto found_added = CollectUntil(
      &watcher, kFilter, /*watch_subtree=*/false, timeout_ms, &events,
      [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_ADDED, L"ext_notify.dat");
      });
  EXPECT_WIN32_OK(found_added)
      << "Waiting for FILE_ACTION_ADDED extended notification on "
         "ext_notify.dat";

  const NotifyRecord *rec =
      FindNotifyEvent(events, FILE_ACTION_ADDED, L"ext_notify.dat");
  if (rec != nullptr) {
    ExpectAddedNotifyMetadata(*rec, *basic.value, *expected_id.value,
                              *expected_dir_id.value);
  }
}

// Spec: [MS-FSA] "Server Requests Change Notifications for a Directory" /
// Win32 ReadDirectoryChangesW — unwatched filter events and subdirectory
// mutations under bWatchSubtree=FALSE do not fire while matching direct-child
// events do.
TEST_F(InfoQueriesTest, ReadDirectoryChangesFilterExclusionAndSubtreeFlag) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_exclusion");
  const std::wstring sub_dir = core::JoinPath(watch_dir, L"sub");
  const std::wstring target = core::JoinPath(watch_dir, L"target.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(target, "seed"));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);

  // 1. Attribute change must NOT trigger a FILE_NOTIFY_CHANGE_SIZE-only watch,
  // while a subsequent size change DOES trigger it.
  {
    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false),
        ERROR_SUCCESS);

    ASSERT_WIN32_TRUE(
        ::SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_HIDDEN));
    std::vector<NotifyRecord> unexpected;
    EXPECT_WIN32_ERROR_CODE(watcher.Wait(quiet_ms, &unexpected), ERROR_TIMEOUT);
    EXPECT_TRUE(unexpected.empty());

    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    {
      auto fh = core::CreateWin32File(target, GENERIC_WRITE, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(fh);
      // Grow past a 4 KiB cluster/page boundary for the positive filter-armed
      // control (sub-cluster size growth is covered separately by
      // ReadDirectoryChangesSizeFilter).
      const std::string grown(8192, 'S');
      ASSERT_WIN32_OK(
          core::WriteAllBytes(fh.value->get(), grown.data(), grown.size()));
      ASSERT_WIN32_TRUE(::FlushFileBuffers(fh.value->get()));
    }
    std::vector<NotifyRecord> size_events;
    auto size_res = CollectUntil(
        &watcher, FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false, timeout_ms,
        &size_events, [](const std::vector<NotifyRecord> &recs) {
          return HasNotifyEvent(recs, FILE_ACTION_MODIFIED, L"target.dat");
        });
    EXPECT_WIN32_OK(size_res) << "Waiting for active FILE_NOTIFY_CHANGE_SIZE";
  }

  // 2. Subdirectory creation must NOT trigger a bWatchSubtree=FALSE watch,
  // while a direct-child creation DOES trigger it.
  {
    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
        ERROR_SUCCESS);

    ASSERT_WIN32_OK(core::WriteFileContents(
        core::JoinPath(sub_dir, L"nested_ignored.txt"), "sub-only"));
    std::vector<NotifyRecord> unexpected;
    EXPECT_WIN32_ERROR_CODE(watcher.Wait(quiet_ms, &unexpected), ERROR_TIMEOUT);
    EXPECT_TRUE(unexpected.empty());

    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    ASSERT_WIN32_OK(core::WriteFileContents(
        core::JoinPath(watch_dir, L"direct_child.txt"), "direct"));
    std::vector<NotifyRecord> direct_events;
    auto direct_res = CollectUntil(
        &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
        timeout_ms, &direct_events, [](const std::vector<NotifyRecord> &recs) {
          return HasNotifyEvent(recs, FILE_ACTION_ADDED, L"direct_child.txt");
        });
    EXPECT_WIN32_OK(direct_res) << "Waiting for direct_child.txt add";
  }
}

// Spec: [MS-FSA] "Server Requests Change Notifications for a Directory" /
// Win32 ReadDirectoryChangesW — FileBasicInformation mutations fire only the
// notify filters matching the fields actually modified: SetFileAttributesW
// must not fire LAST_WRITE or CREATION, and SetFileTime must not fire
// ATTRIBUTES.
TEST_F(InfoQueriesTest, ReadDirectoryChangesBasicInfoFilterIsolation) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_basic_isolation");
  const std::wstring target = core::JoinPath(watch_dir, L"target.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(target, "seed"));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);

  // 1. SetFileAttributesW must NOT fire LAST_WRITE or CREATION, while a real
  // write sentinel proves the watch is active.
  {
    constexpr DWORD kTimeFilter =
        FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION;
    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(watcher.Arm(kTimeFilter, /*watch_subtree=*/false),
                            ERROR_SUCCESS);

    ASSERT_WIN32_TRUE(
        ::SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_HIDDEN));
    std::vector<NotifyRecord> unexpected;
    EXPECT_WIN32_ERROR_CODE(watcher.Wait(quiet_ms, &unexpected), ERROR_TIMEOUT);
    EXPECT_TRUE(unexpected.empty());

    ASSERT_WIN32_ERROR_CODE(watcher.Arm(kTimeFilter, /*watch_subtree=*/false),
                            ERROR_SUCCESS);
    ASSERT_NO_FATAL_FAILURE(
        WriteAndFlushExistingFile(target, "updated-for-last-write"));
    std::vector<NotifyRecord> sentinel_events;
    EXPECT_WIN32_OK(WaitForModifiedNotify(&watcher, kTimeFilter, timeout_ms,
                                          L"target.dat", &sentinel_events))
        << "Waiting for active LAST_WRITE sentinel on target.dat";
  }

  // 2. SetFileTime must NOT fire FILE_NOTIFY_CHANGE_ATTRIBUTES, while a real
  // attribute change sentinel proves the watch is active.
  {
    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_ATTRIBUTES, /*watch_subtree=*/false),
        ERROR_SUCCESS);

    const FILETIME ft_create = core::MakeUtcFileTime(2022, 6, 15, 12, 0, 0);
    const FILETIME ft_write = core::MakeUtcFileTime(2023, 7, 20, 14, 30, 0);
    {
      auto fh = core::CreateWin32File(
          target, FILE_WRITE_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(fh);
      ASSERT_WIN32_TRUE(::SetFileTime(fh.value->get(), &ft_create,
                                      /*lpLastAccessTime=*/nullptr, &ft_write));
    }
    std::vector<NotifyRecord> unexpected;
    EXPECT_WIN32_ERROR_CODE(watcher.Wait(quiet_ms, &unexpected), ERROR_TIMEOUT);
    EXPECT_TRUE(unexpected.empty());

    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_ATTRIBUTES, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    ASSERT_WIN32_TRUE(
        ::SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_ARCHIVE));
    std::vector<NotifyRecord> sentinel_events;
    EXPECT_WIN32_OK(
        WaitForModifiedNotify(&watcher, FILE_NOTIFY_CHANGE_ATTRIBUTES,
                              timeout_ms, L"target.dat", &sentinel_events))
        << "Waiting for active ATTRIBUTES sentinel on target.dat";
  }

  // 3. Each individual SetFileTime field notifies only its own timestamp filter
  // and does not trigger the other two timestamp filters.
  auto assert_single_time_isolated =
      [&](const char *label, const FILETIME *creation,
          const FILETIME *last_access, const FILETIME *last_write,
          DWORD expected_filter, DWORD silent_a, const char *silent_label_a,
          DWORD silent_b, const char *silent_label_b) {
        SCOPED_TRACE(label);
        AsyncDirWatcher w_pos;
        AsyncDirWatcher w_silent_a;
        AsyncDirWatcher w_silent_b;
        ASSERT_WIN32_ERROR_CODE(w_pos.Open(watch_dir), ERROR_SUCCESS);
        ASSERT_WIN32_ERROR_CODE(w_silent_a.Open(watch_dir), ERROR_SUCCESS);
        ASSERT_WIN32_ERROR_CODE(w_silent_b.Open(watch_dir), ERROR_SUCCESS);
        ASSERT_WIN32_ERROR_CODE(
            w_pos.Arm(expected_filter, /*watch_subtree=*/false), ERROR_SUCCESS);
        ASSERT_WIN32_ERROR_CODE(
            w_silent_a.Arm(silent_a, /*watch_subtree=*/false), ERROR_SUCCESS);
        ASSERT_WIN32_ERROR_CODE(
            w_silent_b.Arm(silent_b, /*watch_subtree=*/false), ERROR_SUCCESS);
        {
          auto fh = core::CreateWin32File(
              target, FILE_WRITE_ATTRIBUTES | SYNCHRONIZE, core::kShareAll,
              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
          ASSERT_WIN32_OK(fh);
          ASSERT_WIN32_TRUE(::SetFileTime(fh.value->get(), creation,
                                          last_access, last_write));
        }
        std::vector<NotifyRecord> recs;
        EXPECT_WIN32_OK(WaitForModifiedNotify(&w_pos, expected_filter,
                                              timeout_ms, L"target.dat", &recs))
            << label;
        AssertNoNotifyEvent(&w_silent_a, quiet_ms, silent_label_a);
        AssertNoNotifyEvent(&w_silent_b, quiet_ms, silent_label_b);
      };

  const FILETIME ft_c = core::MakeUtcFileTime(2021, 3, 1, 10, 0, 0);
  const FILETIME ft_a = core::MakeUtcFileTime(2021, 4, 2, 11, 0, 0);
  const FILETIME ft_w = core::MakeUtcFileTime(2021, 5, 3, 12, 0, 0);
  assert_single_time_isolated(
      "CreationTime only", &ft_c, nullptr, nullptr, FILE_NOTIFY_CHANGE_CREATION,
      FILE_NOTIFY_CHANGE_LAST_WRITE, "unexpected LAST_WRITE",
      FILE_NOTIFY_CHANGE_LAST_ACCESS, "unexpected LAST_ACCESS");
  assert_single_time_isolated(
      "LastAccessTime only", nullptr, &ft_a, nullptr,
      FILE_NOTIFY_CHANGE_LAST_ACCESS, FILE_NOTIFY_CHANGE_CREATION,
      "unexpected CREATION", FILE_NOTIFY_CHANGE_LAST_WRITE,
      "unexpected LAST_WRITE");
  assert_single_time_isolated(
      "LastWriteTime only", nullptr, nullptr, &ft_w,
      FILE_NOTIFY_CHANGE_LAST_WRITE, FILE_NOTIFY_CHANGE_CREATION,
      "unexpected CREATION", FILE_NOTIFY_CHANGE_LAST_ACCESS,
      "unexpected LAST_ACCESS");
}

// Spec: [MS-FSA] "Server Requests Change Notifications for a Directory" /
// Win32 ReadDirectoryChangesW — after a write handle closes and its
// FILE_NOTIFY_CHANGE_LAST_WRITE event is delivered, closing a read-only handle
// must not emit a spurious FILE_NOTIFY_CHANGE_LAST_WRITE notification.
TEST_F(InfoQueriesTest,
       ReadDirectoryChangesReadOnlyCloseAfterWriteNoSpuriousNotify) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_ro_close_after_write");
  const std::wstring target = core::JoinPath(watch_dir, L"target.dat");
  const std::wstring sentinel = core::JoinPath(watch_dir, L"sentinel.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(target, "seed"));
  ASSERT_WIN32_OK(core::WriteFileContents(sentinel, "sentinel"));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);

  // Keep a read-only handle open across the write so the FCB stays live (no
  // FCB recycle between the writer close and the reader close), then also open
  // and close a fresh read-only handle after the write completes.
  auto ro_overlapping =
      core::CreateWin32File(target, GENERIC_READ, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(ro_overlapping);

  {
    AsyncDirWatcher write_watcher;
    ASSERT_WIN32_ERROR_CODE(write_watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(write_watcher.Arm(FILE_NOTIFY_CHANGE_LAST_WRITE,
                                              /*watch_subtree=*/false),
                            ERROR_SUCCESS);
    ASSERT_NO_FATAL_FAILURE(
        WriteAndFlushExistingFile(target, "written-before-ro-close"));
    std::vector<NotifyRecord> write_events;
    ASSERT_WIN32_OK(
        WaitForModifiedNotify(&write_watcher, FILE_NOTIFY_CHANGE_LAST_WRITE,
                              timeout_ms, L"target.dat", &write_events))
        << "Waiting for initial FILE_ACTION_MODIFIED on target.dat";
  }

  // Fresh watcher starts with an empty notify queue after the writer closed.
  AsyncDirWatcher ro_watcher;
  ASSERT_WIN32_ERROR_CODE(ro_watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      ro_watcher.Arm(FILE_NOTIFY_CHANGE_LAST_WRITE, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  // Close the overlapping read-only handle and open/read/close a second
  // read-only handle; neither modifies the file.
  ro_overlapping.value->reset();
  {
    auto ro_after = core::CreateWin32File(target, GENERIC_READ, core::kShareAll,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(ro_after);
    auto data = core::ReadAllBytes(ro_after.value->get());
    ASSERT_WIN32_OK(data);
  }

  std::vector<NotifyRecord> unexpected;
  EXPECT_WIN32_ERROR_CODE(ro_watcher.Wait(quiet_ms, &unexpected),
                          ERROR_TIMEOUT);
  EXPECT_FALSE(HasNotifyEvent(unexpected, FILE_ACTION_MODIFIED, L"target.dat"))
      << "Spurious FILE_ACTION_MODIFIED on target.dat after read-only close";

  // Positive control: mutating sentinel.dat proves the watch is active and
  // delivers only sentinel.dat.
  ASSERT_WIN32_ERROR_CODE(
      ro_watcher.Arm(FILE_NOTIFY_CHANGE_LAST_WRITE, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(WriteAndFlushExistingFile(sentinel, "sentinel-ping"));
  std::vector<NotifyRecord> sentinel_events;
  EXPECT_WIN32_OK(
      WaitForModifiedNotify(&ro_watcher, FILE_NOTIFY_CHANGE_LAST_WRITE,
                            timeout_ms, L"sentinel.dat", &sentinel_events))
      << "Waiting for sentinel FILE_ACTION_MODIFIED on sentinel.dat";
  EXPECT_FALSE(
      HasNotifyEvent(sentinel_events, FILE_ACTION_MODIFIED, L"target.dat"));
}

// Spec: ReadDirectoryChangesW with FILE_NOTIFY_CHANGE_DIR_NAME reports
// FILE_ACTION_ADDED when a child directory is created.
TEST_F(InfoQueriesTest, ReadDirectoryChangesDirNameAdded) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_dir_added");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring child = core::JoinPath(watch_dir, L"sub_a");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_DIR_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_TRUE(::CreateDirectoryW(child.c_str(), nullptr));

  std::vector<NotifyRecord> add_recs;
  auto add_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_DIR_NAME, /*watch_subtree=*/false,
      timeout_ms, &add_recs, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_ADDED, L"sub_a");
      });
  EXPECT_WIN32_OK(add_res) << "Waiting for DIR_NAME ADDED";
}

// Spec: ReadDirectoryChangesW with FILE_NOTIFY_CHANGE_DIR_NAME reports
// FILE_ACTION_REMOVED when a child directory is removed.
TEST_F(InfoQueriesTest, ReadDirectoryChangesDirNameRemoved) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_dir_removed");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring child = core::JoinPath(watch_dir, L"sub_b");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(child.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_DIR_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_TRUE(::RemoveDirectoryW(child.c_str()));

  std::vector<NotifyRecord> rem_recs;
  auto rem_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_DIR_NAME, /*watch_subtree=*/false,
      timeout_ms, &rem_recs, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_REMOVED, L"sub_b");
      });
  EXPECT_WIN32_OK(rem_res) << "Waiting for DIR_NAME REMOVED";
}

// Spec: ReadDirectoryChangesW with FILE_NOTIFY_CHANGE_DIR_NAME reports paired
// FILE_ACTION_RENAMED_OLD_NAME and FILE_ACTION_RENAMED_NEW_NAME records when a
// child directory is renamed in place.
TEST_F(InfoQueriesTest, ReadDirectoryChangesDirNameRenamed) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_dir_renamed");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring dir1 = core::JoinPath(watch_dir, L"sub_a");
  const std::wstring dir2 = core::JoinPath(watch_dir, L"sub_b");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir1.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_DIR_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_TRUE(::MoveFileExW(dir1.c_str(), dir2.c_str(), 0));

  std::vector<NotifyRecord> ren_recs;
  auto ren_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_DIR_NAME, /*watch_subtree=*/false,
      timeout_ms, &ren_recs, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_RENAMED_OLD_NAME, L"sub_a") &&
               HasNotifyEvent(recs, FILE_ACTION_RENAMED_NEW_NAME, L"sub_b");
      });
  EXPECT_WIN32_OK(ren_res) << "Waiting for DIR_NAME RENAMED pair";
  ExpectOrderedRenamePair(ren_recs, L"sub_a", L"sub_b");
}

// Spec: ReadDirectoryChangesW with FILE_NOTIFY_CHANGE_SECURITY reports
// FILE_ACTION_MODIFIED when a direct child's DACL is replaced.
TEST_F(InfoQueriesTest, ReadDirectoryChangesSecurityFilter) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);

  const std::wstring watch_dir = TestPath(L"watch_security");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring sec_file = core::JoinPath(watch_dir, L"sec_target.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(sec_file, "sec-notify"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_SECURITY, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  auto set_dacl = core::SetFileSddl(sec_file, DACL_SECURITY_INFORMATION,
                                    L"D:P(A;;FA;;;WD)");
  ASSERT_WIN32_OK(set_dacl);

  std::vector<NotifyRecord> sec_recs;
  auto sec_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_SECURITY, /*watch_subtree=*/false,
      timeout_ms, &sec_recs, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_MODIFIED, L"sec_target.dat");
      });
  EXPECT_WIN32_OK(sec_res) << "Waiting for FILE_NOTIFY_CHANGE_SECURITY";
}

// Spec: a recursive ReadDirectoryChangesW watch reports a move between two
// child directories as FILE_ACTION_REMOVED from the source directory plus
// FILE_ACTION_ADDED in the destination directory, never as a
// RENAMED_OLD_NAME/RENAMED_NEW_NAME pair.
TEST_F(InfoQueriesTest, ReadDirectoryChangesCrossDirectoryMove) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_cross_move");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring dir_a = core::JoinPath(watch_dir, L"move_a");
  const std::wstring dir_b = core::JoinPath(watch_dir, L"move_b");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_b.c_str(), nullptr));
  const std::wstring src = core::JoinPath(dir_a, L"cross.dat");
  const std::wstring dst = core::JoinPath(dir_b, L"cross.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "cross-dir"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::MoveFileExW(src.c_str(), dst.c_str(), 0));
  std::vector<NotifyRecord> move_recs;
  auto move_res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true,
      timeout_ms, &move_recs, [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_REMOVED,
                              L"move_a\\cross.dat") &&
               HasNotifyEvent(recs, FILE_ACTION_ADDED, L"move_b\\cross.dat");
      });
  EXPECT_WIN32_OK(move_res) << "Waiting for cross-directory REMOVED+ADDED";
  EXPECT_FALSE(HasNotifyEvent(move_recs, FILE_ACTION_RENAMED_OLD_NAME,
                              L"move_a\\cross.dat"));
  EXPECT_FALSE(HasNotifyEvent(move_recs, FILE_ACTION_RENAMED_NEW_NAME,
                              L"move_b\\cross.dat"));
}

// Spec: CancelIoEx aborts a pending ReadDirectoryChangesW request, which
// completes with ERROR_OPERATION_ABORTED.
TEST_F(InfoQueriesTest, ReadDirectoryChangesCancelIoEx) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_cancel");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  auto cancel_res = watcher.CancelAndAwaitResult();
  EXPECT_FALSE(cancel_res);
  EXPECT_WIN32_ERROR_CODE(cancel_res.error, ERROR_OPERATION_ABORTED);
}

// Spec: closing the directory handle completes its pending change-notify
// request with STATUS_NOTIFY_CLEANUP (Win32 ERROR_NOTIFY_CLEANUP) and no
// records. STATUS_NOTIFY_CLEANUP has success severity, so the raw completion
// status is read from the OVERLAPPED instead of GetOverlappedResult.
TEST_F(InfoQueriesTest,
       ReadDirectoryChangesHandleCloseCompletesWithNotifyCleanup) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_cleanup");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  NTSTATUS completion_status = STATUS_UNSUCCESSFUL;
  ULONG_PTR completion_bytes = static_cast<ULONG_PTR>(-1);
  ASSERT_WIN32_ERROR_CODE(
      watcher.CloseHandleAndAwaitCompletion(timeout_ms, &completion_status,
                                            &completion_bytes),
      ERROR_SUCCESS);
  EXPECT_NT_STATUS(completion_status, STATUS_NOTIFY_CLEANUP);
  EXPECT_EQ(completion_bytes, ULONG_PTR{0});
}

// Spec: marking the watched directory itself for deletion completes its
// pending change-notify request with STATUS_DELETE_PENDING (Win32
// ERROR_ACCESS_DENIED) while the watching handle is still open.
TEST_F(InfoQueriesTest,
       ReadDirectoryChangesWatchedDirectoryDeletePendingCompletesWatch) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_deleted");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  // Classic (non-POSIX) delete disposition through a second handle: the
  // directory stays delete-pending until the watcher's handle closes.
  auto del_h =
      core::CreateWin32File(watch_dir, DELETE | SYNCHRONIZE, core::kShareAll,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(del_h);
  ASSERT_NT_SUCCESS(
      core::SetDisposition(del_h.value->get(), /*delete_file=*/true).status);

  std::vector<NotifyRecord> recs;
  DWORD bytes_returned = 0xFFFFFFFFu;
  NTSTATUS completion_status = STATUS_UNSUCCESSFUL;
  EXPECT_WIN32_ERROR_CODE(
      watcher.Wait(timeout_ms, &recs, &bytes_returned, &completion_status),
      ERROR_ACCESS_DENIED);
  EXPECT_NT_STATUS(completion_status, STATUS_DELETE_PENDING);
  EXPECT_EQ(bytes_returned, 0u);
  EXPECT_TRUE(recs.empty());
}

// Spec: ReadDirectoryChangesW with FILE_NOTIFY_CHANGE_STREAM_NAME reports
// FILE_ACTION_ADDED_STREAM when a named stream is created on a direct child.
TEST_F(InfoQueriesTest, ReadDirectoryChangesStreamNameAddedStream) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring watch_dir = TestPath(L"watch_stream_add");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring host = core::JoinPath(watch_dir, L"host.txt");
  ASSERT_WIN32_OK(core::WriteFileContents(host, "host"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(kFileNotifyChangeStreamName, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  {
    auto sh =
        core::CreateWin32File(host + L":side", GENERIC_WRITE, core::kShareAll,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(sh);
  }

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, kFileNotifyChangeStreamName, /*watch_subtree=*/false,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasStreamNotifyEvent(r, kFileActionAddedStream, L"host.txt",
                                    L"side");
      });
  EXPECT_WIN32_OK(res) << "Waiting for FILE_ACTION_ADDED_STREAM on host.txt";
}

// Note: Real Windows 11 NTFS does not deliver FILE_ACTION_REMOVED_STREAM via
// ReadDirectoryChangesW when deleting an alternate data stream (whether via
// DeleteFileW, FileDispositionInformation, or FILE_FLAG_DELETE_ON_CLOSE), so
// stream-removal notification is intentionally not asserted here.

// Spec: ReadDirectoryChangesW with FILE_NOTIFY_CHANGE_STREAM_SIZE |
// FILE_NOTIFY_CHANGE_STREAM_WRITE reports FILE_ACTION_MODIFIED_STREAM after an
// existing named stream of a direct child is extended and its handle closed.
TEST_F(InfoQueriesTest, ReadDirectoryChangesStreamSizeWriteModifiedStream) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring watch_dir = TestPath(L"watch_stream_modify");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring host = core::JoinPath(watch_dir, L"host.txt");
  const std::wstring stream = host + L":side";
  ASSERT_WIN32_OK(core::WriteFileContents(host, "host"));
  ASSERT_WIN32_OK(core::WriteFileContents(stream, "side"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  constexpr DWORD kFilter =
      kFileNotifyChangeStreamSize | kFileNotifyChangeStreamWrite;
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(watcher.Arm(kFilter, /*watch_subtree=*/false),
                          ERROR_SUCCESS);
  {
    auto sh = core::CreateWin32File(stream, GENERIC_WRITE, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(sh);
    const std::string grown(256, 'S');
    ASSERT_WIN32_OK(
        core::WriteAllBytes(sh.value->get(), grown.data(), grown.size()));
    ASSERT_WIN32_TRUE(::FlushFileBuffers(sh.value->get()));
  }

  std::vector<NotifyRecord> recs;
  auto res =
      CollectUntil(&watcher, kFilter, /*watch_subtree=*/false, timeout_ms,
                   &recs, [](const std::vector<NotifyRecord> &r) {
                     return HasStreamNotifyEvent(r, kFileActionModifiedStream,
                                                 L"host.txt", L"side");
                   });
  EXPECT_WIN32_OK(res) << "Waiting for FILE_ACTION_MODIFIED_STREAM on host.txt";
}

// Spec: Win32 ReadDirectoryChangesW -- watching FILE_NOTIFY_CHANGE_STREAM_SIZE
// alone reports FILE_ACTION_MODIFIED_STREAM when an alternate data stream
// grows by less than 4 KiB (4 -> 256 bytes).
TEST_F(InfoQueriesTest, ReadDirectoryChangesStreamSizeFilterSubCluster) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring watch_dir = TestPath(L"watch_stream_size_small");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring host = core::JoinPath(watch_dir, L"host.txt");
  const std::wstring stream = host + L":side";
  ASSERT_WIN32_OK(core::WriteFileContents(host, "host"));
  ASSERT_WIN32_OK(core::WriteFileContents(stream, "side"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(kFileNotifyChangeStreamSize, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(
      WriteAndFlushExistingFile(stream, std::string(256, 'S')));

  std::vector<NotifyRecord> recs;
  EXPECT_WIN32_OK(CollectUntil(
      &watcher, kFileNotifyChangeStreamSize, /*watch_subtree=*/false,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasStreamNotifyEvent(r, kFileActionModifiedStream, L"host.txt",
                                    L"side");
      }));
}

// Spec: Win32 ReadDirectoryChangesW -- watching FILE_NOTIFY_CHANGE_STREAM_SIZE
// alone reports FILE_ACTION_MODIFIED_STREAM when an alternate data stream
// grows past 4 KiB (4 -> 8192 bytes).
TEST_F(InfoQueriesTest, ReadDirectoryChangesStreamSizeFilterAbove4KiB) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring watch_dir = TestPath(L"watch_stream_size_large");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring host = core::JoinPath(watch_dir, L"host.txt");
  const std::wstring stream = host + L":side";
  ASSERT_WIN32_OK(core::WriteFileContents(host, "host"));
  ASSERT_WIN32_OK(core::WriteFileContents(stream, "side"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(kFileNotifyChangeStreamSize, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(
      WriteAndFlushExistingFile(stream, std::string(8192, 'S')));

  std::vector<NotifyRecord> recs;
  EXPECT_WIN32_OK(CollectUntil(
      &watcher, kFileNotifyChangeStreamSize, /*watch_subtree=*/false,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasStreamNotifyEvent(r, kFileActionModifiedStream, L"host.txt",
                                    L"side");
      }));
}

// Spec: Win32 ReadDirectoryChangesW -- watching FILE_NOTIFY_CHANGE_STREAM_WRITE
// alone reports FILE_ACTION_MODIFIED_STREAM on a same-size stream overwrite.
TEST_F(InfoQueriesTest, ReadDirectoryChangesStreamWriteFilterSameSize) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring watch_dir = TestPath(L"watch_stream_write_same");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring host = core::JoinPath(watch_dir, L"host.txt");
  const std::wstring stream = host + L":side";
  ASSERT_WIN32_OK(core::WriteFileContents(host, "host"));
  ASSERT_WIN32_OK(core::WriteFileContents(stream, "side"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(kFileNotifyChangeStreamWrite, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(WriteAndFlushExistingFile(stream, "SIDE"));

  std::vector<NotifyRecord> recs;
  EXPECT_WIN32_OK(CollectUntil(
      &watcher, kFileNotifyChangeStreamWrite, /*watch_subtree=*/false,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasStreamNotifyEvent(r, kFileActionModifiedStream, L"host.txt",
                                    L"side");
      }));
}

// Spec: [MS-FSA] 2.1.5.1.2.1 / Win32 ReadDirectoryChangesW -- overwriting an
// existing file via CREATE_ALWAYS, TRUNCATE_EXISTING, or NtCreateFile with
// FILE_SUPERSEDE delivers FILE_ACTION_MODIFIED (not FILE_ACTION_ADDED).
TEST_F(InfoQueriesTest, ReadDirectoryChangesOverwriteAndSupersede) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_overwrite");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring target = core::JoinPath(watch_dir, L"target.dat");
  const std::string seed(8192, 'A');
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);

  auto verify_overwrite_filters = [&](const char *label, auto &&op) {
    SCOPED_TRACE(label);
    ASSERT_WIN32_OK(core::WriteFileContents(target, seed));
    AsyncDirWatcher w_lw;
    AsyncDirWatcher w_size;
    AsyncDirWatcher w_name;
    ASSERT_WIN32_ERROR_CODE(w_lw.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(w_size.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(w_name.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        w_lw.Arm(FILE_NOTIFY_CHANGE_LAST_WRITE, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        w_size.Arm(FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        w_name.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    ASSERT_NO_FATAL_FAILURE(op());
    std::vector<NotifyRecord> lw_recs;
    std::vector<NotifyRecord> size_recs;
    EXPECT_WIN32_OK(WaitForModifiedNotify(&w_lw, FILE_NOTIFY_CHANGE_LAST_WRITE,
                                          timeout_ms, L"target.dat", &lw_recs))
        << label << " (LAST_WRITE)";
    EXPECT_WIN32_OK(WaitForModifiedNotify(&w_size, FILE_NOTIFY_CHANGE_SIZE,
                                          timeout_ms, L"target.dat",
                                          &size_recs))
        << label << " (SIZE)";
    EXPECT_FALSE(HasNotifyEvent(lw_recs, FILE_ACTION_ADDED, L"target.dat"))
        << label << " (LAST_WRITE)";
    EXPECT_FALSE(HasNotifyEvent(size_recs, FILE_ACTION_ADDED, L"target.dat"))
        << label << " (SIZE)";
    AssertNoNotifyEvent(&w_name, quiet_ms, label);
  };

  // 1. CREATE_ALWAYS (FILE_OVERWRITE_IF).
  verify_overwrite_filters("CREATE_ALWAYS overwrite", [&]() {
    auto fh = core::CreateWin32File(target, GENERIC_WRITE, core::kShareAll,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
  });

  // 2. TRUNCATE_EXISTING (FILE_OVERWRITE) under FILE_NOTIFY_CHANGE_SIZE alone.
  ASSERT_WIN32_OK(core::WriteFileContents(target, seed));
  {
    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    auto fh = core::CreateWin32File(target, GENERIC_WRITE, core::kShareAll,
                                    TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
    fh.value->reset();
    std::vector<NotifyRecord> recs;
    EXPECT_WIN32_OK(WaitForModifiedNotify(&watcher, FILE_NOTIFY_CHANGE_SIZE,
                                          timeout_ms, L"target.dat", &recs))
        << "TRUNCATE_EXISTING overwrite";
  }

  // 3. NtCreateFile with FILE_SUPERSEDE.
  verify_overwrite_filters("FILE_SUPERSEDE create", [&]() {
    auto fh = core::NtCreateFilePath(
        TestNtPath(L"watch_overwrite\\target.dat"),
        DELETE | FILE_WRITE_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileSupersede,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
    ASSERT_NT_SUCCESS(fh.status);
    ASSERT_EQ(fh.information, nt::kFileSuperseded);
  });
}

// Spec: [MS-FSA] 2.1.5.15.1 / 2.1.5.15.6 / Win32 ReadDirectoryChangesW --
// shrinking or extending a file via FileEndOfFileInformation or resizing its
// allocation via FileAllocationInformation reports FILE_ACTION_MODIFIED under
// FILE_NOTIFY_CHANGE_SIZE.
TEST_F(InfoQueriesTest, ReadDirectoryChangesSetEndOfFileAndAllocationSize) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_set_size");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring target = core::JoinPath(watch_dir, L"sized.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(target, std::string(8192, 'B')));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  auto run_size_op = [&](const char *label, auto &&op) {
    SCOPED_TRACE(label);
    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    {
      auto fh = core::CreateWin32File(target, GENERIC_WRITE, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(fh);
      ASSERT_NT_SUCCESS(op(fh.value->get()).status);
    }
    std::vector<NotifyRecord> recs;
    EXPECT_WIN32_OK(WaitForModifiedNotify(&watcher, FILE_NOTIFY_CHANGE_SIZE,
                                          timeout_ms, L"sized.dat", &recs))
        << label;
  };

  run_size_op("SetEndOfFile shrink 8192 -> 1024",
              [](HANDLE h) { return core::SetEndOfFileNt(h, 1024); });
  run_size_op("SetEndOfFile extend 1024 -> 16384",
              [](HANDLE h) { return core::SetEndOfFileNt(h, 16384); });
  run_size_op("SetAllocationSize extend -> 65536",
              [](HANDLE h) { return core::SetAllocationSizeNt(h, 65536); });
  run_size_op("SetAllocationSize shrink -> 8192",
              [](HANDLE h) { return core::SetAllocationSizeNt(h, 8192); });
}

// Spec: Win32 ReadDirectoryChangesW -- setting EndOfFile or AllocationSize to
// its already-current value emits no FILE_NOTIFY_CHANGE_SIZE notification,
// while changing EndOfFile afterward does.
TEST_F(InfoQueriesTest, ReadDirectoryChangesNoOpSetSizeSilent) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_noop_set_size");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring target = core::JoinPath(watch_dir, L"noop.dat");
  auto fh =
      core::CreateWin32File(target, GENERIC_READ | GENERIC_WRITE,
                            core::kShareAll, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);
  auto info = core::GetByHandleInfo(fh.value->get());
  ASSERT_WIN32_OK(info);
  if ((info.value->dwFileAttributes & FILE_ATTRIBUTE_COMPRESSED) != 0) {
    ASSERT_WIN32_OK(
        core::SetCompressionState(fh.value->get(), COMPRESSION_FORMAT_NONE));
  }
  constexpr int64_t kInitialSize = 8192;
  ASSERT_NT_SUCCESS(core::SetEndOfFileNt(fh.value->get(), kInitialSize).status);
  auto std_info = core::QueryStandardInfo(fh.value->get());
  ASSERT_NT_SUCCESS(std_info.status);
  const int64_t current_alloc = std_info.value->allocation_size.QuadPart;

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);

  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_NT_SUCCESS(core::SetEndOfFileNt(fh.value->get(), kInitialSize).status);
  AssertNoNotifyEvent(
      &watcher, quiet_ms,
      "No-op SetEndOfFile should not emit FILE_NOTIFY_CHANGE_SIZE");

  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_NT_SUCCESS(
      core::SetAllocationSizeNt(fh.value->get(), current_alloc).status);
  AssertNoNotifyEvent(
      &watcher, quiet_ms,
      "No-op SetAllocationSize should not emit FILE_NOTIFY_CHANGE_SIZE");

  // Positive control: extending EndOfFile fires FILE_NOTIFY_CHANGE_SIZE.
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_NT_SUCCESS(
      core::SetEndOfFileNt(fh.value->get(), kInitialSize * 2).status);
  fh.value->reset();
  std::vector<NotifyRecord> recs;
  EXPECT_WIN32_OK(WaitForModifiedNotify(&watcher, FILE_NOTIFY_CHANGE_SIZE,
                                        timeout_ms, L"noop.dat", &recs));
}

// Spec: [MS-FSA] 2.1.5.15.2 / Win32 ReadDirectoryChangesW -- setting
// FileBasicInformation with all-zero (no-change) fields on a file or directory
// emits no change notifications, while a subsequent real attribute change does
// (note: NTFS does notify when unchanged non-zero fields are written, so only
// the all-zero no-op sentinel is asserted here) (#1175).
TEST_F(InfoQueriesTest, ReadDirectoryChangesNoOpBasicInfoSilent) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_noop_basic_info");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring target_file = core::JoinPath(watch_dir, L"noop.dat");
  const std::wstring target_dir = core::JoinPath(watch_dir, L"noop_dir");
  ASSERT_WIN32_OK(core::WriteFileContents(target_file, "seed"));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(target_dir.c_str(), nullptr));

  constexpr DWORD kBasicFilter =
      FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_LAST_WRITE |
      FILE_NOTIFY_CHANGE_LAST_ACCESS | FILE_NOTIFY_CHANGE_CREATION;
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);

  auto check_noop = [&](const std::wstring &path, const wchar_t *leaf,
                        DWORD open_flags) {
    auto fh = core::CreateWin32File(
        path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
        core::kShareAll, OPEN_EXISTING, open_flags);
    ASSERT_WIN32_OK(fh);
    auto cur = core::QueryBasicInfo(fh.value->get());
    ASSERT_NT_STATUS(cur.status, STATUS_SUCCESS);

    nt::FileBasicInfo zero{};
    ASSERT_WIN32_ERROR_CODE(watcher.Arm(kBasicFilter, /*watch_subtree=*/false),
                            ERROR_SUCCESS);
    ASSERT_NT_SUCCESS(core::SetBasicInfo(fh.value->get(), zero).status);
    AssertNoNotifyEvent(&watcher, quiet_ms,
                        "All-zero FileBasicInformation should be silent");

    nt::FileBasicInfo changed{};
    changed.file_attributes =
        (cur.value->file_attributes & ~FILE_ATTRIBUTE_NORMAL) |
        FILE_ATTRIBUTE_HIDDEN;
    ASSERT_WIN32_ERROR_CODE(watcher.Arm(kBasicFilter, /*watch_subtree=*/false),
                            ERROR_SUCCESS);
    ASSERT_NT_SUCCESS(core::SetBasicInfo(fh.value->get(), changed).status);
    std::vector<NotifyRecord> recs;
    EXPECT_WIN32_OK(
        WaitForModifiedNotify(&watcher, kBasicFilter, timeout_ms, leaf, &recs));
  };

  ASSERT_NO_FATAL_FAILURE(
      check_noop(target_file, L"noop.dat", FILE_ATTRIBUTE_NORMAL));
  ASSERT_NO_FATAL_FAILURE(
      check_noop(target_dir, L"noop_dir", FILE_FLAG_BACKUP_SEMANTICS));
}

// Spec: Win32 ReadDirectoryChangesW -- changing EndOfFile via
// FileEndOfFileInformation reports FILE_ACTION_MODIFIED under
// FILE_NOTIFY_CHANGE_LAST_WRITE.
TEST_F(InfoQueriesTest, ReadDirectoryChangesSetEndOfFileEmitsLastWrite) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_eof_last_write");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring target = core::JoinPath(watch_dir, L"eof_lw.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(target, std::string(8192, 'B')));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_LAST_WRITE, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  {
    auto fh = core::CreateWin32File(target, GENERIC_WRITE, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
    ASSERT_NT_SUCCESS(core::SetEndOfFileNt(fh.value->get(), 4096).status);
  }

  std::vector<NotifyRecord> recs;
  EXPECT_WIN32_OK(WaitForModifiedNotify(&watcher, FILE_NOTIFY_CHANGE_LAST_WRITE,
                                        timeout_ms, L"eof_lw.dat", &recs));
}

// Spec: [MS-FSA] 2.1.5.15.14 / SetFileValidData / Win32 ReadDirectoryChangesW
// -- extending valid data length up to the existing EndOfFile does not change
// file size and must not emit FILE_NOTIFY_CHANGE_SIZE (verified on NTFS), while
// a subsequent SetEndOfFile extension does.
TEST_F(InfoQueriesTest, ReadDirectoryChangesSetValidDataLengthNoSizeNotify) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_LOCAL_VOLUME();

  core::ScopedPrivilege manage_vol(SE_MANAGE_VOLUME_NAME, true);
  if (!manage_vol) {
    RecordSkipCategory("privilege");
    GTEST_SKIP() << "SeManageVolumePrivilege unavailable: "
                 << core::FormatWin32Error(manage_vol.error());
  }

  const std::wstring watch_dir = TestPath(L"watch_vdl");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring target = core::JoinPath(watch_dir, L"vdl.dat");
  auto fh =
      core::CreateWin32File(target, GENERIC_READ | GENERIC_WRITE,
                            core::kShareAll, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);
  auto info = core::GetByHandleInfo(fh.value->get());
  ASSERT_WIN32_OK(info);
  if ((info.value->dwFileAttributes & FILE_ATTRIBUTE_COMPRESSED) != 0) {
    ASSERT_WIN32_OK(
        core::SetCompressionState(fh.value->get(), COMPRESSION_FORMAT_NONE));
  }
  constexpr LONGLONG kSize = 65536;
  ASSERT_NT_SUCCESS(core::SetEndOfFileNt(fh.value->get(), kSize).status);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::SetFileValidData(fh.value->get(), kSize));
  AssertNoNotifyEvent(
      &watcher, quiet_ms,
      "SetFileValidData should not emit FILE_NOTIFY_CHANGE_SIZE");

  // Positive control: extending EndOfFile on the same handle fires SIZE.
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_SIZE, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_NT_SUCCESS(core::SetEndOfFileNt(fh.value->get(), kSize * 2).status);
  fh.value->reset();

  std::vector<NotifyRecord> recs;
  EXPECT_WIN32_OK(WaitForModifiedNotify(&watcher, FILE_NOTIFY_CHANGE_SIZE,
                                        timeout_ms, L"vdl.dat", &recs))
      << "Waiting for FILE_NOTIFY_CHANGE_SIZE sentinel after SetEndOfFile";
}

// Spec: [MS-FSA] 2.1.5.15.12 / Win32 ReadDirectoryChangesW -- replacing an
// existing sibling file with MoveFileExW(MOVEFILE_REPLACE_EXISTING) emits
// FILE_ACTION_REMOVED for the displaced target plus paired RENAMED_OLD_NAME
// and RENAMED_NEW_NAME records for the source and destination.
// OS-build threshold provenance: Windows Server 2016 (build 14393) ntfs.sys
// times out waiting for FILE_ACTION_REMOVED on the displaced target, whereas
// Server 2019 (build 17763) and later emit it (intermediate Win10 builds
// 15063-17134 are untested, so gate at kBuildWin10_1809).
TEST_F(InfoQueriesTest, ReadDirectoryChangesRenameReplaceExistingTarget) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);

  const std::wstring watch_dir = TestPath(L"watch_rename_replace");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring src = core::JoinPath(watch_dir, L"src.txt");
  const std::wstring dst = core::JoinPath(watch_dir, L"dst.txt");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "source"));
  ASSERT_WIN32_OK(core::WriteFileContents(dst, "target"));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(
      ::MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING));

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_REMOVED, L"dst.txt") &&
               HasNotifyEvent(r, FILE_ACTION_RENAMED_OLD_NAME, L"src.txt") &&
               HasNotifyEvent(r, FILE_ACTION_RENAMED_NEW_NAME, L"dst.txt");
      });
  EXPECT_WIN32_OK(res)
      << "Waiting for REMOVED(dst.txt) + RENAMED_OLD(src.txt) + "
         "RENAMED_NEW(dst.txt)";
  ExpectOrderedRenamePair(recs, L"src.txt", L"dst.txt", /*exact_case=*/false,
                          /*allow_removed_target=*/true);
}

// Spec: [MS-FSA] 2.1.5.15.12 / Win32 ReadDirectoryChangesW -- a recursive watch
// over a cross-directory MoveFileExW(MOVEFILE_REPLACE_EXISTING) reports
// FILE_ACTION_REMOVED for the displaced destination and the source plus
// FILE_ACTION_ADDED at the destination.
// OS-build threshold provenance: Windows Server 2016 (build 14393) ntfs.sys
// times out waiting for FILE_ACTION_REMOVED on the displaced target, whereas
// Server 2019 (build 17763) and later emit it.
TEST_F(InfoQueriesTest,
       ReadDirectoryChangesCrossDirRenameReplaceExistingTarget) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1809);

  const std::wstring watch_dir = TestPath(L"watch_cross_replace");
  const std::wstring dir_a = core::JoinPath(watch_dir, L"a");
  const std::wstring dir_b = core::JoinPath(watch_dir, L"b");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_b.c_str(), nullptr));
  const std::wstring src = core::JoinPath(dir_a, L"src.txt");
  const std::wstring dst = core::JoinPath(dir_b, L"dst.txt");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "source"));
  ASSERT_WIN32_OK(core::WriteFileContents(dst, "target"));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(
      ::MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING));

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_REMOVED, L"b\\dst.txt") &&
               HasNotifyEvent(r, FILE_ACTION_REMOVED, L"a\\src.txt") &&
               HasNotifyEvent(r, FILE_ACTION_ADDED, L"b\\dst.txt");
      });
  EXPECT_WIN32_OK(res)
      << "Waiting for REMOVED(b\\dst.txt), REMOVED(a\\src.txt), and "
         "ADDED(b\\dst.txt)";
  EXPECT_FALSE(
      HasNotifyEvent(recs, FILE_ACTION_RENAMED_OLD_NAME, L"a\\src.txt"));
  EXPECT_FALSE(
      HasNotifyEvent(recs, FILE_ACTION_RENAMED_NEW_NAME, L"b\\dst.txt"));
}

// Spec: [MS-FSA] 2.1.5.15.12 / Win32 ReadDirectoryChangesW -- a case-only file
// rename delivers FILE_ACTION_RENAMED_OLD_NAME and FILE_ACTION_RENAMED_NEW_NAME
// carrying the exact old and new UTF-16 casing.
TEST_F(InfoQueriesTest, ReadDirectoryChangesCaseOnlyRename) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_FS_CAPABILITY(FsCapability::kCasePreservedNames);

  const std::wstring watch_dir = TestPath(L"watch_case_rename");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring lower = core::JoinPath(watch_dir, L"mixedname.txt");
  const std::wstring upper = core::JoinPath(watch_dir, L"MixedName.TXT");
  ASSERT_WIN32_OK(core::WriteFileContents(lower, "case"));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::MoveFileExW(lower.c_str(), upper.c_str(), 0));

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasExactCaseNotifyEvent(r, FILE_ACTION_RENAMED_OLD_NAME,
                                       L"mixedname.txt") &&
               HasExactCaseNotifyEvent(r, FILE_ACTION_RENAMED_NEW_NAME,
                                       L"MixedName.TXT");
      });
  EXPECT_WIN32_OK(res) << "Waiting for exact-case RENAMED_OLD/NEW pair";
  ExpectOrderedRenamePair(recs, L"mixedname.txt", L"MixedName.TXT",
                          /*exact_case=*/true, /*allow_removed_target=*/true);
}

// Spec: [MS-FSA] 2.1.5.15.12 / Win32 ReadDirectoryChangesW -- a case-only
// rename issued with non-canonical source path casing still reports the
// canonical on-disk name in FILE_ACTION_RENAMED_OLD_NAME.
TEST_F(InfoQueriesTest, ReadDirectoryChangesCaseOnlyRenameWrongSourceCase) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_FS_CAPABILITY(FsCapability::kCasePreservedNames);

  const std::wstring watch_dir = TestPath(L"watch_case_rename_wrong_src");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring canonical = core::JoinPath(watch_dir, L"mixedname.txt");
  const std::wstring wrong_src = core::JoinPath(watch_dir, L"MIXEDNAME.TXT");
  const std::wstring target = core::JoinPath(watch_dir, L"MixedName.TXT");
  ASSERT_WIN32_OK(core::WriteFileContents(canonical, "case"));
  const auto probe = core::QueryWin32Attributes(wrong_src);
  if (!probe && probe.error == ERROR_FILE_NOT_FOUND) {
    RecordSkipCategory("volume_policy");
    GTEST_SKIP() << "Requires a case-insensitive test directory.";
  }
  ASSERT_WIN32_OK(probe);

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::MoveFileExW(wrong_src.c_str(), target.c_str(), 0));

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_RENAMED_OLD_NAME,
                              L"mixedname.txt") &&
               HasNotifyEvent(r, FILE_ACTION_RENAMED_NEW_NAME,
                              L"MixedName.TXT");
      });
  ASSERT_WIN32_OK(res) << "Waiting for RENAMED_OLD/NEW pair: "
                       << FormatNotifyRecords(recs);
  EXPECT_TRUE(HasExactCaseNotifyEvent(recs, FILE_ACTION_RENAMED_OLD_NAME,
                                      L"mixedname.txt"))
      << "Observed records: " << FormatNotifyRecords(recs);
  EXPECT_TRUE(HasExactCaseNotifyEvent(recs, FILE_ACTION_RENAMED_NEW_NAME,
                                      L"MixedName.TXT"))
      << "Observed records: " << FormatNotifyRecords(recs);
  ExpectOrderedRenamePair(recs, L"mixedname.txt", L"MixedName.TXT",
                          /*exact_case=*/true, /*allow_removed_target=*/true);
}

// Spec: [MS-FSA] 2.1.5.15.12 / Win32 ReadDirectoryChangesW -- a recursive watch
// reports an in-subdirectory rename with subtree-relative paths for both
// FILE_ACTION_RENAMED_OLD_NAME and FILE_ACTION_RENAMED_NEW_NAME.
TEST_F(InfoQueriesTest, ReadDirectoryChangesSubtreeRenameInChildDir) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_sub_rename");
  const std::wstring sub = core::JoinPath(watch_dir, L"sub");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));
  const std::wstring old_path = core::JoinPath(sub, L"old.txt");
  const std::wstring new_path = core::JoinPath(sub, L"new.txt");
  ASSERT_WIN32_OK(core::WriteFileContents(old_path, "nested"));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::MoveFileExW(old_path.c_str(), new_path.c_str(), 0));

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_RENAMED_OLD_NAME,
                              L"sub\\old.txt") &&
               HasNotifyEvent(r, FILE_ACTION_RENAMED_NEW_NAME, L"sub\\new.txt");
      });
  EXPECT_WIN32_OK(res) << "Waiting for subtree RENAMED_OLD/NEW pair";
  ExpectOrderedRenamePair(recs, L"sub\\old.txt", L"sub\\new.txt");
}

// Spec: [MS-FSA] 2.1.5.15.12 / Win32 ReadDirectoryChangesW -- moving a child
// directory across parent folders under a recursive FILE_NOTIFY_CHANGE_DIR_NAME
// watch reports REMOVED and ADDED rather than a RENAMED pair.
TEST_F(InfoQueriesTest, ReadDirectoryChangesCrossDirectoryDirMove) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_cross_dir_move");
  const std::wstring dir_a = core::JoinPath(watch_dir, L"move_a");
  const std::wstring dir_b = core::JoinPath(watch_dir, L"move_b");
  const std::wstring src = core::JoinPath(dir_a, L"sub");
  const std::wstring dst = core::JoinPath(dir_b, L"sub");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_b.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(src.c_str(), nullptr));
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(src, L"leaf.txt"), "leaf"));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_DIR_NAME, /*watch_subtree=*/true),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::MoveFileExW(src.c_str(), dst.c_str(), 0));

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_DIR_NAME, /*watch_subtree=*/true, timeout_ms,
      &recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_REMOVED, L"move_a\\sub") &&
               HasNotifyEvent(r, FILE_ACTION_ADDED, L"move_b\\sub");
      });
  EXPECT_WIN32_OK(res) << "Waiting for cross-dir folder REMOVED + ADDED";
  EXPECT_FALSE(
      HasNotifyEvent(recs, FILE_ACTION_RENAMED_OLD_NAME, L"move_a\\sub"));
  EXPECT_FALSE(
      HasNotifyEvent(recs, FILE_ACTION_RENAMED_NEW_NAME, L"move_b\\sub"));
}

// Spec: [MS-FSA] 2.1.5.15.12 / Win32 ReadDirectoryChangesW -- moving a file
// between two separately watched non-recursive directories delivers REMOVED to
// the source watcher and ADDED to the destination watcher.
TEST_F(InfoQueriesTest,
       ReadDirectoryChangesCrossDirectoryMoveDualNonRecursiveWatchers) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring dir_a = TestPath(L"watch_dual_a");
  const std::wstring dir_b = TestPath(L"watch_dual_b");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_b.c_str(), nullptr));
  const std::wstring src = core::JoinPath(dir_a, L"item.dat");
  const std::wstring dst = core::JoinPath(dir_b, L"item.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(src, "dual"));

  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  AsyncDirWatcher src_watcher;
  AsyncDirWatcher dst_watcher;
  ASSERT_WIN32_ERROR_CODE(src_watcher.Open(dir_a), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(dst_watcher.Open(dir_b), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      src_watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      dst_watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::MoveFileExW(src.c_str(), dst.c_str(), 0));

  std::vector<NotifyRecord> src_recs;
  auto src_res = CollectUntil(
      &src_watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &src_recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_REMOVED, L"item.dat");
      });
  std::vector<NotifyRecord> dst_recs;
  auto dst_res = CollectUntil(
      &dst_watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &dst_recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_ADDED, L"item.dat");
      });
  EXPECT_WIN32_OK(src_res) << "Source watcher missing REMOVED(item.dat)";
  EXPECT_WIN32_OK(dst_res) << "Destination watcher missing ADDED(item.dat)";
  EXPECT_FALSE(HasNotifyEvent(src_recs, FILE_ACTION_ADDED, L"item.dat"));
  EXPECT_FALSE(
      HasNotifyEvent(src_recs, FILE_ACTION_RENAMED_OLD_NAME, L"item.dat"));
  EXPECT_FALSE(
      HasNotifyEvent(src_recs, FILE_ACTION_RENAMED_NEW_NAME, L"item.dat"));
  EXPECT_FALSE(HasNotifyEvent(dst_recs, FILE_ACTION_REMOVED, L"item.dat"));
  EXPECT_FALSE(
      HasNotifyEvent(dst_recs, FILE_ACTION_RENAMED_OLD_NAME, L"item.dat"));
  EXPECT_FALSE(
      HasNotifyEvent(dst_recs, FILE_ACTION_RENAMED_NEW_NAME, L"item.dat"));
}

// Spec: [MS-FSA] 2.1.5.11 / 2.1.5.15.12 / Win32 ReadDirectoryChangesW --
// renaming a directory while a change-notify watch handle is open (shared with
// FILE_SHARE_DELETE) preserves notification delivery for children created under
// the directory's new name.
TEST_F(InfoQueriesTest, ReadDirectoryChangesWatchedDirectoryRenamed) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring old_dir = TestPath(L"watch_self_old");
  const std::wstring new_dir = TestPath(L"watch_self_new_longer_name");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(old_dir.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(old_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::MoveFileExW(old_dir.c_str(), new_dir.c_str(), 0));
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(new_dir, L"after.txt"), "after"));

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_ADDED, L"after.txt");
      });
  EXPECT_WIN32_OK(res)
      << "Watcher on renamed directory missed FILE_ACTION_ADDED(after.txt)";
}

// Spec: [MS-FSA] 2.1.5.11 / 2.1.5.15.3 / Win32 ReadDirectoryChangesW --
// FILE_FLAG_DELETE_ON_CLOSE emits FILE_ACTION_REMOVED on close, deferred
// disposition deletion stays silent until the last handle closes (with the path
// removed once notified), and clearing disposition emits no removal.
TEST_F(InfoQueriesTest, ReadDirectoryChangesDeleteOnCloseAndDeferredLastClose) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_del_modes");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);

  // 1. FILE_FLAG_DELETE_ON_CLOSE.
  {
    const std::wstring doc_path = core::JoinPath(watch_dir, L"doc.txt");
    auto fh =
        core::CreateWin32File(doc_path, GENERIC_WRITE | DELETE, core::kShareAll,
                              CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE);
    ASSERT_WIN32_OK(fh);
    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    fh.value->reset();
    std::vector<NotifyRecord> recs;
    EXPECT_WIN32_OK(CollectUntil(&watcher, FILE_NOTIFY_CHANGE_FILE_NAME,
                                 /*watch_subtree=*/false, timeout_ms, &recs,
                                 [](const std::vector<NotifyRecord> &r) {
                                   return HasNotifyEvent(r, FILE_ACTION_REMOVED,
                                                         L"doc.txt");
                                 }))
        << "Waiting for REMOVED on FILE_FLAG_DELETE_ON_CLOSE";
  }

  // 2. Deferred delete waits for last handle close.
  {
    const std::wstring def_path = core::JoinPath(watch_dir, L"deferred.txt");
    ASSERT_WIN32_OK(core::WriteFileContents(def_path, "hold"));
    auto h1 =
        core::CreateWin32File(def_path, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    auto h2 = core::CreateWin32File(def_path, GENERIC_READ, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h1);
    ASSERT_WIN32_OK(h2);

    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    ASSERT_NT_SUCCESS(
        core::SetDisposition(h1.value->get(), /*delete_file=*/true).status);
    h1.value->reset();
    AssertNoNotifyEvent(&watcher, quiet_ms,
                        "Premature REMOVED while sibling handle still open");

    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    h2.value->reset();
    std::vector<NotifyRecord> recs;
    EXPECT_WIN32_OK(CollectUntil(&watcher, FILE_NOTIFY_CHANGE_FILE_NAME,
                                 /*watch_subtree=*/false, timeout_ms, &recs,
                                 [](const std::vector<NotifyRecord> &r) {
                                   return HasNotifyEvent(r, FILE_ACTION_REMOVED,
                                                         L"deferred.txt");
                                 }))
        << "Waiting for REMOVED after last handle closes";
    EXPECT_TRUE(helpers::CheckFileNotFound(def_path));
  }

  // 3. Cleared delete disposition produces no REMOVED notification.
  {
    const std::wstring keep_path = core::JoinPath(watch_dir, L"kept.txt");
    ASSERT_WIN32_OK(core::WriteFileContents(keep_path, "keep"));
    AsyncDirWatcher watcher;
    ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    {
      auto fh = core::CreateWin32File(keep_path, DELETE | SYNCHRONIZE,
                                      core::kShareAll, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL);
      ASSERT_WIN32_OK(fh);
      ASSERT_NT_SUCCESS(
          core::SetDisposition(fh.value->get(), /*delete_file=*/true).status);
      ASSERT_NT_SUCCESS(
          core::SetDisposition(fh.value->get(), /*delete_file=*/false).status);
    }
    AssertNoNotifyEvent(&watcher, quiet_ms,
                        "Spurious REMOVED after clearing delete disposition");
    EXPECT_TRUE(helpers::CheckFileContents(keep_path, "keep"));

    // Positive sentinel: watcher remains active and delivers a subsequent add.
    ASSERT_WIN32_ERROR_CODE(
        watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    ASSERT_WIN32_OK(core::WriteFileContents(
        core::JoinPath(watch_dir, L"sentinel_kept.txt"), "sentinel"));
    std::vector<NotifyRecord> sentinel_recs;
    EXPECT_WIN32_OK(CollectUntil(
        &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
        timeout_ms, &sentinel_recs,
        [](const std::vector<NotifyRecord> &r) {
          return HasNotifyEvent(r, FILE_ACTION_ADDED, L"sentinel_kept.txt");
        }))
        << "Watcher failed to deliver sentinel_kept.txt after cleared delete";
  }
}

// Spec: [MS-FSA] 2.1.5.15.2 / SetFileTime / Win32 ReadDirectoryChangesW --
// explicitly setting creation, last-access, or last-write time delivers
// FILE_ACTION_MODIFIED for the corresponding notify filter.
TEST_F(InfoQueriesTest,
       ReadDirectoryChangesCreationLastAccessAndSetFileTimeWrite) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_times");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring target = core::JoinPath(watch_dir, L"target.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(target, "time"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  const FILETIME ft_create = core::MakeUtcFileTime(2022, 1, 10, 8, 0, 0);
  const FILETIME ft_access = core::MakeUtcFileTime(2022, 2, 11, 9, 0, 0);
  const FILETIME ft_write = core::MakeUtcFileTime(2022, 3, 12, 10, 0, 0);

  AssertSetFileTimeNotifies(watch_dir, target, FILE_NOTIFY_CHANGE_CREATION,
                            &ft_create, nullptr, nullptr, timeout_ms,
                            "FILE_NOTIFY_CHANGE_CREATION");
  AssertSetFileTimeNotifies(watch_dir, target, FILE_NOTIFY_CHANGE_LAST_ACCESS,
                            nullptr, &ft_access, nullptr, timeout_ms,
                            "FILE_NOTIFY_CHANGE_LAST_ACCESS");
  AssertSetFileTimeNotifies(watch_dir, target, FILE_NOTIFY_CHANGE_LAST_WRITE,
                            nullptr, nullptr, &ft_write, timeout_ms,
                            "FILE_NOTIFY_CHANGE_LAST_WRITE");
}

// Spec: [MS-FSA] 2.1.5.11 / Win32 ReadDirectoryChangesW -- changing a child
// directory's attributes delivers FILE_ACTION_MODIFIED under
// FILE_NOTIFY_CHANGE_ATTRIBUTES.
TEST_F(InfoQueriesTest, ReadDirectoryChangesDirectoryAttributes) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_dir_attrs");
  const std::wstring child = core::JoinPath(watch_dir, L"sub_meta");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(child.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_ATTRIBUTES, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_TRUE(::SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_HIDDEN));
  std::vector<NotifyRecord> recs;
  EXPECT_WIN32_OK(WaitForModifiedNotify(&watcher, FILE_NOTIFY_CHANGE_ATTRIBUTES,
                                        timeout_ms, L"sub_meta", &recs))
      << "Child directory ATTRIBUTES modify";
}

// Spec: [MS-FSA] 2.1.5.11 / Win32 ReadDirectoryChangesW -- changing a child
// directory's DACL delivers FILE_ACTION_MODIFIED under
// FILE_NOTIFY_CHANGE_SECURITY.
TEST_F(InfoQueriesTest, ReadDirectoryChangesDirectorySecurity) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_FS_CAPABILITY(FsCapability::kPersistentAcls);

  const std::wstring watch_dir = TestPath(L"watch_dir_sec");
  const std::wstring child = core::JoinPath(watch_dir, L"sub_meta");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(child.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_SECURITY, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_OK(core::SetFileSddl(child, DACL_SECURITY_INFORMATION,
                                    L"D:P(A;OICI;FA;;;WD)"));
  std::vector<NotifyRecord> recs;
  EXPECT_WIN32_OK(WaitForModifiedNotify(&watcher, FILE_NOTIFY_CHANGE_SECURITY,
                                        timeout_ms, L"sub_meta", &recs))
      << "Child directory SECURITY modify";
}

// Spec: [MS-FSA] 2.1.5.11 / Win32 ReadDirectoryChangesW -- independent watcher
// handles on the same directory each receive only events matching their own
// latched CompletionFilter and bWatchSubtree flag.
TEST_F(InfoQueriesTest, ReadDirectoryChangesMultipleConcurrentWatchers) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_multi");
  const std::wstring sub = core::JoinPath(watch_dir, L"sub");
  const std::wstring seed = core::JoinPath(watch_dir, L"seed.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(sub.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(seed, "seed"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);

  AsyncDirWatcher w_name;
  AsyncDirWatcher w_attr;
  AsyncDirWatcher w_tree;
  ASSERT_WIN32_ERROR_CODE(w_name.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(w_attr.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(w_tree.Open(watch_dir), ERROR_SUCCESS);

  auto arm_all = [&]() {
    ASSERT_WIN32_ERROR_CODE(
        w_name.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        w_attr.Arm(FILE_NOTIFY_CHANGE_ATTRIBUTES, /*watch_subtree=*/false),
        ERROR_SUCCESS);
    ASSERT_WIN32_ERROR_CODE(
        w_tree.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true),
        ERROR_SUCCESS);
  };

  // Nested file create reaches only the recursive watcher.
  ASSERT_NO_FATAL_FAILURE(arm_all());
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(sub, L"deep.txt"), "deep"));
  std::vector<NotifyRecord> tree_recs;
  EXPECT_WIN32_OK(CollectUntil(
      &w_tree, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true, timeout_ms,
      &tree_recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_ADDED, L"sub\\deep.txt");
      }));
  AssertNoNotifyEvent(&w_name, quiet_ms, "Non-recursive name watcher fired");
  AssertNoNotifyEvent(&w_attr, quiet_ms, "Attribute watcher fired on create");

  // Direct-child attribute change reaches only the attribute watcher.
  ASSERT_NO_FATAL_FAILURE(arm_all());
  ASSERT_WIN32_TRUE(::SetFileAttributesW(seed.c_str(), FILE_ATTRIBUTE_HIDDEN));
  std::vector<NotifyRecord> attr_recs;
  EXPECT_WIN32_OK(WaitForModifiedNotify(&w_attr, FILE_NOTIFY_CHANGE_ATTRIBUTES,
                                        timeout_ms, L"seed.dat", &attr_recs));
  AssertNoNotifyEvent(&w_name, quiet_ms, "Name watcher fired on attr change");
  AssertNoNotifyEvent(&w_tree, quiet_ms, "Tree watcher fired on attr change");

  // Direct-child file create reaches both name watchers, not attribute watcher.
  ASSERT_NO_FATAL_FAILURE(arm_all());
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(watch_dir, L"top.txt"), "top"));
  std::vector<NotifyRecord> name_recs;
  std::vector<NotifyRecord> tree_top_recs;
  EXPECT_WIN32_OK(CollectUntil(
      &w_name, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &name_recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_ADDED, L"top.txt");
      }));
  EXPECT_WIN32_OK(CollectUntil(
      &w_tree, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/true, timeout_ms,
      &tree_top_recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_ADDED, L"top.txt");
      }));
  AssertNoNotifyEvent(&w_attr, quiet_ms, "Attribute watcher fired on top.txt");
}

// Spec: [MS-FSA] 2.1.5.11 / Win32 ReadDirectoryChangesW -- matching changes
// that occur between consecutive ReadDirectoryChangesW calls on the same handle
// are buffered without loss when they fit inside the handle's notify buffer.
TEST_F(InfoQueriesTest, ReadDirectoryChangesQueuedEventsBetweenRearms) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_queued");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir, /*buffer_size=*/8192),
                          ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(watch_dir, L"seed.txt"), "seed"));
  ASSERT_NO_FATAL_FAILURE(AwaitSeedAdd(&watcher, timeout_ms, L"seed.txt"));

  // Create three files while no ReadDirectoryChangesW IRP is pending.
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(watch_dir, L"q_1.txt"), "1"));
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(watch_dir, L"q_2.txt"), "2"));
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(watch_dir, L"q_3.txt"), "3"));

  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_ADDED, L"q_1.txt") &&
               HasNotifyEvent(r, FILE_ACTION_ADDED, L"q_2.txt") &&
               HasNotifyEvent(r, FILE_ACTION_ADDED, L"q_3.txt");
      });
  EXPECT_WIN32_OK(res) << "Waiting for all 3 buffered FILE_ACTION_ADDED events";
}

// Spec: [MS-FSCC] 2.7.1 / Win32 ReadDirectoryChangesW -- create and delete
// notifications preserve non-ASCII UTF-16 filenames verbatim.
TEST_F(InfoQueriesTest, ReadDirectoryChangesNonAsciiUnicodeCreateAndDelete) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_unicode_cd");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring name_a = L"caf\u00E9_\u043F\u0430\u043F\u043A\u0430.txt";
  const std::wstring path_a = core::JoinPath(watch_dir, name_a);
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_OK(core::WriteFileContents(path_a, "uni"));
  ASSERT_WIN32_TRUE(::DeleteFileW(path_a.c_str()));

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &recs, [&](const std::vector<NotifyRecord> &r) {
        return HasExactCaseNotifyEvent(r, FILE_ACTION_ADDED, name_a) &&
               HasExactCaseNotifyEvent(r, FILE_ACTION_REMOVED, name_a);
      });
  EXPECT_WIN32_OK(res) << "Waiting for Unicode ADDED/REMOVED records";
}

// Spec: [MS-FSCC] 2.7.1 / Win32 ReadDirectoryChangesW -- rename notifications
// preserve non-ASCII UTF-16 filenames verbatim.
TEST_F(InfoQueriesTest, ReadDirectoryChangesNonAsciiUnicodeRename) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_unicode");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring name_a = L"caf\u00E9_\u043F\u0430\u043F\u043A\u0430.txt";
  const std::wstring name_b = L"\u65E5\u672C\u8A9E_\u00FC.txt";
  const std::wstring path_a = core::JoinPath(watch_dir, name_a);
  const std::wstring path_b = core::JoinPath(watch_dir, name_b);
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  ASSERT_WIN32_OK(core::WriteFileContents(path_a, "uni"));

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::MoveFileExW(path_a.c_str(), path_b.c_str(), 0));

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &recs, [&](const std::vector<NotifyRecord> &r) {
        return HasExactCaseNotifyEvent(r, FILE_ACTION_RENAMED_OLD_NAME,
                                       name_a) &&
               HasExactCaseNotifyEvent(r, FILE_ACTION_RENAMED_NEW_NAME, name_b);
      });
  EXPECT_WIN32_OK(res) << "Waiting for Unicode RENAMED_OLD/RENAMED_NEW records";
  ExpectOrderedRenamePair(recs, name_a, name_b, /*exact_case=*/true);
}

// Spec: [MS-FSA] 2.1.5.11 / Win32 ReadDirectoryChangesW -- watching the volume
// or mount root reports direct-child file creation and deletion without a
// leading backslash.
TEST_F(InfoQueriesTest, ReadDirectoryChangesMountRootWatch) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_VOLUME_ROOT();
  REQUIRE_ADMIN();

  const std::wstring root_path = VolumeRootPath();
  const std::wstring file_name =
      L"fstest_root_notify_" + TempDir().Basename() + L".tmp";
  const std::wstring file_path = core::JoinPath(root_path, file_name);
  ScopedFileDelete cleanup(file_path);
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(root_path), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "root"));
  ASSERT_WIN32_TRUE(::DeleteFileW(file_path.c_str()));

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &recs, [&](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_ADDED, file_name) &&
               HasNotifyEvent(r, FILE_ACTION_REMOVED, file_name);
      });
  EXPECT_WIN32_OK(res) << "Waiting for volume-root ADDED and REMOVED";
}

// Spec: [MS-FSA] 2.1.5.11 / Win32 ReadDirectoryChangesW -- issuing a change
// notification request against a regular file handle fails with
// STATUS_INVALID_PARAMETER (ERROR_INVALID_PARAMETER).
TEST_F(InfoQueriesTest, ReadDirectoryChangesRegularFileHandleRejected) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring file_path = TestPath(L"not_a_dir.dat");
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "file"));
  auto fh =
      core::CreateWin32File(file_path, FILE_LIST_DIRECTORY, core::kShareAll,
                            OPEN_EXISTING, FILE_FLAG_OVERLAPPED);
  ASSERT_WIN32_OK(fh);

  struct ProbeIo {
    OVERLAPPED ov{};
    std::vector<uint64_t> buf;
  };
  auto io = std::make_unique<ProbeIo>();
  io->buf.assign(32, 0ULL);
  core::UniqueHandle ev(::CreateEventW(nullptr, /*bManualReset=*/TRUE,
                                       /*bInitialState=*/FALSE, nullptr));
  ASSERT_TRUE(ev.valid());
  io->ov.hEvent = ev.get();
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = ::ReadDirectoryChangesW(
      fh.value->get(), io->buf.data(),
      static_cast<DWORD>(io->buf.size() * sizeof(uint64_t)),
      /*bWatchSubtree=*/FALSE, FILE_NOTIFY_CHANGE_FILE_NAME, nullptr, &io->ov,
      nullptr);
  if (ok != FALSE) {
    const DWORD wait_rc = ::WaitForSingleObject(ev.get(), timeout_ms);
    if (wait_rc != static_cast<DWORD>(WAIT_OBJECT_0)) {
      ADD_FAILURE() << "ReadDirectoryChangesW stayed pending on regular file "
                       "(wait_rc="
                    << wait_rc << ")";
      ::CancelIoEx(fh.value->get(), &io->ov);
      if (::WaitForSingleObject(ev.get(), timeout_ms) !=
          static_cast<DWORD>(WAIT_OBJECT_0)) {
        // Deliberately leak OVERLAPPED and output buffer if cancellation does
        // not complete before returning.
        (void)io.release();
      }
      return;
    }
    DWORD transferred = 0;
    const BOOL done = ::GetOverlappedResult(fh.value->get(), &io->ov,
                                            &transferred, /*bWait=*/FALSE);
    EXPECT_FALSE(done);
    EXPECT_WIN32_ERROR_CODE(::GetLastError(), ERROR_INVALID_PARAMETER);
  } else {
    EXPECT_WIN32_ERROR_CODE(::GetLastError(), ERROR_INVALID_PARAMETER);
  }
}

// Spec: [MS-FSCC] 2.7.3 / Win32 ReadDirectoryChangesExW -- Windows 11 22H2+
// ReadDirectoryNotifyFullInformation delivers FileNotifyFullInfo carrying the
// matching 64-bit FileId and non-zero FileAttributes.
TEST_F(InfoQueriesTest, ReadDirectoryChangesExFullInfo) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_MIN_OS_BUILD(core::kBuildWin11_22H2);

  FnReadDirectoryChangesExW read_dir_changes_ex =
      ResolveReadDirectoryChangesExW();
  ASSERT_NE(read_dir_changes_ex, nullptr)
      << "ReadDirectoryChangesExW must be exported on Windows 11 22H2+";

  const std::wstring watch_dir = TestPath(L"watch_full");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring file_path = core::JoinPath(watch_dir, L"full_notify.dat");
  constexpr DWORD kFilter = FILE_NOTIFY_CHANGE_FILE_NAME |
                            FILE_NOTIFY_CHANGE_ATTRIBUTES |
                            FILE_NOTIFY_CHANGE_SIZE;
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  watcher.EnableFullInfo(read_dir_changes_ex);
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(watcher.Arm(kFilter, /*watch_subtree=*/false),
                          ERROR_SUCCESS);

  ASSERT_WIN32_OK(core::WriteFileContents(file_path, "hello-full-notify"));
  auto expected_dir_id =
      core::QueryPathFileIndex(watch_dir, /*backup_semantics=*/true);
  ASSERT_WIN32_OK(expected_dir_id);
  auto fh = core::CreateWin32File(file_path, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  core::kShareAll, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);
  auto basic = core::QueryBasicInfo(fh.value->get());
  ASSERT_NT_SUCCESS(basic.status);
  auto expected_id = core::GetFileIndex(fh.value->get());
  ASSERT_WIN32_OK(expected_id);
  ASSERT_NE(*expected_id.value, 0ULL);
  fh.value->reset();

  std::vector<NotifyRecord> events;
  auto found = CollectUntil(
      &watcher, kFilter, /*watch_subtree=*/false, timeout_ms, &events,
      [](const std::vector<NotifyRecord> &recs) {
        return HasNotifyEvent(recs, FILE_ACTION_ADDED, L"full_notify.dat");
      });
  EXPECT_WIN32_OK(found) << "Waiting for full-info FILE_ACTION_ADDED";

  const NotifyRecord *rec =
      FindNotifyEvent(events, FILE_ACTION_ADDED, L"full_notify.dat");
  if (rec != nullptr) {
    ExpectAddedNotifyMetadata(*rec, *basic.value, *expected_id.value,
                              *expected_dir_id.value);
    EXPECT_TRUE(rec->has_full_info);
    // "full_notify.dat" has an 11-character stem (non-8.3), so when 8.3 short
    // names are enabled NTFS pairs it with a generated DOS name and tags the
    // long-name record with FILE_NAME_FLAG_NTFS (0x01).
    if (ShortNamesEnabled()) {
      EXPECT_EQ(rec->file_name_flags, kFileNameFlagNtfs);
    } else {
      const bool valid_flags = rec->file_name_flags == kFileNameFlagHardlink ||
                               rec->file_name_flags == kFileNameFlagNtfs ||
                               rec->file_name_flags == kFileNameFlagBoth;
      EXPECT_TRUE(valid_flags) << "Unexpected FileNameFlags: 0x" << std::hex
                               << static_cast<unsigned>(rec->file_name_flags);
    }
    EXPECT_EQ(static_cast<unsigned>(rec->reserved), 0u);
  }
}

// Spec: [MS-FSA] 2.1.5.15.12 / [MS-FSCC] 2.7.1 / Win32 ReadDirectoryChangesW --
// on real Windows 11 NTFS, renaming a named alternate data stream does not
// trigger FILE_NOTIFY_CHANGE_STREAM_NAME; instead it reports
// FILE_ACTION_MODIFIED on the host file under FILE_NOTIFY_CHANGE_LAST_WRITE and
// FILE_ACTION_MODIFIED_STREAM on the new stream name under
// FILE_NOTIFY_CHANGE_STREAM_WRITE.
TEST_F(InfoQueriesTest, ReadDirectoryChangesStreamRename) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring watch_dir = TestPath(L"watch_stream_rename");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring host = core::JoinPath(watch_dir, L"host.txt");
  const std::wstring old_stream = host + L":old";
  ASSERT_WIN32_OK(core::WriteFileContents(host, "host"));
  ASSERT_WIN32_OK(core::WriteFileContents(old_stream, "stream-body"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);

  AsyncDirWatcher host_watcher;
  AsyncDirWatcher stream_watcher;
  AsyncDirWatcher stream_name_watcher;
  ASSERT_WIN32_ERROR_CODE(host_watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(stream_watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(stream_name_watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      host_watcher.Arm(FILE_NOTIFY_CHANGE_LAST_WRITE, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      stream_watcher.Arm(kFileNotifyChangeStreamWrite, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(stream_name_watcher.Arm(kFileNotifyChangeStreamName,
                                                  /*watch_subtree=*/false),
                          ERROR_SUCCESS);
  {
    auto sh =
        core::CreateWin32File(old_stream, DELETE | SYNCHRONIZE, core::kShareAll,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(sh);
    ASSERT_NT_SUCCESS(core::SetRenameInfo(sh.value->get(), L":new",
                                          /*root_dir=*/nullptr,
                                          /*replace_if_exists=*/false)
                          .status);
  }

  std::vector<NotifyRecord> host_recs;
  EXPECT_WIN32_OK(WaitForModifiedNotify(&host_watcher,
                                        FILE_NOTIFY_CHANGE_LAST_WRITE,
                                        timeout_ms, L"host.txt", &host_recs))
      << "Waiting for FILE_ACTION_MODIFIED on host.txt after stream rename";

  std::vector<NotifyRecord> stream_recs;
  auto stream_res = CollectUntil(
      &stream_watcher, kFileNotifyChangeStreamWrite, /*watch_subtree=*/false,
      timeout_ms, &stream_recs, [](const std::vector<NotifyRecord> &r) {
        return HasStreamNotifyEvent(r, kFileActionModifiedStream, L"host.txt",
                                    L"new");
      });
  EXPECT_WIN32_OK(stream_res)
      << "Waiting for FILE_ACTION_MODIFIED_STREAM on host.txt:new after stream "
         "rename; observed: "
      << FormatNotifyRecords(stream_recs);

  AssertNoNotifyEvent(
      &stream_name_watcher, quiet_ms,
      "NTFS stream rename should not emit FILE_NOTIFY_CHANGE_STREAM_NAME");
}

// Note: Real Windows 11 NTFS (build 26200) does not emit a
// ReadDirectoryChangesW record (even with notify filter 0x0FFF) immediately
// after writing through MapViewOfFile, calling FlushViewOfFile and
// FlushFileBuffers, unmapping, and closing the handle, so mapped-write notify
// delivery is intentionally not asserted here.

// Spec: [MS-FSA] 2.1.5.11 / 2.1.5.15.12 / Win32 ReadDirectoryChangesW --
// moving a watched directory to a different parent folder while its watch
// handle stays open preserves notification delivery for new children.
TEST_F(InfoQueriesTest,
       ReadDirectoryChangesWatchedDirectoryMovedAcrossParents) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring parent_a = TestPath(L"watch_move_pa");
  const std::wstring parent_b = TestPath(L"watch_move_pb");
  const std::wstring old_dir = core::JoinPath(parent_a, L"watched");
  const std::wstring new_dir = core::JoinPath(parent_b, L"watched_moved");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(parent_a.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(parent_b.c_str(), nullptr));
  ASSERT_WIN32_TRUE(::CreateDirectoryW(old_dir.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(old_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  ASSERT_WIN32_TRUE(::MoveFileExW(old_dir.c_str(), new_dir.c_str(), 0));
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(new_dir, L"after.txt"), "after"));

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_ADDED, L"after.txt");
      });
  EXPECT_WIN32_OK(res)
      << "Watcher on cross-parent moved dir missed FILE_ACTION_ADDED";
}

// Spec: [MS-FSA] 2.1.5.11 / Win32 ReadDirectoryChangesW -- opening an existing
// file with read/write access and closing it without modifying data or metadata
// must not emit a change notification.
TEST_F(InfoQueriesTest,
       ReadDirectoryChangesNoOpReadWriteOpenCloseNoSpuriousNotify) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_noop_rw");
  const std::wstring target = core::JoinPath(watch_dir, L"idle.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(target, "idle"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);
  constexpr DWORD kFilter =
      FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES |
      FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(watcher.Arm(kFilter, /*watch_subtree=*/false),
                          ERROR_SUCCESS);
  {
    auto fh = core::CreateWin32File(target, GENERIC_READ | GENERIC_WRITE,
                                    core::kShareAll, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
  }
  AssertNoNotifyEvent(&watcher, quiet_ms,
                      "No-op read/write open+close emitted change notify");

  ASSERT_WIN32_ERROR_CODE(watcher.Arm(kFilter, /*watch_subtree=*/false),
                          ERROR_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(WriteAndFlushExistingFile(target, "changed"));
  std::vector<NotifyRecord> recs;
  EXPECT_WIN32_OK(
      WaitForModifiedNotify(&watcher, kFilter, timeout_ms, L"idle.dat", &recs))
      << "Waiting for active sentinel on idle.dat";
}

// Spec: [MS-FSA] 2.1.5.4 / 2.1.5.11 / Win32 ReadDirectoryChangesW -- a
// zero-byte WriteFile that leaves content and size unchanged must not emit
// FILE_NOTIFY_CHANGE_LAST_WRITE or FILE_NOTIFY_CHANGE_SIZE.
TEST_F(InfoQueriesTest, ReadDirectoryChangesZeroByteWriteNoSpuriousNotify) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_zero_write");
  const std::wstring target = core::JoinPath(watch_dir, L"zero.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(target, "hello"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);
  constexpr DWORD kFilter =
      FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(watcher.Arm(kFilter, /*watch_subtree=*/false),
                          ERROR_SUCCESS);
  {
    auto fh = core::CreateWin32File(target, GENERIC_WRITE, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
    DWORD written = 1;
    const char dummy = 0;
    ASSERT_WIN32_TRUE(
        ::WriteFile(fh.value->get(), &dummy, 0, &written, nullptr));
    EXPECT_EQ(written, 0u);
  }
  AssertNoNotifyEvent(&watcher, quiet_ms,
                      "Zero-byte WriteFile emitted LAST_WRITE/SIZE notify");

  ASSERT_WIN32_ERROR_CODE(watcher.Arm(kFilter, /*watch_subtree=*/false),
                          ERROR_SUCCESS);
  ASSERT_NO_FATAL_FAILURE(WriteAndFlushExistingFile(target, "non-empty"));
  std::vector<NotifyRecord> recs;
  EXPECT_WIN32_OK(
      WaitForModifiedNotify(&watcher, kFilter, timeout_ms, L"zero.dat", &recs))
      << "Waiting for active sentinel on zero.dat";
}

// Spec: [MS-FSA] 2.1.5.11 / Win32 ReadDirectoryChangesW -- the filesystem
// latches CompletionFilter from the first request issued on a directory handle
// and ignores a different filter passed on subsequent requests.
TEST_F(InfoQueriesTest, ReadDirectoryChangesFilterLatchedOnFirstCall) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_latch");
  const std::wstring target = core::JoinPath(watch_dir, L"target.dat");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  ASSERT_WIN32_OK(core::WriteFileContents(target, "seed"));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(watch_dir, L"seed1.txt"), "1"));
  ASSERT_NO_FATAL_FAILURE(AwaitSeedAdd(&watcher, timeout_ms, L"seed1.txt"));

  // Re-arm the same handle requesting ATTRIBUTES; FILE_NAME must remain active.
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_ATTRIBUTES, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_TRUE(
      ::SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_HIDDEN));
  AssertNoNotifyEvent(&watcher, quiet_ms,
                      "Subsequent filter replaced latched FILE_NAME filter");

  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_ATTRIBUTES, /*watch_subtree=*/false),
      ERROR_SUCCESS);
  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(watch_dir, L"seed2.txt"), "2"));
  std::vector<NotifyRecord> second_recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_ATTRIBUTES, /*watch_subtree=*/false,
      timeout_ms, &second_recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_ADDED, L"seed2.txt");
      });
  EXPECT_WIN32_OK(res) << "Latched FILE_NAME filter stopped delivering events";
}

// Spec: Win32 FindFirstChangeNotificationW / FindNextChangeNotification --
// creating a child signals the wait handle, re-arming stays unsignaled while
// idle, and a second child creation signals it again.
TEST_F(InfoQueriesTest, FindFirstChangeNotificationCreateAndReset) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  const std::wstring watch_dir = TestPath(L"watch_ffcn");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  const DWORD quiet_ms = std::min<DWORD>(timeout_ms, 250u);

  ScopedFindChangeHandle handle(
      ::FindFirstChangeNotificationW(watch_dir.c_str(), /*bWatchSubtree=*/FALSE,
                                     FILE_NOTIFY_CHANGE_FILE_NAME));
  ASSERT_TRUE(handle.valid()) << core::FormatWin32Error(::GetLastError());

  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(watch_dir, L"a.txt"), "first"));
  EXPECT_EQ(::WaitForSingleObject(handle.get(), timeout_ms),
            static_cast<DWORD>(WAIT_OBJECT_0));

  ASSERT_WIN32_TRUE(::FindNextChangeNotification(handle.get()));
  EXPECT_EQ(::WaitForSingleObject(handle.get(), quiet_ms),
            static_cast<DWORD>(WAIT_TIMEOUT));

  ASSERT_WIN32_OK(
      core::WriteFileContents(core::JoinPath(watch_dir, L"b.txt"), "second"));
  EXPECT_EQ(::WaitForSingleObject(handle.get(), timeout_ms),
            static_cast<DWORD>(WAIT_OBJECT_0));
}

// Spec: [MS-FSA] 2.1.5.11 / Win32 ReadDirectoryChangesW -- creating a file from
// a separate child process delivers FILE_ACTION_ADDED to the watching process.
TEST_F(InfoQueriesTest, ReadDirectoryChangesCrossProcessMutation) {
  REQUIRE_FS_CAPABILITY(FsCapability::kChangeNotifications);

  wchar_t sys_dir_buf[MAX_PATH]{};
  const UINT sys_len = ::GetSystemDirectoryW(sys_dir_buf, MAX_PATH);
  ASSERT_GT(sys_len, 0u);
  ASSERT_LT(sys_len, static_cast<UINT>(MAX_PATH));
  const std::wstring sys_dir(sys_dir_buf, sys_len);
  const std::wstring cmd_exe = core::JoinPath(sys_dir, L"cmd.exe");

  const std::wstring watch_dir = TestPath(L"watch_xproc");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(watch_dir.c_str(), nullptr));
  const std::wstring target = core::JoinPath(watch_dir, L"child_proc.txt");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  AsyncDirWatcher watcher;
  ASSERT_WIN32_ERROR_CODE(watcher.Open(watch_dir), ERROR_SUCCESS);
  ASSERT_WIN32_ERROR_CODE(
      watcher.Arm(FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false),
      ERROR_SUCCESS);

  std::wstring cmd_line =
      L"\"" + cmd_exe + L"\" /d /c \"echo x>\"" + target + L"\"\"";
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  ASSERT_WIN32_TRUE(
      ::CreateProcessW(cmd_exe.c_str(), cmd_line.data(), nullptr, nullptr,
                       /*bInheritHandles=*/FALSE, CREATE_NO_WINDOW, nullptr,
                       sys_dir.c_str(), &si, &pi));
  core::UniqueHandle proc(pi.hProcess);
  core::UniqueHandle thread(pi.hThread);
  const DWORD wait_rc = ::WaitForSingleObject(proc.get(), timeout_ms);
  if (wait_rc != static_cast<DWORD>(WAIT_OBJECT_0)) {
    ::TerminateProcess(proc.get(), 1);
    ::WaitForSingleObject(proc.get(), 5000);
  }
  ASSERT_EQ(wait_rc, static_cast<DWORD>(WAIT_OBJECT_0));
  DWORD exit_code = 1;
  ASSERT_WIN32_TRUE(::GetExitCodeProcess(proc.get(), &exit_code));
  ASSERT_EQ(exit_code, 0u);

  std::vector<NotifyRecord> recs;
  auto res = CollectUntil(
      &watcher, FILE_NOTIFY_CHANGE_FILE_NAME, /*watch_subtree=*/false,
      timeout_ms, &recs, [](const std::vector<NotifyRecord> &r) {
        return HasNotifyEvent(r, FILE_ACTION_ADDED, L"child_proc.txt");
      });
  EXPECT_WIN32_OK(res) << "Waiting for cross-process ADDED(child_proc.txt)";
}

// Spec: [MS-FSCC] 2.4.16 — NtSetEaFile/NtQueryEaFile preserve binary values,
// uppercase EA names, update FileEaInformation, and honor single-entry restart.
TEST_F(InfoQueriesTest, ExtendedAttributesSetAndQuery) {
  REQUIRE_FS_CAPABILITY(FsCapability::kExtendedAttributes);

  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryEaFile, nullptr);

  const std::wstring file_path = TestPath(L"ea_set_query.dat");
  auto fh =
      core::CreateWin32File(file_path, GENERIC_READ | GENERIC_WRITE,
                            core::kShareAll, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  const std::vector<uint8_t> bin_val = {0x00, 0x01, 0x7F, 0x80, 0xFF};
  const std::vector<uint8_t> text_val = {'a', 'l', 'i', 'c', 'e'};
  ASSERT_NT_SUCCESS(SetEaEntries(
      fh.value->get(), {{0, "author", text_val}, {0, "bin_val", bin_val}}));

  // Verify FileEaInformation reports non-zero EaSize.
  auto ea_size = QueryEaSize(fh.value->get());
  ASSERT_NT_SUCCESS(ea_size.status);
  EXPECT_GT(*ea_size.value, 0u);

  // Full batch query: NTFS uppercases EA names and preserves binary values.
  {
    auto all_eas = QueryAllEas(fh.value->get());
    ASSERT_NT_STATUS(all_eas.status, STATUS_SUCCESS);
    // On Server 2016 (14393), NTFS FileEaInformation returns the packed OS/2
    // FEALIST size (4 + sum(5 + EaNameLength + EaValueLength) = 37 bytes); on
    // Server 2019 (17763) and later it returns at least the
    // FILE_FULL_EA_INFORMATION length (41 bytes). Intermediate builds
    // 15063-17134 are untested, so require the exact packed size on
    // <= kBuildWin10_1607, the full query length on >= kBuildWin10_1809, and
    // at least the packed size between them.
    const ULONG packed_fea_list_size = static_cast<ULONG>(
        4u + (5u + (sizeof("author") - 1u) + text_val.size()) +
        (5u + (sizeof("bin_val") - 1u) + bin_val.size()));
    if (Os().build <= core::kBuildWin10_1607) {
      EXPECT_EQ(*ea_size.value, packed_fea_list_size);
    } else if (Os().build >= core::kBuildWin10_1809) {
      EXPECT_GE(*ea_size.value, static_cast<ULONG>(all_eas.information));
    } else {
      EXPECT_GE(*ea_size.value, packed_fea_list_size);
    }
    ASSERT_EQ(all_eas.value->size(), size_t{2});
    const core::EaEntry *ea_author = FindEa(*all_eas.value, "AUTHOR");
    const core::EaEntry *ea_bin = FindEa(*all_eas.value, "BIN_VAL");
    ASSERT_NE(ea_author, nullptr);
    ASSERT_NE(ea_bin, nullptr);
    EXPECT_EQ(ea_author->flags, 0u);
    EXPECT_EQ(ea_bin->flags, 0u);
    EXPECT_EQ(ea_author->value, text_val);
    EXPECT_EQ(ea_bin->value, bin_val);
  }

  // ReturnSingleEntry + RestartScan walk.
  {
    std::vector<uint8_t> out_buf(1024, 0);
    std::vector<std::string> walked_names;
    bool first = true;
    for (int iter = 0; iter < 16; ++iter) {
      nt::IoStatusBlock iosb{};
      const NTSTATUS st = ntdll.NtQueryEaFile(
          fh.value->get(), &iosb, out_buf.data(),
          static_cast<ULONG>(out_buf.size()), /*return_single_entry=*/TRUE,
          nullptr, 0, nullptr, /*restart_scan=*/first ? TRUE : FALSE);
      first = false;
      if (st == nt::kStatusNoMoreEas) {
        break;
      }
      ASSERT_NT_STATUS(st, STATUS_SUCCESS);
      ASSERT_LE(static_cast<size_t>(iosb.information), out_buf.size());
      std::string parse_err;
      const std::vector<core::EaEntry> single = core::ParseEaBuffer(
          out_buf.data(), static_cast<size_t>(iosb.information), &parse_err);
      ASSERT_TRUE(parse_err.empty()) << parse_err;
      ASSERT_EQ(single.size(), size_t{1});
      EXPECT_EQ(single[0].flags, 0u);
      if (single[0].name == "AUTHOR") {
        EXPECT_EQ(single[0].value, text_val);
      } else if (single[0].name == "BIN_VAL") {
        EXPECT_EQ(single[0].value, bin_val);
      }
      walked_names.push_back(single[0].name);
    }
    const std::vector<std::string> expected_names = {"AUTHOR", "BIN_VAL"};
    EXPECT_MULTISET_EQ(walked_names, expected_names);

    // RestartScan=TRUE resets cursor back to the first EA.
    ASSERT_FALSE(walked_names.empty());
    nt::IoStatusBlock iosb{};
    const NTSTATUS st = ntdll.NtQueryEaFile(
        fh.value->get(), &iosb, out_buf.data(),
        static_cast<ULONG>(out_buf.size()), /*return_single_entry=*/TRUE,
        nullptr, 0, nullptr, /*restart_scan=*/TRUE);
    ASSERT_NT_STATUS(st, STATUS_SUCCESS);
    ASSERT_LE(static_cast<size_t>(iosb.information), out_buf.size());
    std::string parse_err;
    const std::vector<core::EaEntry> restarted = core::ParseEaBuffer(
        out_buf.data(), static_cast<size_t>(iosb.information), &parse_err);
    ASSERT_TRUE(parse_err.empty()) << parse_err;
    ASSERT_EQ(restarted.size(), size_t{1});
    EXPECT_EQ(restarted[0].name, walked_names[0]);
    EXPECT_EQ(restarted[0].flags, 0u);
    if (restarted[0].name == "AUTHOR") {
      EXPECT_EQ(restarted[0].value, text_val);
    } else if (restarted[0].name == "BIN_VAL") {
      EXPECT_EQ(restarted[0].value, bin_val);
    }
  }
}

// Spec: [MS-FSA] 2.1.5.1 — NtCreateFile with an EA buffer persists both
// FILE_NEED_EA and optional EAs across handle close and reopen.
TEST_F(InfoQueriesTest, ExtendedAttributesCreateWithEaBuffer) {
  REQUIRE_FS_CAPABILITY(FsCapability::kExtendedAttributes);

  const std::vector<uint8_t> req_val = {'v', '1'};
  const std::vector<uint8_t> opt_val = {'o', 'k'};
  std::vector<uint8_t> ea_buf = core::BuildEaBuffer({
      {nt::kFileNeedEa, "req_meta", req_val},
      {0, "opt_meta", opt_val},
  });

  const std::wstring nt_path = TestNtPath(L"ea_create.dat");
  auto created = core::NtCreateFilePath(
      nt_path, FILE_GENERIC_READ | FILE_GENERIC_WRITE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileCreate,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert, nullptr,
      ea_buf.data(), static_cast<ULONG>(ea_buf.size()));
  ASSERT_NT_SUCCESS(created.status);

  auto check_eas = [&](HANDLE h) {
    auto parsed = QueryAllEas(h);
    ASSERT_NT_SUCCESS(parsed.status);
    ASSERT_EQ(parsed.value->size(), size_t{2});
    const core::EaEntry *ea_req = FindEa(*parsed.value, "REQ_META");
    const core::EaEntry *ea_opt = FindEa(*parsed.value, "OPT_META");
    ASSERT_NE(ea_req, nullptr);
    ASSERT_NE(ea_opt, nullptr);
    EXPECT_EQ(ea_req->flags, nt::kFileNeedEa);
    EXPECT_EQ(ea_req->value, req_val);
    EXPECT_EQ(ea_opt->flags, 0u);
    EXPECT_EQ(ea_opt->value, opt_val);
  };

  check_eas(created.value->get());
  ASSERT_FALSE(HasFatalFailure());
  created.value->reset();

  auto reopened = core::CreateWin32File(TestPath(L"ea_create.dat"),
                                        GENERIC_READ, core::kShareAll,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(reopened);
  check_eas(reopened.value->get());
}

// Spec: [MS-FSCC] 2.4.16 — files without EAs return STATUS_NO_EAS_ON_FILE and
// setting an EA with EaValueLength==0 removes it and resets EaSize to 0.
TEST_F(InfoQueriesTest, ExtendedAttributesDeleteAndEmptyQuery) {
  REQUIRE_FS_CAPABILITY(FsCapability::kExtendedAttributes);

  const std::wstring file_path = TestPath(L"ea_delete.dat");
  auto fh =
      core::CreateWin32File(file_path, GENERIC_READ | GENERIC_WRITE,
                            core::kShareAll, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  auto initial_size = QueryEaSize(fh.value->get());
  ASSERT_NT_SUCCESS(initial_size.status);
  EXPECT_EQ(*initial_size.value, 0u);
  EXPECT_NT_STATUS(QueryAllEas(fh.value->get(), /*buf_size=*/1024).status,
                   nt::kStatusNoEasOnFile);

  // Add an EA, confirm presence.
  ASSERT_NT_SUCCESS(
      SetEaEntries(fh.value->get(), {{0, "temp_ea", {'x', 'y', 'z'}}}));
  auto populated_size = QueryEaSize(fh.value->get());
  ASSERT_NT_SUCCESS(populated_size.status);
  EXPECT_GT(*populated_size.value, 0u);

  // Delete the EA by setting EaValueLength == 0.
  ASSERT_NT_SUCCESS(SetEaEntries(fh.value->get(), {{0, "temp_ea", {}}}));
  auto cleared_size = QueryEaSize(fh.value->get());
  ASSERT_NT_SUCCESS(cleared_size.status);
  EXPECT_EQ(*cleared_size.value, 0u);
  EXPECT_NT_STATUS(QueryAllEas(fh.value->get(), /*buf_size=*/1024).status,
                   nt::kStatusNoEasOnFile);
}

// Spec: [MS-FSCC] 2.4.16 — NtQueryEaFile with a FILE_GET_EA_INFORMATION EaList
// returns exactly the requested subset of a file's EAs.
TEST_F(InfoQueriesTest, ExtendedAttributesEaListQueryReturnsRequestedSubset) {
  REQUIRE_FS_CAPABILITY(FsCapability::kExtendedAttributes);

  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtQueryEaFile, nullptr);

  const std::wstring list_path = TestPath(L"ea_list_filter.dat");
  auto fh =
      core::CreateWin32File(list_path, GENERIC_READ | GENERIC_WRITE,
                            core::kShareAll, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  const std::vector<uint8_t> val_one = {'1', '1', '1'};
  const std::vector<uint8_t> val_two = {'2', '2', '2', '2'};
  const std::vector<uint8_t> val_three = {'3', '3', '3', '3', '3'};
  ASSERT_NT_SUCCESS(
      SetEaEntries(fh.value->get(), {
                                        {0, "ea_one", val_one},
                                        {0, "ea_two", val_two},
                                        {0, "ea_three", val_three},
                                    }));

  std::vector<uint8_t> get_ea_list =
      BuildGetEaListBuffer({"ea_one", "ea_three"});
  std::vector<uint8_t> out_buf(4096, 0);
  nt::IoStatusBlock iosb{};
  const NTSTATUS st = ntdll.NtQueryEaFile(
      fh.value->get(), &iosb, out_buf.data(),
      static_cast<ULONG>(out_buf.size()), /*return_single_entry=*/FALSE,
      get_ea_list.data(), static_cast<ULONG>(get_ea_list.size()), nullptr,
      /*restart_scan=*/TRUE);
  ASSERT_NT_STATUS(st, STATUS_SUCCESS);
  ASSERT_LE(static_cast<size_t>(iosb.information), out_buf.size());

  std::string parse_err;
  const std::vector<core::EaEntry> subset = core::ParseEaBuffer(
      out_buf.data(), static_cast<size_t>(iosb.information), &parse_err);
  ASSERT_TRUE(parse_err.empty()) << parse_err;
  ASSERT_EQ(subset.size(), size_t{2});
  const core::EaEntry *e1 = FindEa(subset, "EA_ONE");
  const core::EaEntry *e3 = FindEa(subset, "EA_THREE");
  ASSERT_NE(e1, nullptr);
  ASSERT_NE(e3, nullptr);
  EXPECT_EQ(FindEa(subset, "EA_TWO"), nullptr);
  EXPECT_EQ(e1->value, val_one);
  EXPECT_EQ(e3->value, val_three);

  // Querying a nonexistent EA name in EaList returns an entry with
  // EaValueLength == 0 alongside any matching entries.
  {
    std::vector<uint8_t> missing_list =
        BuildGetEaListBuffer({"ea_one", "missing_ea"});
    std::vector<uint8_t> missing_out(4096, 0);
    nt::IoStatusBlock missing_iosb{};
    const NTSTATUS missing_st = ntdll.NtQueryEaFile(
        fh.value->get(), &missing_iosb, missing_out.data(),
        static_cast<ULONG>(missing_out.size()), /*return_single_entry=*/FALSE,
        missing_list.data(), static_cast<ULONG>(missing_list.size()), nullptr,
        /*restart_scan=*/TRUE);
    ASSERT_NT_STATUS(missing_st, STATUS_SUCCESS);
    ASSERT_LE(static_cast<size_t>(missing_iosb.information),
              missing_out.size());
    std::string missing_err;
    const std::vector<core::EaEntry> missing_res = core::ParseEaBuffer(
        missing_out.data(), static_cast<size_t>(missing_iosb.information),
        &missing_err);
    ASSERT_TRUE(missing_err.empty()) << missing_err;
    ASSERT_EQ(missing_res.size(), size_t{2});
    const core::EaEntry *found_one = FindEa(missing_res, "EA_ONE");
    const core::EaEntry *found_missing = FindEa(missing_res, "MISSING_EA");
    ASSERT_NE(found_one, nullptr);
    ASSERT_NE(found_missing, nullptr);
    EXPECT_EQ(found_one->value, val_one);
    EXPECT_EQ(found_missing->flags, 0u);
    EXPECT_TRUE(found_missing->value.empty());
  }
}

// Spec: [MS-FSA] 2.1.5.1 — a file whose EAs all lack FILE_NEED_EA can be
// opened with FILE_NO_EA_KNOWLEDGE.
TEST_F(InfoQueriesTest, ExtendedAttributesOptionalEaAllowsNoEaKnowledgeOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kExtendedAttributes);

  const std::wstring file_path = TestPath(L"ea_optional.dat");
  {
    auto fh = core::CreateWin32File(file_path, GENERIC_READ | GENERIC_WRITE,
                                    core::kShareAll, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(fh);
    ASSERT_NT_SUCCESS(
        SetEaEntries(fh.value->get(), {{0, "opt_ea", {'o', 'k'}}}));
    auto ea_size = QueryEaSize(fh.value->get());
    ASSERT_NT_SUCCESS(ea_size.status);
    ASSERT_GT(*ea_size.value, 0u);
  }

  auto opt_open =
      core::NtOpenFilePath(TestNtPath(L"ea_optional.dat"),
                           FILE_READ_DATA | SYNCHRONIZE, core::kShareAll,
                           nt::kFileNoEaKnowledge | nt::kFileNonDirectoryFile |
                               nt::kFileSynchronousIoNonalert);
  EXPECT_NT_SUCCESS(opt_open.status);
}

// Spec: [MS-FSA] 2.1.5.1 — a file carrying a FILE_NEED_EA extended attribute
// rejects opens that specify FILE_NO_EA_KNOWLEDGE with STATUS_ACCESS_DENIED,
// while opens without that option succeed.
TEST_F(InfoQueriesTest, ExtendedAttributesNeedEaBlocksNoEaKnowledgeOpen) {
  REQUIRE_FS_CAPABILITY(FsCapability::kExtendedAttributes);

  const std::wstring need_nt = TestNtPath(L"ea_need_block.dat");
  std::vector<uint8_t> need_buf =
      core::BuildEaBuffer({{nt::kFileNeedEa, "req_ea", {'!'}}});
  auto created = core::NtCreateFilePath(
      need_nt, FILE_GENERIC_READ | FILE_GENERIC_WRITE, FILE_ATTRIBUTE_NORMAL,
      core::kShareAll, nt::kFileCreate,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert, nullptr,
      need_buf.data(), static_cast<ULONG>(need_buf.size()));
  ASSERT_NT_SUCCESS(created.status);
  created.value->reset();

  auto blocked = core::NtOpenFilePath(
      need_nt, FILE_READ_DATA | SYNCHRONIZE, core::kShareAll,
      nt::kFileNoEaKnowledge | nt::kFileNonDirectoryFile |
          nt::kFileSynchronousIoNonalert);
  EXPECT_NT_STATUS(blocked.status, STATUS_ACCESS_DENIED);

  auto allowed = core::NtOpenFilePath(
      need_nt, FILE_READ_DATA | SYNCHRONIZE, core::kShareAll,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
  EXPECT_NT_SUCCESS(allowed.status);
}

// Spec: [MS-FSCC] 2.4.16 — NtSetEaFile rejects a structurally inconsistent
// FILE_FULL_EA_INFORMATION list with STATUS_EA_LIST_INCONSISTENT and stores
// nothing. (The I/O manager validates the list layout before the request
// reaches the filesystem.)
TEST_F(InfoQueriesTest, ExtendedAttributesInconsistentEaListRejected) {
  REQUIRE_FS_CAPABILITY(FsCapability::kExtendedAttributes);

  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtSetEaFile, nullptr);

  const std::wstring invalid_path = TestPath(L"ea_inconsistent.dat");
  auto fh =
      core::CreateWin32File(invalid_path, GENERIC_READ | GENERIC_WRITE,
                            core::kShareAll, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  // NextEntryOffset pointing far past buffer end is structurally inconsistent.
  std::vector<uint8_t> bad_buf(32, 0);
  auto *bad_hdr = reinterpret_cast<nt::FileFullEaInfo *>(bad_buf.data());
  bad_hdr->next_entry_offset = 4096;
  bad_hdr->flags = 0;
  bad_hdr->ea_name_length = 3;
  bad_hdr->ea_value_length = 2;
  std::memcpy(bad_hdr->ea_name, "bad\0ok", 6);
  nt::IoStatusBlock iosb{};
  const NTSTATUS bad_st =
      ntdll.NtSetEaFile(fh.value->get(), &iosb, bad_buf.data(),
                        static_cast<ULONG>(bad_buf.size()));
  EXPECT_NT_STATUS(bad_st, nt::kStatusEaListInconsistent);

  auto ea_size = QueryEaSize(fh.value->get());
  ASSERT_NT_SUCCESS(ea_size.status);
  EXPECT_EQ(*ea_size.value, 0u);
}

// Spec: [MS-FSCC] 2.4.16 — NtSetEaFile rejects a well-formed EA list whose
// packed size exceeds NTFS's 64 KiB per-file EA limit with
// STATUS_EA_TOO_LARGE and stores nothing.
TEST_F(InfoQueriesTest, ExtendedAttributesOversizedEaSetRejected) {
  REQUIRE_FS_CAPABILITY(FsCapability::kExtendedAttributes);

  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtSetEaFile, nullptr);

  const std::wstring big_path = TestPath(L"ea_oversized.dat");
  auto fh =
      core::CreateWin32File(big_path, GENERIC_READ | GENERIC_WRITE,
                            core::kShareAll, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  const std::vector<uint8_t> large_chunk(40000, 0x41);
  std::vector<uint8_t> oversized = core::BuildEaBuffer({
      {0, "big_ea_1", large_chunk},
      {0, "big_ea_2", large_chunk},
  });
  ASSERT_GT(oversized.size(), size_t{65536});
  nt::IoStatusBlock big_iosb{};
  const NTSTATUS big_st =
      ntdll.NtSetEaFile(fh.value->get(), &big_iosb, oversized.data(),
                        static_cast<ULONG>(oversized.size()));
  EXPECT_NT_STATUS(big_st, nt::kStatusEaTooLarge);

  auto ea_size = QueryEaSize(fh.value->get());
  ASSERT_NT_SUCCESS(ea_size.status);
  EXPECT_EQ(*ea_size.value, 0u);
}

// Spec: [MS-FSCC] 2.4.16 — an EA name containing a character that is not
// permitted in EA names ('?' here) is rejected with STATUS_INVALID_EA_NAME
// and nothing is stored.
TEST_F(InfoQueriesTest, ExtendedAttributesInvalidEaNameRejected) {
  REQUIRE_FS_CAPABILITY(FsCapability::kExtendedAttributes);

  const std::wstring file_path = TestPath(L"ea_bad_name.dat");
  auto fh =
      core::CreateWin32File(file_path, GENERIC_READ | GENERIC_WRITE,
                            core::kShareAll, CREATE_NEW, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  EXPECT_NT_STATUS(SetEaEntries(fh.value->get(), {{0, "bad?name", {'x'}}}),
                   STATUS_INVALID_EA_NAME);

  auto ea_size = QueryEaSize(fh.value->get());
  ASSERT_NT_SUCCESS(ea_size.status);
  EXPECT_EQ(*ea_size.value, 0u);
}

// Spec: [MS-FSCC] 2.4.16 — directories carry extended attributes exactly like
// files: an EA set on a directory handle is returned (upper-cased name,
// unchanged value) by NtQueryEaFile and counted by FileEaInformation.
TEST_F(InfoQueriesTest, ExtendedAttributesOnDirectory) {
  REQUIRE_FS_CAPABILITY(FsCapability::kExtendedAttributes);

  const std::wstring dir_path = TestPath(L"ea_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir_path.c_str(), nullptr));
  auto dh = core::CreateWin32File(
      dir_path,
      FILE_READ_EA | FILE_WRITE_EA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(dh);

  const std::vector<uint8_t> dir_val = {'d', 'i', 'r', 0x00, 0xFF};
  ASSERT_NT_SUCCESS(SetEaEntries(dh.value->get(), {{0, "dir_meta", dir_val}}));

  auto ea_size = QueryEaSize(dh.value->get());
  ASSERT_NT_SUCCESS(ea_size.status);
  EXPECT_GT(*ea_size.value, 0u);

  auto all_eas = QueryAllEas(dh.value->get());
  ASSERT_NT_STATUS(all_eas.status, STATUS_SUCCESS);
  ASSERT_EQ(all_eas.value->size(), size_t{1});
  const core::EaEntry *ea = FindEa(*all_eas.value, "DIR_META");
  ASSERT_NE(ea, nullptr);
  EXPECT_EQ(ea->flags, 0u);
  EXPECT_EQ(ea->value, dir_val);
  dh.value->reset();

  // Directory EA persists across close and reopen.
  auto reopened = core::CreateWin32File(
      dir_path, FILE_READ_EA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(reopened);
  auto reopened_size = QueryEaSize(reopened.value->get());
  ASSERT_NT_STATUS(reopened_size.status, STATUS_SUCCESS);
  EXPECT_EQ(*reopened_size.value, *ea_size.value);
  auto reopened_eas = QueryAllEas(reopened.value->get());
  ASSERT_NT_STATUS(reopened_eas.status, STATUS_SUCCESS);
  ASSERT_EQ(reopened_eas.value->size(), size_t{1});
  const core::EaEntry *reopened_ea = FindEa(*reopened_eas.value, "DIR_META");
  ASSERT_NE(reopened_ea, nullptr);
  EXPECT_EQ(reopened_ea->flags, 0u);
  EXPECT_EQ(reopened_ea->value, dir_val);
}

// Spec: FSCTL_CREATE_OR_GET/GET/DELETE_OBJECT_ID manage 16-byte Object IDs
// that resolve via OpenFileById(ObjectIdType) without deleting the file.
TEST_F(InfoQueriesTest, ObjectIdCreateGetAndOpenByObjectId) {
  REQUIRE_FS_CAPABILITY(FsCapability::kObjectIds);
  REQUIRE_LOCAL_VOLUME();

  const std::wstring file_path = TestPath(L"oid_target.dat");
  const std::string payload = "object-id-payload";
  ASSERT_WIN32_OK(core::WriteFileContents(file_path, payload));

  auto fh = core::CreateWin32File(file_path, GENERIC_READ | GENERIC_WRITE,
                                  core::kShareAll, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(fh);

  auto orig_idx = core::GetFileIndex(fh.value->get());
  ASSERT_WIN32_OK(orig_idx);

  // Fresh file has no Object ID yet.
  {
    FILE_OBJECTID_BUFFER probe{};
    DWORD returned = 0;
    EXPECT_WIN32_ERROR(
        ::DeviceIoControl(fh.value->get(), FSCTL_GET_OBJECT_ID, nullptr, 0,
                          &probe, sizeof(probe), &returned, nullptr),
        ERROR_FILE_NOT_FOUND);
  }

  // Create or get Object ID.
  FILE_OBJECTID_BUFFER created_oid{};
  {
    DWORD returned = 0;
    ASSERT_WIN32_TRUE(::DeviceIoControl(
        fh.value->get(), FSCTL_CREATE_OR_GET_OBJECT_ID, nullptr, 0,
        &created_oid, sizeof(created_oid), &returned, nullptr));
    EXPECT_EQ(returned, static_cast<DWORD>(sizeof(FILE_OBJECTID_BUFFER)));
    EXPECT_FALSE(helpers::AllBytesEqual(created_oid.ObjectId,
                                        sizeof(created_oid.ObjectId), 0));
  }

  // FSCTL_GET_OBJECT_ID returns the exact same 16-byte ObjectId.
  {
    FILE_OBJECTID_BUFFER fetched_oid{};
    DWORD returned = 0;
    ASSERT_WIN32_TRUE(::DeviceIoControl(
        fh.value->get(), FSCTL_GET_OBJECT_ID, nullptr, 0, &fetched_oid,
        sizeof(fetched_oid), &returned, nullptr));
    EXPECT_EQ(returned, static_cast<DWORD>(sizeof(FILE_OBJECTID_BUFFER)));
    EXPECT_EQ(std::memcmp(created_oid.ObjectId, fetched_oid.ObjectId,
                          sizeof(created_oid.ObjectId)),
              0);
  }

  // Second FSCTL_CREATE_OR_GET_OBJECT_ID is idempotent and returns the same ID.
  {
    FILE_OBJECTID_BUFFER second_oid{};
    DWORD returned = 0;
    ASSERT_WIN32_TRUE(::DeviceIoControl(
        fh.value->get(), FSCTL_CREATE_OR_GET_OBJECT_ID, nullptr, 0, &second_oid,
        sizeof(second_oid), &returned, nullptr));
    EXPECT_EQ(returned, static_cast<DWORD>(sizeof(FILE_OBJECTID_BUFFER)));
    EXPECT_EQ(std::memcmp(created_oid.ObjectId, second_oid.ObjectId,
                          sizeof(created_oid.ObjectId)),
              0);
  }

  auto dir_h = core::CreateWin32File(
      TempDir().ExtendedPath(), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(dir_h);

  FILE_ID_DESCRIPTOR desc{};
  desc.dwSize = sizeof(desc);
  desc.Type = ObjectIdType;
  static_assert(sizeof(desc.ObjectId) == sizeof(created_oid.ObjectId));
  std::memcpy(&desc.ObjectId, created_oid.ObjectId, sizeof(desc.ObjectId));

  // OpenFileById with ObjectIdType opens the exact same file.
  {
    ::SetLastError(ERROR_SUCCESS);
    core::UniqueHandle h_oid(::OpenFileById(
        dir_h.value->get(), &desc, GENERIC_READ, core::kShareAll, nullptr, 0));
    const DWORD open_err = ::GetLastError();
    ASSERT_TRUE(h_oid) << "OpenFileById(ObjectIdType) failed: "
                       << core::FormatWin32Error(open_err);

    auto rd = core::ReadAllBytes(h_oid.get());
    ASSERT_WIN32_OK(rd);
    EXPECT_EQ(*rd.value, payload);

    auto idx = core::GetFileIndex(h_oid.get());
    ASSERT_WIN32_OK(idx);
    EXPECT_EQ(*idx.value, *orig_idx.value);
  }

  // Delete Object ID metadata only; underlying file survives intact and
  // OpenFileById using the deleted Object ID fails.
  {
    DWORD returned = 0;
    ASSERT_WIN32_TRUE(::DeviceIoControl(fh.value->get(), FSCTL_DELETE_OBJECT_ID,
                                        nullptr, 0, nullptr, 0, &returned,
                                        nullptr));
  }
  {
    FILE_OBJECTID_BUFFER after_del{};
    DWORD returned = 0;
    EXPECT_WIN32_ERROR(
        ::DeviceIoControl(fh.value->get(), FSCTL_GET_OBJECT_ID, nullptr, 0,
                          &after_del, sizeof(after_del), &returned, nullptr),
        ERROR_FILE_NOT_FOUND);
  }
  {
    ::SetLastError(ERROR_SUCCESS);
    core::UniqueHandle stale_oid(::OpenFileById(
        dir_h.value->get(), &desc, GENERIC_READ, core::kShareAll, nullptr, 0));
    const DWORD stale_err = ::GetLastError();
    EXPECT_FALSE(stale_oid);
    EXPECT_WIN32_ERROR_CODE(stale_err, ERROR_FILE_NOT_FOUND);
  }
  fh.value->reset();

  EXPECT_TRUE(helpers::CheckFileContents(file_path, payload));
}

void ForceLink_InfoQueriesNotifyEa() {}

}  // namespace fstest
