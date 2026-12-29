#include "stdafx.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr DWORD kStopWaitTimeoutMs = 2000;
constexpr DWORD kStopPollIntervalMs = 100;
constexpr DWORD kStartRetryTimeoutMs = 5000;
constexpr DWORD kStartPollIntervalMs = 50;
// Fallback only when MSI properties are absent; must match $(var.MajorVersion)
// in dokan_wix/version.xml and DOKAN_DRIVER_SERVICE in dokan/dokanc.h.
constexpr LPCWSTR kDefaultServiceName = L"Dokan3";

// Keep service type, start type, error control, and binary path aligned with
// DokanServiceInstall in dokan/mount.c and DOKAN_DRIVER_FULL_PATH in
// dokan_control/dokanctl.c.
constexpr DWORD kDriverServiceType = SERVICE_FILE_SYSTEM_DRIVER;
constexpr DWORD kDriverStartType = SERVICE_AUTO_START;
constexpr DWORD kDriverErrorControl = SERVICE_ERROR_IGNORE;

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
  std::wstring service_name;
  std::wstring major_version;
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
  *params = ActionParams{};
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
      if (key == L"SERVICENAME" && !val.empty()) {
        params->service_name = val;
      } else if (key == L"MAJORVERSION" && !val.empty()) {
        params->major_version = val;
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
  return !params->service_name.empty();
}

HRESULT ExpandEnvString(const std::wstring &input, std::wstring *out_expanded) {
  out_expanded->clear();
  DWORD needed = ExpandEnvironmentStringsW(input.c_str(), nullptr, 0);
  if (needed == 0) {
    return HRESULT_FROM_WIN32(GetLastError());
  }
  std::wstring buffer(needed, L'\0');
  DWORD written = ExpandEnvironmentStringsW(input.c_str(), &buffer[0], needed);
  if (written == 0 || written > needed) {
    DWORD err = GetLastError();
    return HRESULT_FROM_WIN32(err != ERROR_SUCCESS ? err
                                                   : ERROR_INSUFFICIENT_BUFFER);
  }
  buffer.resize(written - 1);
  *out_expanded = std::move(buffer);
  return S_OK;
}

LONG SetRegStringValue(HKEY key, LPCWSTR value_name, DWORD reg_type,
                       const std::wstring &value) {
  return RegSetValueExW(key, value_name, 0, reg_type,
                        reinterpret_cast<const BYTE *>(value.c_str()),
                        static_cast<DWORD>((value.size() + 1) * sizeof(WCHAR)));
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

LONG QueryRegistryWideBuffer(HKEY key, LPCWSTR value_name, DWORD expected_type,
                             std::vector<WCHAR> *out_buffer,
                             size_t *out_wchar_count) {
  out_buffer->clear();
  *out_wchar_count = 0;

  for (int attempt = 0; attempt < 4; ++attempt) {
    DWORD type = 0;
    DWORD byte_count = 0;
    LONG status =
        RegQueryValueExW(key, value_name, nullptr, &type, nullptr, &byte_count);
    if (status != ERROR_SUCCESS) {
      return status;
    }
    if (type != expected_type) {
      return ERROR_DATATYPE_MISMATCH;
    }
    if (byte_count == 0) {
      out_buffer->assign(2, L'\0');
      *out_wchar_count = 0;
      return ERROR_SUCCESS;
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
    if (status != ERROR_SUCCESS) {
      return status;
    }
    if (type != expected_type) {
      return ERROR_DATATYPE_MISMATCH;
    }
    *out_wchar_count = (read_bytes + sizeof(WCHAR) - 1) / sizeof(WCHAR);
    return ERROR_SUCCESS;
  }
  return ERROR_MORE_DATA;
}

std::vector<std::wstring> SplitCommaSeparatedTokens(const std::wstring &csv) {
  std::vector<std::wstring> tokens;
  size_t pos = 0;
  while (pos <= csv.size()) {
    size_t comma = csv.find(L',', pos);
    std::wstring token = (comma == std::wstring::npos)
                             ? csv.substr(pos)
                             : csv.substr(pos, comma - pos);
    if (!token.empty()) {
      tokens.push_back(std::move(token));
    }
    if (comma == std::wstring::npos) {
      break;
    }
    pos = comma + 1;
  }
  return tokens;
}

std::wstring JoinCommaSeparatedTokens(const std::vector<std::wstring> &tokens) {
  std::wstring joined;
  for (const std::wstring &token : tokens) {
    if (!joined.empty()) {
      joined.push_back(L',');
    }
    joined += token;
  }
  return joined;
}

std::wstring AddCommaSeparatedToken(const std::wstring &csv,
                                    const std::wstring &token_value,
                                    bool *added) {
  *added = false;
  std::wstring target_lower = ToLowerAscii(token_value);
  std::vector<std::wstring> tokens = SplitCommaSeparatedTokens(csv);
  for (const std::wstring &token : tokens) {
    if (ToLowerAscii(token) == target_lower) {
      return csv;
    }
  }
  tokens.push_back(token_value);
  *added = true;
  return JoinCommaSeparatedTokens(tokens);
}

std::wstring RemoveCommaSeparatedToken(const std::wstring &csv,
                                       const std::wstring &token_value,
                                       bool *removed) {
  *removed = false;
  std::wstring target_lower = ToLowerAscii(token_value);
  std::vector<std::wstring> kept;
  for (std::wstring &token : SplitCommaSeparatedTokens(csv)) {
    if (ToLowerAscii(token) == target_lower) {
      *removed = true;
    } else {
      kept.push_back(std::move(token));
    }
  }
  return JoinCommaSeparatedTokens(kept);
}

std::wstring BuildDriverBinaryPath(const std::wstring &lower_service_name) {
  return L"%SystemRoot%\\System32\\drivers\\" + lower_service_name + L".sys";
}

bool DriverBinaryExists(const std::wstring &driver_path) {
  std::wstring expanded_path;
  if (FAILED(ExpandEnvString(driver_path, &expanded_path)) ||
      expanded_path.empty()) {
    return false;
  }
  const DWORD attrs = GetFileAttributesW(expanded_path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

enum class StartAttemptResult { kRunning, kRetry, kFail, kQueryFailed };

StartAttemptResult ClassifyStartFailure(SC_HANDLE svc,
                                        const std::wstring &service_name,
                                        const std::wstring &driver_path,
                                        DWORD *err) {
  if (*err == ERROR_SERVICE_ALREADY_RUNNING) {
    // QueryServiceStatus refreshes SCM's cached driver state after
    // ZwUnloadDriver; treat the service as started only while it is running or
    // starting.
    SERVICE_STATUS status = {};
    if (!QueryServiceStatus(svc, &status)) {
      const DWORD query_err = GetLastError();
      WcaLog(LOGMSG_STANDARD,
             "QueryServiceStatus(%ls) failed (%lu) after "
             "ERROR_SERVICE_ALREADY_RUNNING.",
             service_name.c_str(), query_err);
      if (query_err != ERROR_SUCCESS) {
        *err = query_err;
      }
      return StartAttemptResult::kQueryFailed;
    }
    if (status.dwCurrentState == SERVICE_RUNNING ||
        status.dwCurrentState == SERVICE_START_PENDING) {
      return StartAttemptResult::kRunning;
    }
    return StartAttemptResult::kRetry;
  }
  if (*err == ERROR_SERVICE_START_HANG) {
    return StartAttemptResult::kRetry;
  }
  // After SERVICE_STOPPED, Windows can return ERROR_FILE_NOT_FOUND while the
  // prior driver image finishes unmapping even when the binary is on disk.
  if (*err == ERROR_FILE_NOT_FOUND && DriverBinaryExists(driver_path)) {
    return StartAttemptResult::kRetry;
  }
  return StartAttemptResult::kFail;
}

HRESULT StartDriverService(SC_HANDLE svc, const std::wstring &service_name,
                           const std::wstring &driver_path) {
  const ULONGLONG start_ms = GetTickCount64();
  DWORD retries = 0;
  DWORD err = ERROR_SUCCESS;
  StartAttemptResult outcome = StartAttemptResult::kFail;
  for (;;) {
    outcome = StartAttemptResult::kRunning;
    err = ERROR_SUCCESS;
    if (!StartServiceW(svc, 0, nullptr)) {
      err = GetLastError();
      outcome = ClassifyStartFailure(svc, service_name, driver_path, &err);
    }
    if (outcome == StartAttemptResult::kRunning) {
      if (retries > 0) {
        WcaLog(LOGMSG_STANDARD,
               "StartServiceW(%ls) succeeded (err=%lu) after %lu retries.",
               service_name.c_str(), err, retries);
      }
      return S_OK;
    }
    if (outcome != StartAttemptResult::kRetry ||
        GetTickCount64() - start_ms >= kStartRetryTimeoutMs) {
      break;
    }
    ++retries;
    Sleep(kStartPollIntervalMs);
  }
  if (outcome == StartAttemptResult::kQueryFailed) {
    return HRESULT_FROM_WIN32(err);
  }
  if (retries > 0) {
    WcaLog(LOGMSG_STANDARD,
           "StartServiceW(%ls) failed (%lu) after %lu retries.",
           service_name.c_str(), err, retries);
  } else {
    WcaLog(LOGMSG_STANDARD, "StartServiceW(%ls) failed (%lu).",
           service_name.c_str(), err);
  }
  return HRESULT_FROM_WIN32(err);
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
  if (QueryRegistryWideBuffer(key.Get(), L"PendingFileRenameOperations",
                              REG_MULTI_SZ, &buffer,
                              &wchar_count) != ERROR_SUCCESS ||
      wchar_count == 0) {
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

  std::wstring sys_path = BuildDriverBinaryPath(lower_service_name);
  status = SetRegStringValue(key.Get(), L"EventMessageFile", REG_EXPAND_SZ,
                             sys_path);
  if (status != ERROR_SUCCESS) {
    WcaLog(LOGMSG_STANDARD, "Warning: failed to write EventMessageFile (%ld).",
           status);
  }

  DWORD types_supported = 0x7;
  status = RegSetValueExW(key.Get(), L"TypesSupported", 0, REG_DWORD,
                          reinterpret_cast<const BYTE *>(&types_supported),
                          sizeof(types_supported));
  if (status != ERROR_SUCCESS) {
    WcaLog(LOGMSG_STANDARD, "Warning: failed to write TypesSupported (%ld).",
           status);
  }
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

HRESULT EnsureNetworkProviderRegistration(const std::wstring &service_name,
                                          const std::wstring &major_version) {
  std::wstring np_key_path = L"SYSTEM\\CurrentControlSet\\Services\\" +
                             service_name + L"\\NetworkProvider";
  ScopedRegKey np_key;
  LONG status =
      RegCreateKeyExW(HKEY_LOCAL_MACHINE, np_key_path.c_str(), 0, nullptr,
                      REG_OPTION_NON_VOLATILE, KEY_SET_VALUE | KEY_WOW64_64KEY,
                      nullptr, np_key.Put(), nullptr);
  if (status != ERROR_SUCCESS) {
    WcaLog(LOGMSG_STANDARD, "Failed to create %ls (%ld).", np_key_path.c_str(),
           status);
    return HRESULT_FROM_WIN32(status);
  }

  std::wstring device_name = L"\\Device\\DokanRedirector" + major_version;
  std::wstring provider_path =
      L"%SystemRoot%\\System32\\dokannp" + major_version + L".dll";

  status = SetRegStringValue(np_key.Get(), L"DeviceName", REG_SZ, device_name);
  if (status != ERROR_SUCCESS) {
    WcaLog(LOGMSG_STANDARD, "Failed to set NetworkProvider\\DeviceName (%ld).",
           status);
    return HRESULT_FROM_WIN32(status);
  }
  status = SetRegStringValue(np_key.Get(), L"Name", REG_SZ, service_name);
  if (status != ERROR_SUCCESS) {
    WcaLog(LOGMSG_STANDARD, "Failed to set NetworkProvider\\Name (%ld).",
           status);
    return HRESULT_FROM_WIN32(status);
  }
  status = SetRegStringValue(np_key.Get(), L"ProviderPath", REG_EXPAND_SZ,
                             provider_path);
  if (status != ERROR_SUCCESS) {
    WcaLog(LOGMSG_STANDARD,
           "Failed to set NetworkProvider\\ProviderPath (%ld).", status);
    return HRESULT_FROM_WIN32(status);
  }

  ScopedRegKey order_key;
  status = RegOpenKeyExW(
      HKEY_LOCAL_MACHINE,
      L"SYSTEM\\CurrentControlSet\\Control\\NetworkProvider\\Order", 0,
      KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY, order_key.Put());
  if (status != ERROR_SUCCESS) {
    WcaLog(LOGMSG_STANDARD, "Failed to open NetworkProvider\\Order (%ld).",
           status);
    return HRESULT_FROM_WIN32(status);
  }

  std::vector<WCHAR> buffer;
  size_t wchar_count = 0;
  status = QueryRegistryWideBuffer(order_key.Get(), L"ProviderOrder", REG_SZ,
                                   &buffer, &wchar_count);
  std::wstring current_order;
  if (status == ERROR_SUCCESS && wchar_count > 0) {
    current_order = std::wstring(buffer.data());
  } else if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) {
    WcaLog(LOGMSG_STANDARD, "Failed to query ProviderOrder (%ld).", status);
    return HRESULT_FROM_WIN32(status);
  }

  bool added = false;
  std::wstring updated_order =
      AddCommaSeparatedToken(current_order, service_name, &added);
  if (!added) {
    return S_OK;
  }

  status = SetRegStringValue(order_key.Get(), L"ProviderOrder", REG_SZ,
                             updated_order);
  if (status != ERROR_SUCCESS) {
    WcaLog(LOGMSG_STANDARD, "Failed to update ProviderOrder (%ld).", status);
    return HRESULT_FROM_WIN32(status);
  }
  WcaLog(LOGMSG_STANDARD, "Registered %ls in NetworkProvider\\Order.",
         service_name.c_str());
  return S_OK;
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
  if (QueryRegistryWideBuffer(order_key.Get(), L"ProviderOrder", REG_SZ,
                              &buffer, &wchar_count) != ERROR_SUCCESS ||
      wchar_count == 0) {
    return;
  }

  bool removed = false;
  std::wstring updated = RemoveCommaSeparatedToken(std::wstring(buffer.data()),
                                                   service_name, &removed);
  if (!removed) {
    return;
  }

  LONG set_status =
      SetRegStringValue(order_key.Get(), L"ProviderOrder", REG_SZ, updated);
  if (set_status != ERROR_SUCCESS) {
    WcaLog(LOGMSG_STANDARD,
           "RemoveNetworkProviderRegistration: failed to update "
           "ProviderOrder (%ld).",
           set_status);
  }
}

HRESULT InstallAndStartDriverService(const std::wstring &service_name) {
  std::wstring lower_name = ToLowerAscii(service_name);
  std::wstring driver_path = BuildDriverBinaryPath(lower_name);

  std::wstring expanded_path;
  HRESULT hr = ExpandEnvString(driver_path, &expanded_path);
  if (FAILED(hr)) {
    WcaLog(LOGMSG_STANDARD, "Failed to expand driver path \"%ls\" (0x%08lx).",
           driver_path.c_str(), hr);
    return hr;
  }
  if (GetFileAttributesW(expanded_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "Driver file \"%ls\" is missing (%lu).",
           expanded_path.c_str(), err);
    return HRESULT_FROM_WIN32(err != ERROR_SUCCESS ? err
                                                   : ERROR_FILE_NOT_FOUND);
  }

  ScopedScHandle scm(OpenSCManagerW(
      nullptr, nullptr, SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT));
  if (!scm.IsValid()) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "OpenSCManagerW failed (%lu).", err);
    return HRESULT_FROM_WIN32(err);
  }

  ScopedScHandle svc(
      CreateServiceW(scm.Get(), service_name.c_str(), service_name.c_str(),
                     SERVICE_START | SERVICE_QUERY_STATUS, kDriverServiceType,
                     kDriverStartType, kDriverErrorControl, driver_path.c_str(),
                     nullptr, nullptr, nullptr, nullptr, nullptr));
  if (!svc.IsValid()) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "CreateServiceW(%ls) failed (%lu).",
           service_name.c_str(), err);
    return HRESULT_FROM_WIN32(err);
  }

  EnsureDriverEventLog(lower_name);

  hr = StartDriverService(svc.Get(), service_name, driver_path);
  if (FAILED(hr)) {
    return hr;
  }
  WcaLog(LOGMSG_STANDARD, "Installed and started driver service %ls.",
         service_name.c_str());
  return S_OK;
}

HRESULT RepairExistingDriverService(const std::wstring &service_name,
                                    DWORD current_state) {
  std::wstring lower_name = ToLowerAscii(service_name);
  std::wstring driver_path = BuildDriverBinaryPath(lower_name);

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

  if (!ChangeServiceConfigW(svc.Get(), kDriverServiceType, kDriverStartType,
                            kDriverErrorControl, driver_path.c_str(), nullptr,
                            nullptr, nullptr, nullptr, nullptr,
                            service_name.c_str())) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "ChangeServiceConfigW(%ls) failed (%lu).",
           service_name.c_str(), err);
    return HRESULT_FROM_WIN32(err);
  }

  EnsureDriverEventLog(lower_name);

  bool pending_rename = IsDriverFilePendingRename(service_name);
  if (current_state == SERVICE_STOPPED && !pending_rename) {
    HRESULT hr = StartDriverService(svc.Get(), service_name, driver_path);
    if (FAILED(hr)) {
      return hr;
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

void WaitBrieflyForServiceStop(SC_HANDLE svc) {
  ULONGLONG deadline_ms = GetTickCount64() + kStopWaitTimeoutMs;
  while (GetTickCount64() < deadline_ms) {
    SERVICE_STATUS status = {};
    if (!QueryServiceStatus(svc, &status) ||
        status.dwCurrentState == SERVICE_STOPPED) {
      return;
    }
    Sleep(kStopPollIntervalMs);
  }
}

void RequestDriverServiceStop(SC_HANDLE svc, const std::wstring &service_name) {
  SERVICE_STATUS status = {};
  if (!QueryServiceStatus(svc, &status) ||
      status.dwCurrentState == SERVICE_STOPPED) {
    return;
  }
  if (status.dwCurrentState == SERVICE_STOP_PENDING) {
    WaitBrieflyForServiceStop(svc);
    return;
  }
  if (ControlService(svc, SERVICE_CONTROL_STOP, &status)) {
    if (status.dwCurrentState != SERVICE_STOPPED) {
      WaitBrieflyForServiceStop(svc);
    }
    return;
  }
  DWORD err = GetLastError();
  if (err != ERROR_SERVICE_NOT_ACTIVE) {
    WcaLog(LOGMSG_STANDARD,
           "StopAndDeleteDriverService: ControlService(%ls, STOP) (%lu).",
           service_name.c_str(), err);
  }
}

HRESULT StopAndDeleteDriverService(const std::wstring &service_name) {
  ScopedScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  if (!scm.IsValid()) {
    DWORD err = GetLastError();
    WcaLog(LOGMSG_STANDARD, "StopAndDeleteDriverService: OpenSCManagerW (%lu).",
           err);
    return HRESULT_FROM_WIN32(err);
  }

  ScopedScHandle svc(
      OpenServiceW(scm.Get(), service_name.c_str(),
                   SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE));
  if (!svc.IsValid()) {
    DWORD err = GetLastError();
    if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
      return S_OK;
    }
    WcaLog(LOGMSG_STANDARD,
           "StopAndDeleteDriverService: OpenServiceW(%ls) failed (%lu).",
           service_name.c_str(), err);
    return HRESULT_FROM_WIN32(err);
  }

  RequestDriverServiceStop(svc.Get(), service_name);

  if (!DeleteService(svc.Get())) {
    DWORD err = GetLastError();
    if (err != ERROR_SERVICE_MARKED_FOR_DELETE &&
        err != ERROR_SERVICE_DOES_NOT_EXIST) {
      WcaLog(LOGMSG_STANDARD,
             "StopAndDeleteDriverService: DeleteService(%ls) failed (%lu).",
             service_name.c_str(), err);
      return HRESULT_FROM_WIN32(err);
    }
  }
  return S_OK;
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
      ExitOnFailure(hr, "CustomActionData is missing SERVICENAME");
    }
    if (params.major_version.empty()) {
      hr = E_INVALIDARG;
      ExitOnFailure(hr, "CustomActionData is missing MAJORVERSION");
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
      hr = InstallAndStartDriverService(params.service_name);
      ExitOnFailure(hr, "Failed to install and start driver service");
    } else {
      WcaLog(
          LOGMSG_STANDARD,
          "Service %ls already exists (state=%lu, upgrade=%d, installed=%d); "
          "reconciling in place.",
          params.service_name.c_str(), service_state, params.is_upgrade ? 1 : 0,
          params.is_installed ? 1 : 0);
      hr = RepairExistingDriverService(params.service_name, service_state);
      ExitOnFailure(hr, "Failed to reconcile existing driver service");
    }

    hr = EnsureNetworkProviderRegistration(params.service_name,
                                           params.major_version);
    ExitOnFailure(hr, "Failed to register network provider");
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
  if (FAILED(GetMsiProperty(hInstall, L"CustomActionData", &raw_data))) {
    return WcaFinalize(ERROR_SUCCESS);
  }
  ActionParams params;
  if (!ParseCustomActionData(raw_data, &params)) {
    return WcaFinalize(ERROR_SUCCESS);
  }

  RemoveDriverEventLog(ToLowerAscii(params.service_name));
  RemoveNetworkProviderRegistration(params.service_name);
  if (!IsServiceMarkedForDelete(params.service_name)) {
    HRESULT rb_hr = StopAndDeleteDriverService(params.service_name);
    if (FAILED(rb_hr)) {
      WcaLog(LOGMSG_STANDARD,
             "Rollback StopAndDeleteDriverService returned 0x%08lx "
             "(ignored).",
             rb_hr);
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
      ExitOnFailure(hr, "CustomActionData is missing SERVICENAME");
    }

    RemoveDriverEventLog(ToLowerAscii(params.service_name));
    RemoveNetworkProviderRegistration(params.service_name);

    if (IsServiceMarkedForDelete(params.service_name)) {
      WcaLog(LOGMSG_STANDARD,
             "Service %ls is already marked for deletion; cleaned event log "
             "and network provider without re-deleting the service.",
             params.service_name.c_str());
    } else {
      hr = StopAndDeleteDriverService(params.service_name);
      ExitOnFailure(hr, "Failed to stop and delete driver service");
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
      !IsVersionGreater(package_ver, installed_ver)) {
    WcaLog(LOGMSG_STANDARD,
           "CheckFourthFieldDowngrade: installed version %ls is the same as or "
           "newer than package version %ls; blocking install.",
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
