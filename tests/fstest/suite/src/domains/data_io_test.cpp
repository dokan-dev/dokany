// SPDX-License-Identifier: MIT

#include "fstest/suite/register_suites.h"

#include "assertions.h"
#include "domain_fixtures.h"
#include "domain_helpers.h"
#include "fstest/core/file_ops.h"
#include "fstest/core/handle.h"
#include "fstest/core/nt_types.h"
#include "fstest/core/ntdll.h"
#include "fstest/core/os_info.h"
#include "fstest/core/security.h"
#include "fstest/core/status.h"
#include "fstest/suite/test_fixture.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <malloc.h>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fstest {
namespace {

class AlignedBuffer {
 public:
  AlignedBuffer() noexcept = default;
  AlignedBuffer(size_t size, size_t alignment) noexcept
      : ptr_(static_cast<uint8_t *>(::_aligned_malloc(size, alignment))),
        size_(ptr_ != nullptr ? size : 0) {}

  ~AlignedBuffer() { reset(); }

  AlignedBuffer(const AlignedBuffer &) = delete;
  AlignedBuffer &operator=(const AlignedBuffer &) = delete;

  AlignedBuffer(AlignedBuffer &&other) noexcept
      : ptr_(std::exchange(other.ptr_, nullptr)),
        size_(std::exchange(other.size_, 0)) {}

  AlignedBuffer &operator=(AlignedBuffer &&other) noexcept {
    if (this != &other) {
      reset();
      ptr_ = std::exchange(other.ptr_, nullptr);
      size_ = std::exchange(other.size_, 0);
    }
    return *this;
  }

  uint8_t *data() noexcept { return ptr_; }
  const uint8_t *data() const noexcept { return ptr_; }
  size_t size() const noexcept { return size_; }
  explicit operator bool() const noexcept { return ptr_ != nullptr; }

  void reset() noexcept {
    if (ptr_ != nullptr) {
      ::_aligned_free(ptr_);
      ptr_ = nullptr;
      size_ = 0;
    }
  }

 private:
  uint8_t *ptr_ = nullptr;
  size_t size_ = 0;
};

uint8_t PatternByte(size_t offset) noexcept {
  // Deterministic non-MZ benign byte pattern.
  return static_cast<uint8_t>(
      ((offset * 37u) + ((offset >> 11) * 17u) + 0x23u) & 0xFFu);
}

core::Win32Result<core::UniqueHandle> OpenRwFile(
    std::wstring_view path, DWORD disposition = OPEN_EXISTING,
    DWORD flags = FILE_ATTRIBUTE_NORMAL) {
  return core::CreateWin32File(path, GENERIC_READ | GENERIC_WRITE,
                               core::kShareAll, disposition, flags);
}

core::Win32Result<DWORD> OverlappedTransferAt(HANDLE h, uint64_t offset,
                                              void *buf, DWORD len,
                                              bool is_write, DWORD timeout_ms) {
  core::Win32Result<DWORD> res{};
  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!ev) {
    const DWORD err = ::GetLastError();
    res.error = (err != ERROR_SUCCESS) ? err : ERROR_GEN_FAILURE;
    return res;
  }

  OVERLAPPED ov = MakeOffsetOverlapped(offset, ev.get());
  ::SetLastError(ERROR_SUCCESS);
  const BOOL ok = is_write ? ::WriteFile(h, buf, len, nullptr, &ov)
                           : ::ReadFile(h, buf, len, nullptr, &ov);
  return helpers::CompleteOverlappedIo(h, &ov, ev.get(), ok, timeout_ms);
}

core::Win32Result<DWORD> OverlappedWriteAt(HANDLE h, uint64_t offset,
                                           const void *buf, DWORD len,
                                           DWORD timeout_ms) {
  return OverlappedTransferAt(h, offset, const_cast<void *>(buf), len,
                              /*is_write=*/true, timeout_ms);
}

core::Win32Result<DWORD> OverlappedReadAt(HANDLE h, uint64_t offset, void *buf,
                                          DWORD len, DWORD timeout_ms) {
  return OverlappedTransferAt(h, offset, buf, len, /*is_write=*/false,
                              timeout_ms);
}

// Cancels `ov` on `file` if it is still in flight and blocks until the kernel
// is done with it, so a caller-owned OVERLAPPED / buffer can safely leave
// scope. Harmless when the request already completed: CancelIoEx then fails
// ERROR_NOT_FOUND and GetOverlappedResult returns without waiting.
void CancelAndDrainOverlapped(HANDLE file, OVERLAPPED *ov) noexcept {
  ::CancelIoEx(file, ov);
  DWORD ignored = 0;
  ::GetOverlappedResult(file, ov, &ignored, /*bWait=*/TRUE);
}

// Issues one overlapped ReadFile/WriteFile on an IOCP-bound handle and
// dequeues its completion packet. `ov` lives in this frame (and `buf` in the
// caller's), so once the request is in flight every exit path either has
// dequeued the packet for `&ov` or cancels and drains the request first; a
// timeout or a foreign packet can therefore never leave the kernel completing
// into a dead stack frame. (A drained request still leaves its packet queued
// on `iocp`; that packet only carries the stale pointer value, which later
// calls report as a mismatch instead of dereferencing.)
::testing::AssertionResult IocpTransferAt(HANDLE file, HANDLE iocp,
                                          ULONG_PTR expected_key,
                                          uint64_t offset, void *buf, DWORD len,
                                          bool is_write, DWORD timeout_ms) {
  OVERLAPPED ov = MakeOffsetOverlapped(offset);
  ::SetLastError(ERROR_SUCCESS);
  const BOOL immediate_ok = is_write ? ::WriteFile(file, buf, len, nullptr, &ov)
                                     : ::ReadFile(file, buf, len, nullptr, &ov);
  if (immediate_ok == FALSE) {
    const DWORD err = ::GetLastError();
    if (err != static_cast<DWORD>(ERROR_IO_PENDING)) {
      // Failed synchronously: nothing is in flight and no packet is queued.
      return ::testing::AssertionFailure()
             << (is_write ? "WriteFile" : "ReadFile")
             << " failed immediately with " << core::FormatWin32Error(err);
    }
  }

  DWORD bytes_transferred = 0;
  ULONG_PTR completion_key = 0;
  LPOVERLAPPED done_ov = nullptr;
  ::SetLastError(ERROR_SUCCESS);
  const BOOL gqcs_ok = ::GetQueuedCompletionStatus(
      iocp, &bytes_transferred, &completion_key, &done_ov, timeout_ms);
  const DWORD gqcs_err = (gqcs_ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();

  if (done_ov != &ov) {
    CancelAndDrainOverlapped(file, &ov);
    if (done_ov == nullptr) {
      return ::testing::AssertionFailure()
             << "GetQueuedCompletionStatus dequeued no packet within "
             << timeout_ms << " ms: " << core::FormatWin32Error(gqcs_err);
    }
    return ::testing::AssertionFailure()
           << "GetQueuedCompletionStatus dequeued a packet for a different "
              "OVERLAPPED (key="
           << completion_key << ", bytes=" << bytes_transferred << ")";
  }
  if (gqcs_ok == FALSE) {
    return ::testing::AssertionFailure()
           << (is_write ? "WriteFile" : "ReadFile") << " completed with "
           << core::FormatWin32Error(gqcs_err);
  }
  if (completion_key != expected_key || bytes_transferred != len) {
    return ::testing::AssertionFailure()
           << "IOCP packet mismatch: key=" << completion_key << " (expected "
           << expected_key << "), bytes=" << bytes_transferred << " (expected "
           << len << ")";
  }
  return ::testing::AssertionSuccess();
}

// Owns the OVERLAPPED blocks, events, and buffers of a batch of overlapped
// requests issued on one handle before any of them is waited on. Every slot is
// heap-allocated and address-stable, and the destructor cancels and drains
// whatever is still in flight, so an early ASSERT_* return can never let the
// kernel complete I/O into freed memory. Declare it after the file handle it
// uses so it is destroyed first.
class OverlappedBatch {
 public:
  explicit OverlappedBatch(HANDLE file) noexcept : file_(file) {}

  ~OverlappedBatch() {
    for (auto &slot : slots_) {
      if (slot->in_flight) {
        ::CancelIoEx(file_, &slot->ov);
        DWORD ignored = 0;
        ::GetOverlappedResult(file_, &slot->ov, &ignored, /*bWait=*/TRUE);
      }
    }
  }

  OverlappedBatch(const OverlappedBatch &) = delete;
  OverlappedBatch &operator=(const OverlappedBatch &) = delete;

  // Issues one overlapped transfer of `buffer.size()` bytes at `offset`
  // without waiting for it and returns the index of its slot.
  core::Win32Result<size_t> Submit(uint64_t offset, std::vector<uint8_t> buffer,
                                   bool is_write) {
    core::Win32Result<size_t> res{};
    auto slot = std::make_unique<Slot>();
    ::SetLastError(ERROR_SUCCESS);
    slot->event.reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!slot->event.valid()) {
      const DWORD err = ::GetLastError();
      res.error = (err != ERROR_SUCCESS) ? err : ERROR_GEN_FAILURE;
      return res;
    }
    slot->buffer = std::move(buffer);
    slot->ov = MakeOffsetOverlapped(offset, slot->event.get());
    const DWORD len = static_cast<DWORD>(slot->buffer.size());
    ::SetLastError(ERROR_SUCCESS);
    const BOOL ok =
        is_write
            ? ::WriteFile(file_, slot->buffer.data(), len, nullptr, &slot->ov)
            : ::ReadFile(file_, slot->buffer.data(), len, nullptr, &slot->ov);
    if (ok == FALSE) {
      const DWORD err = ::GetLastError();
      if (err != static_cast<DWORD>(ERROR_IO_PENDING)) {
        res.error = (err != ERROR_SUCCESS) ? err : ERROR_GEN_FAILURE;
        return res;
      }
    }
    // Whether it completed inline (TRUE) or is pending, the result is
    // collected later through the slot's event and GetOverlappedResult.
    slot->in_flight = true;
    slots_.push_back(std::move(slot));
    res.error = ERROR_SUCCESS;
    res.value = slots_.size() - 1u;
    return res;
  }

  // Waits up to `timeout_ms` for slot `index` and returns the bytes
  // transferred. On timeout the slot stays in flight for the destructor.
  core::Win32Result<DWORD> Wait(size_t index, DWORD timeout_ms) {
    core::Win32Result<DWORD> res{};
    if (index >= slots_.size() || !slots_[index]->in_flight) {
      res.error = ERROR_INVALID_PARAMETER;
      return res;
    }
    Slot &slot = *slots_[index];
    DWORD transferred = 0;
    ::SetLastError(ERROR_SUCCESS);
    BOOL ok =
        ::GetOverlappedResult(file_, &slot.ov, &transferred, /*bWait=*/FALSE);
    DWORD err = (ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();
    if (ok == FALSE && err == static_cast<DWORD>(ERROR_IO_INCOMPLETE)) {
      // Still pending: wait on the request's own event, then collect.
      ::SetLastError(ERROR_SUCCESS);
      const DWORD wait_rc = ::WaitForSingleObject(slot.event.get(), timeout_ms);
      if (wait_rc != static_cast<DWORD>(WAIT_OBJECT_0)) {
        const DWORD wait_err = (wait_rc == static_cast<DWORD>(WAIT_TIMEOUT))
                                   ? static_cast<DWORD>(ERROR_TIMEOUT)
                                   : ::GetLastError();
        res.error = (wait_err != ERROR_SUCCESS) ? wait_err : ERROR_GEN_FAILURE;
        return res;
      }
      ::SetLastError(ERROR_SUCCESS);
      ok = ::GetOverlappedResult(file_, &slot.ov, &transferred,
                                 /*bWait=*/FALSE);
      err = (ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();
    }
    if (ok == FALSE) {
      res.error = (err != ERROR_SUCCESS) ? err : ERROR_GEN_FAILURE;
      if (res.error != static_cast<DWORD>(ERROR_IO_INCOMPLETE)) {
        slot.in_flight = false;
      }
      return res;
    }
    slot.in_flight = false;
    res.error = ERROR_SUCCESS;
    res.value = transferred;
    return res;
  }

  // Buffer of slot `index`; only meaningful once Wait(index) has succeeded.
  const std::vector<uint8_t> &Buffer(size_t index) const {
    return slots_[index]->buffer;
  }

 private:
  struct Slot {
    OVERLAPPED ov{};
    core::UniqueHandle event;
    std::vector<uint8_t> buffer;
    bool in_flight = false;
  };

  HANDLE file_ = nullptr;
  std::vector<std::unique_ptr<Slot>> slots_;
};

bool SeekTo(HANDLE h, int64_t offset, DWORD method,
            int64_t *new_pos_out = nullptr) noexcept {
  LARGE_INTEGER dist{};
  dist.QuadPart = offset;
  LARGE_INTEGER pos{};
  if (::SetFilePointerEx(h, dist, &pos, method) == FALSE) {
    return false;
  }
  if (new_pos_out != nullptr) {
    *new_pos_out = pos.QuadPart;
  }
  return true;
}

std::vector<DWORD> UnalignedSectorSizes(uint32_t bytes_per_sector) {
  std::vector<DWORD> sizes = {1u, 13u};
  if (bytes_per_sector >= 2u) {
    const DWORD half = static_cast<DWORD>(bytes_per_sector / 2u);
    if (std::find(sizes.begin(), sizes.end(), half) == sizes.end()) {
      sizes.push_back(half);
    }
  }
  return sizes;
}

::testing::AssertionResult CheckStandardInfoEof(HANDLE h, int64_t expected_eof,
                                                int64_t min_alloc = -1) {
  auto std_info = core::QueryStandardInfo(h);
  if (!std_info) {
    return ::testing::AssertionFailure()
           << "QueryStandardInfo failed: "
           << core::FormatNtStatus(std_info.status);
  }
  if (std_info.value->end_of_file.QuadPart != expected_eof) {
    return ::testing::AssertionFailure()
           << "Expected EndOfFile=" << expected_eof << ", got "
           << std_info.value->end_of_file.QuadPart;
  }
  if (min_alloc >= 0 && std_info.value->allocation_size.QuadPart < min_alloc) {
    return ::testing::AssertionFailure()
           << "Expected AllocationSize >= " << min_alloc << ", got "
           << std_info.value->allocation_size.QuadPart;
  }
  return ::testing::AssertionSuccess();
}

NTSTATUS SetValidDataLengthNt(HANDLE h, LONGLONG vdl) noexcept {
  nt::FileValidDataLengthInfo vdl_info{};
  vdl_info.valid_data_length.QuadPart = vdl;
  return core::SetFixedFileInfo(
             h, nt::FileInfoClass::FileValidDataLengthInformation, vdl_info)
      .status;
}

// NtReadFile / NtWriteFile at `byte_offset` with a stack IO_STATUS_BLOCK. Only
// valid on synchronous handles (FILE_SYNCHRONOUS_IO_*), which never return
// STATUS_PENDING. Should a handle pend anyway, the kernel would complete into
// `iosb` after this frame is gone, so wait for the request (the file object is
// signaled on completion), record an explicit failure, and return
// STATUS_PENDING, which no caller accepts as an expected status.
NTSTATUS NtTransferAt(HANDLE h, LONGLONG byte_offset, void *buf, ULONG len,
                      bool is_write, ULONG_PTR *info_out = nullptr) {
  if (info_out != nullptr) {
    *info_out = 0;
  }
  const auto &ntdll = core::Ntdll();
  if (ntdll.NtWriteFile == nullptr || ntdll.NtReadFile == nullptr) {
    return STATUS_NOT_IMPLEMENTED;
  }
  nt::IoStatusBlock iosb{};
  LARGE_INTEGER offset{};
  offset.QuadPart = byte_offset;
  const NTSTATUS st = is_write
                          ? ntdll.NtWriteFile(h, nullptr, nullptr, nullptr,
                                              &iosb, buf, len, &offset, nullptr)
                          : ntdll.NtReadFile(h, nullptr, nullptr, nullptr,
                                             &iosb, buf, len, &offset, nullptr);
  if (st == STATUS_PENDING) {
    ::WaitForSingleObject(h, INFINITE);
    ADD_FAILURE() << (is_write ? "NtWriteFile" : "NtReadFile")
                  << " returned STATUS_PENDING: NtTransferAt requires a "
                     "synchronous handle (final status "
                  << core::FormatNtStatus(iosb.status) << ")";
    return STATUS_PENDING;
  }
  if (info_out != nullptr) {
    *info_out = iosb.information;
  }
  return st;
}

// NtReadFile / NtWriteFile at `byte_offset` on an asynchronous handle (no
// FILE_SYNCHRONOUS_IO_*), waiting on a dedicated manual-reset event when the
// call returns STATUS_PENDING. On timeout, cancels and drains the request
// before returning so the kernel cannot complete into the stack `iosb`.
NTSTATUS NtAsyncTransferAt(HANDLE h, LONGLONG byte_offset, void *buf, ULONG len,
                           bool is_write, DWORD timeout_ms,
                           ULONG_PTR *info_out = nullptr) {
  if (info_out != nullptr) {
    *info_out = 0;
  }
  const auto &ntdll = core::Ntdll();
  if (ntdll.NtWriteFile == nullptr || ntdll.NtReadFile == nullptr) {
    return STATUS_NOT_IMPLEMENTED;
  }
  core::UniqueHandle ev(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
  if (!ev.valid()) {
    ADD_FAILURE() << "CreateEventW failed: "
                  << core::FormatWin32Error(::GetLastError());
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  nt::IoStatusBlock iosb{};
  LARGE_INTEGER offset{};
  offset.QuadPart = byte_offset;
  NTSTATUS st = STATUS_UNSUCCESSFUL;
  if (is_write) {
    st = ntdll.NtWriteFile(h, ev.get(), nullptr, nullptr, &iosb, buf, len,
                           &offset, nullptr);
  } else {
    st = ntdll.NtReadFile(h, ev.get(), nullptr, nullptr, &iosb, buf, len,
                          &offset, nullptr);
  }
  if (st == STATUS_PENDING) {
    const DWORD wait = ::WaitForSingleObject(ev.get(), timeout_ms);
    if (wait != static_cast<DWORD>(WAIT_OBJECT_0)) {
      ::CancelIoEx(h, nullptr);
      ::WaitForSingleObject(ev.get(), INFINITE);
      ADD_FAILURE() << "Async " << (is_write ? "NtWriteFile" : "NtReadFile")
                    << " did not complete within " << timeout_ms
                    << " ms (wait result " << wait << "); request cancelled";
      return STATUS_IO_TIMEOUT;
    }
    st = iosb.status;
  }
  if (info_out != nullptr) {
    *info_out = iosb.information;
  }
  return st;
}

NTSTATUS SetFilePositionNt(HANDLE h, LONGLONG offset) noexcept {
  nt::FilePositionInfo pos{};
  pos.current_byte_offset.QuadPart = offset;
  return core::SetFixedFileInfo(h, nt::FileInfoClass::FilePositionInformation,
                                pos)
      .status;
}

::testing::AssertionResult CheckFilePositionNt(HANDLE h, LONGLONG expected) {
  const auto res = core::QueryFixedFileInfo<nt::FilePositionInfo>(
      h, nt::FileInfoClass::FilePositionInformation);
  if (!res) {
    return ::testing::AssertionFailure()
           << "QueryFixedFileInfo(FilePositionInformation) failed: "
           << core::FormatNtStatus(res.status);
  }
  if (res.value->current_byte_offset.QuadPart != expected) {
    return ::testing::AssertionFailure()
           << "Expected CurrentByteOffset=" << expected << ", got "
           << res.value->current_byte_offset.QuadPart;
  }
  return ::testing::AssertionSuccess();
}

struct CopyProgressState {
  int calls = 0;
  LONGLONG last_total = -1;
  LONGLONG last_transferred = -1;
};

DWORD CALLBACK CopyProgressCallback(
    LARGE_INTEGER total_file_size, LARGE_INTEGER total_bytes_transferred,
    LARGE_INTEGER /*stream_size*/, LARGE_INTEGER /*stream_bytes_transferred*/,
    DWORD /*stream_number*/, DWORD /*callback_reason*/, HANDLE /*source_file*/,
    HANDLE /*destination_file*/, LPVOID data) {
  auto *state = static_cast<CopyProgressState *>(data);
  if (state != nullptr) {
    ++state->calls;
    state->last_total = total_file_size.QuadPart;
    state->last_transferred = total_bytes_transferred.QuadPart;
  }
  return PROGRESS_CONTINUE;
}

// Heap-allocated (std::shared_ptr) and self-contained: the worker dereferences
// nothing outside this object, so a worker that outlives a timed-out Join()
// can never touch the test's stack frame. `ok` / `error` may only be read
// after the worker has been joined.
struct StressWorkerContext {
  int tid = 0;
  int iterations = 0;
  std::wstring stress_dir;
  bool ok = true;
  std::string error;

  static DWORD WINAPI Run(LPVOID param) {
    auto *ctx = static_cast<StressWorkerContext *>(param);
    const int t = ctx->tid;
    const std::wstring &dir = ctx->stress_dir;

    auto fail = [&](const std::string &msg) {
      ctx->ok = false;
      ctx->error = msg;
    };

    for (int iter = 0; iter < ctx->iterations; ++iter) {
      const std::wstring filename =
          L"w" + std::to_wstring(t) + L"_i" + std::to_wstring(iter) + L".dat";
      const std::wstring fpath = core::JoinPath(dir, filename);

      const size_t payload_len =
          512u + static_cast<size_t>(((t * 31) + (iter * 17)) % 4096);
      std::vector<uint8_t> expected(payload_len);
      for (size_t i = 0; i < payload_len; ++i) {
        expected[i] = PatternByte(static_cast<size_t>(t * 997 + iter * 53) + i);
      }

      {
        auto h = OpenRwFile(fpath, CREATE_NEW);
        if (!h) {
          fail("CreateFileW failed on " + core::WideToUtf8(filename) + ": " +
               core::FormatWin32Error(h.error));
          return 0;
        }
        auto wr = core::WriteAllBytes(h.value->get(), expected.data(),
                                      expected.size());
        if (!wr) {
          fail("WriteAllBytes failed on " + core::WideToUtf8(filename) + ": " +
               core::FormatWin32Error(wr.error));
          return 0;
        }
        if (!SeekBegin(h.value->get(), 0)) {
          const DWORD seek_err = ::GetLastError();
          fail("SetFilePointerEx failed on " + core::WideToUtf8(filename) +
               ": " + core::FormatWin32Error(seek_err));
          return 0;
        }
        auto rd = core::ReadAllBytes(h.value->get());
        if (!rd) {
          fail("ReadAllBytes failed on " + core::WideToUtf8(filename) + ": " +
               core::FormatWin32Error(rd.error));
          return 0;
        }
        if (rd.value->size() != expected.size() ||
            std::memcmp(rd.value->data(), expected.data(), expected.size()) !=
                0) {
          fail("Data integrity mismatch on " + core::WideToUtf8(filename));
          return 0;
        }
      }

      // Enumerate the shared directory while peers create and delete their
      // own files. This worker's file is closed but not yet deleted, so it
      // must be listed exactly once, and no name may ever be returned twice.
      auto list = core::ListDirectoryWin32(dir);
      if (!list) {
        fail("ListDirectoryWin32 failed at iter " + std::to_string(iter) +
             ": " + core::FormatWin32Error(list.error));
        return 0;
      }
      std::vector<std::wstring> entries = *list.value;
      std::sort(entries.begin(), entries.end());
      const bool has_dot = std::binary_search(entries.begin(), entries.end(),
                                              std::wstring(L"."));
      const bool has_dotdot = std::binary_search(entries.begin(), entries.end(),
                                                 std::wstring(L".."));
      if (!has_dot || !has_dotdot) {
        fail("Directory listing missing . or .. at iter " +
             std::to_string(iter));
        return 0;
      }
      const auto duplicate = std::adjacent_find(entries.begin(), entries.end());
      if (duplicate != entries.end()) {
        fail("Directory listing returned '" + core::WideToUtf8(*duplicate) +
             "' more than once at iter " + std::to_string(iter));
        return 0;
      }
      if (!std::binary_search(entries.begin(), entries.end(), filename)) {
        fail("Directory listing is missing this worker's own file " +
             core::WideToUtf8(filename) + " at iter " + std::to_string(iter));
        return 0;
      }

      if (::DeleteFileW(fpath.c_str()) == FALSE) {
        const DWORD delete_err = ::GetLastError();
        fail("DeleteFileW failed on " + core::WideToUtf8(filename) + ": " +
             core::FormatWin32Error(delete_err));
        return 0;
      }
    }
    return 0;
  }
};

// Buffers and handle shared by the FILE_FLAG_NO_BUFFERING tests. Members are
// declared so the handle closes before the buffers are freed.
struct NoBufferingFile {
  uint32_t sector = 0;
  uint32_t total_size = 0;  // Two sectors.
  AlignedBuffer
      write_buf;           // `total_size` bytes of PatternByte, sector-aligned.
  AlignedBuffer read_buf;  // `total_size` zero bytes, sector-aligned.
  core::UniqueHandle handle;  // Opened with FILE_FLAG_NO_BUFFERING.

  std::string_view Pattern() const noexcept {
    return std::string_view(reinterpret_cast<const char *>(write_buf.data()),
                            total_size);
  }
};

::testing::AssertionResult InitNoBufferingBuffers(uint32_t sector,
                                                  NoBufferingFile *out) {
  if (sector < 512u || (sector & (sector - 1u)) != 0u) {
    return ::testing::AssertionFailure() << "Effective sector size " << sector
                                         << " is not a power of two >= 512";
  }
  out->sector = sector;
  out->total_size = sector * 2u;
  out->write_buf = AlignedBuffer(out->total_size, sector);
  out->read_buf = AlignedBuffer(out->total_size, sector);
  if (!out->write_buf || !out->read_buf) {
    return ::testing::AssertionFailure()
           << "_aligned_malloc(" << out->total_size << ", " << sector
           << ") failed";
  }
  for (size_t i = 0; i < out->total_size; ++i) {
    out->write_buf.data()[i] = PatternByte(i);
  }
  std::memset(out->read_buf.data(), 0, out->total_size);
  return ::testing::AssertionSuccess();
}

// Creates `path` holding two sectors of PatternByte data through an ordinary
// buffered handle, then opens it with FILE_FLAG_NO_BUFFERING. The rejection
// tests use this so they never depend on the unbuffered write path, which is a
// contract of its own (NoBufferingAlignedRoundTrip).
::testing::AssertionResult OpenPatternedNoBufferingFile(std::wstring_view path,
                                                        uint32_t sector,
                                                        NoBufferingFile *out) {
  if (auto init = InitNoBufferingBuffers(sector, out); !init) {
    return init;
  }
  auto seeded = core::WriteFileContents(path, out->Pattern());
  if (!seeded) {
    return ::testing::AssertionFailure()
           << "Failed to seed '" << core::WideToUtf8(path)
           << "': " << core::FormatWin32Error(seeded.error);
  }
  auto h = OpenRwFile(path, OPEN_EXISTING,
                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING);
  if (!h) {
    return ::testing::AssertionFailure()
           << "Failed to open '" << core::WideToUtf8(path)
           << "' with FILE_FLAG_NO_BUFFERING: "
           << core::FormatWin32Error(h.error);
  }
  out->handle = std::move(*h.value);
  return ::testing::AssertionSuccess();
}

}  // namespace

// Spec: [MS-FSA] 2.1.5.15.5 FileEndOfFileInformation -- extending EOF
// zero-fills newly exposed bytes and shrinking truncates file size persistently
// across close.
TEST_F(DataIoTest, SetEndOfFileExtendAndShrink) {
  const std::wstring path = TestPath(L"eof_extend_shrink.dat");

  auto h = OpenRwFile(path, CREATE_ALWAYS);
  ASSERT_WIN32_OK(h);

  auto info = core::GetByHandleInfo(h.value->get());
  ASSERT_WIN32_OK(info);
  EXPECT_EQ(core::FileSizeOf(*info.value), 0u);

  FILE_END_OF_FILE_INFO eof_info{};
  eof_info.EndOfFile.QuadPart = 42;
  ASSERT_WIN32_TRUE(::SetFileInformationByHandle(
      h.value->get(), FileEndOfFileInfo, &eof_info, sizeof(eof_info)));

  info = core::GetByHandleInfo(h.value->get());
  ASSERT_WIN32_OK(info);
  EXPECT_EQ(core::FileSizeOf(*info.value), 42u);

  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
  auto data = core::ReadAllBytes(h.value->get());
  ASSERT_WIN32_OK(data);
  ASSERT_EQ(data.value->size(), 42u);
  EXPECT_TRUE(helpers::AllBytesEqual(*data.value, '\0'));

  eof_info.EndOfFile.QuadPart = 13;
  ASSERT_WIN32_TRUE(::SetFileInformationByHandle(
      h.value->get(), FileEndOfFileInfo, &eof_info, sizeof(eof_info)));

  info = core::GetByHandleInfo(h.value->get());
  ASSERT_WIN32_OK(info);
  EXPECT_EQ(core::FileSizeOf(*info.value), 13u);

  h.value->reset();

  EXPECT_TRUE(helpers::CheckFileContents(path, std::string(13u, '\0')));
  ASSERT_WIN32_TRUE(::DeleteFileW(path.c_str()));
}

// Spec: [MS-FSA] 2.1.5.3 / 2.1.5.4 -- sequential ReadFile/WriteFile,
// SetFilePointerEx origins, short read at EOF, and 0-byte reads at/past EOF.
TEST_F(DataIoTest, ReadWriteBasicAndSeekOffsets) {
  const std::wstring path = TestPath(L"rw_seek.dat");

  auto h = OpenRwFile(path, CREATE_ALWAYS);
  ASSERT_WIN32_OK(h);

  const std::string part1 = "Hello, ";
  const std::string part2 = "NTFS world!";
  ASSERT_WIN32_OK(
      core::WriteAllBytes(h.value->get(), part1.data(), part1.size()));
  ASSERT_WIN32_OK(
      core::WriteAllBytes(h.value->get(), part2.data(), part2.size()));

  int64_t pos = -1;
  ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 0, FILE_CURRENT, &pos));
  EXPECT_EQ(pos, 18);

  ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 0, FILE_BEGIN, &pos));
  EXPECT_EQ(pos, 0);

  char buf[64]{};
  DWORD bytes_read = 0;
  ASSERT_WIN32_TRUE(::ReadFile(h.value->get(), buf, 5, &bytes_read, nullptr));
  EXPECT_EQ(bytes_read, 5u);
  EXPECT_EQ(std::string(buf, bytes_read), "Hello");

  ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 2, FILE_CURRENT, &pos));
  EXPECT_EQ(pos, 7);
  ASSERT_WIN32_TRUE(::ReadFile(h.value->get(), buf, 4, &bytes_read, nullptr));
  EXPECT_EQ(bytes_read, 4u);
  EXPECT_EQ(std::string(buf, bytes_read), "NTFS");

  // Straddling EOF returns exact remaining bytes + TRUE.
  ASSERT_WIN32_TRUE(SeekTo(h.value->get(), -6, FILE_END, &pos));
  EXPECT_EQ(pos, 12);
  ASSERT_WIN32_TRUE(
      ::ReadFile(h.value->get(), buf, sizeof(buf), &bytes_read, nullptr));
  EXPECT_EQ(bytes_read, 6u);
  EXPECT_EQ(std::string(buf, bytes_read), "world!");

  // Reading at EOF returns 0 bytes + TRUE.
  bytes_read = 99;
  ASSERT_WIN32_TRUE(::ReadFile(h.value->get(), buf, 16, &bytes_read, nullptr));
  EXPECT_EQ(bytes_read, 0u);

  // Reading past EOF returns 0 bytes + TRUE and does not extend file size.
  ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 100, FILE_BEGIN, &pos));
  EXPECT_EQ(pos, 100);
  bytes_read = 99;
  ASSERT_WIN32_TRUE(::ReadFile(h.value->get(), buf, 16, &bytes_read, nullptr));
  EXPECT_EQ(bytes_read, 0u);

  LARGE_INTEGER size{};
  ASSERT_WIN32_TRUE(::GetFileSizeEx(h.value->get(), &size));
  EXPECT_EQ(size.QuadPart, 18);
}

// Spec: [MS-FSA] 2.1.5.4 Write -- writing past EOF extends EndOfFile and
// zero-fills every unwritten byte in the intervening gap.
TEST_F(DataIoTest, WriteBeyondEofZeroFillsGap) {
  const std::wstring path = TestPath(L"write_gap.dat");

  auto h = OpenRwFile(path, CREATE_ALWAYS);
  ASSERT_WIN32_OK(h);

  constexpr int64_t kGapOffset = 65536;
  const std::string tail = "GAP_END_PAYLOAD!";
  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), kGapOffset));
  ASSERT_WIN32_OK(
      core::WriteAllBytes(h.value->get(), tail.data(), tail.size()));

  EXPECT_TRUE(CheckStandardInfoEof(
      h.value->get(), kGapOffset + static_cast<int64_t>(tail.size())));

  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
  auto contents = core::ReadAllBytes(h.value->get());
  ASSERT_WIN32_OK(contents);
  ASSERT_EQ(contents.value->size(),
            static_cast<size_t>(kGapOffset) + tail.size());
  EXPECT_TRUE(helpers::AllBytesEqual(
      std::string_view(contents.value->data(), static_cast<size_t>(kGapOffset)),
      '\0'));
  EXPECT_EQ(contents.value->substr(static_cast<size_t>(kGapOffset)), tail);
}

// Spec: [MS-FSA] 2.1.5.4 Write -- FILE_APPEND_DATA-only handles always append
// at current EOF, ignoring both file pointer position and OVERLAPPED.Offset.
TEST_F(DataIoTest, AppendOnlyHandleWritesAtCurrentEof) {
  const std::wstring path = TestPath(L"append_only.dat");

  auto init = core::WriteFileContents(path, "AAAA");
  ASSERT_WIN32_OK(init);

  // Synchronous append-only handle: seek to 0 must be ignored on WriteFile.
  {
    auto h = core::CreateWin32File(path, FILE_APPEND_DATA | SYNCHRONIZE,
                                   core::kShareAll, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);

    ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
    const std::string chunk = "BBBB";
    ASSERT_WIN32_OK(
        core::WriteAllBytes(h.value->get(), chunk.data(), chunk.size()));
  }

  // Overlapped append-only handle: explicit OVERLAPPED.Offset = 0 must also
  // append at EOF.
  {
    auto h = core::CreateWin32File(
        path, FILE_APPEND_DATA | SYNCHRONIZE, core::kShareAll, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
    ASSERT_WIN32_OK(h);

    const std::string chunk = "CCCC";
    auto wr = OverlappedWriteAt(h.value->get(), 0, chunk.data(),
                                static_cast<DWORD>(chunk.size()),
                                Config().timing.async_timeout_ms);
    ASSERT_WIN32_OK(wr);
    EXPECT_EQ(*wr.value, static_cast<DWORD>(chunk.size()));
    int64_t pos = -1;
    ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 0, FILE_CURRENT, &pos));
    EXPECT_EQ(pos, 0);
  }

  EXPECT_TRUE(helpers::CheckFileContents(path, "AAAABBBBCCCC"));
}

// Spec: [MS-FSA] 2.1.5.4 Write / WDK ZwWriteFile -- synchronous non-paging
// appends (FILE_APPEND_DATA-only handle, OVERLAPPED offset -1, and NtWriteFile
// with FILE_WRITE_TO_END_OF_FILE = -1) advance CurrentByteOffset to the new
// EOF so subsequent pointer-relative writes continue at EOF.
TEST_F(DataIoTest, SyncAppendWriteAdvancesFilePositionToNewEof) {
  // 1. Synchronous FILE_APPEND_DATA-only handle.
  {
    const std::wstring path = TestPath(L"sync_append_pos_only.dat");
    ASSERT_WIN32_OK(core::WriteFileContents(path, "AAAA"));
    auto h = core::CreateWin32File(path, FILE_APPEND_DATA | SYNCHRONIZE,
                                   core::kShareAll, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);
    ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
    const std::string chunk = "BBBB";
    ASSERT_WIN32_OK(
        core::WriteAllBytes(h.value->get(), chunk.data(), chunk.size()));
    int64_t pos = -1;
    ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 0, FILE_CURRENT, &pos));
    EXPECT_EQ(pos, 8);
    EXPECT_TRUE(helpers::CheckFileContents(path, "AAAABBBB"));
  }

  // 2. Synchronous read/write handle with OVERLAPPED(-1), then sequential
  // write.
  {
    const std::wstring path = TestPath(L"sync_append_pos_ov.dat");
    ASSERT_WIN32_OK(core::WriteFileContents(path, "HEAD_"));
    auto h = OpenRwFile(path, OPEN_EXISTING);
    ASSERT_WIN32_OK(h);
    ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));

    OVERLAPPED ov = MakeOffsetOverlapped(0xFFFFFFFFFFFFFFFFULL);
    const std::string tail1 = "TAIL1_";
    DWORD written = 0;
    ASSERT_WIN32_TRUE(::WriteFile(h.value->get(), tail1.data(),
                                  static_cast<DWORD>(tail1.size()), &written,
                                  &ov));
    EXPECT_EQ(written, static_cast<DWORD>(tail1.size()));
    int64_t pos = -1;
    ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 0, FILE_CURRENT, &pos));
    EXPECT_EQ(pos, 11);

    const std::string next = "NEXT";
    ASSERT_WIN32_OK(
        core::WriteAllBytes(h.value->get(), next.data(), next.size()));
    ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 0, FILE_CURRENT, &pos));
    EXPECT_EQ(pos, 15);
    h.value->reset();
    EXPECT_TRUE(helpers::CheckFileContents(path, "HEAD_TAIL1_NEXT"));
  }

  // 3. Synchronous NtWriteFile with FILE_WRITE_TO_END_OF_FILE (-1), then
  // FILE_USE_FILE_POINTER_POSITION (-2).
  {
    const std::wstring nt_path = TestNtPath(L"sync_append_pos_nt.dat");
    auto h = core::NtCreateFilePath(
        nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
        FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOverwriteIf,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
    ASSERT_NT_STATUS(h.status, STATUS_SUCCESS);

    const std::string header = "HEADER__";
    const std::string mid = "MID_DATA";
    const std::string eof_part = "_EOF_END";
    const std::string seq_part = "!SEQ";
    ULONG_PTR info = 0;
    ASSERT_NT_STATUS(
        NtTransferAt(h.value->get(), 0, const_cast<char *>(header.data()),
                     static_cast<ULONG>(header.size()),
                     /*is_write=*/true, &info),
        STATUS_SUCCESS);
    ASSERT_NT_STATUS(
        NtTransferAt(h.value->get(), 1024, const_cast<char *>(mid.data()),
                     static_cast<ULONG>(mid.size()),
                     /*is_write=*/true, &info),
        STATUS_SUCCESS);
    ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
    ASSERT_NT_STATUS(
        NtTransferAt(h.value->get(), -1, const_cast<char *>(eof_part.data()),
                     static_cast<ULONG>(eof_part.size()),
                     /*is_write=*/true, &info),
        STATUS_SUCCESS);
    int64_t pos = -1;
    ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 0, FILE_CURRENT, &pos));
    EXPECT_EQ(pos, 1040);

    ASSERT_NT_STATUS(
        NtTransferAt(h.value->get(), -2, const_cast<char *>(seq_part.data()),
                     static_cast<ULONG>(seq_part.size()),
                     /*is_write=*/true, &info),
        STATUS_SUCCESS);
    EXPECT_EQ(info, static_cast<ULONG_PTR>(seq_part.size()));
    ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 0, FILE_CURRENT, &pos));
    EXPECT_EQ(pos, 1044);

    char buf[20]{};
    ASSERT_NT_STATUS(
        NtTransferAt(h.value->get(), 1024, buf, 20, /*is_write=*/false, &info),
        STATUS_SUCCESS);
    EXPECT_EQ(info, ULONG_PTR{20});
    EXPECT_EQ(std::string(buf, 20), mid + eof_part + seq_part);
  }
}

// Spec: Win32 FILE_FLAG_OVERLAPPED / [MS-FSA] 2.1.5.3-4 -- overlapped writes
// and reads issued one at a time (each completed before the next starts) at
// non-monotonic explicit offsets land where OVERLAPPED.Offset says, stay
// coherent across two handles, and leave zero-filled gaps. Requests that are
// in flight simultaneously are covered by
// OverlappedConcurrentWritesAndReadsOnOneHandle.
TEST_F(DataIoTest, OverlappedAsyncReadWriteExplicitOffsets) {
  const std::wstring path = TestPath(L"overlapped_io.dat");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  auto h1 = OpenRwFile(path, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
  ASSERT_WIN32_OK(h1);

  struct ChunkSpec {
    uint64_t offset;
    std::string_view data;
  };
  constexpr std::array<ChunkSpec, 3> kH1Writes = {{
      {16384u, "SECOND_CHUNK_16!"},
      {0u, "FIRST_CHUNK_16B!"},
      {8192u, "THIRD_CHUNK_16B!"},
  }};
  for (const auto &chunk : kH1Writes) {
    auto wr =
        OverlappedWriteAt(h1.value->get(), chunk.offset, chunk.data.data(),
                          static_cast<DWORD>(chunk.data.size()), timeout_ms);
    ASSERT_WIN32_OK(wr);
    EXPECT_EQ(*wr.value, static_cast<DWORD>(chunk.data.size()));
  }

  // Second overlapped handle writing another offset must not disturb H1.
  auto h2 = OpenRwFile(path, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
  ASSERT_WIN32_OK(h2);
  constexpr ChunkSpec kH2Write = {24576u, "HANDLE2_CHUNK16!"};
  auto wr3 =
      OverlappedWriteAt(h2.value->get(), kH2Write.offset, kH2Write.data.data(),
                        static_cast<DWORD>(kH2Write.data.size()), timeout_ms);
  ASSERT_WIN32_OK(wr3);
  EXPECT_EQ(*wr3.value, static_cast<DWORD>(kH2Write.data.size()));

  // Read back out of order from H1 and verify zero-filled gap too.
  constexpr std::array<ChunkSpec, 4> kReadOrder = {{
      kH1Writes[2],
      kH1Writes[1],
      kH1Writes[0],
      kH2Write,
  }};
  char buf[16]{};
  for (const auto &expected : kReadOrder) {
    auto rd =
        OverlappedReadAt(h1.value->get(), expected.offset, buf,
                         static_cast<DWORD>(expected.data.size()), timeout_ms);
    ASSERT_WIN32_OK(rd);
    EXPECT_EQ(*rd.value, static_cast<DWORD>(expected.data.size()));
    EXPECT_EQ(std::string_view(buf, *rd.value), expected.data);
  }

  EXPECT_TRUE(CheckStandardInfoEof(h1.value->get(), 24592));

  constexpr std::array<uint64_t, 3> kGapOffsets = {16u, 8208u, 16400u};
  constexpr size_t kGapLen = 8192u - 16u;
  for (const uint64_t gap_off : kGapOffsets) {
    SCOPED_TRACE("gap_offset=" + std::to_string(gap_off));
    std::vector<uint8_t> gap(kGapLen, 0xFF);
    auto rd_gap = OverlappedReadAt(h1.value->get(), gap_off, gap.data(),
                                   static_cast<DWORD>(gap.size()), timeout_ms);
    ASSERT_WIN32_OK(rd_gap);
    EXPECT_EQ(*rd_gap.value, static_cast<DWORD>(gap.size()));
    EXPECT_TRUE(helpers::AllBytesEqual(gap, 0x00));
  }
}

// Spec: Win32 FILE_FLAG_OVERLAPPED / [MS-FSA] 2.1.5.3-4 -- several overlapped
// requests issued on one handle before any of them is waited on each transfer
// their full length at their own OVERLAPPED.Offset, independent of submission
// and completion order.
TEST_F(DataIoTest, OverlappedConcurrentWritesAndReadsOnOneHandle) {
  const std::wstring path = TestPath(L"overlapped_concurrent.dat");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  constexpr size_t kRequests = 8;
  constexpr size_t kChunk = 65536;
  // Chunk indexes in submission order (deliberately neither ascending nor
  // descending file offsets).
  constexpr std::array<size_t, kRequests> kWriteOrder = {5, 0, 7, 2,
                                                         6, 1, 4, 3};
  constexpr std::array<size_t, kRequests> kReadOrder = {3, 6, 0, 5, 1, 7, 2, 4};

  auto h = OpenRwFile(path, CREATE_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
  ASSERT_WIN32_OK(h);

  {
    OverlappedBatch writes(h.value->get());
    std::array<size_t, kRequests> slot_of{};
    for (const size_t chunk_index : kWriteOrder) {
      const size_t file_offset = chunk_index * kChunk;
      std::vector<uint8_t> chunk(kChunk);
      for (size_t i = 0; i < kChunk; ++i) {
        chunk[i] = PatternByte(file_offset + i);
      }
      auto submitted = writes.Submit(static_cast<uint64_t>(file_offset),
                                     std::move(chunk), /*is_write=*/true);
      ASSERT_WIN32_OK(submitted) << "WriteFile for chunk " << chunk_index;
      slot_of[chunk_index] = *submitted.value;
    }
    for (size_t chunk_index = 0; chunk_index < kRequests; ++chunk_index) {
      auto done = writes.Wait(slot_of[chunk_index], timeout_ms);
      ASSERT_WIN32_OK(done) << "Write completion for chunk " << chunk_index;
      EXPECT_EQ(*done.value, static_cast<DWORD>(kChunk))
          << "chunk " << chunk_index;
    }
  }

  EXPECT_TRUE(CheckStandardInfoEof(h.value->get(),
                                   static_cast<int64_t>(kRequests * kChunk)));

  {
    OverlappedBatch reads(h.value->get());
    std::array<size_t, kRequests> slot_of{};
    for (const size_t chunk_index : kReadOrder) {
      auto submitted =
          reads.Submit(static_cast<uint64_t>(chunk_index * kChunk),
                       std::vector<uint8_t>(kChunk, 0xEE), /*is_write=*/false);
      ASSERT_WIN32_OK(submitted) << "ReadFile for chunk " << chunk_index;
      slot_of[chunk_index] = *submitted.value;
    }
    for (size_t chunk_index = 0; chunk_index < kRequests; ++chunk_index) {
      auto done = reads.Wait(slot_of[chunk_index], timeout_ms);
      ASSERT_WIN32_OK(done) << "Read completion for chunk " << chunk_index;
      ASSERT_EQ(*done.value, static_cast<DWORD>(kChunk))
          << "chunk " << chunk_index;
      const std::vector<uint8_t> &data = reads.Buffer(slot_of[chunk_index]);
      const size_t file_offset = chunk_index * kChunk;
      size_t first_bad = kChunk;
      for (size_t i = 0; i < kChunk; ++i) {
        if (data[i] != PatternByte(file_offset + i)) {
          first_bad = i;
          break;
        }
      }
      EXPECT_EQ(first_bad, kChunk)
          << "chunk " << chunk_index << " differs from the written pattern at "
          << "file offset " << (file_offset + first_bad);
    }
  }
}

// Spec: Win32 IOCP / CancelIoEx -- overlapped WriteFile/ReadFile on an IOCP
// handle post completion packets, CancelIoEx on an idle handle returns
// ERROR_NOT_FOUND, and CancelIoEx cancels a real pending IRP with
// ERROR_OPERATION_ABORTED.
TEST_F(DataIoTest, OverlappedAsyncReadWriteIocpAndCancelIoEx) {
  const std::wstring path = TestPath(L"overlapped_iocp.dat");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;
  constexpr ULONG_PTR kCompletionKey = 0x1A2B3C4Du;

  ::SetLastError(ERROR_SUCCESS);
  core::UniqueHandle iocp(
      ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0));
  const DWORD iocp_err = ::GetLastError();
  ASSERT_TRUE(iocp.valid()) << core::FormatWin32Error(iocp_err);

  auto h = OpenRwFile(path, CREATE_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
  ASSERT_WIN32_OK(h);

  ::SetLastError(ERROR_SUCCESS);
  HANDLE attached =
      ::CreateIoCompletionPort(h.value->get(), iocp.get(), kCompletionKey, 0);
  const DWORD attach_err = ::GetLastError();
  ASSERT_EQ(attached, iocp.get()) << core::FormatWin32Error(attach_err);

  std::string high_payload = "IOCP_HIGH_CHUNK!";
  std::string base_payload = "IOCP_BASE_CHUNK!";

  ASSERT_TRUE(IocpTransferAt(
      h.value->get(), iocp.get(), kCompletionKey, 8192, high_payload.data(),
      static_cast<DWORD>(high_payload.size()), /*is_write=*/true, timeout_ms));
  ASSERT_TRUE(IocpTransferAt(
      h.value->get(), iocp.get(), kCompletionKey, 0, base_payload.data(),
      static_cast<DWORD>(base_payload.size()), /*is_write=*/true, timeout_ms));

  char read_buf[16]{};
  ASSERT_TRUE(IocpTransferAt(h.value->get(), iocp.get(), kCompletionKey, 8192,
                             read_buf, sizeof(read_buf), /*is_write=*/false,
                             timeout_ms));
  EXPECT_EQ(std::string(read_buf, 16), high_payload);

  std::memset(read_buf, 0, sizeof(read_buf));
  ASSERT_TRUE(IocpTransferAt(h.value->get(), iocp.get(), kCompletionKey, 0,
                             read_buf, sizeof(read_buf), /*is_write=*/false,
                             timeout_ms));
  EXPECT_EQ(std::string(read_buf, 16), base_payload);

  std::array<uint8_t, 64> gap_buf{};
  gap_buf.fill(0xAA);
  ASSERT_TRUE(IocpTransferAt(h.value->get(), iocp.get(), kCompletionKey, 4096,
                             gap_buf.data(), static_cast<DWORD>(gap_buf.size()),
                             /*is_write=*/false, timeout_ms));
  EXPECT_TRUE(helpers::AllBytesEqual(gap_buf.data(), gap_buf.size(), 0x00));

  // CancelIoEx on an idle handle with zero pending IRPs returns
  // ERROR_NOT_FOUND.
  EXPECT_WIN32_ERROR(::CancelIoEx(h.value->get(), nullptr), ERROR_NOT_FOUND);
  OVERLAPPED idle_ov = MakeOffsetOverlapped(0);
  EXPECT_WIN32_ERROR(::CancelIoEx(h.value->get(), &idle_ov), ERROR_NOT_FOUND);

  // CancelIoEx on a real pending overlapped LockFileEx IRP aborts it and
  // delivers ERROR_OPERATION_ABORTED to the bound IOCP.
  {
    auto h_blocker = OpenRwFile(path, OPEN_EXISTING);
    ASSERT_WIN32_OK(h_blocker);
    OVERLAPPED blk_ov = MakeOffsetOverlapped(0);
    ASSERT_WIN32_TRUE(
        ::LockFileEx(h_blocker.value->get(),
                     LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                     /*dwReserved=*/0, 64, 0, &blk_ov));
    bool blocker_locked = true;

    // Declared before `lock_guard` so `~PendingLockGuard` cancels, releases
    // `h_blocker` if needed, and blocks in `GetOverlappedResult(..., TRUE)`
    // before `pending_lock_ov` or `blk_ov` can leave scope on any exit path.
    OVERLAPPED pending_lock_ov = MakeOffsetOverlapped(0);
    struct PendingLockGuard {
      HANDLE file = INVALID_HANDLE_VALUE;
      HANDLE blocker = INVALID_HANDLE_VALUE;
      OVERLAPPED *blocker_ov = nullptr;
      bool *blocker_locked_flag = nullptr;
      OVERLAPPED *ov = nullptr;
      bool armed = false;

      void Drain() noexcept {
        if (!armed) {
          return;
        }
        armed = false;
        ::CancelIoEx(file, ov);
        if (blocker_locked_flag != nullptr && *blocker_locked_flag) {
          *blocker_locked_flag = false;
          ::UnlockFileEx(blocker, /*dwReserved=*/0, 64, 0, blocker_ov);
        }
        DWORD ignored = 0;
        ::GetOverlappedResult(file, ov, &ignored, /*bWait=*/TRUE);
      }

      ~PendingLockGuard() { Drain(); }
    } lock_guard{h.value->get(),  h_blocker.value->get(), &blk_ov,
                 &blocker_locked, &pending_lock_ov,       /*armed=*/false};

    ::SetLastError(ERROR_SUCCESS);
    const BOOL lock_ok =
        ::LockFileEx(h.value->get(), LOCKFILE_EXCLUSIVE_LOCK, /*dwReserved=*/0,
                     64, 0, &pending_lock_ov);
    const DWORD lock_err =
        (lock_ok != FALSE) ? ERROR_SUCCESS : ::GetLastError();
    if (lock_ok != FALSE || lock_err == ERROR_IO_PENDING) {
      lock_guard.armed = true;
    }
    ASSERT_EQ(lock_ok, FALSE);
    ASSERT_WIN32_ERROR_CODE(lock_err, ERROR_IO_PENDING);

    ASSERT_WIN32_TRUE(::CancelIoEx(h.value->get(), &pending_lock_ov));

    DWORD cancel_bytes = 0;
    ULONG_PTR cancel_key = 0;
    LPOVERLAPPED cancel_done_ov = nullptr;
    ::SetLastError(ERROR_SUCCESS);
    const BOOL gqcs_ok = ::GetQueuedCompletionStatus(
        iocp.get(), &cancel_bytes, &cancel_key, &cancel_done_ov, timeout_ms);
    const DWORD gqcs_err = ::GetLastError();
    if (cancel_done_ov == &pending_lock_ov) {
      lock_guard.armed = false;
    } else {
      // Timeout or stale foreign packet: drain `pending_lock_ov` before stack
      // teardown.
      lock_guard.Drain();
    }
    EXPECT_EQ(gqcs_ok, FALSE);
    EXPECT_EQ(cancel_done_ov, &pending_lock_ov);
    EXPECT_EQ(cancel_key, kCompletionKey);
    EXPECT_WIN32_ERROR_CODE(gqcs_err, ERROR_OPERATION_ABORTED);

    if (blocker_locked) {
      blocker_locked = false;
      ASSERT_WIN32_TRUE(::UnlockFileEx(h_blocker.value->get(), /*dwReserved=*/0,
                                       64, 0, &blk_ov));
    }
  }
}

// Spec: [MS-FSA] 2.1.5.15.5 FileEndOfFileInformation -- shrinking EOF discards
// truncated tail data so re-extending returns zeroes rather than stale bytes.
TEST_F(DataIoTest, SetEndOfFileShrinkAndReExtendZeroFillsOldData) {
  const std::wstring path = TestPath(L"shrink_reextend.dat");

  auto h = OpenRwFile(path, CREATE_ALWAYS);
  ASSERT_WIN32_OK(h);

  constexpr size_t kInitialSize = 16384;
  constexpr size_t kShrinkSize = 4096;
  std::vector<uint8_t> pattern(kInitialSize, 0xA5);
  ASSERT_WIN32_OK(
      core::WriteAllBytes(h.value->get(), pattern.data(), pattern.size()));

  ASSERT_WIN32_TRUE(
      SeekBegin(h.value->get(), static_cast<int64_t>(kShrinkSize)));
  ASSERT_WIN32_TRUE(::SetEndOfFile(h.value->get()));

  LARGE_INTEGER sz{};
  ASSERT_WIN32_TRUE(::GetFileSizeEx(h.value->get(), &sz));
  EXPECT_EQ(sz.QuadPart, static_cast<LONGLONG>(kShrinkSize));

  ASSERT_WIN32_TRUE(
      SeekBegin(h.value->get(), static_cast<int64_t>(kInitialSize)));
  ASSERT_WIN32_TRUE(::SetEndOfFile(h.value->get()));

  ASSERT_WIN32_TRUE(::GetFileSizeEx(h.value->get(), &sz));
  EXPECT_EQ(sz.QuadPart, static_cast<LONGLONG>(kInitialSize));

  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
  auto contents = core::ReadAllBytes(h.value->get());
  ASSERT_WIN32_OK(contents);
  ASSERT_EQ(contents.value->size(), kInitialSize);

  const auto *bytes = reinterpret_cast<const uint8_t *>(contents.value->data());
  EXPECT_TRUE(helpers::AllBytesEqual(bytes, kShrinkSize, 0xA5));
  EXPECT_TRUE(helpers::AllBytesEqual(bytes + kShrinkSize,
                                     kInitialSize - kShrinkSize, 0x00));
}

// Spec: [MS-FSA] 2.1.5.15.1 FileAllocationInformation -- preallocation raises
// AllocationSize without moving EOF, and shrinking allocation truncates EOF.
TEST_F(DataIoTest, FileAllocationInfoPreallocateAndTruncate) {
  const std::wstring path = TestPath(L"alloc_info.dat");

  auto h = OpenRwFile(path, CREATE_ALWAYS);
  ASSERT_WIN32_OK(h);

  auto info = core::GetByHandleInfo(h.value->get());
  ASSERT_WIN32_OK(info);
  if ((info.value->dwFileAttributes & FILE_ATTRIBUTE_COMPRESSED) != 0) {
    ASSERT_WIN32_OK(
        core::SetCompressionState(h.value->get(), COMPRESSION_FORMAT_NONE));
  }

  const int64_t expected_alloc =
      std::max<int64_t>(4096, Caps().bytes_per_cluster);
  const int64_t prealloc = std::max<int64_t>(65536, expected_alloc * 4);
  const int64_t write_len = prealloc / 2;

  // Preallocate at least 64 KiB (guaranteed non-resident) and query on the SAME
  // open handle before closing (NTFS truncates excess preallocation on
  // cleanup).
  ASSERT_NT_STATUS(core::SetAllocationSizeNt(h.value->get(), prealloc).status,
                   STATUS_SUCCESS);
  EXPECT_TRUE(CheckStandardInfoEof(h.value->get(), 0, prealloc));

  // Write half of prealloc: AllocationSize must remain at least prealloc.
  std::vector<uint8_t> payload(static_cast<size_t>(write_len), 0x5C);
  ASSERT_WIN32_OK(
      core::WriteAllBytes(h.value->get(), payload.data(), payload.size()));
  EXPECT_TRUE(CheckStandardInfoEof(h.value->get(), write_len, prealloc));

  // Shrink allocation to expected_alloc: must shrink both AllocationSize and
  // EOF, preserve leading bytes, and discard tail bytes upon re-extension.
  ASSERT_NT_STATUS(
      core::SetAllocationSizeNt(h.value->get(), expected_alloc).status,
      STATUS_SUCCESS);
  auto shrunk = core::QueryStandardInfo(h.value->get());
  ASSERT_NT_STATUS(shrunk.status, STATUS_SUCCESS);
  EXPECT_EQ(shrunk.value->end_of_file.QuadPart, expected_alloc);
  EXPECT_EQ(shrunk.value->allocation_size.QuadPart, expected_alloc);

  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
  auto kept = core::ReadAllBytes(h.value->get());
  ASSERT_WIN32_OK(kept);
  ASSERT_EQ(kept.value->size(), static_cast<size_t>(expected_alloc));
  EXPECT_TRUE(helpers::AllBytesEqual(
      reinterpret_cast<const uint8_t *>(kept.value->data()),
      static_cast<size_t>(expected_alloc), 0x5C));

  ASSERT_NT_STATUS(core::SetEndOfFileNt(h.value->get(), write_len).status,
                   STATUS_SUCCESS);
  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
  auto extended = core::ReadAllBytes(h.value->get());
  ASSERT_WIN32_OK(extended);
  ASSERT_EQ(extended.value->size(), static_cast<size_t>(write_len));
  const auto *ext_bytes =
      reinterpret_cast<const uint8_t *>(extended.value->data());
  EXPECT_TRUE(helpers::AllBytesEqual(
      ext_bytes, static_cast<size_t>(expected_alloc), 0x5C));
  EXPECT_TRUE(helpers::AllBytesEqual(
      ext_bytes + expected_alloc,
      static_cast<size_t>(write_len - expected_alloc), 0x00));
}

// Spec: [MS-FSA] 2.1.5.5 Cleanup / Win32 FileAllocationInfo -- closing the
// last open handle to a 0-byte file trims unused preallocation back to 0.
TEST_F(DataIoTest, FileAllocationInfoExcessPreallocationTrimmedOnClose) {
  const std::wstring path = TestPath(L"alloc_trim_on_close.dat");
  const int64_t prealloc =
      std::max<int64_t>(65536, static_cast<int64_t>(Caps().bytes_per_cluster));

  {
    auto h = OpenRwFile(path, CREATE_ALWAYS);
    ASSERT_WIN32_OK(h);
    auto info = core::GetByHandleInfo(h.value->get());
    ASSERT_WIN32_OK(info);
    if ((info.value->dwFileAttributes & FILE_ATTRIBUTE_COMPRESSED) != 0) {
      ASSERT_WIN32_OK(
          core::SetCompressionState(h.value->get(), COMPRESSION_FORMAT_NONE));
    }
    ASSERT_NT_STATUS(core::SetAllocationSizeNt(h.value->get(), prealloc).status,
                     STATUS_SUCCESS);
    EXPECT_TRUE(CheckStandardInfoEof(h.value->get(), 0, prealloc));
  }

  auto reopened =
      core::CreateWin32File(path, FILE_READ_ATTRIBUTES, core::kShareAll,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(reopened);
  auto std_info = core::QueryStandardInfo(reopened.value->get());
  ASSERT_NT_STATUS(std_info.status, STATUS_SUCCESS);
  EXPECT_EQ(std_info.value->end_of_file.QuadPart, 0);
  EXPECT_EQ(std_info.value->allocation_size.QuadPart, 0);
}

// Spec: [MS-FSA] 2.1.5.3 / 2.1.5.4 -- writes and overwrites on one open handle
// are immediately visible to concurrent reader handles without closing.
TEST_F(DataIoTest, MultiHandleReadWriteCoherence) {
  const std::wstring path = TestPath(L"coherence.dat");

  auto init = core::WriteFileContents(path, "INITIAL_0000");
  ASSERT_WIN32_OK(init);

  auto h_write = core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_write);

  auto h_read = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_read);

  auto read1 = core::ReadAllBytes(h_read.value->get());
  ASSERT_WIN32_OK(read1);
  EXPECT_EQ(*read1.value, "INITIAL_0000");

  const std::string updated = "UPDATED_DATA_EXTENDED!";
  ASSERT_WIN32_OK(core::WriteAllBytes(h_write.value->get(), updated.data(),
                                      updated.size()));

  LARGE_INTEGER sz{};
  ASSERT_WIN32_TRUE(::GetFileSizeEx(h_read.value->get(), &sz));
  EXPECT_EQ(sz.QuadPart, static_cast<LONGLONG>(updated.size()));

  ASSERT_WIN32_TRUE(SeekBegin(h_read.value->get(), 0));
  auto read2 = core::ReadAllBytes(h_read.value->get());
  ASSERT_WIN32_OK(read2);
  EXPECT_EQ(*read2.value, updated);

  // Mid-file overwrite on H1 immediately visible on H2.
  ASSERT_WIN32_TRUE(SeekBegin(h_write.value->get(), 8));
  const std::string patch = "ABCD";
  ASSERT_WIN32_OK(
      core::WriteAllBytes(h_write.value->get(), patch.data(), patch.size()));

  ASSERT_WIN32_TRUE(SeekBegin(h_read.value->get(), 0));
  auto read3 = core::ReadAllBytes(h_read.value->get());
  ASSERT_WIN32_OK(read3);
  EXPECT_EQ(*read3.value, "UPDATED_ABCD_EXTENDED!");
}

// Spec: Win32 File Buffering / [MS-FSA] 2.1.5.3-4 -- on a
// FILE_FLAG_NO_BUFFERING handle, sector-aligned writes and reads (aligned
// length, offset, and buffer address) round-trip data byte for byte.
TEST_F(DataIoTest, NoBufferingAlignedRoundTrip) {
  const std::wstring path = TestPath(L"no_buffering_roundtrip.dat");
  NoBufferingFile nb;
  ASSERT_TRUE(InitNoBufferingBuffers(EffectiveSectorSize(), &nb));

  auto h = OpenRwFile(path, CREATE_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING);
  ASSERT_WIN32_OK(h);
  nb.handle = std::move(*h.value);

  DWORD transferred = 0;
  ASSERT_WIN32_TRUE(::WriteFile(nb.handle.get(), nb.write_buf.data(),
                                nb.total_size, &transferred, nullptr));
  EXPECT_EQ(transferred, nb.total_size);

  ASSERT_WIN32_TRUE(SeekBegin(nb.handle.get(), 0));
  transferred = 0;
  ASSERT_WIN32_TRUE(::ReadFile(nb.handle.get(), nb.read_buf.data(),
                               nb.total_size, &transferred, nullptr));
  EXPECT_EQ(transferred, nb.total_size);
  EXPECT_EQ(std::memcmp(nb.write_buf.data(), nb.read_buf.data(), nb.total_size),
            0);

  // Aligned read of the second sector only.
  std::memset(nb.read_buf.data(), 0, nb.total_size);
  ASSERT_WIN32_TRUE(
      SeekBegin(nb.handle.get(), static_cast<int64_t>(nb.sector)));
  transferred = 0;
  ASSERT_WIN32_TRUE(::ReadFile(nb.handle.get(), nb.read_buf.data(), nb.sector,
                               &transferred, nullptr));
  EXPECT_EQ(transferred, nb.sector);
  EXPECT_EQ(std::memcmp(nb.write_buf.data() + nb.sector, nb.read_buf.data(),
                        nb.sector),
            0);
}

// Spec: Win32 File Buffering -- on a FILE_FLAG_NO_BUFFERING handle a transfer
// length that is not a multiple of the sector size fails
// ERROR_INVALID_PARAMETER for both WriteFile and ReadFile.
TEST_F(DataIoTest, NoBufferingUnalignedLengthRejected) {
  const std::wstring path = TestPath(L"no_buffering_bad_len.dat");
  NoBufferingFile nb;
  ASSERT_TRUE(OpenPatternedNoBufferingFile(path, EffectiveSectorSize(), &nb));

  // Use a distinct inverted pattern so a buggy unaligned write that mutates
  // the file before returning ERROR_INVALID_PARAMETER is caught below.
  AlignedBuffer intruder_buf(nb.total_size, nb.sector);
  ASSERT_TRUE(intruder_buf);
  for (size_t i = 0; i < nb.total_size; ++i) {
    intruder_buf.data()[i] = static_cast<uint8_t>(~PatternByte(i));
  }

  DWORD transferred = 0;
  for (const DWORD bad_len : UnalignedSectorSizes(
           std::min<uint32_t>(Caps().bytes_per_sector, nb.sector))) {
    SCOPED_TRACE("length=" + std::to_string(bad_len));
    EXPECT_WIN32_ERROR(::WriteFile(nb.handle.get(), intruder_buf.data(),
                                   bad_len, &transferred, nullptr),
                       ERROR_INVALID_PARAMETER);
    EXPECT_WIN32_ERROR(::ReadFile(nb.handle.get(), nb.read_buf.data(), bad_len,
                                  &transferred, nullptr),
                       ERROR_INVALID_PARAMETER);
  }

  // The rejected writes must not have modified the file.
  nb.handle.reset();
  EXPECT_TRUE(helpers::CheckFileContents(path, nb.Pattern()));
}

// Spec: Win32 File Buffering / [MS-FSCC] 2.4.40 FilePositionInformation -- on
// a FILE_FLAG_NO_BUFFERING handle, moving the file pointer to an offset that
// is not a multiple of the sector size fails ERROR_INVALID_PARAMETER and leaves
// CurrentByteOffset unchanged.
TEST_F(DataIoTest, NoBufferingUnalignedSeekOffsetRejected) {
  const std::wstring path = TestPath(L"no_buffering_bad_seek.dat");
  NoBufferingFile nb;
  ASSERT_TRUE(OpenPatternedNoBufferingFile(path, EffectiveSectorSize(), &nb));

  for (const DWORD bad_off : UnalignedSectorSizes(
           std::min<uint32_t>(Caps().bytes_per_sector, nb.sector))) {
    SCOPED_TRACE("offset=" + std::to_string(bad_off));
    LARGE_INTEGER li{};
    li.QuadPart = bad_off;
    EXPECT_WIN32_ERROR(
        ::SetFilePointerEx(nb.handle.get(), li, nullptr, FILE_BEGIN),
        ERROR_INVALID_PARAMETER);
    int64_t pos = -1;
    ASSERT_WIN32_TRUE(SeekTo(nb.handle.get(), 0, FILE_CURRENT, &pos));
    EXPECT_EQ(pos, 0);
  }
}

// Spec: Win32 File Buffering -- on a FILE_FLAG_NO_BUFFERING handle, WriteFile
// and ReadFile with an explicit OVERLAPPED offset that is not a multiple of
// the sector size fail ERROR_INVALID_PARAMETER (aligned length and buffer).
TEST_F(DataIoTest, NoBufferingUnalignedExplicitOffsetRejected) {
  const std::wstring path = TestPath(L"no_buffering_bad_offset.dat");
  NoBufferingFile nb;
  ASSERT_TRUE(OpenPatternedNoBufferingFile(path, EffectiveSectorSize(), &nb));

  DWORD transferred = 0;
  for (const DWORD bad_off : UnalignedSectorSizes(
           std::min<uint32_t>(Caps().bytes_per_sector, nb.sector))) {
    SCOPED_TRACE("offset=" + std::to_string(bad_off));
    OVERLAPPED ov = MakeOffsetOverlapped(bad_off);
    EXPECT_WIN32_ERROR(::WriteFile(nb.handle.get(), nb.write_buf.data(),
                                   nb.sector, &transferred, &ov),
                       ERROR_INVALID_PARAMETER);
    EXPECT_WIN32_ERROR(::ReadFile(nb.handle.get(), nb.read_buf.data(),
                                  nb.sector, &transferred, &ov),
                       ERROR_INVALID_PARAMETER);
  }

  // The rejected write must not have modified the file.
  nb.handle.reset();
  EXPECT_TRUE(helpers::CheckFileContents(path, nb.Pattern()));
}

// Spec: Win32 File Buffering / [MS-FSCC] 2.4.3 FileAlignmentInformation -- a
// FILE_FLAG_NO_BUFFERING transfer (aligned offset and length) from a user
// buffer whose address violates the device's AlignmentRequirement mask fails
// ERROR_INVALID_PARAMETER; when the address satisfies the mask the transfer
// succeeds. The mask is device-specific (FILE_BYTE_ALIGNMENT == 0 accepts
// every address), so the expectation is derived from the queried mask instead
// of assuming that an odd address is always rejected.
TEST_F(DataIoTest, NoBufferingBufferAddressHonorsAlignmentRequirement) {
  const std::wstring path = TestPath(L"no_buffering_buf_addr.dat");
  NoBufferingFile nb;
  ASSERT_TRUE(OpenPatternedNoBufferingFile(path, EffectiveSectorSize(), &nb));

  auto alignment = helpers::QueryAlignmentRequirement(nb.handle.get());
  ASSERT_NT_STATUS(alignment.status, STATUS_SUCCESS);
  ASSERT_TRUE(alignment.value.has_value());
  const ULONG mask = *alignment.value;
  SCOPED_TRACE("FileAlignmentInformation mask=" + std::to_string(mask));
  // AlignmentRequirement is always one less than a power of two.
  ASSERT_EQ(mask & (mask + 1u), 0u);

  // total_size == sector * 2 keeps [1, 1 + sector) strictly in bounds.
  uint8_t *const odd_write = nb.write_buf.data() + 1;
  uint8_t *const odd_read = nb.read_buf.data() + 1;
  const bool write_misaligned = (reinterpret_cast<uintptr_t>(odd_write) &
                                 static_cast<uintptr_t>(mask)) != 0u;
  const bool read_misaligned = (reinterpret_cast<uintptr_t>(odd_read) &
                                static_cast<uintptr_t>(mask)) != 0u;

  DWORD transferred = 0;
  ASSERT_WIN32_TRUE(SeekBegin(nb.handle.get(), 0));
  if (write_misaligned) {
    EXPECT_WIN32_ERROR(::WriteFile(nb.handle.get(), odd_write, nb.sector,
                                   &transferred, nullptr),
                       ERROR_INVALID_PARAMETER);
  } else {
    ASSERT_WIN32_TRUE(::WriteFile(nb.handle.get(), odd_write, nb.sector,
                                  &transferred, nullptr));
    EXPECT_EQ(transferred, nb.sector);
  }

  ASSERT_WIN32_TRUE(SeekBegin(nb.handle.get(), 0));
  if (read_misaligned) {
    EXPECT_WIN32_ERROR(
        ::ReadFile(nb.handle.get(), odd_read, nb.sector, &transferred, nullptr),
        ERROR_INVALID_PARAMETER);
  } else {
    transferred = 0;
    ASSERT_WIN32_TRUE(::ReadFile(nb.handle.get(), odd_read, nb.sector,
                                 &transferred, nullptr));
    EXPECT_EQ(transferred, nb.sector);
    // The first sector holds the seeded pattern unless the write above was
    // accepted, in which case it holds the bytes written from `odd_write`.
    const uint8_t *const expected =
        write_misaligned ? nb.write_buf.data() : odd_write;
    EXPECT_EQ(std::memcmp(odd_read, expected, nb.sector), 0);

    // Sector 1 must remain unmodified in both cases.
    std::memset(odd_read, 0, nb.sector);
    transferred = 0;
    ASSERT_WIN32_TRUE(
        SeekBegin(nb.handle.get(), static_cast<int64_t>(nb.sector)));
    ASSERT_WIN32_TRUE(::ReadFile(nb.handle.get(), odd_read, nb.sector,
                                 &transferred, nullptr));
    EXPECT_EQ(transferred, nb.sector);
    EXPECT_EQ(std::memcmp(odd_read, nb.write_buf.data() + nb.sector, nb.sector),
              0);
  }

  if (write_misaligned) {
    nb.handle.reset();
    EXPECT_TRUE(helpers::CheckFileContents(path, nb.Pattern()));
  }
}

// Spec: Win32 File Buffering / [MS-FSA] 2.1.5.3 -- a sector-aligned
// FILE_FLAG_NO_BUFFERING read that crosses a non-sector-multiple EOF succeeds
// and returns only the bytes up to EOF.
TEST_F(DataIoTest, NoBufferingShortReadAtNonSectorMultipleEof) {
  const std::wstring path = TestPath(L"no_buffering_short_eof.dat");
  NoBufferingFile nb;
  ASSERT_TRUE(InitNoBufferingBuffers(EffectiveSectorSize(), &nb));

  // Write 100 bytes through a buffered handle, then issue a sector-aligned
  // NO_BUFFERING read of `sector` bytes -> returns 100 bytes.
  constexpr size_t kShortLen = 100u;
  std::string short_payload(kShortLen, '\0');
  for (size_t i = 0; i < kShortLen; ++i) {
    short_payload[i] = static_cast<char>(PatternByte(i + 7u));
  }
  auto wr_short = core::WriteFileContents(path, short_payload);
  ASSERT_WIN32_OK(wr_short);

  auto h_short =
      core::CreateWin32File(path, GENERIC_READ, core::kShareAll, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING);
  ASSERT_WIN32_OK(h_short);
  nb.handle = std::move(*h_short.value);

  DWORD transferred = 0;
  ASSERT_WIN32_TRUE(::ReadFile(nb.handle.get(), nb.read_buf.data(), nb.sector,
                               &transferred, nullptr));
  EXPECT_EQ(transferred, static_cast<DWORD>(kShortLen));
  EXPECT_EQ(std::memcmp(nb.read_buf.data(), short_payload.data(), kShortLen),
            0);
}

// Spec: [MS-FSA] 2.1.5.7 Flush -- writes on a FILE_FLAG_WRITE_THROUGH handle
// followed by FlushFileBuffers succeed and the data reads back intact after
// the handle is closed, while FlushFileBuffers on a handle without write
// access fails ERROR_ACCESS_DENIED.
//
// This deliberately does not claim to verify durability: on a cached file
// system the read-back is served from the same cache the write populated (and
// even an unbuffered read is preceded by an implicit cache flush), so whether
// the bytes reached stable storage is not observable without a crash or
// remount. What is falsifiable here is the success/failure contract of the
// flush call and that write-through I/O does not lose or corrupt data.
TEST_F(DataIoTest, WriteThroughAndFlushFileBuffers) {
  const std::wstring path = TestPath(L"write_through.dat");
  const std::string payload = "PERSISTENT_WRITE_THROUGH_PAYLOAD_2026";

  {
    auto h = OpenRwFile(path, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH);
    ASSERT_WIN32_OK(h);

    ASSERT_WIN32_OK(
        core::WriteAllBytes(h.value->get(), payload.data(), payload.size()));
    ASSERT_WIN32_TRUE(::FlushFileBuffers(h.value->get()));
  }

  auto h_ro = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_ro);

  auto data = core::ReadAllBytes(h_ro.value->get());
  ASSERT_WIN32_OK(data);
  EXPECT_EQ(*data.value, payload);

  EXPECT_WIN32_ERROR(::FlushFileBuffers(h_ro.value->get()),
                     ERROR_ACCESS_DENIED);
}

// Spec: [MS-FSA] 2.1.5.7 / WDK NtFlushBuffersFileEx -- default, data-only,
// no-sync, and data-sync-only flush flags succeed on writable handles with
// IoStatus == {STATUS_SUCCESS, 0}, while unknown flags or reserved parameters
// fail STATUS_INVALID_PARAMETER and read-only handles fail
// STATUS_ACCESS_DENIED.
TEST_F(DataIoTest, NtFlushBuffersFileExModes) {
  REQUIRE_MIN_OS_BUILD(core::kBuildWin10_1709);

  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtFlushBuffersFileEx, nullptr);

  const std::wstring path = TestPath(L"flush_ex_modes.dat");
  const std::string part1 = "FLUSH_EX_PART_1_";
  const std::string part2 = "FLUSH_EX_PART_2_";
  const std::string part3 = "FLUSH_EX_PART_3_";
  const std::string part4 = "FLUSH_EX_PART_4";

  {
    auto h = OpenRwFile(path, CREATE_ALWAYS);
    ASSERT_WIN32_OK(h);

    auto expect_flush_ok = [&](ULONG flags) {
      nt::IoStatusBlock iosb{};
      iosb.status = STATUS_UNSUCCESSFUL;
      iosb.information = 0xDEADBEEFu;
      EXPECT_NT_STATUS(ntdll.NtFlushBuffersFileEx(h.value->get(), flags,
                                                  nullptr, 0UL, &iosb),
                       STATUS_SUCCESS);
      EXPECT_NT_STATUS(iosb.status, STATUS_SUCCESS);
      EXPECT_EQ(iosb.information, ULONG_PTR{0});
    };

    ASSERT_WIN32_OK(
        core::WriteAllBytes(h.value->get(), part1.data(), part1.size()));
    expect_flush_ok(0UL);

    ASSERT_WIN32_OK(
        core::WriteAllBytes(h.value->get(), part2.data(), part2.size()));
    expect_flush_ok(nt::kFlushFlagsFileDataOnly);

    ASSERT_WIN32_OK(
        core::WriteAllBytes(h.value->get(), part3.data(), part3.size()));
    expect_flush_ok(nt::kFlushFlagsNoSync);

    ASSERT_WIN32_OK(
        core::WriteAllBytes(h.value->get(), part4.data(), part4.size()));
    expect_flush_ok(nt::kFlushFlagsFileDataSyncOnly);

    // Non-null Parameters / non-zero ParametersSize must fail
    // STATUS_INVALID_PARAMETER per WDK NtFlushBuffersFileEx documentation.
    nt::IoStatusBlock iosb{};
    ULONG reserved_param = 0;
    EXPECT_NT_STATUS(
        ntdll.NtFlushBuffersFileEx(h.value->get(), 0UL, &reserved_param,
                                   sizeof(reserved_param), &iosb),
        STATUS_INVALID_PARAMETER);
  }

  auto h_ro = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h_ro);

  nt::IoStatusBlock ro_iosb{};
  EXPECT_NT_STATUS(
      ntdll.NtFlushBuffersFileEx(h_ro.value->get(), nt::kFlushFlagsFileDataOnly,
                                 nullptr, 0UL, &ro_iosb),
      STATUS_ACCESS_DENIED);
  EXPECT_NT_STATUS(
      ntdll.NtFlushBuffersFileEx(h_ro.value->get(), nt::kFlushFlagsNoSync,
                                 nullptr, 0UL, &ro_iosb),
      STATUS_ACCESS_DENIED);
  EXPECT_NT_STATUS(ntdll.NtFlushBuffersFileEx(h_ro.value->get(),
                                              nt::kFlushFlagsFileDataSyncOnly,
                                              nullptr, 0UL, &ro_iosb),
                   STATUS_ACCESS_DENIED);

  auto data = core::ReadAllBytes(h_ro.value->get());
  ASSERT_WIN32_OK(data);
  EXPECT_EQ(*data.value, part1 + part2 + part3 + part4);
}

// Spec: [MS-FSA] 2.1.5.3 / 2.1.5.4 -- multi-megabyte writes across irregular
// chunk sizes preserve byte-for-byte integrity on random and sequential reads.
TEST_F(DataIoTest, LargeReadWriteMultiMegabyteIntegrity) {
  const std::wstring path = TestPath(L"large_4mib.dat");
  constexpr size_t kTotalBytes = 4u * 1024u * 1024u;
  constexpr std::array<size_t, 3> kChunkSizes = {65536u, 131072u, 13312u};

  {
    auto h = core::CreateWin32File(path, GENERIC_WRITE, core::kShareAll,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL);
    ASSERT_WIN32_OK(h);

    std::vector<uint8_t> chunk_buf(131072u);
    size_t offset = 0;
    size_t step = 0;
    while (offset < kTotalBytes) {
      const size_t len = std::min(kChunkSizes[step % kChunkSizes.size()],
                                  kTotalBytes - offset);
      for (size_t i = 0; i < len; ++i) {
        chunk_buf[i] = PatternByte(offset + i);
      }
      auto wr = core::WriteAllBytes(h.value->get(), chunk_buf.data(), len);
      ASSERT_WIN32_OK(wr);
      offset += len;
      ++step;
    }
  }

  auto h = core::CreateWin32File(path, GENERIC_READ, core::kShareAll,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
  ASSERT_WIN32_OK(h);

  LARGE_INTEGER sz{};
  ASSERT_WIN32_TRUE(::GetFileSizeEx(h.value->get(), &sz));
  ASSERT_EQ(sz.QuadPart, static_cast<LONGLONG>(kTotalBytes));

  // Random-offset spot checks.
  constexpr std::array<size_t, 5> kSpotOffsets = {
      0u, 13311u, 524295u, (2u * 1024u * 1024u) - 19u, kTotalBytes - 4099u};
  std::vector<uint8_t> spot(4099u);
  for (size_t off : kSpotOffsets) {
    const size_t len = std::min(spot.size(), kTotalBytes - off);
    ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), static_cast<int64_t>(off)));
    DWORD bytes_read = 0;
    ASSERT_WIN32_TRUE(::ReadFile(h.value->get(), spot.data(),
                                 static_cast<DWORD>(len), &bytes_read,
                                 nullptr));
    ASSERT_EQ(bytes_read, static_cast<DWORD>(len));
    for (size_t i = 0; i < len; ++i) {
      ASSERT_EQ(spot[i], PatternByte(off + i))
          << "Mismatch at offset " << (off + i);
    }
  }

  // Full sequential verification.
  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
  std::vector<uint8_t> read_buf(65536u);
  size_t verified = 0;
  while (verified < kTotalBytes) {
    DWORD bytes_read = 0;
    ASSERT_WIN32_TRUE(::ReadFile(h.value->get(), read_buf.data(),
                                 static_cast<DWORD>(read_buf.size()),
                                 &bytes_read, nullptr));
    ASSERT_GT(bytes_read, 0u);
    for (DWORD i = 0; i < bytes_read; ++i) {
      ASSERT_EQ(read_buf[i], PatternByte(verified + i))
          << "Sequential mismatch at offset " << (verified + i);
    }
    verified += bytes_read;
  }
  EXPECT_EQ(verified, kTotalBytes);
}

// Spec: [MS-FSA] 2.1.5.3 / 2.1.5.4 -- 0-byte ReadFile succeeds transferring 0
// bytes and 0-byte WriteFile past EOF does not extend EndOfFile.
TEST_F(DataIoTest, ZeroByteReadAndZeroByteWritePastEofDoesNotExtend) {
  const std::wstring path = TestPath(L"zero_rw_past_eof.dat");
  const std::string initial = "1234567890";

  auto h = OpenRwFile(path, CREATE_ALWAYS);
  ASSERT_WIN32_OK(h);
  ASSERT_WIN32_OK(
      core::WriteAllBytes(h.value->get(), initial.data(), initial.size()));

  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
  uint8_t dummy = 0x55;
  DWORD transferred = 42;
  ASSERT_WIN32_TRUE(
      ::ReadFile(h.value->get(), &dummy, 0, &transferred, nullptr));
  EXPECT_EQ(transferred, 0u);

  // Seek far past EOF and perform a 0-byte write -> must NOT extend EndOfFile.
  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 65536));
  transferred = 42;
  ASSERT_WIN32_TRUE(
      ::WriteFile(h.value->get(), &dummy, 0, &transferred, nullptr));
  EXPECT_EQ(transferred, 0u);

  EXPECT_TRUE(CheckStandardInfoEof(h.value->get(),
                                   static_cast<int64_t>(initial.size())));

  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));
  auto contents = core::ReadAllBytes(h.value->get());
  ASSERT_WIN32_OK(contents);
  EXPECT_EQ(*contents.value, initial);
}

// Spec: [MS-FSA] 2.1.5.4 Write -- OVERLAPPED Offset/OffsetHigh set to
// 0xFFFFFFFF atomically appends at current EOF regardless of file pointer.
TEST_F(DataIoTest, OverlappedWriteToEndOfFileAtomicAppend) {
  const std::wstring path = TestPath(L"ov_atomic_append.dat");
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  auto init = core::WriteFileContents(path, "HEAD_");
  ASSERT_WIN32_OK(init);

  // Synchronous handle with seek at 0 + OVERLAPPED(-1) appends at EOF.
  {
    auto h = OpenRwFile(path, OPEN_EXISTING);
    ASSERT_WIN32_OK(h);
    ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 0));

    OVERLAPPED ov = MakeOffsetOverlapped(0xFFFFFFFFFFFFFFFFULL);
    const std::string tail1 = "TAIL1_";
    DWORD written = 0;
    ASSERT_WIN32_TRUE(::WriteFile(h.value->get(), tail1.data(),
                                  static_cast<DWORD>(tail1.size()), &written,
                                  &ov));
    EXPECT_EQ(written, static_cast<DWORD>(tail1.size()));
  }

  // Overlapped handle with Offset=0xFFFFFFFF, OffsetHigh=0xFFFFFFFF appends.
  {
    auto h = OpenRwFile(path, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
    ASSERT_WIN32_OK(h);

    const std::string tail2 = "TAIL2";
    auto wr =
        OverlappedWriteAt(h.value->get(), 0xFFFFFFFFFFFFFFFFULL, tail2.data(),
                          static_cast<DWORD>(tail2.size()), timeout_ms);
    ASSERT_WIN32_OK(wr);
    EXPECT_EQ(*wr.value, static_cast<DWORD>(tail2.size()));
    int64_t pos = -1;
    ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 0, FILE_CURRENT, &pos));
    EXPECT_EQ(pos, 0);
  }

  EXPECT_TRUE(helpers::CheckFileContents(path, "HEAD_TAIL1_TAIL2"));
}

// Spec: Win32 CopyFileExW -- copies primary data, invokes the progress
// callback, honors COPY_FILE_FAIL_IF_EXISTS, and overwrites writable targets.
TEST_F(DataIoTest, CopyFileExRespectsFailIfExists) {
  const std::wstring src = TestPath(L"copy_src.dat");
  const std::wstring dst = TestPath(L"copy_dst.dat");
  const std::string main_payload = "COPY_SRC_CONTENT_12345";

  ASSERT_WIN32_OK(core::WriteFileContents(src, main_payload));

  CopyProgressState progress{};
  ASSERT_WIN32_TRUE(::CopyFileExW(
      src.c_str(), dst.c_str(), &CopyProgressCallback, &progress, nullptr, 0));
  EXPECT_GT(progress.calls, 0);
  EXPECT_EQ(progress.last_total, static_cast<LONGLONG>(main_payload.size()));
  EXPECT_EQ(progress.last_transferred,
            static_cast<LONGLONG>(main_payload.size()));
  EXPECT_TRUE(helpers::CheckFileContents(dst, main_payload));

  // Update source with a shorter payload, then verify COPY_FILE_FAIL_IF_EXISTS
  // fails with ERROR_FILE_EXISTS and preserves the existing destination
  // content; a subsequent overwrite must truncate trailing bytes.
  const std::string updated_payload = "UPDATED_SHORT";
  ASSERT_WIN32_OK(core::WriteFileContents(src, updated_payload));
  EXPECT_WIN32_ERROR(::CopyFileExW(src.c_str(), dst.c_str(), nullptr, nullptr,
                                   nullptr, COPY_FILE_FAIL_IF_EXISTS),
                     ERROR_FILE_EXISTS);
  EXPECT_TRUE(helpers::CheckFileContents(dst, main_payload));

  // Overwriting a normal writable destination succeeds with updated content.
  ASSERT_WIN32_TRUE(
      ::CopyFileExW(src.c_str(), dst.c_str(), nullptr, nullptr, nullptr, 0));
  EXPECT_TRUE(helpers::CheckFileContents(dst, updated_payload));
}

// Spec: Win32 CopyFileExW / [MS-FSA] 2.1.5.1 -- CopyFileExW preserves named
// alternate data streams alongside default stream contents.
TEST_F(DataIoTest, CopyFileExPreservesAlternateStreams) {
  REQUIRE_FS_CAPABILITY(FsCapability::kNamedStreams);

  const std::wstring src = TestPath(L"copy_ads_src.dat");
  const std::wstring dst = TestPath(L"copy_ads_dst.dat");
  const std::string main_payload = "COPY_ADS_MAIN_CONTENT_12345";
  const std::string ads_payload = "ADS_META_PAYLOAD_98765";

  ASSERT_WIN32_OK(core::WriteFileContents(src, main_payload));
  auto ads_wr = core::WriteFileContents(src + L":meta", ads_payload);
  ASSERT_WIN32_OK(ads_wr);

  ASSERT_WIN32_TRUE(
      ::CopyFileExW(src.c_str(), dst.c_str(), nullptr, nullptr, nullptr, 0));

  EXPECT_TRUE(helpers::CheckFileContents(dst, main_payload));
  EXPECT_TRUE(helpers::CheckFileContents(dst + L":meta", ads_payload));
}

// Spec: Win32 CopyFileExW / [MS-FSA] 2.1.5.1.2 -- overwriting a READONLY
// destination fails ERROR_ACCESS_DENIED and preserves destination contents.
TEST_F(DataIoTest, CopyFileExOverReadOnlyDestinationFailsAccessDenied) {
  const std::wstring src = TestPath(L"copy_ro_src.dat");
  const std::wstring dst = TestPath(L"copy_ro_dst.dat");
  const std::string src_payload = "NEW_SRC_PAYLOAD_BLOCKED";
  const std::string dst_payload = "ORIGINAL_READONLY_DST_DATA";

  ASSERT_WIN32_OK(core::WriteFileContents(src, src_payload));
  ASSERT_WIN32_OK(core::WriteFileContents(dst, dst_payload));
  ASSERT_WIN32_TRUE(::SetFileAttributesW(dst.c_str(), FILE_ATTRIBUTE_READONLY));

  EXPECT_WIN32_ERROR(
      ::CopyFileExW(src.c_str(), dst.c_str(), nullptr, nullptr, nullptr, 0),
      ERROR_ACCESS_DENIED);

  auto dst_data = core::ReadFileContents(dst);
  EXPECT_WIN32_TRUE(::SetFileAttributesW(dst.c_str(), FILE_ATTRIBUTE_NORMAL));

  ASSERT_WIN32_OK(dst_data);
  EXPECT_EQ(*dst_data.value, dst_payload);
}

// Spec: [MS-FSA] 2.1.5.3 / 2.1.5.4 -- NtReadFile and NtWriteFile honor explicit
// ByteOffset, FILE_WRITE_TO_END_OF_FILE (-1) append, and STATUS_END_OF_FILE.
TEST_F(DataIoTest, NtReadWriteFileExplicitByteOffset) {
  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtWriteFile, nullptr);
  ASSERT_NE(ntdll.NtReadFile, nullptr);

  const std::wstring nt_path = TestNtPath(L"nt_rw_offset.dat");
  auto h = core::NtCreateFilePath(
      nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOverwriteIf,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_NT_STATUS(h.status, STATUS_SUCCESS);
  ASSERT_TRUE(h.value.has_value());

  const std::string header = "HEADER__";
  const std::string mid = "MID_DATA";
  const std::string eof_part = "_EOF_END";
  ULONG_PTR info = 0;

  ASSERT_NT_STATUS(
      NtTransferAt(h.value->get(), 0, const_cast<char *>(header.data()),
                   static_cast<ULONG>(header.size()),
                   /*is_write=*/true, &info),
      STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(header.size()));

  ASSERT_NT_STATUS(
      NtTransferAt(h.value->get(), 1024, const_cast<char *>(mid.data()),
                   static_cast<ULONG>(mid.size()),
                   /*is_write=*/true, &info),
      STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(mid.size()));

  // FILE_WRITE_TO_END_OF_FILE (ByteOffset.QuadPart == -1).
  ASSERT_NT_STATUS(
      NtTransferAt(h.value->get(), -1, const_cast<char *>(eof_part.data()),
                   static_cast<ULONG>(eof_part.size()),
                   /*is_write=*/true, &info),
      STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(eof_part.size()));

  EXPECT_TRUE(CheckStandardInfoEof(h.value->get(), 1040));

  // Explicit-offset reads.
  char buf[16]{};
  ASSERT_NT_STATUS(
      NtTransferAt(h.value->get(), 0, buf, 8, /*is_write=*/false, &info),
      STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{8});
  EXPECT_EQ(std::string(buf, 8), header);

  ASSERT_NT_STATUS(
      NtTransferAt(h.value->get(), 1024, buf, 16, /*is_write=*/false, &info),
      STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{16});
  EXPECT_EQ(std::string(buf, 16), mid + eof_part);

  // Gap reads back as zeroes.
  std::memset(buf, 0x77, sizeof(buf));
  ASSERT_NT_STATUS(
      NtTransferAt(h.value->get(), 500, buf, 16, /*is_write=*/false, &info),
      STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{16});
  EXPECT_TRUE(helpers::AllBytesEqual(std::string_view(buf, sizeof(buf)), '\0'));

  // Read past EOF returns STATUS_END_OF_FILE.
  EXPECT_NT_STATUS(
      NtTransferAt(h.value->get(), 2000, buf, 8, /*is_write=*/false),
      STATUS_END_OF_FILE);
}

// Spec: [MS-FSA] 2.1.5.3 / WDK NtReadFile -- buffered (non-paging) NtReadFile
// at or past EOF fails with STATUS_END_OF_FILE, reports Information == 0, and
// leaves the caller buffer untouched; short buffered reads copy only [0, read)
// and preserve [read, len) on both synchronous and asynchronous handles.
TEST_F(DataIoTest, NtReadFileEofAndShortReadPreserveUnreadBuffer) {
  constexpr LONGLONG kUseFilePointerPosition = -2;
  constexpr LONGLONG kAsyncInitialPos = 3;
  constexpr char kSentinelA = static_cast<char>(0xA5);
  constexpr char kSentinelB = static_cast<char>(0x5A);
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  const auto run_read = [timeout_ms](HANDLE h, bool is_async, LONGLONG offset,
                                     char *buf, ULONG len, ULONG_PTR *info) {
    if (is_async) {
      return NtAsyncTransferAt(h, offset, buf, len, /*is_write=*/false,
                               timeout_ms, info);
    }
    return NtTransferAt(h, offset, buf, len, /*is_write=*/false, info);
  };

  struct FileCase {
    const wchar_t *leaf;
    size_t file_size;
    LONGLONG short_offset;
    ULONG read_len;
  };
  // Covers empty, resident-sized, and multi-page non-resident-sized files.
  constexpr FileCase kFiles[] = {
      {L"nt_read_preserve_empty.dat", 0u, 0, 64u},
      {L"nt_read_preserve_small.dat", 16u, 10, 64u},
      {L"nt_read_preserve_large.dat", 5000u, 4096, 4096u},
  };

  for (const auto &fc : kFiles) {
    SCOPED_TRACE(fc.file_size);
    std::string payload(fc.file_size, '\0');
    for (size_t i = 0; i < fc.file_size; ++i) {
      payload[i] = static_cast<char>(PatternByte(i + 13u));
    }
    ASSERT_WIN32_OK(core::WriteFileContents(TestPath(fc.leaf), payload));

    const std::wstring nt_path = TestNtPath(fc.leaf);
    auto sync_h = core::NtCreateFilePath(
        nt_path, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileOpen,
        nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
    ASSERT_NT_STATUS(sync_h.status, STATUS_SUCCESS);
    auto async_h = core::NtCreateFilePath(
        nt_path, FILE_READ_DATA | SYNCHRONIZE, FILE_ATTRIBUTE_NORMAL,
        core::kShareAll, nt::kFileOpen, nt::kFileNonDirectoryFile);
    ASSERT_NT_STATUS(async_h.status, STATUS_SUCCESS);
    ASSERT_NT_STATUS(SetFilePositionNt(async_h.value->get(), kAsyncInitialPos),
                     STATUS_SUCCESS);

    std::vector<char> buf(fc.read_len, kSentinelA);
    const LONGLONG eof = static_cast<LONGLONG>(fc.file_size);
    const LONGLONG eof_offsets[] = {eof, eof + 4096};
    for (const bool is_async : {false, true}) {
      SCOPED_TRACE(is_async ? "async" : "sync");
      const HANDLE h = is_async ? async_h.value->get() : sync_h.value->get();
      ULONG_PTR info = 0;
      for (const LONGLONG off : eof_offsets) {
        std::fill(buf.begin(), buf.end(), kSentinelA);
        EXPECT_NT_STATUS(
            run_read(h, is_async, off, buf.data(), fc.read_len, &info),
            STATUS_END_OF_FILE);
        EXPECT_EQ(info, ULONG_PTR{0});
        EXPECT_TRUE(helpers::AllBytesEqual(
            std::string_view(buf.data(), buf.size()), kSentinelA));
      }
      if (fc.file_size > 0u) {
        const size_t start = static_cast<size_t>(fc.short_offset);
        const size_t expected = fc.file_size - start;
        std::fill(buf.begin(), buf.end(), kSentinelB);
        ASSERT_NT_STATUS(run_read(h, is_async, fc.short_offset, buf.data(),
                                  fc.read_len, &info),
                         STATUS_SUCCESS);
        ASSERT_EQ(info, static_cast<ULONG_PTR>(expected));
        EXPECT_EQ(std::string_view(buf.data(), expected),
                  std::string_view(payload.data() + start, expected));
        EXPECT_TRUE(helpers::AllBytesEqual(
            std::string_view(buf.data() + expected, buf.size() - expected),
            kSentinelB));
        EXPECT_TRUE(CheckFilePositionNt(h, is_async ? kAsyncInitialPos : eof));
      }
    }

    // Pointer-relative read at EOF preserves buffer, Information, and position.
    ASSERT_NT_STATUS(SetFilePositionNt(sync_h.value->get(), eof),
                     STATUS_SUCCESS);
    std::fill(buf.begin(), buf.end(), kSentinelA);
    ULONG_PTR info = 0;
    EXPECT_NT_STATUS(
        NtTransferAt(sync_h.value->get(), kUseFilePointerPosition, buf.data(),
                     fc.read_len, /*is_write=*/false, &info),
        STATUS_END_OF_FILE);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(helpers::AllBytesEqual(std::string_view(buf.data(), buf.size()),
                                       kSentinelA));
    EXPECT_TRUE(CheckFilePositionNt(sync_h.value->get(), eof));
  }
}

// Spec: WDK NtReadFile / NtWriteFile -- a negative ByteOffset other than the
// special values FILE_WRITE_TO_END_OF_FILE (-1, valid for writes only) and
// FILE_USE_FILE_POINTER_POSITION (-2) fails STATUS_INVALID_PARAMETER and
// leaves the file untouched. (The I/O manager validates this before the
// request reaches the file system; the test guards that a mounted file system
// never sees, and never acts on, such an offset.)
TEST_F(DataIoTest, NtReadWriteFileNegativeByteOffsetFailsInvalidParameter) {
  const std::wstring nt_path = TestNtPath(L"nt_rw_negative_offset.dat");
  auto h = core::NtCreateFilePath(
      nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOverwriteIf,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_NT_STATUS(h.status, STATUS_SUCCESS);
  ASSERT_TRUE(h.value.has_value());

  const std::string original = "NEGATIVE_OFFSET_GUARD";
  ULONG_PTR info = 0;
  ASSERT_NT_STATUS(
      NtTransferAt(h.value->get(), 0, const_cast<char *>(original.data()),
                   static_cast<ULONG>(original.size()),
                   /*is_write=*/true, &info),
      STATUS_SUCCESS);
  ASSERT_EQ(info, static_cast<ULONG_PTR>(original.size()));

  const std::string intruder = "XXXXXXXX";
  char buf[8]{};
  for (const LONGLONG bad_offset : {LONGLONG{-3}, LONGLONG{-4096},
                                    (std::numeric_limits<LONGLONG>::min)()}) {
    SCOPED_TRACE("ByteOffset=" + std::to_string(bad_offset));
    EXPECT_NT_STATUS(NtTransferAt(h.value->get(), bad_offset,
                                  const_cast<char *>(intruder.data()),
                                  static_cast<ULONG>(intruder.size()),
                                  /*is_write=*/true),
                     STATUS_INVALID_PARAMETER);
    EXPECT_NT_STATUS(NtTransferAt(h.value->get(), bad_offset, buf,
                                  static_cast<ULONG>(sizeof(buf)),
                                  /*is_write=*/false),
                     STATUS_INVALID_PARAMETER);
  }

  // FILE_WRITE_TO_END_OF_FILE (-1) is valid only for NtWriteFile, not reads.
  EXPECT_NT_STATUS(
      NtTransferAt(h.value->get(), -1, buf, static_cast<ULONG>(sizeof(buf)),
                   /*is_write=*/false),
      STATUS_INVALID_PARAMETER);

  EXPECT_TRUE(CheckStandardInfoEof(h.value->get(),
                                   static_cast<int64_t>(original.size())));
  std::string readback(original.size(), '\0');
  ASSERT_NT_STATUS(NtTransferAt(h.value->get(), 0, readback.data(),
                                static_cast<ULONG>(readback.size()),
                                /*is_write=*/false, &info),
                   STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(original.size()));
  EXPECT_EQ(readback, original);
}

// Spec: WDK NtReadFile / NtWriteFile / [MS-FSA] 2.1.5.3-4 -- on a synchronous
// handle, ByteOffset FILE_USE_FILE_POINTER_POSITION (-2) transfers at the
// file object's current byte offset and advances it by the bytes transferred.
TEST_F(DataIoTest, NtReadWriteFileUseFilePointerPosition) {
  constexpr LONGLONG kUseFilePointerPosition = -2;

  const std::wstring nt_path = TestNtPath(L"nt_rw_file_pointer.dat");
  auto h = core::NtCreateFilePath(
      nt_path, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOverwriteIf,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_NT_STATUS(h.status, STATUS_SUCCESS);
  ASSERT_TRUE(h.value.has_value());

  const std::string part_a = "AAAA";
  const std::string part_b = "BBBB";
  const std::string part_c = "CCCC";
  ULONG_PTR info = 0;
  ASSERT_NT_STATUS(
      NtTransferAt(h.value->get(), 0, const_cast<char *>(part_a.data()),
                   static_cast<ULONG>(part_a.size()),
                   /*is_write=*/true, &info),
      STATUS_SUCCESS);
  ASSERT_EQ(info, static_cast<ULONG_PTR>(part_a.size()));

  // Two consecutive pointer-relative writes starting at offset 4 must land
  // back to back, proving the second one saw the advanced position.
  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 4));
  ASSERT_NT_STATUS(NtTransferAt(h.value->get(), kUseFilePointerPosition,
                                const_cast<char *>(part_b.data()),
                                static_cast<ULONG>(part_b.size()),
                                /*is_write=*/true, &info),
                   STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(part_b.size()));
  ASSERT_NT_STATUS(NtTransferAt(h.value->get(), kUseFilePointerPosition,
                                const_cast<char *>(part_c.data()),
                                static_cast<ULONG>(part_c.size()),
                                /*is_write=*/true, &info),
                   STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(part_c.size()));

  EXPECT_TRUE(CheckStandardInfoEof(h.value->get(), 12));
  int64_t pos = -1;
  ASSERT_WIN32_TRUE(SeekTo(h.value->get(), 0, FILE_CURRENT, &pos));
  EXPECT_EQ(pos, 12);

  // Pointer-relative reads: 4 bytes from offset 2, then the 6 remaining
  // bytes, then STATUS_END_OF_FILE.
  char buf[16]{};
  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), 2));
  ASSERT_NT_STATUS(NtTransferAt(h.value->get(), kUseFilePointerPosition, buf, 4,
                                /*is_write=*/false, &info),
                   STATUS_SUCCESS);
  ASSERT_EQ(info, ULONG_PTR{4});
  EXPECT_EQ(std::string(buf, 4), "AABB");

  ASSERT_NT_STATUS(NtTransferAt(h.value->get(), kUseFilePointerPosition, buf,
                                static_cast<ULONG>(sizeof(buf)),
                                /*is_write=*/false, &info),
                   STATUS_SUCCESS);
  ASSERT_EQ(info, ULONG_PTR{6});
  EXPECT_EQ(std::string(buf, 6), "BBCCCC");

  EXPECT_NT_STATUS(NtTransferAt(h.value->get(), kUseFilePointerPosition, buf,
                                static_cast<ULONG>(sizeof(buf)),
                                /*is_write=*/false),
                   STATUS_END_OF_FILE);
}

// Spec: WDK NtReadFile / NtWriteFile / [MS-FSA] 2.1.5.3-4 -- on an
// asynchronous handle (without FILE_SYNCHRONOUS_IO_*),
// FILE_USE_FILE_POINTER_POSITION (-2), negative non-sentinel offsets, and
// FILE_WRITE_TO_END_OF_FILE (-1) on reads fail STATUS_INVALID_PARAMETER without
// modifying file data or FilePositionInformation, whereas -1 writes append to
// EOF and -2 succeeds on a synchronous handle.
TEST_F(DataIoTest, NtReadWriteFileAsyncSentinelAndNegativeOffsets) {
  constexpr LONGLONG kWriteToEof = -1;
  constexpr LONGLONG kUseFilePointerPosition = -2;
  constexpr LONGLONG kInitialPos = 4;
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  const std::wstring nt_path = TestNtPath(L"nt_rw_async_sentinels.dat");
  auto sync_h = core::NtCreateFilePath(
      nt_path,
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOverwriteIf,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_NT_STATUS(sync_h.status, STATUS_SUCCESS);
  ASSERT_TRUE(sync_h.value.has_value());

  const std::string original = "ASYNC_SENTINEL_GUARD";
  ULONG_PTR info = 0;
  ASSERT_NT_STATUS(
      NtTransferAt(sync_h.value->get(), 0, const_cast<char *>(original.data()),
                   static_cast<ULONG>(original.size()), /*is_write=*/true,
                   &info),
      STATUS_SUCCESS);
  ASSERT_EQ(info, static_cast<ULONG_PTR>(original.size()));

  auto async_h = core::NtOpenFilePath(
      nt_path,
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      core::kShareAll, nt::kFileNonDirectoryFile);
  ASSERT_NT_STATUS(async_h.status, STATUS_SUCCESS);
  ASSERT_TRUE(async_h.value.has_value());

  ASSERT_NT_STATUS(SetFilePositionNt(async_h.value->get(), kInitialPos),
                   STATUS_SUCCESS);

  std::string intruder = "XXXXXXXX";
  std::array<char, 8> read_buf{};
  constexpr char kSentinel = static_cast<char>(0xA5);

  // -2 is rejected on async handles for both non-zero and zero lengths.
  for (const ULONG len : {ULONG{8}, ULONG{0}}) {
    SCOPED_TRACE("async -2 len=" + std::to_string(len));
    read_buf.fill(kSentinel);
    EXPECT_NT_STATUS(
        NtAsyncTransferAt(async_h.value->get(), kUseFilePointerPosition,
                          read_buf.data(), len, /*is_write=*/false, timeout_ms,
                          &info),
        STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(helpers::AllBytesEqual(
        std::string_view(read_buf.data(), read_buf.size()), kSentinel));
    EXPECT_NT_STATUS(
        NtAsyncTransferAt(async_h.value->get(), kUseFilePointerPosition,
                          intruder.data(), len, /*is_write=*/true, timeout_ms,
                          &info),
        STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(CheckFilePositionNt(async_h.value->get(), kInitialPos));
  }

  // Synchronous control on the same file: -2 reads at CurrentByteOffset and
  // advances it.
  ASSERT_NT_STATUS(SetFilePositionNt(sync_h.value->get(), kInitialPos),
                   STATUS_SUCCESS);
  read_buf.fill(kSentinel);
  ASSERT_NT_STATUS(
      NtTransferAt(sync_h.value->get(), kUseFilePointerPosition,
                   read_buf.data(), static_cast<ULONG>(read_buf.size()),
                   /*is_write=*/false, &info),
      STATUS_SUCCESS);
  ASSERT_EQ(info, ULONG_PTR{8});
  EXPECT_EQ(std::string(read_buf.data(), 8), original.substr(4, 8));
  EXPECT_TRUE(CheckFilePositionNt(sync_h.value->get(), kInitialPos + 8));

  // Negative non-sentinel offsets fail on async reads and writes.
  for (const LONGLONG bad_offset : {LONGLONG{-3}, LONGLONG{-4096},
                                    (std::numeric_limits<LONGLONG>::min)()}) {
    SCOPED_TRACE("async bad_offset=" + std::to_string(bad_offset));
    read_buf.fill(kSentinel);
    EXPECT_NT_STATUS(
        NtAsyncTransferAt(async_h.value->get(), bad_offset, read_buf.data(),
                          static_cast<ULONG>(read_buf.size()),
                          /*is_write=*/false, timeout_ms, &info),
        STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(helpers::AllBytesEqual(
        std::string_view(read_buf.data(), read_buf.size()), kSentinel));
    EXPECT_NT_STATUS(
        NtAsyncTransferAt(async_h.value->get(), bad_offset, intruder.data(),
                          static_cast<ULONG>(intruder.size()),
                          /*is_write=*/true, timeout_ms, &info),
        STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
  }
  EXPECT_NT_STATUS(
      NtAsyncTransferAt(async_h.value->get(), -3, read_buf.data(), 0,
                        /*is_write=*/false, timeout_ms, &info),
      STATUS_INVALID_PARAMETER);
  EXPECT_NT_STATUS(
      NtAsyncTransferAt(async_h.value->get(), -3, intruder.data(), 0,
                        /*is_write=*/true, timeout_ms, &info),
      STATUS_INVALID_PARAMETER);

  // -1 is invalid for async reads (both non-zero and zero length).
  for (const ULONG len : {ULONG{8}, ULONG{0}}) {
    SCOPED_TRACE("async read -1 len=" + std::to_string(len));
    EXPECT_NT_STATUS(
        NtAsyncTransferAt(async_h.value->get(), kWriteToEof, read_buf.data(),
                          len, /*is_write=*/false, timeout_ms, &info),
        STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
  }
  EXPECT_TRUE(CheckStandardInfoEof(sync_h.value->get(),
                                   static_cast<int64_t>(original.size())));
  EXPECT_TRUE(CheckFilePositionNt(async_h.value->get(), kInitialPos));

  // -1 remains valid for async writes without changing the async handle's
  // FilePositionInformation. Pick a length so -1 + len, len, and
  // original.size() + len are all distinct from kInitialPos.
  std::string tail = "_TAIL_END";
  EXPECT_NT_STATUS(
      NtAsyncTransferAt(async_h.value->get(), kWriteToEof, tail.data(), 0,
                        /*is_write=*/true, timeout_ms, &info),
      STATUS_SUCCESS);
  EXPECT_EQ(info, ULONG_PTR{0});
  EXPECT_TRUE(CheckStandardInfoEof(sync_h.value->get(),
                                   static_cast<int64_t>(original.size())));

  ASSERT_NT_STATUS(
      NtAsyncTransferAt(async_h.value->get(), kWriteToEof, tail.data(),
                        static_cast<ULONG>(tail.size()), /*is_write=*/true,
                        timeout_ms, &info),
      STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(tail.size()));
  EXPECT_TRUE(CheckFilePositionNt(async_h.value->get(), kInitialPos));

  const std::string expected = original + tail;
  EXPECT_TRUE(CheckStandardInfoEof(sync_h.value->get(),
                                   static_cast<int64_t>(expected.size())));
  std::string readback(expected.size(), '\0');
  ASSERT_NT_STATUS(NtTransferAt(sync_h.value->get(), 0, readback.data(),
                                static_cast<ULONG>(readback.size()),
                                /*is_write=*/false, &info),
                   STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(expected.size()));
  EXPECT_EQ(readback, expected);
}

// Spec: WDK NtReadFile / NtWriteFile / [MS-FSA] 2.1.5.3-4 -- byte ranges whose
// end exceeds MAXLONGLONG (INT64_MAX) fail STATUS_INVALID_PARAMETER on both
// reads and writes (sync, async, and sync FILE_USE_FILE_POINTER_POSITION) while
// leaving file contents, EOF, caller read buffer, and CurrentByteOffset intact.
// Zero-length transfers at MAXLONGLONG succeed, and reads ending at exactly
// MAXLONGLONG return STATUS_END_OF_FILE.
TEST_F(DataIoTest, NtReadWriteFileByteRangeOverflowFailsInvalidParameter) {
  constexpr LONGLONG kMaxOffset = (std::numeric_limits<LONGLONG>::max)();
  constexpr LONGLONG kNearMax = LONGLONG{0x7FFFFFFFFFFFFFF0};
  constexpr LONGLONG kUseFilePointerPosition = -2;
  constexpr LONGLONG kSavedPos = 4;
  constexpr char kSentinel = static_cast<char>(0xA5);
  const DWORD timeout_ms = Config().timing.async_timeout_ms;

  const std::wstring nt_path = TestNtPath(L"nt_rw_range_overflow.dat");
  auto sync_h = core::NtCreateFilePath(
      nt_path,
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_ATTRIBUTE_NORMAL, core::kShareAll, nt::kFileOverwriteIf,
      nt::kFileNonDirectoryFile | nt::kFileSynchronousIoNonalert);
  ASSERT_NT_STATUS(sync_h.status, STATUS_SUCCESS);
  ASSERT_TRUE(sync_h.value.has_value());

  const std::string original = "OVERFLOW_RANGE_GUARD";
  ULONG_PTR info = 0;
  ASSERT_NT_STATUS(
      NtTransferAt(sync_h.value->get(), 0, const_cast<char *>(original.data()),
                   static_cast<ULONG>(original.size()), /*is_write=*/true,
                   &info),
      STATUS_SUCCESS);
  ASSERT_EQ(info, static_cast<ULONG_PTR>(original.size()));

  auto async_h = core::NtOpenFilePath(
      nt_path,
      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      core::kShareAll, nt::kFileNonDirectoryFile);
  ASSERT_NT_STATUS(async_h.status, STATUS_SUCCESS);
  ASSERT_TRUE(async_h.value.has_value());

  struct RangeCase {
    const char *name;
    LONGLONG offset;
    ULONG length;
  };
  constexpr RangeCase kOverflowCases[] = {
      {"near_max_plus_64", kNearMax, 64u},
      {"near_max_plus_16", kNearMax, 16u},
      {"max_plus_1", kMaxOffset, 1u},
      {"max_minus_63_plus_64", kMaxOffset - 63, 64u},
  };

  std::array<char, 64> read_buf{};
  std::array<char, 64> write_buf{};
  write_buf.fill('Z');

  ASSERT_NT_STATUS(SetFilePositionNt(sync_h.value->get(), kSavedPos),
                   STATUS_SUCCESS);
  for (const auto &tc : kOverflowCases) {
    SCOPED_TRACE(tc.name);
    read_buf.fill(kSentinel);
    EXPECT_NT_STATUS(
        NtTransferAt(sync_h.value->get(), tc.offset, read_buf.data(), tc.length,
                     /*is_write=*/false, &info),
        STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(helpers::AllBytesEqual(
        std::string_view(read_buf.data(), read_buf.size()), kSentinel));
    EXPECT_NT_STATUS(NtTransferAt(sync_h.value->get(), tc.offset,
                                  write_buf.data(), tc.length,
                                  /*is_write=*/true, &info),
                     STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(CheckFilePositionNt(sync_h.value->get(), kSavedPos));

    read_buf.fill(kSentinel);
    EXPECT_NT_STATUS(NtAsyncTransferAt(async_h.value->get(), tc.offset,
                                       read_buf.data(), tc.length,
                                       /*is_write=*/false, timeout_ms, &info),
                     STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(helpers::AllBytesEqual(
        std::string_view(read_buf.data(), read_buf.size()), kSentinel));
    EXPECT_NT_STATUS(NtAsyncTransferAt(async_h.value->get(), tc.offset,
                                       write_buf.data(), tc.length,
                                       /*is_write=*/true, timeout_ms, &info),
                     STATUS_INVALID_PARAMETER);
    EXPECT_EQ(info, ULONG_PTR{0});
  }

  // Zero-length transfers at or near MAXLONGLONG do not overflow.
  for (const LONGLONG offset : {kNearMax, kMaxOffset}) {
    SCOPED_TRACE("zero_len offset=" + std::to_string(offset));
    EXPECT_NT_STATUS(NtTransferAt(sync_h.value->get(), offset, read_buf.data(),
                                  0, /*is_write=*/false, &info),
                     STATUS_SUCCESS);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_NT_STATUS(NtTransferAt(sync_h.value->get(), offset, write_buf.data(),
                                  0, /*is_write=*/true, &info),
                     STATUS_SUCCESS);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_TRUE(CheckFilePositionNt(sync_h.value->get(), kSavedPos));

    EXPECT_NT_STATUS(
        NtAsyncTransferAt(async_h.value->get(), offset, read_buf.data(), 0,
                          /*is_write=*/false, timeout_ms, &info),
        STATUS_SUCCESS);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_NT_STATUS(
        NtAsyncTransferAt(async_h.value->get(), offset, write_buf.data(), 0,
                          /*is_write=*/true, timeout_ms, &info),
        STATUS_SUCCESS);
    EXPECT_EQ(info, ULONG_PTR{0});
  }

  // Synchronous FILE_USE_FILE_POINTER_POSITION (-2) near MAXLONGLONG.
  ASSERT_NT_STATUS(SetFilePositionNt(sync_h.value->get(), kMaxOffset - 4),
                   STATUS_SUCCESS);
  read_buf.fill(kSentinel);
  EXPECT_NT_STATUS(NtTransferAt(sync_h.value->get(), kUseFilePointerPosition,
                                read_buf.data(), 8u, /*is_write=*/false, &info),
                   STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, ULONG_PTR{0});
  EXPECT_TRUE(helpers::AllBytesEqual(
      std::string_view(read_buf.data(), read_buf.size()), kSentinel));
  EXPECT_NT_STATUS(NtTransferAt(sync_h.value->get(), kUseFilePointerPosition,
                                write_buf.data(), 8u, /*is_write=*/true, &info),
                   STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, ULONG_PTR{0});
  EXPECT_TRUE(CheckFilePositionNt(sync_h.value->get(), kMaxOffset - 4));
  // Exact MAXLONGLONG end offset (MAXLONGLONG - 4 + 4) is non-wrapping.
  EXPECT_NT_STATUS(NtTransferAt(sync_h.value->get(), kUseFilePointerPosition,
                                read_buf.data(), 4u, /*is_write=*/false, &info),
                   STATUS_END_OF_FILE);
  EXPECT_EQ(info, ULONG_PTR{0});
  EXPECT_TRUE(CheckFilePositionNt(sync_h.value->get(), kMaxOffset - 4));

  ASSERT_NT_STATUS(SetFilePositionNt(sync_h.value->get(), kMaxOffset),
                   STATUS_SUCCESS);
  read_buf.fill(kSentinel);
  EXPECT_NT_STATUS(NtTransferAt(sync_h.value->get(), kUseFilePointerPosition,
                                read_buf.data(), 1u, /*is_write=*/false, &info),
                   STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, ULONG_PTR{0});
  EXPECT_TRUE(helpers::AllBytesEqual(
      std::string_view(read_buf.data(), read_buf.size()), kSentinel));
  EXPECT_NT_STATUS(NtTransferAt(sync_h.value->get(), kUseFilePointerPosition,
                                write_buf.data(), 1u, /*is_write=*/true, &info),
                   STATUS_INVALID_PARAMETER);
  EXPECT_EQ(info, ULONG_PTR{0});
  EXPECT_NT_STATUS(NtTransferAt(sync_h.value->get(), kUseFilePointerPosition,
                                read_buf.data(), 0u, /*is_write=*/false, &info),
                   STATUS_SUCCESS);
  EXPECT_NT_STATUS(NtTransferAt(sync_h.value->get(), kUseFilePointerPosition,
                                write_buf.data(), 0u, /*is_write=*/true, &info),
                   STATUS_SUCCESS);
  EXPECT_TRUE(CheckFilePositionNt(sync_h.value->get(), kMaxOffset));

  // Explicit reads ending at exactly MAXLONGLONG do not overflow and reach EOF.
  // (CurrentByteOffset is not asserted here: NTFS updates it to ByteOffset on
  // uncached/fresh sync handles while leaving it unchanged on FastIo-warmed
  // handles.)
  constexpr RangeCase kExactMaxReads[] = {
      {"near_max_plus_15", kNearMax, 15u},
      {"max_minus_63_plus_63", kMaxOffset - 63, 63u},
  };
  for (const auto &tc : kExactMaxReads) {
    SCOPED_TRACE(tc.name);
    EXPECT_NT_STATUS(
        NtTransferAt(sync_h.value->get(), tc.offset, read_buf.data(), tc.length,
                     /*is_write=*/false, &info),
        STATUS_END_OF_FILE);
    EXPECT_EQ(info, ULONG_PTR{0});
    EXPECT_NT_STATUS(NtAsyncTransferAt(async_h.value->get(), tc.offset,
                                       read_buf.data(), tc.length,
                                       /*is_write=*/false, timeout_ms, &info),
                     STATUS_END_OF_FILE);
    EXPECT_EQ(info, ULONG_PTR{0});
  }

  EXPECT_TRUE(CheckStandardInfoEof(sync_h.value->get(),
                                   static_cast<int64_t>(original.size())));
  std::string readback(original.size(), '\0');
  ASSERT_NT_STATUS(NtTransferAt(sync_h.value->get(), 0, readback.data(),
                                static_cast<ULONG>(readback.size()),
                                /*is_write=*/false, &info),
                   STATUS_SUCCESS);
  EXPECT_EQ(info, static_cast<ULONG_PTR>(original.size()));
  EXPECT_EQ(readback, original);
}

// Spec: [MS-FSA] 2.1.5.15.7 / 2.1.5.15.15 FileValidDataLengthInformation --
// SetFileValidData requires SeManageVolumePrivilege at open time, rejects
// VDL > EndOfFile and VDL shrink, and extends valid data length up to EOF.
TEST_F(DataIoTest, FileValidDataLengthExtend) {
  REQUIRE_LOCAL_VOLUME();

  // SE_MANAGE_VOLUME_NAME must be enabled BEFORE opening the privileged handle.
  core::ScopedPrivilege manage_vol(SE_MANAGE_VOLUME_NAME, true);
  if (!manage_vol) {
    RecordSkipCategory("privilege");
    GTEST_SKIP() << "SeManageVolumePrivilege unavailable: "
                 << core::FormatWin32Error(manage_vol.error());
  }

  const std::wstring path = TestPath(L"vdl_extend.dat");
  auto h = OpenRwFile(path, CREATE_ALWAYS);
  ASSERT_WIN32_OK(h);

  // Ensure file is not inherited-compressed (SetFileValidData rejects
  // compressed files on NTFS).
  auto info = core::GetByHandleInfo(h.value->get());
  ASSERT_WIN32_OK(info);
  if ((info.value->dwFileAttributes & FILE_ATTRIBUTE_COMPRESSED) != 0) {
    auto decompress =
        core::SetCompressionState(h.value->get(), COMPRESSION_FORMAT_NONE);
    ASSERT_WIN32_OK(decompress);
  }

  constexpr LONGLONG kVdl1 = 65536;
  ASSERT_WIN32_TRUE(SeekBegin(h.value->get(), kVdl1));
  ASSERT_WIN32_TRUE(::SetEndOfFile(h.value->get()));

  // Negative check 1: handle opened without SeManageVolumePrivilege fails
  // SetFileValidData with ERROR_PRIVILEGE_NOT_HELD (1314).
  auto unpriv_token = core::CreateTokenWithoutPrivilege(SE_MANAGE_VOLUME_NAME);
  ASSERT_WIN32_OK(unpriv_token);
  {
    core::ScopedImpersonation imp(unpriv_token.value->get());
    ASSERT_TRUE(imp) << core::FormatWin32Error(imp.error());
    auto h_unpriv = OpenRwFile(path, OPEN_EXISTING);
    ASSERT_WIN32_OK(h_unpriv);
    EXPECT_WIN32_ERROR(::SetFileValidData(h_unpriv.value->get(), kVdl1),
                       ERROR_PRIVILEGE_NOT_HELD);
  }

  // Negative check 2: setting VDL > EndOfFile fails INVALID_PARAMETER.
  EXPECT_WIN32_ERROR(::SetFileValidData(h.value->get(), kVdl1 + 4096),
                     ERROR_INVALID_PARAMETER);
  EXPECT_NT_STATUS(SetValidDataLengthNt(h.value->get(), kVdl1 + 4096),
                   STATUS_INVALID_PARAMETER);

  // Positive check 1: privileged handle extends VDL to EOF via Win32.
  ASSERT_WIN32_TRUE(::SetFileValidData(h.value->get(), kVdl1));
  EXPECT_TRUE(CheckStandardInfoEof(h.value->get(), kVdl1));

  // Negative check 3: shrinking VDL below current VDL fails
  // STATUS_INVALID_PARAMETER.
  EXPECT_NT_STATUS(SetValidDataLengthNt(h.value->get(), 4096),
                   STATUS_INVALID_PARAMETER);

  // Positive check 2: direct NT FileValidDataLengthInformation extends further.
  const auto &ntdll = core::Ntdll();
  ASSERT_NE(ntdll.NtSetInformationFile, nullptr);
  constexpr LONGLONG kVdl2 = 131072;
  ASSERT_NT_STATUS(core::SetEndOfFileNt(h.value->get(), kVdl2).status,
                   STATUS_SUCCESS);
  ASSERT_NT_STATUS(SetValidDataLengthNt(h.value->get(), kVdl2), STATUS_SUCCESS);
  EXPECT_TRUE(CheckStandardInfoEof(h.value->get(), kVdl2));
  EXPECT_NT_STATUS(SetValidDataLengthNt(h.value->get(), kVdl1 + 4096),
                   STATUS_INVALID_PARAMETER);
}

// Spec: [MS-FSA] 2.1.5.3 / 2.1.5.4 / Win32 ReadFile / WriteFile -- parallel
// create/write/read/verify/delete and directory enumeration complete cleanly
// without corruption or orphaned files.
TEST_F(DataIoTest, ConcurrentMultiThreadedReadWriteAndDirStress) {
  const std::wstring stress_dir = TestPath(L"stress_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(stress_dir.c_str(), nullptr));

  constexpr int kNumThreads = 4;
  constexpr int kIterations = 30;
  constexpr ULONGLONG kJoinBudgetMs = 120000;

  // Each worker context is heap-allocated and co-owned by its ScopedThread,
  // so a worker that is still running after a timed-out Join() keeps a live
  // context and never touches this frame. Contexts are declared before the
  // threads so the threads are torn down first.
  std::array<std::shared_ptr<StressWorkerContext>, kNumThreads> contexts;
  for (int t = 0; t < kNumThreads; ++t) {
    auto ctx = std::make_shared<StressWorkerContext>();
    ctx->tid = t;
    ctx->iterations = kIterations;
    ctx->stress_dir = stress_dir;
    contexts[static_cast<size_t>(t)] = std::move(ctx);
  }

  std::array<ScopedThread, kNumThreads> workers;
  for (int t = 0; t < kNumThreads; ++t) {
    const size_t i = static_cast<size_t>(t);
    ASSERT_TRUE(workers[i].Start(&StressWorkerContext::Run, contexts[i]))
        << core::FormatWin32Error(workers[i].LastError());
  }

  // Explicitly join every worker (sharing one overall time budget) before
  // looking at any result; a context whose worker did not exit is never read.
  const ULONGLONG deadline = ::GetTickCount64() + kJoinBudgetMs;
  bool all_joined = true;
  for (int t = 0; t < kNumThreads; ++t) {
    const size_t i = static_cast<size_t>(t);
    const ULONGLONG now = ::GetTickCount64();
    const DWORD remaining_ms =
        (now < deadline) ? static_cast<DWORD>(deadline - now) : DWORD{0};
    if (!workers[i].Join(remaining_ms)) {
      all_joined = false;
      ADD_FAILURE() << "Worker " << t << " did not exit within "
                    << kJoinBudgetMs << " ms: "
                    << core::FormatWin32Error(workers[i].LastError());
      continue;
    }
    EXPECT_TRUE(contexts[i]->ok)
        << "Worker " << t << " failed: " << contexts[i]->error;
  }
  ASSERT_TRUE(all_joined);

  EXPECT_TRUE(helpers::CheckDirEntries(stress_dir, {L".", L".."}));
}

// Spec: [MS-FSA] 2.1.5.15.1 / 2.1.5.15.5 -- setting FileEndOfFileInformation or
// FileAllocationInformation on a directory fails STATUS_INVALID_PARAMETER.
TEST_F(DataIoTest, SetEndOfFileAndAllocationOnDirectoryFails) {
  const std::wstring dir = TestPath(L"eof_alloc_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));

  auto h = core::CreateWin32File(
      dir, FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
      core::kShareAll, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(h);

  EXPECT_NT_STATUS(core::SetEndOfFileNt(h.value->get(), 64).status,
                   STATUS_INVALID_PARAMETER);
  EXPECT_NT_STATUS(core::SetAllocationSizeNt(h.value->get(), 64).status,
                   STATUS_INVALID_PARAMETER);
}

// Spec: [MS-FSA] 2.1.5.3 -- ReadFile and NtReadFile on a directory handle fail
// STATUS_INVALID_DEVICE_REQUEST (Win32 ERROR_INVALID_FUNCTION) and leave the
// directory unchanged.
TEST_F(DataIoTest, ReadOnDirectoryHandleFailsInvalidFunction) {
  const std::wstring dir = TestPath(L"read_on_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));

  // FILE_LIST_DIRECTORY is the directory alias of FILE_READ_DATA, so the I/O
  // manager's access check passes and the read reaches the file system.
  auto h = core::CreateWin32File(dir, FILE_LIST_DIRECTORY | SYNCHRONIZE,
                                 core::kShareAll, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(h);

  char buf[16] = "DIR_DATA_IO_REQ";
  DWORD transferred = 0;
  EXPECT_WIN32_ERROR(
      ::ReadFile(h.value->get(), buf, static_cast<DWORD>(sizeof(buf)),
                 &transferred, nullptr),
      ERROR_INVALID_FUNCTION);
  EXPECT_NT_STATUS(
      NtTransferAt(h.value->get(), 0, buf, static_cast<ULONG>(sizeof(buf)),
                   /*is_write=*/false),
      STATUS_INVALID_DEVICE_REQUEST);

  h.value->reset();
  EXPECT_TRUE(helpers::CheckDirEntries(dir, {L".", L".."}));
}

// Spec: [MS-FSA] 2.1.5.4 -- WriteFile and NtWriteFile on a directory handle
// fail STATUS_INVALID_DEVICE_REQUEST (Win32 ERROR_INVALID_FUNCTION) and leave
// the directory unchanged.
TEST_F(DataIoTest, WriteOnDirectoryHandleFailsInvalidFunction) {
  const std::wstring dir = TestPath(L"write_on_dir");
  ASSERT_WIN32_TRUE(::CreateDirectoryW(dir.c_str(), nullptr));

  // FILE_ADD_FILE is the directory alias of FILE_WRITE_DATA, so the I/O
  // manager's access check passes and the write reaches the file system.
  auto h =
      core::CreateWin32File(dir, FILE_ADD_FILE | SYNCHRONIZE, core::kShareAll,
                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
  ASSERT_WIN32_OK(h);

  char buf[16] = "DIR_DATA_IO_REQ";
  DWORD transferred = 0;
  EXPECT_WIN32_ERROR(
      ::WriteFile(h.value->get(), buf, static_cast<DWORD>(sizeof(buf)),
                  &transferred, nullptr),
      ERROR_INVALID_FUNCTION);
  EXPECT_NT_STATUS(
      NtTransferAt(h.value->get(), 0, buf, static_cast<ULONG>(sizeof(buf)),
                   /*is_write=*/true),
      STATUS_INVALID_DEVICE_REQUEST);

  h.value->reset();
  EXPECT_TRUE(helpers::CheckDirEntries(dir, {L".", L".."}));
}

void ForceLink_DataIo() {}

}  // namespace fstest
