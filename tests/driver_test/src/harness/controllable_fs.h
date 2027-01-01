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

#pragma once

#include "harness/dokan_headers.h"
#include "harness/gate.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dokan_driver_test {

enum class FsOp : size_t {
  kCreate = 0,
  kCleanup,
  kClose,
  kRead,
  kWrite,
  kFlush,
  kGetFileInfo,
  kFindFiles,
  kSetBasicInfo,
  kSetDisposition,
  kMoveFile,
  kSetEndOfFile,
  kSetAllocationSize,
  kLockFile,
  kUnlockFile,
  // Runs after HandleCreate returns STATUS_SUCCESS (including existing-object
  // opens for FILE_OPEN_IF, FILE_OVERWRITE_IF, and FILE_SUPERSEDE) and releases
  // data_lock_, before returning to the driver. *status_out is initialized to
  // the HandleCreate status; the hook's return value and any write to
  // *status_out are ignored to preserve refcounts.
  kPostCreate,
  kGetFileSecurity,
  kCount,
};

struct OpContext {
  FsOp op = FsOp::kCreate;
  std::wstring normalized_path;
  LPCWSTR raw_file_name = nullptr;
  const DOKAN_IO_SECURITY_CONTEXT *security_context = nullptr;
  const DOKAN_CREATE_PARAMS *create_params = nullptr;
  DOKAN_CREATE_RESULT *create_result = nullptr;
  DOKAN_WRITE_RESULT *write_result = nullptr;
  DOKAN_MUTATION_RESULT *mutation_result = nullptr;
  const DOKAN_FILE_INFO *file_info = nullptr;
  // Populated only for FsOp::kCreate and FsOp::kPostCreate, where ZwCreateFile
  // receives a mutable DOKAN_FILE_INFO.
  PDOKAN_FILE_INFO mutable_file_info = nullptr;
  ACCESS_MASK desired_access = 0;
  ULONG create_options = 0;
  ULONG create_disposition = 0;
  int64_t offset = 0;
  uint32_t length = 0;
  ULONGLONG lock_offset = 0;
  ULONGLONG lock_length = 0;
  ULONG lock_key = 0;
  ULONG lock_flags = 0;
  ULONG rename_flags = 0;
};

// Optional interceptor executed outside ControllableFs's internal SRWLOCK.
// Returning true indicates *status_out supplies the result and skips the
// default in-memory operation. For void callbacks (Cleanup/Close), the return
// value is ignored after the hook runs.
using OpHook = std::function<bool(const OpContext &ctx, NTSTATUS *status_out)>;

struct CleanupRecord {
  uint64_t node_id = 0;
  std::wstring path;
  bool delete_pending = false;
  int remaining_open_handles = 0;
};

// Thread-safe in-memory Dokan filesystem keyed by opaque monotonic node IDs
// stored in DOKAN_FILE_INFO::Context so handles displaced by rename overwrites
// stay addressable until CloseFile.
class ControllableFs {
 public:
  static constexpr uint64_t kRootNodeId = 1;

  static std::shared_ptr<ControllableFs> Create(
      std::wstring volume_label = L"DokanDriverTest");

  DOKAN_OPERATIONS BuildOperations() noexcept;

  // Normalizes a Dokan callback path (leading '\', stripped trailing '\'
  // except on root "\", upper-cased ASCII/BMP via LCMapStringEx ordinal fold).
  static std::wstring NormalizeKey(std::wstring_view path);
  // Returns true for the volume root ("\") and its NTFS default directory
  // index stream aliases ("\::$INDEX_ALLOCATION", "\:$I30:$INDEX_ALLOCATION").
  static bool IsVolumeRootPath(std::wstring_view path);

  // Seeds initial files or directories directly without traversing the driver.
  void SeedDirectory(std::wstring_view path);
  void SeedFile(std::wstring_view path, std::vector<uint8_t> data);
  // Overrides the AllocationSize reported by GetFileInformation / FindFiles for
  // an existing seeded file (for example, DOKAN_ALLOCATION_SIZE_ZERO). Returns
  // false if the path does not exist or refers to a directory.
  [[nodiscard]] bool SetNodeAllocationSize(std::wstring_view path,
                                           LONGLONG allocation_size);
  // Overrides the ReparseTag reported by GetFileInformation / FindFiles and
  // sets or clears FILE_ATTRIBUTE_REPARSE_POINT on an existing node.
  [[nodiscard]] bool SetNodeReparseTag(std::wstring_view path,
                                       ULONG reparse_tag);
  bool ReadNodeBytes(std::wstring_view path, std::vector<uint8_t> *out) const;

  // Controls whether HandleWrite populates optional GROWTH_KNOWN, EOF_EXTENDED,
  // and HAS_SIZES fields on non-empty non-paging writes (default true). Tests
  // probing dokan3.sys's cached AdvancedFCBHeader.FileSize via
  // FILE_NOTIFY_CHANGE_SIZE disable this while keeping data mutation and
  // HAS_END_OFFSET intact.
  void SetReportWriteGrowthAndSizes(bool enabled) noexcept {
    report_write_growth_and_sizes_.store(enabled, std::memory_order_release);
  }
  bool ReportWriteGrowthAndSizes() const noexcept {
    return report_write_growth_and_sizes_.load(std::memory_order_acquire);
  }

  // Registers a hook and tracks gates so teardown unconditionally unblocks all
  // parked callbacks.
  void TrackGate(const std::shared_ptr<CallbackGate> &gate);
  void SetHook(FsOp op, OpHook hook);
  void ClearHooks();
  void DisarmAndReleaseAllHooks();

  // Attaches opaque per-instance state for custom DOKAN_OPERATIONS wrappers
  // (for example via MountConfig::customize_ops). Retained across ClearHooks()
  // and DisarmAndReleaseAllHooks() so wrappers remain valid through unmount.
  void SetUserData(std::shared_ptr<void> user_data);
  static std::shared_ptr<void> UserDataFromInfo(const DOKAN_FILE_INFO *info);

  int ActiveCallbacks(FsOp op) const noexcept;
  std::string FormatActiveCallbacks() const;
  std::vector<CleanupRecord> SnapshotCleanupRecords() const;
  void ClearCleanupRecords();

  bool WaitForMounted(DWORD timeout_ms) const;
  std::wstring MountedPoint() const;
  int MountedCount() const noexcept {
    return mounted_count_.load(std::memory_order_acquire);
  }
  int UnmountedCount() const noexcept {
    return unmounted_count_.load(std::memory_order_acquire);
  }

 private:
  struct Node {
    uint64_t id = 0;
    uint64_t file_index = 0;
    bool is_directory = false;
    bool unlinked = false;
    ULONG attributes = FILE_ATTRIBUTE_NORMAL;
    ULONG reparse_tag = 0;
    LARGE_INTEGER creation_time{};
    LARGE_INTEGER last_access_time{};
    LARGE_INTEGER last_write_time{};
    LARGE_INTEGER change_time{};
    LONGLONG allocation_size = 0;
    std::wstring display_path;
    std::vector<uint8_t> data;
    int open_handles = 0;
    int context_refs = 0;
  };

  explicit ControllableFs(std::wstring volume_label);

  static ControllableFs *FromInfo(const DOKAN_FILE_INFO *info) noexcept;
  static LARGE_INTEGER CurrentFileTime() noexcept;
  static std::wstring ParentKey(std::wstring_view normalized_key);
  static std::wstring LeafName(std::wstring_view display_path);

  OpHook LookupHook(FsOp op) const;
  static OpContext MakeOpContext(FsOp op, LPCWSTR raw_path,
                                 const DOKAN_FILE_INFO *info);
  bool RunHook(FsOp op, LPCWSTR raw_path, const DOKAN_FILE_INFO *info,
               NTSTATUS *status_out, int64_t offset = 0, uint32_t length = 0,
               ULONG rename_flags = 0);
  void ReleaseNodeRefLocked(uint64_t node_id);
  bool DirectoryHasChildrenLocked(std::wstring_view dir_key) const;
  void RelocateDescendantsLocked(std::wstring_view old_key,
                                 std::wstring_view old_display,
                                 std::wstring_view new_display);
  Node *ResolveNodeLocked(LPCWSTR raw_path, const DOKAN_FILE_INFO *info);
  NTSTATUS OpenExistingNodeLocked(Node *node, const DOKAN_CREATE_PARAMS *params,
                                  bool want_dir, bool want_non_dir,
                                  DOKAN_CREATE_RESULT *result,
                                  DOKAN_FILE_INFO *info);
  NTSTATUS CreateNewNodeLocked(const std::wstring &display,
                               const std::wstring &key,
                               const DOKAN_CREATE_PARAMS *params, bool want_dir,
                               DOKAN_CREATE_RESULT *result,
                               DOKAN_FILE_INFO *info);

  NTSTATUS HandleCreate(LPCWSTR file_name, const DOKAN_CREATE_PARAMS *params,
                        DOKAN_CREATE_RESULT *result, DOKAN_FILE_INFO *info);
  void HandleCleanup(LPCWSTR file_name, DOKAN_MUTATION_RESULT *result,
                     const DOKAN_FILE_INFO *info);
  void HandleClose(LPCWSTR file_name, const DOKAN_FILE_INFO *info);
  NTSTATUS HandleRead(LPCWSTR file_name, LPVOID buffer, DWORD buffer_length,
                      LPDWORD read_length, LONGLONG offset,
                      const DOKAN_FILE_INFO *info);
  NTSTATUS HandleWrite(LPCWSTR file_name, LPCVOID buffer, DWORD bytes_to_write,
                       LONGLONG offset, DOKAN_WRITE_RESULT *result,
                       const DOKAN_FILE_INFO *info);
  NTSTATUS HandleFlush(LPCWSTR file_name, const DOKAN_FILE_INFO *info);
  NTSTATUS HandleGetFileInfo(LPCWSTR file_name, PDOKAN_FILE_INFORMATION buffer,
                             const DOKAN_FILE_INFO *info);
  NTSTATUS HandleFindFiles(LPCWSTR file_name, PFillFindData fill_find_data,
                           ULONG find_flags, const DOKAN_FILE_INFO *info);
  NTSTATUS HandleGetFileSecurity(LPCWSTR file_name,
                                 SECURITY_INFORMATION security_info,
                                 PSECURITY_DESCRIPTOR security_descriptor,
                                 ULONG buffer_length, PULONG length_needed,
                                 const DOKAN_FILE_INFO *info);
  NTSTATUS HandleSetBasicInfo(LPCWSTR file_name,
                              const DOKAN_BASIC_INFORMATION *basic_info,
                              const DOKAN_FILE_INFO *info);
  NTSTATUS HandleSetDisposition(LPCWSTR file_name, ULONG disposition_flags,
                                const DOKAN_FILE_INFO *info);
  NTSTATUS HandleMoveFile(LPCWSTR file_name, LPCWSTR new_file_name,
                          ULONG rename_flags, const DOKAN_FILE_INFO *info);
  NTSTATUS HandleSetEndOfFile(LPCWSTR file_name, LONGLONG byte_offset,
                              const DOKAN_FILE_INFO *info);
  NTSTATUS HandleSetAllocationSize(LPCWSTR file_name, LONGLONG alloc_size,
                                   DOKAN_MUTATION_RESULT *result,
                                   const DOKAN_FILE_INFO *info);
  NTSTATUS HandleLockOp(FsOp op, LPCWSTR file_name, ULONGLONG byte_offset,
                        ULONGLONG length, ULONG key, ULONG lock_flags,
                        const DOKAN_FILE_INFO *info);
  NTSTATUS HandleLockFile(LPCWSTR file_name, ULONGLONG byte_offset,
                          ULONGLONG length, ULONG key, ULONG lock_flags,
                          const DOKAN_FILE_INFO *info);
  NTSTATUS HandleUnlockFile(LPCWSTR file_name, ULONGLONG byte_offset,
                            ULONGLONG length, ULONG key,
                            const DOKAN_FILE_INFO *info);
  NTSTATUS HandleGetDiskFreeSpace(PULONGLONG free_bytes, PULONGLONG total_bytes,
                                  PULONGLONG total_free_bytes,
                                  const DOKAN_FILE_INFO *info);
  NTSTATUS HandleGetVolumeInfo(DOKAN_VOLUME_INFORMATION *volume_info,
                               const DOKAN_FILE_INFO *info);
  NTSTATUS HandleMounted(LPCWSTR mount_point, const DOKAN_FILE_INFO *info);
  NTSTATUS HandleUnmounted(const DOKAN_FILE_INFO *info);

  static NTSTATUS DOKAN_CALLBACK ThunkCreate(LPCWSTR file_name,
                                             const DOKAN_CREATE_PARAMS *params,
                                             DOKAN_CREATE_RESULT *result,
                                             DOKAN_FILE_INFO *info);
  static VOID DOKAN_CALLBACK ThunkCleanup(LPCWSTR file_name,
                                          DOKAN_MUTATION_RESULT *result,
                                          const DOKAN_FILE_INFO *info);
  static VOID DOKAN_CALLBACK ThunkClose(LPCWSTR file_name,
                                        const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkRead(LPCWSTR file_name, LPVOID buffer,
                                           DWORD buffer_length,
                                           LPDWORD read_length, LONGLONG offset,
                                           const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkWrite(LPCWSTR file_name, LPCVOID buffer,
                                            DWORD bytes_to_write,
                                            LONGLONG offset,
                                            DOKAN_WRITE_RESULT *result,
                                            const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkFlush(LPCWSTR file_name,
                                            const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK
  ThunkGetFileInfo(LPCWSTR file_name, PDOKAN_FILE_INFORMATION buffer,
                   const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkFindFiles(LPCWSTR file_name,
                                                PFillFindData fill_find_data,
                                                ULONG find_flags,
                                                const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkGetFileSecurity(
      LPCWSTR file_name, SECURITY_INFORMATION security_info,
      PSECURITY_DESCRIPTOR security_descriptor, ULONG buffer_length,
      PULONG length_needed, const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkSetBasicInfo(
      LPCWSTR file_name, const DOKAN_BASIC_INFORMATION *basic_info,
      const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkSetDisposition(
      LPCWSTR file_name, ULONG disposition_flags, const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkMoveFile(LPCWSTR file_name,
                                               LPCWSTR new_file_name,
                                               ULONG rename_flags,
                                               const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkSetEndOfFile(LPCWSTR file_name,
                                                   LONGLONG byte_offset,
                                                   const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkSetAllocationSize(
      LPCWSTR file_name, LONGLONG alloc_size, DOKAN_MUTATION_RESULT *result,
      const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkLockFile(LPCWSTR file_name,
                                               ULONGLONG byte_offset,
                                               ULONGLONG length, ULONG key,
                                               ULONG lock_flags,
                                               const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkUnlockFile(LPCWSTR file_name,
                                                 ULONGLONG byte_offset,
                                                 ULONGLONG length, ULONG key,
                                                 const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkGetDiskFreeSpace(
      PULONGLONG free_bytes, PULONGLONG total_bytes,
      PULONGLONG total_free_bytes, const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkGetVolumeInfo(
      DOKAN_VOLUME_INFORMATION *volume_info, const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkMounted(LPCWSTR mount_point,
                                              const DOKAN_FILE_INFO *info);
  static NTSTATUS DOKAN_CALLBACK ThunkUnmounted(const DOKAN_FILE_INFO *info);

  mutable SRWLOCK data_lock_ = SRWLOCK_INIT;
  std::wstring volume_label_;
  uint64_t next_node_id_ = 1;
  std::unordered_map<uint64_t, Node> nodes_;
  std::unordered_map<std::wstring, uint64_t> path_index_;
  std::vector<CleanupRecord> cleanup_records_;
  std::wstring mounted_point_;

  mutable SRWLOCK hook_lock_ = SRWLOCK_INIT;
  bool hooks_disarmed_ = false;
  OpHook hooks_[static_cast<size_t>(FsOp::kCount)];
  std::vector<std::weak_ptr<CallbackGate>> tracked_gates_;
  std::shared_ptr<void> user_data_;

  std::atomic<bool> report_write_growth_and_sizes_{true};
  std::atomic<int> active_ops_[static_cast<size_t>(FsOp::kCount)]{};
  std::atomic<int> mounted_count_{0};
  std::atomic<int> unmounted_count_{0};
  fstest::core::UniqueHandle mounted_event_;
};

// RAII guard that unconditionally clears all ControllableFs hooks (and releases
// tracked gates) on scope exit.
struct ScopedClearHooks {
  std::shared_ptr<ControllableFs> fs;

  explicit ScopedClearHooks(std::shared_ptr<ControllableFs> target_fs) noexcept
      : fs(std::move(target_fs)) {}
  ~ScopedClearHooks() {
    if (fs != nullptr) {
      fs->ClearHooks();
    }
  }

  ScopedClearHooks(const ScopedClearHooks &) = delete;
  ScopedClearHooks &operator=(const ScopedClearHooks &) = delete;
};

// RAII guard that temporarily toggles
// ControllableFs::SetReportWriteGrowthAndSizes and restores the prior setting
// on scope exit.
struct ScopedWriteGrowthAndSizes {
  std::shared_ptr<ControllableFs> fs;
  bool previous = true;

  ScopedWriteGrowthAndSizes(std::shared_ptr<ControllableFs> target_fs,
                            bool enabled) noexcept
      : fs(std::move(target_fs)),
        previous(fs != nullptr ? fs->ReportWriteGrowthAndSizes() : true) {
    if (fs != nullptr) {
      fs->SetReportWriteGrowthAndSizes(enabled);
    }
  }
  ~ScopedWriteGrowthAndSizes() {
    if (fs != nullptr) {
      fs->SetReportWriteGrowthAndSizes(previous);
    }
  }

  ScopedWriteGrowthAndSizes(const ScopedWriteGrowthAndSizes &) = delete;
  ScopedWriteGrowthAndSizes &operator=(const ScopedWriteGrowthAndSizes &) =
      delete;
};

}  // namespace dokan_driver_test
