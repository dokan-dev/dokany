#include "stdafx.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr DWORD kDokanCtlTimeoutMs = 120000;
constexpr DWORD kPipePollIntervalMs = 50;
constexpr DWORD kTerminateWaitMs = 5000;
constexpr DWORD kPostExitDrainMs = 1000;
constexpr size_t kMaxCapturedOutputBytes = 65536;
constexpr size_t kMaxLogChunkBytes = 1024;
// Fallback only when SERVICENAME is absent; must match $(var.MajorVersion)
// in dokan_wix/version.xml and DOKAN_DRIVER_SERVICE in dokan/dokanc.h.
constexpr LPCWSTR kDefaultServiceName = L"Dokan3";

class ScopedHandle {
 public:
  ScopedHandle() = default;
  explicit ScopedHandle(HANDLE handle) : handle_(handle) {}
  ~ScopedHandle() { Reset(); }

  ScopedHandle(const ScopedHandle &) = delete;
  ScopedHandle &operator=(const ScopedHandle &) = delete;

  HANDLE Get() const { return handle_; }
  HANDLE *Put() {
    Reset();
    return &handle_;
  }
  bool IsValid() const {
    return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
  }
  void Reset(HANDLE handle = nullptr) {
    if (IsValid()) {
      CloseHandle(handle_);
    }
    handle_ = handle;
  }

 private:
  HANDLE handle_ = nullptr;
};

class ScopedScHandle {
 public:
  ScopedScHandle() = default;
  explicit ScopedScHandle(SC_HANDLE handle) : handle_(handle) {}
  ~ScopedScHandle() { Reset(); }

  ScopedScHandle(const ScopedScHandle &) = delete;
  ScopedScHandle &operator=(const ScopedScHandle &) = delete;

  SC_HANDLE Get() const { return handle_; }
  bool IsValid() const { return handle_ != nullptr; }
  void Reset(SC_HANDLE handle = nullptr) {
    if (handle_ != nullptr) {
      CloseServiceHandle(handle_);
    }
    handle_ = handle;
  }

 private:
  SC_HANDLE handle_ = nullptr;
};

class ScopedRegKey {
 public:
  ScopedRegKey() = default;
  explicit ScopedRegKey(HKEY key) : key_(key) {}
  ~ScopedRegKey() { Reset(); }

  ScopedRegKey(const ScopedRegKey &) = delete;
  ScopedRegKey &operator=(const ScopedRegKey &) = delete;

  HKEY Get() const { return key_; }
  HKEY *Put() {
    Reset();
    return &key_;
  }
  bool IsValid() const { return key_ != nullptr; }
  void Reset(HKEY key = nullptr) {
    if (key_ != nullptr) {
      RegCloseKey(key_);
    }
    key_ = key;
  }

 private:
  HKEY key_ = nullptr;
};

struct ActionParams {
  std::wstring install_folder;
  std::wstring service_name = kDefaultServiceName;
  bool is_upgrade = false;
  bool is_installed = false;
};

std::wstring ToLowerAscii(const std::wstring &input) {
  std::wstring result = input;
  std::transform(result.begin(), result.end(), result.begin(),
                 [](wchar_t ch) -> wchar_t {
                   if (ch >= L'A' && ch <= L'Z') {
                     return static_cast<wchar_t>(ch - L'A' + L'a');
                   }
                   return ch;
                 });
  return result;
}

bool ParseFourPartVersion(const std::wstring &text, DWORD out_version[4]) {
  out_version[0] = 0;
  out_version[1] = 0;
  out_version[2] = 0;
  out_version[3] = 0;

  if (text.empty()) {
    return false;
  }

  size_t pos = 0;
  int part = 0;
  while (pos <= text.size()) {
    if (part >= 4) {
      return false;
    }
    size_t dot = text.find(L'.', pos);
    size_t end = (dot == std::wstring::npos) ? text.size() : dot;
    if (end == pos) {
      return false;
    }

    ULONGLONG value = 0;
    for (size_t i = pos; i < end; ++i) {
      if (text[i] < L'0' || text[i] > L'9') {
        return false;
      }
      value = value * 10 + static_cast<ULONGLONG>(text[i] - L'0');
      if (value > MAXDWORD) {
        return false;
      }
    }
    out_version[part++] = static_cast<DWORD>(value);

    if (dot == std::wstring::npos) {
      break;
    }
    pos = dot + 1;
  }
  return part > 0;
}

bool IsVersionGreater(const DWORD lhs[4], const DWORD rhs[4]) {
  for (int i = 0; i < 4; ++i) {
    if (lhs[i] != rhs[i]) {
      return lhs[i] > rhs[i];
    }
  }
  return false;
}

std::wstring BuildDokanCtlPath(const std::wstring &install_folder) {
  std::wstring path = install_folder;
  if (!path.empty() && path.back() != L'\\' && path.back() != L'/') {
    path.push_back(L'\\');
  }
  path += L"dokanctl.exe";
  return path;
}

HRESULT GetMsiProperty(MSIHANDLE hInstall, LPCWSTR property_name,
                       std::wstring *out_value) {
  out_value->clear();
  DWORD len = 0;
  WCHAR empty[1] = L"";
  UINT status = MsiGetPropertyW(hInstall, property_name, empty, &len);
  if (status == ERROR_SUCCESS) {
    return S_OK;
  }
  if (status != ERROR_MORE_DATA) {
    return HRESULT_FROM_WIN32(status);
  }

  std::wstring buffer(len + 1, L'\0');
  DWORD buf_size = len + 1;
  status = MsiGetPropertyW(hInstall, property_name, &buffer[0], &buf_size);
  if (status != ERROR_SUCCESS) {
    return HRESULT_FROM_WIN32(status);
  }
  buffer.resize(buf_size);
  *out_value = std::move(buffer);
  return S_OK;
}

bool ParseCustomActionData(const std::wstring &raw_data, ActionParams *params) {
  size_t pos = 0;
  while (pos < raw_data.size()) {
    size_t sep = raw_data.find(L'|', pos);
    std::wstring token = (sep == std::wstring::npos)
                             ? raw_data.substr(pos)
                             : raw_data.substr(pos, sep - pos);
    size_t eq = token.find(L'=');
    if (eq != std::wstring::npos) {
      std::wstring key = token.substr(0, eq);
      std::wstring val = token.substr(eq + 1);
      if (key == L"INSTALLFOLDER") {
        params->install_folder = val;
      } else if (key == L"SERVICENAME" && !val.empty()) {
        params->service_name = val;
      } else if (key == L"IS_UPGRADE") {
        params->is_upgrade = !val.empty() && val != L"0";
      } else if (key == L"IS_INSTALLED") {
        params->is_installed = !val.empty() && val != L"0";
      }
    }
    if (sep == std::wstring::npos) {
      break;
    }
    pos = sep + 1;
  }
  return !params->install_folder.empty();
}

void LogCapturedOutput(const std::string &output) {
  if (output.empty()) {
    WcaLog(LOGMSG_STANDARD, "dokanctl produced no output.");
    return;
  }
  size_t offset = 0;
  while (offset < output.size()) {
    size_t chunk_len = std::min(kMaxLogChunkBytes, output.size() - offset);
    std::string chunk = output.substr(offset, chunk_len);
    WcaLog(LOGMSG_STANDARD, "dokanctl output: %s", chunk.c_str());
    offset += chunk_len;
  }
}

void AppendCapturedChunk(const char *chunk, DWORD bytes_read,
                         std::string *captured) {
  if (captured->size() < kMaxCapturedOutputBytes) {
    size_t remaining = kMaxCapturedOutputBytes - captured->size();
    size_t to_append = std::min(remaining, static_cast<size_t>(bytes_read));
    captured->append(chunk, to_append);
  }
}

void DrainAvailablePipe(HANDLE read_pipe, ULONGLONG deadline_ms,
                        std::string *captured) {
  char chunk[512];
  while (GetTickCount64() < deadline_ms) {
    DWORD bytes_avail = 0;
    if (!PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &bytes_avail, nullptr) ||
        bytes_avail == 0) {
      return;
    }
    DWORD to_read =
        std::min<DWORD>(bytes_avail, static_cast<DWORD>(sizeof(chunk)));
    DWORD bytes_read = 0;
    if (!ReadFile(read_pipe, chunk, to_read, &bytes_read, nullptr) ||
        bytes_read == 0) {
      return;
    }
    AppendCapturedChunk(chunk, bytes_read, captured);
  }
}

HRESULT StartDokanCtlProcess(const std::wstring &install_folder,
                             const std::wstring &args) {
  if (install_folder.empty()) {
    WcaLog(LOGMSG_STANDARD, "INSTALLFOLDER is empty.");
    return E_INVALIDARG;
  }

  std::wstring exe_path = BuildDokanCtlPath(install_folder);
  std::wstring cmd_line = L"\"" + exe_path + L"\" " + args;
  WcaLog(LOGMSG_STANDARD, "Executing dokanctl: \"%ls\" %ls", exe_path.c_str(),
         args.c_str());

  SECURITY_ATTRIBUTES sa = {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  ScopedHandle stdout_read;
  ScopedHandle stdout_write;
  if (!CreatePipe(stdout_read.Put(), stdout_write.Put(), &sa, 0)) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "CreatePipe failed (%lu).", err);
    return HRESULT_FROM_WIN32(err);
  }
  if (!SetHandleInformation(stdout_read.Get(), HANDLE_FLAG_INHERIT, 0)) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "SetHandleInformation failed (%lu).", err);
    return HRESULT_FROM_WIN32(err);
  }

  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  si.hStdOutput = stdout_write.Get();
  si.hStdError = stdout_write.Get();
  si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
  si.wShowWindow = SW_HIDE;

  PROCESS_INFORMATION pi = {};
  std::vector<WCHAR> mutable_cmd(cmd_line.begin(), cmd_line.end());
  mutable_cmd.push_back(L'\0');

  if (!CreateProcessW(exe_path.c_str(), mutable_cmd.data(), nullptr, nullptr,
                      TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "CreateProcessW failed (%lu) for \"%ls\".", err,
           exe_path.c_str());
    return HRESULT_FROM_WIN32(err);
  }

  ScopedHandle proc_handle(pi.hProcess);
  ScopedHandle thread_handle(pi.hThread);

  // Close the write end in the parent so PeekNamedPipe observes pipe closure
  // once dokanctl exits, while enforcing kDokanCtlTimeoutMs during draining.
  stdout_write.Reset();

  std::string captured_output;
  ULONGLONG deadline_ms = GetTickCount64() + kDokanCtlTimeoutMs;
  bool process_exited = false;
  DWORD wait_error = ERROR_SUCCESS;

  for (;;) {
    DrainAvailablePipe(stdout_read.Get(), deadline_ms, &captured_output);

    ULONGLONG now_ms = GetTickCount64();
    DWORD remaining_ms = (now_ms < deadline_ms)
                             ? static_cast<DWORD>(std::min<ULONGLONG>(
                                   deadline_ms - now_ms, kPipePollIntervalMs))
                             : 0;

    DWORD wait_res = WaitForSingleObject(proc_handle.Get(), remaining_ms);
    if (wait_res == WAIT_OBJECT_0) {
      process_exited = true;
      break;
    }
    if (wait_res == WAIT_FAILED) {
      wait_error = GetLastError();
      break;
    }
    if (GetTickCount64() >= deadline_ms) {
      break;
    }
  }

  if (!process_exited) {
    if (wait_error != ERROR_SUCCESS) {
      LogCapturedOutput(captured_output);
      WcaLog(LOGMSG_STANDARD, "WaitForSingleObject failed (%lu).", wait_error);
      return HRESULT_FROM_WIN32(wait_error);
    }
    WcaLog(LOGMSG_STANDARD, "dokanctl timed out after %lu ms; terminating.",
           kDokanCtlTimeoutMs);
    TerminateProcess(proc_handle.Get(), 1);
    WaitForSingleObject(proc_handle.Get(), kTerminateWaitMs);
    DrainAvailablePipe(stdout_read.Get(), GetTickCount64() + kPostExitDrainMs,
                       &captured_output);
    LogCapturedOutput(captured_output);
    return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
  }

  DrainAvailablePipe(stdout_read.Get(), GetTickCount64() + kPostExitDrainMs,
                     &captured_output);
  LogCapturedOutput(captured_output);

  DWORD exit_code = 1;
  if (!GetExitCodeProcess(proc_handle.Get(), &exit_code)) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "GetExitCodeProcess failed (%lu).", err);
    return HRESULT_FROM_WIN32(err);
  }

  if (exit_code != 0) {
    WcaLog(LOGMSG_STANDARD, "dokanctl returned non-zero exit code (%lu).",
           exit_code);
    return E_FAIL;
  }
  return S_OK;
}

bool IsServiceMarkedForDelete(const std::wstring &service_name) {
  std::wstring key_path =
      L"SYSTEM\\CurrentControlSet\\Services\\" + service_name;
  ScopedRegKey key;
  LONG status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, key_path.c_str(), 0,
                              KEY_QUERY_VALUE | KEY_WOW64_64KEY, key.Put());
  if (status != ERROR_SUCCESS) {
    return false;
  }
  DWORD delete_flag = 0;
  DWORD type = 0;
  DWORD size = sizeof(delete_flag);
  status = RegQueryValueExW(key.Get(), L"DeleteFlag", nullptr, &type,
                            reinterpret_cast<BYTE *>(&delete_flag), &size);
  return status == ERROR_SUCCESS && type == REG_DWORD && delete_flag == 1;
}

bool QueryRegistryWideBuffer(HKEY key, LPCWSTR value_name, DWORD expected_type,
                             std::vector<WCHAR> *out_buffer,
                             size_t *out_wchar_count) {
  out_buffer->clear();
  *out_wchar_count = 0;

  for (int attempt = 0; attempt < 4; ++attempt) {
    DWORD type = 0;
    DWORD byte_count = 0;
    LONG status =
        RegQueryValueExW(key, value_name, nullptr, &type, nullptr, &byte_count);
    if (status != ERROR_SUCCESS || type != expected_type || byte_count == 0) {
      return false;
    }

    size_t wchar_count = (byte_count + sizeof(WCHAR) - 1) / sizeof(WCHAR);
    out_buffer->assign(wchar_count + 2, L'\0');
    DWORD read_bytes = static_cast<DWORD>(wchar_count * sizeof(WCHAR));
    status = RegQueryValueExW(key, value_name, nullptr, &type,
                              reinterpret_cast<BYTE *>(out_buffer->data()),
                              &read_bytes);
    if (status == ERROR_MORE_DATA) {
      continue;
    }
    if (status != ERROR_SUCCESS || type != expected_type) {
      return false;
    }
    *out_wchar_count = (read_bytes + sizeof(WCHAR) - 1) / sizeof(WCHAR);
    return true;
  }
  return false;
}

std::wstring RemoveCommaSeparatedToken(const std::wstring &csv,
                                       const std::wstring &target_lower,
                                       bool *removed) {
  *removed = false;
  std::wstring updated;
  size_t pos = 0;
  while (pos <= csv.size()) {
    size_t comma = csv.find(L',', pos);
    std::wstring token = (comma == std::wstring::npos)
                             ? csv.substr(pos)
                             : csv.substr(pos, comma - pos);
    if (ToLowerAscii(token) == target_lower) {
      *removed = true;
    } else if (!token.empty()) {
      if (!updated.empty()) {
        updated.push_back(L',');
      }
      updated += token;
    }
    if (comma == std::wstring::npos) {
      break;
    }
    pos = comma + 1;
  }
  return updated;
}

bool IsDriverFilePendingRename(const std::wstring &service_name) {
  ScopedRegKey key;
  LONG status =
      RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                    L"SYSTEM\\CurrentControlSet\\Control\\Session Manager", 0,
                    KEY_QUERY_VALUE | KEY_WOW64_64KEY, key.Put());
  if (status != ERROR_SUCCESS) {
    return false;
  }

  std::vector<WCHAR> buffer;
  size_t wchar_count = 0;
  if (!QueryRegistryWideBuffer(key.Get(), L"PendingFileRenameOperations",
                               REG_MULTI_SZ, &buffer, &wchar_count)) {
    return false;
  }

  std::wstring needle = L"\\" + ToLowerAscii(service_name) + L".sys";
  size_t pos = 0;
  while (pos < wchar_count) {
    std::wstring entry(&buffer[pos]);
    if (entry.empty()) {
      ++pos;
      continue;
    }
    if (ToLowerAscii(entry).find(needle) != std::wstring::npos) {
      return true;
    }
    pos += entry.size() + 1;
  }
  return false;
}

HRESULT QueryDriverServiceState(const std::wstring &service_name, bool *exists,
                                DWORD *current_state) {
  *exists = false;
  *current_state = 0;

  ScopedScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  if (!scm.IsValid()) {
    return HRESULT_FROM_WIN32(GetLastError());
  }

  ScopedScHandle svc(
      OpenServiceW(scm.Get(), service_name.c_str(), SERVICE_QUERY_STATUS));
  if (!svc.IsValid()) {
    DWORD err = GetLastError();
    if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
      return S_OK;
    }
    return HRESULT_FROM_WIN32(err);
  }

  SERVICE_STATUS status = {};
  if (!QueryServiceStatus(svc.Get(), &status)) {
    return HRESULT_FROM_WIN32(GetLastError());
  }
  *exists = true;
  *current_state = status.dwCurrentState;
  return S_OK;
}

void EnsureDriverEventLog(const std::wstring &lower_service_name) {
  std::wstring key_path =
      L"SYSTEM\\CurrentControlSet\\Services\\EventLog\\System\\" +
      lower_service_name;
  ScopedRegKey key;
  LONG status = RegCreateKeyExW(
      HKEY_LOCAL_MACHINE, key_path.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
      KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, key.Put(), nullptr);
  if (status != ERROR_SUCCESS) {
    WcaLog(LOGMSG_STANDARD, "Warning: failed to ensure EventLog key (%ld).",
           status);
    return;
  }

  std::wstring sys_path =
      L"%SystemRoot%\\System32\\drivers\\" + lower_service_name + L".sys";
  RegSetValueExW(key.Get(), L"EventMessageFile", 0, REG_EXPAND_SZ,
                 reinterpret_cast<const BYTE *>(sys_path.c_str()),
                 static_cast<DWORD>((sys_path.size() + 1) * sizeof(WCHAR)));

  DWORD types_supported = 0x7;
  RegSetValueExW(key.Get(), L"TypesSupported", 0, REG_DWORD,
                 reinterpret_cast<const BYTE *>(&types_supported),
                 sizeof(types_supported));
}

void RemoveDriverEventLog(const std::wstring &lower_service_name) {
  ScopedRegKey key;
  LONG status =
      RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                    L"SYSTEM\\CurrentControlSet\\Services\\EventLog\\System", 0,
                    DELETE | KEY_WOW64_64KEY, key.Put());
  if (status != ERROR_SUCCESS) {
    return;
  }
  RegDeleteKeyExW(key.Get(), lower_service_name.c_str(), KEY_WOW64_64KEY, 0);
}

void RemoveNetworkProviderRegistration(const std::wstring &service_name) {
  std::wstring svc_key_path =
      L"SYSTEM\\CurrentControlSet\\Services\\" + service_name;
  ScopedRegKey svc_key;
  LONG status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, svc_key_path.c_str(), 0,
                              DELETE | KEY_WOW64_64KEY, svc_key.Put());
  if (status == ERROR_SUCCESS) {
    LONG del_status =
        RegDeleteKeyExW(svc_key.Get(), L"NetworkProvider", KEY_WOW64_64KEY, 0);
    if (del_status != ERROR_SUCCESS && del_status != ERROR_FILE_NOT_FOUND &&
        del_status != ERROR_PATH_NOT_FOUND) {
      WcaLog(LOGMSG_STANDARD,
             "RemoveNetworkProviderRegistration: failed to delete "
             "%ls\\NetworkProvider (%ld).",
             service_name.c_str(), del_status);
    }
  }

  ScopedRegKey order_key;
  status = RegOpenKeyExW(
      HKEY_LOCAL_MACHINE,
      L"SYSTEM\\CurrentControlSet\\Control\\NetworkProvider\\Order", 0,
      KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY, order_key.Put());
  if (status != ERROR_SUCCESS) {
    if (status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND) {
      WcaLog(LOGMSG_STANDARD,
             "RemoveNetworkProviderRegistration: failed to open "
             "NetworkProvider\\Order (%ld).",
             status);
    }
    return;
  }

  std::vector<WCHAR> buffer;
  size_t wchar_count = 0;
  if (!QueryRegistryWideBuffer(order_key.Get(), L"ProviderOrder", REG_SZ,
                               &buffer, &wchar_count)) {
    return;
  }

  bool removed = false;
  std::wstring updated = RemoveCommaSeparatedToken(
      std::wstring(buffer.data()), ToLowerAscii(service_name), &removed);
  if (!removed) {
    return;
  }

  LONG set_status =
      RegSetValueExW(order_key.Get(), L"ProviderOrder", 0, REG_SZ,
                     reinterpret_cast<const BYTE *>(updated.c_str()),
                     static_cast<DWORD>((updated.size() + 1) * sizeof(WCHAR)));
  if (set_status != ERROR_SUCCESS) {
    WcaLog(LOGMSG_STANDARD,
           "RemoveNetworkProviderRegistration: failed to update "
           "ProviderOrder (%ld).",
           set_status);
  }
}

// Keep service type, start type, error control, and binary path aligned with
// DokanServiceInstall in dokan/mount.c and DOKAN_DRIVER_FULL_PATH in
// dokan_control/dokanctl.c.
HRESULT RepairExistingDriverService(const std::wstring &service_name,
                                    DWORD current_state) {
  std::wstring lower_name = ToLowerAscii(service_name);
  std::wstring driver_path =
      L"%SystemRoot%\\system32\\drivers\\" + lower_name + L".sys";

  ScopedScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  if (!scm.IsValid()) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "OpenSCManagerW failed (%lu).", err);
    return HRESULT_FROM_WIN32(err);
  }

  ScopedScHandle svc(OpenServiceW(
      scm.Get(), service_name.c_str(),
      SERVICE_CHANGE_CONFIG | SERVICE_QUERY_STATUS | SERVICE_START));
  if (!svc.IsValid()) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "OpenServiceW(%ls) failed (%lu).",
           service_name.c_str(), err);
    return HRESULT_FROM_WIN32(err);
  }

  if (!ChangeServiceConfigW(svc.Get(), SERVICE_FILE_SYSTEM_DRIVER,
                            SERVICE_AUTO_START, SERVICE_ERROR_IGNORE,
                            driver_path.c_str(), nullptr, nullptr, nullptr,
                            nullptr, nullptr, service_name.c_str())) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "ChangeServiceConfigW(%ls) failed (%lu).",
           service_name.c_str(), err);
    return HRESULT_FROM_WIN32(err);
  }

  EnsureDriverEventLog(lower_name);

  bool pending_rename = IsDriverFilePendingRename(service_name);
  if (current_state == SERVICE_STOPPED && !pending_rename) {
    if (!StartServiceW(svc.Get(), 0, nullptr)) {
      DWORD err = GetLastError();
      if (err != ERROR_SERVICE_ALREADY_RUNNING) {
        WcaLog(LOGMSG_STANDARD, "StartServiceW(%ls) failed (%lu).",
               service_name.c_str(), err);
        return HRESULT_FROM_WIN32(err);
      }
    }
    WcaLog(LOGMSG_STANDARD, "Started existing driver service %ls.",
           service_name.c_str());
  } else if (current_state == SERVICE_STOP_PENDING || pending_rename) {
    WcaLog(LOGMSG_STANDARD,
           "Existing driver service %ls (state=%lu, pendingRename=%d) "
           "will pick up updated binary after reboot.",
           service_name.c_str(), current_state, pending_rename ? 1 : 0);
  }

  return S_OK;
}

void TryDirectServiceCleanup(const std::wstring &service_name) {
  RemoveDriverEventLog(ToLowerAscii(service_name));
  RemoveNetworkProviderRegistration(service_name);
  ScopedScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  if (!scm.IsValid()) {
    WcaLog(LOGMSG_STANDARD,
           "TryDirectServiceCleanup: OpenSCManagerW failed (%lu).",
           GetLastError());
    return;
  }
  ScopedScHandle svc(
      OpenServiceW(scm.Get(), service_name.c_str(),
                   SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE));
  if (!svc.IsValid()) {
    DWORD err = GetLastError();
    if (err != ERROR_SERVICE_DOES_NOT_EXIST) {
      WcaLog(LOGMSG_STANDARD,
             "TryDirectServiceCleanup: OpenServiceW(%ls) failed (%lu).",
             service_name.c_str(), err);
    }
    return;
  }
  SERVICE_STATUS status = {};
  if (!ControlService(svc.Get(), SERVICE_CONTROL_STOP, &status)) {
    DWORD err = GetLastError();
    if (err != ERROR_SERVICE_NOT_ACTIVE) {
      WcaLog(LOGMSG_STANDARD,
             "TryDirectServiceCleanup: ControlService(%ls, STOP) failed (%lu).",
             service_name.c_str(), err);
    }
  }
  if (!DeleteService(svc.Get())) {
    DWORD err = GetLastError();
    if (err != ERROR_SERVICE_MARKED_FOR_DELETE) {
      WcaLog(LOGMSG_STANDARD,
             "TryDirectServiceCleanup: DeleteService(%ls) failed (%lu).",
             service_name.c_str(), err);
    }
  }
}

}  // namespace

UINT __stdcall ExecuteInstall(MSIHANDLE hInstall) {
  HRESULT hr = WcaInitialize(hInstall, "ExecuteInstall");
  ExitOnFailure(hr, "Failed to initialize ExecuteInstall");

  {
    std::wstring raw_data;
    hr = GetMsiProperty(hInstall, L"CustomActionData", &raw_data);
    ExitOnFailure(hr, "Failed to read CustomActionData");

    ActionParams params;
    if (!ParseCustomActionData(raw_data, &params)) {
      hr = E_INVALIDARG;
      ExitOnFailure(hr, "CustomActionData is missing INSTALLFOLDER");
    }

    if (IsServiceMarkedForDelete(params.service_name)) {
      WcaLog(LOGMSG_STANDARD,
             "Service %ls is marked for deletion; reboot is required first.",
             params.service_name.c_str());
      hr = HRESULT_FROM_WIN32(ERROR_SERVICE_MARKED_FOR_DELETE);
      ExitOnFailure(hr, "Dokan service marked for delete");
    }

    bool service_exists = false;
    DWORD service_state = 0;
    hr = QueryDriverServiceState(params.service_name, &service_exists,
                                 &service_state);
    ExitOnFailure(hr, "Failed to query driver service state");

    if (!service_exists) {
      hr = StartDokanCtlProcess(params.install_folder, L"/i a");
      ExitOnFailure(hr, "dokanctl /i a failed");
    } else {
      WcaLog(
          LOGMSG_STANDARD,
          "Service %ls already exists (state=%lu, upgrade=%d, installed=%d); "
          "reconciling in place.",
          params.service_name.c_str(), service_state, params.is_upgrade ? 1 : 0,
          params.is_installed ? 1 : 0);
      hr = RepairExistingDriverService(params.service_name, service_state);
      ExitOnFailure(hr, "Failed to reconcile existing driver service");

      hr = StartDokanCtlProcess(params.install_folder, L"/i n");
      ExitOnFailure(hr, "dokanctl /i n failed");
    }
  }

  WcaLog(LOGMSG_STANDARD, "ExecuteInstall completed successfully.");

LExit:
  UINT er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
  return WcaFinalize(er);
}

UINT __stdcall ExecuteInstallRollback(MSIHANDLE hInstall) {
  HRESULT hr = WcaInitialize(hInstall, "ExecuteInstallRollback");
  if (FAILED(hr)) {
    return WcaFinalize(ERROR_SUCCESS);
  }

  std::wstring raw_data;
  if (SUCCEEDED(GetMsiProperty(hInstall, L"CustomActionData", &raw_data))) {
    ActionParams params;
    if (ParseCustomActionData(raw_data, &params)) {
      std::wstring exe_path = BuildDokanCtlPath(params.install_folder);
      if (GetFileAttributesW(exe_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        HRESULT rb_hr = StartDokanCtlProcess(params.install_folder, L"/r a");
        if (FAILED(rb_hr)) {
          WcaLog(LOGMSG_STANDARD,
                 "Rollback dokanctl /r a returned 0x%08lx (ignored).", rb_hr);
        }
      } else {
        TryDirectServiceCleanup(params.service_name);
      }
    }
  }

  return WcaFinalize(ERROR_SUCCESS);
}

UINT __stdcall ExecuteUninstall(MSIHANDLE hInstall) {
  HRESULT hr = WcaInitialize(hInstall, "ExecuteUninstall");
  ExitOnFailure(hr, "Failed to initialize ExecuteUninstall");

  {
    std::wstring raw_data;
    hr = GetMsiProperty(hInstall, L"CustomActionData", &raw_data);
    ExitOnFailure(hr, "Failed to read CustomActionData");

    ActionParams params;
    if (!ParseCustomActionData(raw_data, &params)) {
      hr = E_INVALIDARG;
      ExitOnFailure(hr, "CustomActionData is missing INSTALLFOLDER");
    }

    bool already_marked_for_delete =
        IsServiceMarkedForDelete(params.service_name);
    if (already_marked_for_delete) {
      WcaLog(LOGMSG_STANDARD,
             "Service %ls is already marked for deletion; cleaning network "
             "provider and event log without re-deleting the service.",
             params.service_name.c_str());
      RemoveDriverEventLog(ToLowerAscii(params.service_name));
    }

    std::wstring exe_path = BuildDokanCtlPath(params.install_folder);
    if (GetFileAttributesW(exe_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
      LPCWSTR uninstall_args = already_marked_for_delete ? L"/r n" : L"/r a";
      hr = StartDokanCtlProcess(params.install_folder, uninstall_args);
      ExitOnFailure(hr, "dokanctl uninstall failed");
    } else if (!already_marked_for_delete) {
      WcaLog(LOGMSG_STANDARD,
             "dokanctl.exe not found at \"%ls\"; falling back to direct "
             "service and network provider cleanup.",
             exe_path.c_str());
      TryDirectServiceCleanup(params.service_name);
    } else {
      WcaLog(LOGMSG_STANDARD,
             "dokanctl.exe not found at \"%ls\"; cleaning network provider "
             "registration directly.",
             exe_path.c_str());
      RemoveNetworkProviderRegistration(params.service_name);
    }
  }

  WcaLog(LOGMSG_STANDARD, "ExecuteUninstall completed successfully.");

LExit:
  UINT er = SUCCEEDED(hr) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
  return WcaFinalize(er);
}

UINT __stdcall CheckFourthFieldDowngrade(MSIHANDLE hInstall) {
  HRESULT hr = WcaInitialize(hInstall, "CheckFourthFieldDowngrade");
  if (FAILED(hr)) {
    return WcaFinalize(ERROR_SUCCESS);
  }

  std::wstring installed_str;
  std::wstring package_str;
  GetMsiProperty(hInstall, L"REGINSTALLEDVERSION", &installed_str);
  GetMsiProperty(hInstall, L"ProductVersion", &package_str);

  DWORD installed_ver[4] = {};
  DWORD package_ver[4] = {};
  if (ParseFourPartVersion(installed_str, installed_ver) &&
      ParseFourPartVersion(package_str, package_ver) &&
      IsVersionGreater(installed_ver, package_ver)) {
    WcaLog(LOGMSG_STANDARD,
           "CheckFourthFieldDowngrade: installed version %ls is newer than "
           "package version %ls; blocking downgrade.",
           installed_str.c_str(), package_str.c_str());
    MsiSetPropertyW(hInstall, L"DOKANFOURTHFIELDDOWNGRADE", L"1");
  }

  return WcaFinalize(ERROR_SUCCESS);
}

UINT __stdcall CapturePreInstallDriverState(MSIHANDLE hInstall) {
  HRESULT hr = WcaInitialize(hInstall, "CapturePreInstallDriverState");
  if (FAILED(hr)) {
    return WcaFinalize(ERROR_SUCCESS);
  }

  std::wstring service_name;
  if (FAILED(GetMsiProperty(hInstall, L"SERVICENAME", &service_name)) ||
      service_name.empty()) {
    service_name = kDefaultServiceName;
  }

  bool service_exists = false;
  DWORD service_state = 0;
  HRESULT query_hr =
      QueryDriverServiceState(service_name, &service_exists, &service_state);
  if (FAILED(query_hr)) {
    WcaLog(LOGMSG_STANDARD,
           "CapturePreInstallDriverState(%ls): QueryDriverServiceState failed "
           "(0x%08lx).",
           service_name.c_str(), query_hr);
  }

  bool was_running =
      SUCCEEDED(query_hr) && service_exists && service_state != SERVICE_STOPPED;
  if (was_running) {
    MsiSetPropertyW(hInstall, L"DOKANDRIVERWASRUNNING", L"1");
  }
  WcaLog(LOGMSG_STANDARD,
         "CapturePreInstallDriverState(%ls): exists=%d state=%lu -> "
         "wasRunning=%d.",
         service_name.c_str(), service_exists ? 1 : 0, service_state,
         was_running ? 1 : 0);

  return WcaFinalize(ERROR_SUCCESS);
}

UINT __stdcall CheckRebootRequired(MSIHANDLE hInstall) {
  HRESULT hr = WcaInitialize(hInstall, "CheckRebootRequired");
  if (FAILED(hr)) {
    return WcaFinalize(ERROR_SUCCESS);
  }

  std::wstring service_name;
  if (FAILED(GetMsiProperty(hInstall, L"SERVICENAME", &service_name)) ||
      service_name.empty()) {
    service_name = kDefaultServiceName;
  }

  std::wstring remove_prop;
  GetMsiProperty(hInstall, L"REMOVE", &remove_prop);
  std::wstring upgrade_prop;
  GetMsiProperty(hInstall, L"WIX_UPGRADE_DETECTED", &upgrade_prop);
  std::wstring was_running_prop;
  GetMsiProperty(hInstall, L"DOKANDRIVERWASRUNNING", &was_running_prop);

  bool is_uninstall = (ToLowerAscii(remove_prop) == L"all");
  bool is_upgrade = !upgrade_prop.empty();
  bool driver_was_running =
      !was_running_prop.empty() && was_running_prop != L"0";

  bool marked_for_delete = IsServiceMarkedForDelete(service_name);
  bool pending_rename = IsDriverFilePendingRename(service_name);
  bool service_exists = false;
  DWORD service_state = 0;
  HRESULT query_hr =
      QueryDriverServiceState(service_name, &service_exists, &service_state);
  if (FAILED(query_hr)) {
    WcaLog(
        LOGMSG_STANDARD,
        "CheckRebootRequired(%ls): QueryDriverServiceState failed (0x%08lx).",
        service_name.c_str(), query_hr);
  }
  bool driver_loaded = SUCCEEDED(query_hr) && service_exists &&
                       (service_state == SERVICE_STOP_PENDING ||
                        service_state == SERVICE_RUNNING);
  bool driver_stop_pending = SUCCEEDED(query_hr) && service_exists &&
                             (service_state == SERVICE_STOP_PENDING);

  bool needs_reboot = false;
  if (is_uninstall) {
    needs_reboot = marked_for_delete || pending_rename || driver_loaded;
  } else {
    needs_reboot = marked_for_delete || pending_rename || driver_stop_pending ||
                   (is_upgrade && driver_was_running);
  }

  WcaLog(LOGMSG_STANDARD,
         "CheckRebootRequired(%ls): uninstall=%d upgrade=%d wasRunning=%d "
         "deleteFlag=%d pendingRename=%d exists=%d state=%lu -> reboot=%d.",
         service_name.c_str(), is_uninstall ? 1 : 0, is_upgrade ? 1 : 0,
         driver_was_running ? 1 : 0, marked_for_delete ? 1 : 0,
         pending_rename ? 1 : 0, service_exists ? 1 : 0, service_state,
         needs_reboot ? 1 : 0);

  if (needs_reboot) {
    MsiSetPropertyW(hInstall, L"DOKANREBOOTREQUIRED", L"1");
  }

  return WcaFinalize(ERROR_SUCCESS);
}

extern "C" BOOL WINAPI DllMain(HINSTANCE hInst, ULONG ulReason,
                               LPVOID lpReserved) {
  UNREFERENCED_PARAMETER(lpReserved);
  switch (ulReason) {
    case DLL_PROCESS_ATTACH:
      WcaGlobalInitialize(hInst);
      break;

    case DLL_PROCESS_DETACH:
      WcaGlobalFinalize();
      break;
  }

  return TRUE;
}
