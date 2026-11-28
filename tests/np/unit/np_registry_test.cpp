// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Dokan Project Contributors

#include "np_test_support.h"

#include <cstring>
#include <string>
#include <vector>

namespace dokan_np_test {
namespace {

constexpr wchar_t kServiceKey[] =
    L"System\\CurrentControlSet\\Services\\dokan" DOKAN_MAJOR_API_VERSION;
constexpr wchar_t kServiceNpKey[] =
    L"System\\CurrentControlSet\\Services\\doka"
    L"n" DOKAN_MAJOR_API_VERSION L"\\NetworkProvider";
constexpr wchar_t kOrderKey[] =
    L"System\\CurrentControlSet\\Control\\NetworkProvider\\Order";
constexpr wchar_t kHwOrderKey[] =
    L"System\\CurrentControlSet\\Control\\NetworkProvider\\HwOrder";

class ScopedHkcuSandbox : public ::testing::Test {
protected:
  void SetUp() override {
    // Build a deterministic unique HKCU subkey without requiring Rpcrt4.
    const DWORD pid = ::GetCurrentProcessId();
    const DWORD tick = ::GetTickCount();
    static DWORD seq = 0;
    ++seq;
    subkey_path_ = L"Software\\DokanNpUnitTest\\run_" + std::to_wstring(pid) +
                   L"_" + std::to_wstring(tick) + L"_" + std::to_wstring(seq);
    ASSERT_EQ(::RegCreateKeyExW(HKEY_CURRENT_USER, subkey_path_.c_str(), 0,
                                nullptr, REG_OPTION_NON_VOLATILE,
                                KEY_ALL_ACCESS, nullptr, &root_, nullptr),
              ERROR_SUCCESS);
  }

  void TearDown() override {
    if (root_ != nullptr) {
      ::RegCloseKey(root_);
      root_ = nullptr;
    }
    if (!subkey_path_.empty()) {
      ::RegDeleteTreeW(HKEY_CURRENT_USER, subkey_path_.c_str());
    }
  }

  void SeedOrderValue(LPCWSTR key_path, DWORD type, const void *data,
                      DWORD bytes) {
    HKEY key = nullptr;
    ASSERT_EQ(::RegCreateKeyExW(root_, key_path, 0, nullptr,
                                REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS,
                                nullptr, &key, nullptr),
              ERROR_SUCCESS);
    ASSERT_EQ(::RegSetValueExW(key, L"ProviderOrder", 0, type,
                               static_cast<const BYTE *>(data), bytes),
              ERROR_SUCCESS);
    ::RegCloseKey(key);
  }

  void SeedOrderString(LPCWSTR key_path, const std::wstring &val,
                       DWORD type = REG_SZ, bool include_nul = true) {
    const DWORD bytes = static_cast<DWORD>(
        (val.size() + (include_nul ? 1u : 0u)) * sizeof(WCHAR));
    SeedOrderValue(key_path, type, val.c_str(), bytes);
  }

  std::pair<DWORD, std::wstring> ReadOrderString(LPCWSTR key_path) {
    HKEY key = nullptr;
    EXPECT_EQ(::RegOpenKeyExW(root_, key_path, 0, KEY_QUERY_VALUE, &key),
              ERROR_SUCCESS);
    DWORD type = 0;
    DWORD bytes = 0;
    EXPECT_EQ(::RegQueryValueExW(key, L"ProviderOrder", nullptr, &type, nullptr,
                                 &bytes),
              ERROR_SUCCESS);
    std::vector<WCHAR> buf(bytes / sizeof(WCHAR) + 2, L'\0');
    EXPECT_EQ(::RegQueryValueExW(key, L"ProviderOrder", nullptr, &type,
                                 reinterpret_cast<BYTE *>(buf.data()), &bytes),
              ERROR_SUCCESS);
    ::RegCloseKey(key);
    return {type, std::wstring(buf.data())};
  }

  HKEY root_ = nullptr;
  std::wstring subkey_path_;
};

TEST(NpRegistryPureTest, ProviderOrderAddTokenCases) {
  struct Case {
    const wchar_t *input;
    const wchar_t *expected; // nullptr means no change needed
  };
  const Case cases[] = {
      {nullptr, L"Dokan3"},
      {L"", L"Dokan3"},
      {L"   ", L"Dokan3"},
      {L"LanmanWorkstation", L"LanmanWorkstation,Dokan3"},
      {L"LanmanWorkstation,", L"LanmanWorkstation,Dokan3"},
      {L"LanmanWorkstation, , ", L"LanmanWorkstation,Dokan3"},
      {L"Dokan3", nullptr},
      {L"dokan3", nullptr},
      {L"LanmanWorkstation,Dokan3,RDPNP", nullptr},
      {L" LanmanWorkstation , dokan3 , RDPNP ", nullptr},
      {L"Dokan2,Dokan30,MyDokan3,Dokan3x",
       L"Dokan2,Dokan30,MyDokan3,Dokan3x,Dokan3"},
  };

  for (const auto &c : cases) {
    LPWSTR out = reinterpret_cast<LPWSTR>(0x1);
    ASSERT_EQ(DokanProviderOrderAdd(c.input, L"Dokan3", &out),
              static_cast<DWORD>(ERROR_SUCCESS));
    if (c.expected == nullptr) {
      EXPECT_EQ(out, nullptr) << "input=" << (c.input ? c.input : L"<null>");
    } else {
      ASSERT_NE(out, nullptr);
      EXPECT_STREQ(out, c.expected);
    }
    DokanProviderOrderFree(out);
  }
  DokanProviderOrderFree(nullptr);
}

TEST(NpRegistryPureTest, ProviderOrderAddBeforeAndValidation) {
  struct Case {
    const wchar_t *input;
    const wchar_t *expected; // nullptr means no change needed
  };
  const Case cases[] = {
      {nullptr, L"Dokan3"},
      {L"LanmanWorkstation,RDPNP", L"LanmanWorkstation,RDPNP,Dokan3"},
      {L"Dokan2", L"Dokan3,Dokan2"},
      {L"Dokan2,RDPNP", L"Dokan3,Dokan2,RDPNP"},
      {L"LanmanWorkstation,Dokan2,RDPNP",
       L"LanmanWorkstation,Dokan3,Dokan2,RDPNP"},
      {L"LanmanWorkstation, dokan2 ,RDPNP",
       L"LanmanWorkstation,Dokan3, dokan2 ,RDPNP"},
      {L"LanmanWorkstation,Dokan20,RDPNP",
       L"LanmanWorkstation,Dokan20,RDPNP,Dokan3"},
      {L"Dokan2,Dokan3", nullptr},
      {L"Dokan3,Dokan2", nullptr},
  };

  for (const auto &c : cases) {
    LPWSTR out = reinterpret_cast<LPWSTR>(0x1);
    ASSERT_EQ(DokanProviderOrderAddBefore(c.input, L"Dokan3", L"Dokan2", &out),
              static_cast<DWORD>(ERROR_SUCCESS));
    if (c.expected == nullptr) {
      EXPECT_EQ(out, nullptr) << "input=" << (c.input ? c.input : L"<null>");
    } else {
      ASSERT_NE(out, nullptr);
      EXPECT_STREQ(out, c.expected);
    }
    DokanProviderOrderFree(out);
  }

  // Invalid parameters.
  LPWSTR out = nullptr;
  EXPECT_EQ(DokanProviderOrderAdd(L"RDPNP", L"Dokan3", nullptr),
            Dw(ERROR_INVALID_PARAMETER));
  EXPECT_EQ(DokanProviderOrderRemove(L"RDPNP", L"Dokan3", nullptr),
            Dw(ERROR_INVALID_PARAMETER));
  for (const wchar_t *bad : {L"", L"Dokan 3", L"Dokan,3", L"Dokan\t3"}) {
    EXPECT_EQ(DokanProviderOrderAdd(L"RDPNP", bad, &out),
              Dw(ERROR_INVALID_PARAMETER));
    EXPECT_EQ(DokanProviderOrderAddBefore(L"RDPNP", L"Dokan3", bad, &out),
              Dw(ERROR_INVALID_PARAMETER));
    EXPECT_EQ(DokanProviderOrderRemove(L"RDPNP", bad, &out),
              Dw(ERROR_INVALID_PARAMETER));
  }
  EXPECT_EQ(DokanProviderOrderAdd(L"RDPNP", nullptr, &out),
            Dw(ERROR_INVALID_PARAMETER));
  EXPECT_EQ(DokanProviderOrderRemove(L"RDPNP", nullptr, &out),
            Dw(ERROR_INVALID_PARAMETER));
  EXPECT_EQ(DokanNetworkProviderInstallAt(nullptr), Dw(ERROR_INVALID_HANDLE));
  EXPECT_EQ(DokanNetworkProviderUninstallAt(nullptr), Dw(ERROR_INVALID_HANDLE));
}

TEST(NpRegistryPureTest, ProviderOrderRemoveTokenCases) {
  struct Case {
    const wchar_t *input;
    const wchar_t *expected; // nullptr means no change needed
  };
  const Case cases[] = {
      {nullptr, nullptr},
      {L"", nullptr},
      {L"LanmanWorkstation,RDPNP", nullptr},
      {L"Dokan2,Dokan30,Dokan3x", nullptr},
      {L"Dokan3", L""},
      {L"dokan3", L""},
      {L"Dokan3,LanmanWorkstation,RDPNP", L"LanmanWorkstation,RDPNP"},
      {L"LanmanWorkstation,Dokan3,RDPNP", L"LanmanWorkstation,RDPNP"},
      {L"LanmanWorkstation,RDPNP,Dokan3", L"LanmanWorkstation,RDPNP"},
      {L" Dokan3 , LanmanWorkstation , dokan3 , Dokan30 , RDPNP ",
       L"LanmanWorkstation,Dokan30,RDPNP"},
  };

  for (const auto &c : cases) {
    LPWSTR out = reinterpret_cast<LPWSTR>(0x1);
    ASSERT_EQ(DokanProviderOrderRemove(c.input, L"Dokan3", &out),
              static_cast<DWORD>(ERROR_SUCCESS));
    if (c.expected == nullptr) {
      EXPECT_EQ(out, nullptr) << "input=" << (c.input ? c.input : L"<null>");
    } else {
      ASSERT_NE(out, nullptr);
      EXPECT_STREQ(out, c.expected);
    }
    DokanProviderOrderFree(out);
  }
}

TEST_F(ScopedHkcuSandbox,
       InstallUninstallIdempotentAndPreservesTypesAndForeignTokens) {
  SeedOrderString(kOrderKey, L"LanmanWorkstation,Dokan2,RDPNP,Dokan30,",
                  REG_EXPAND_SZ);
  SeedOrderString(kHwOrderKey, L"RDPNP,LanmanWorkstation", REG_SZ);

  ASSERT_EQ(DokanNetworkProviderInstallAt(root_),
            static_cast<DWORD>(ERROR_SUCCESS));

  // Verify NetworkProvider key values.
  HKEY np_key = nullptr;
  ASSERT_EQ(::RegOpenKeyExW(root_, kServiceNpKey, 0, KEY_QUERY_VALUE, &np_key),
            ERROR_SUCCESS);
  DWORD cls = 0;
  DWORD cls_sz = sizeof(cls);
  DWORD cls_type = 0;
  ASSERT_EQ(::RegQueryValueExW(np_key, L"Class", nullptr, &cls_type,
                               reinterpret_cast<BYTE *>(&cls), &cls_sz),
            ERROR_SUCCESS);
  EXPECT_EQ(cls_type, static_cast<DWORD>(REG_DWORD));
  EXPECT_EQ(cls, static_cast<DWORD>(WN_NETWORK_CLASS));

  DWORD path_type = 0;
  WCHAR path_buf[256]{};
  DWORD path_sz = sizeof(path_buf);
  ASSERT_EQ(::RegQueryValueExW(np_key, L"ProviderPath", nullptr, &path_type,
                               reinterpret_cast<BYTE *>(path_buf), &path_sz),
            ERROR_SUCCESS);
  EXPECT_EQ(path_type, static_cast<DWORD>(REG_EXPAND_SZ));
  EXPECT_STREQ(path_buf, L"%SystemRoot%\\System32\\dokannp3.dll");

  DWORD dev_type = 0;
  WCHAR dev_buf[256]{};
  DWORD dev_sz = sizeof(dev_buf);
  ASSERT_EQ(::RegQueryValueExW(np_key, L"DeviceName", nullptr, &dev_type,
                               reinterpret_cast<BYTE *>(dev_buf), &dev_sz),
            ERROR_SUCCESS);
  EXPECT_EQ(dev_type, static_cast<DWORD>(REG_SZ));
  EXPECT_STREQ(dev_buf, L"\\Device\\DokanRedirector3");

  DWORD name_type = 0;
  WCHAR name_buf[256]{};
  DWORD name_sz = sizeof(name_buf);
  ASSERT_EQ(::RegQueryValueExW(np_key, L"Name", nullptr, &name_type,
                               reinterpret_cast<BYTE *>(name_buf), &name_sz),
            ERROR_SUCCESS);
  EXPECT_EQ(name_type, static_cast<DWORD>(REG_SZ));
  EXPECT_STREQ(name_buf, DOKAN_NP_NAME);
  ::RegCloseKey(np_key);

  // Dokan3 is placed before Dokan2 so legacy Dokan 2.x cannot hijack Dokan 3
  // UNC queries when both are installed side by side.
  auto [order_type, order_val] = ReadOrderString(kOrderKey);
  EXPECT_EQ(order_type, static_cast<DWORD>(REG_EXPAND_SZ));
  EXPECT_EQ(order_val, L"LanmanWorkstation,Dokan3,Dokan2,RDPNP,Dokan30,");

  auto [hw_type, hw_val] = ReadOrderString(kHwOrderKey);
  EXPECT_EQ(hw_type, static_cast<DWORD>(REG_SZ));
  EXPECT_EQ(hw_val, L"RDPNP,LanmanWorkstation,Dokan3");

  // Second install is idempotent.
  ASSERT_EQ(DokanNetworkProviderInstallAt(root_),
            static_cast<DWORD>(ERROR_SUCCESS));
  EXPECT_EQ(ReadOrderString(kOrderKey).second,
            L"LanmanWorkstation,Dokan3,Dokan2,RDPNP,Dokan30,");

  // Uninstall removes Dokan3 while preserving foreign tokens & REG_EXPAND_SZ.
  ASSERT_EQ(DokanNetworkProviderUninstallAt(root_),
            static_cast<DWORD>(ERROR_SUCCESS));
  auto [after_type, after_val] = ReadOrderString(kOrderKey);
  EXPECT_EQ(after_type, static_cast<DWORD>(REG_EXPAND_SZ));
  EXPECT_EQ(after_val, L"LanmanWorkstation,Dokan2,RDPNP,Dokan30");
  EXPECT_EQ(ReadOrderString(kHwOrderKey).second, L"RDPNP,LanmanWorkstation");

  HKEY missing_np = nullptr;
  EXPECT_EQ(
      ::RegOpenKeyExW(root_, kServiceNpKey, 0, KEY_QUERY_VALUE, &missing_np),
      ERROR_FILE_NOT_FOUND);

  // Uninstall again when service key is completely deleted succeeds.
  ::RegDeleteTreeW(root_, kServiceKey);
  EXPECT_EQ(DokanNetworkProviderUninstallAt(root_),
            static_cast<DWORD>(ERROR_SUCCESS));
}

TEST_F(ScopedHkcuSandbox, HandlesUnterminatedRegSzCorruptOrderAndMissingKey) {
  // Missing primary Order key fails Install without creating NetworkProvider.
  EXPECT_EQ(DokanNetworkProviderInstallAt(root_), Dw(ERROR_FILE_NOT_FOUND));
  HKEY missing_np = nullptr;
  EXPECT_EQ(
      ::RegOpenKeyExW(root_, kServiceNpKey, 0, KEY_QUERY_VALUE, &missing_np),
      ERROR_FILE_NOT_FOUND);

  // Missing HwOrder is fine; unterminated REG_SZ in Order is safe.
  SeedOrderString(kOrderKey, L"LanmanWorkstation", REG_SZ,
                  /*include_nul=*/false);
  ASSERT_EQ(DokanNetworkProviderInstallAt(root_),
            static_cast<DWORD>(ERROR_SUCCESS));
  EXPECT_EQ(ReadOrderString(kOrderKey).second, L"LanmanWorkstation,Dokan3");

  // Odd-byte REG_SZ rejected on Install with ERROR_INVALID_DATA; Uninstall
  // leaves the foreign value untouched and succeeds while deleting our key.
  const uint8_t odd_bytes[3] = {'A', 0, 'B'};
  SeedOrderValue(kOrderKey, REG_SZ, odd_bytes, sizeof(odd_bytes));
  EXPECT_EQ(DokanNetworkProviderInstallAt(root_), Dw(ERROR_INVALID_DATA));
  EXPECT_EQ(DokanNetworkProviderUninstallAt(root_), Dw(ERROR_SUCCESS));
  EXPECT_EQ(
      ::RegOpenKeyExW(root_, kServiceNpKey, 0, KEY_QUERY_VALUE, &missing_np),
      ERROR_FILE_NOT_FOUND);

  // Non-string REG_DWORD rejected on Install with ERROR_INVALID_DATATYPE and
  // leaves NetworkProvider absent; Uninstall leaves the foreign REG_DWORD
  // untouched and succeeds so MSI uninstall cannot become trapped.
  const DWORD bad_val = 42;
  SeedOrderValue(kOrderKey, REG_DWORD, &bad_val, sizeof(bad_val));
  EXPECT_EQ(DokanNetworkProviderInstallAt(root_), Dw(ERROR_INVALID_DATATYPE));
  EXPECT_EQ(
      ::RegOpenKeyExW(root_, kServiceNpKey, 0, KEY_QUERY_VALUE, &missing_np),
      ERROR_FILE_NOT_FOUND);
  EXPECT_EQ(DokanNetworkProviderUninstallAt(root_), Dw(ERROR_SUCCESS));
  HKEY check_key = nullptr;
  ASSERT_EQ(::RegOpenKeyExW(root_, kOrderKey, 0, KEY_QUERY_VALUE, &check_key),
            ERROR_SUCCESS);
  DWORD check_type = 0;
  DWORD check_val = 0;
  DWORD check_sz = sizeof(check_val);
  ASSERT_EQ(::RegQueryValueExW(check_key, L"ProviderOrder", nullptr,
                               &check_type,
                               reinterpret_cast<BYTE *>(&check_val), &check_sz),
            ERROR_SUCCESS);
  ::RegCloseKey(check_key);
  EXPECT_EQ(check_type, static_cast<DWORD>(REG_DWORD));
  EXPECT_EQ(check_val, bad_val);
}

TEST_F(ScopedHkcuSandbox, OptionalHwOrderNeverBlocksInstallOrUninstall) {
  // Existing Order key without ProviderOrder value -> treated as empty list.
  HKEY empty_order = nullptr;
  ASSERT_EQ(::RegCreateKeyExW(root_, kOrderKey, 0, nullptr,
                              REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, nullptr,
                              &empty_order, nullptr),
            ERROR_SUCCESS);
  ::RegCloseKey(empty_order);

  // Existing HwOrder key WITHOUT ProviderOrder value must NOT get a brand-new
  // ProviderOrder value created by Install.
  HKEY empty_hw = nullptr;
  ASSERT_EQ(::RegCreateKeyExW(root_, kHwOrderKey, 0, nullptr,
                              REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, nullptr,
                              &empty_hw, nullptr),
            ERROR_SUCCESS);
  ::RegCloseKey(empty_hw);

  ASSERT_EQ(DokanNetworkProviderInstallAt(root_), Dw(ERROR_SUCCESS));
  EXPECT_EQ(ReadOrderString(kOrderKey).second, L"Dokan3");
  HKEY hw_check = nullptr;
  ASSERT_EQ(::RegOpenKeyExW(root_, kHwOrderKey, 0, KEY_QUERY_VALUE, &hw_check),
            ERROR_SUCCESS);
  EXPECT_EQ(::RegQueryValueExW(hw_check, L"ProviderOrder", nullptr, nullptr,
                               nullptr, nullptr),
            ERROR_FILE_NOT_FOUND);
  ::RegCloseKey(hw_check);

  // Corrupt HwOrder (REG_DWORD) must NOT fail either Install or Uninstall,
  // while primary Order and NetworkProvider are cleanly installed/removed.
  const DWORD bad_val = 7;
  SeedOrderValue(kHwOrderKey, REG_DWORD, &bad_val, sizeof(bad_val));
  EXPECT_EQ(DokanNetworkProviderInstallAt(root_), Dw(ERROR_SUCCESS));
  EXPECT_EQ(DokanNetworkProviderUninstallAt(root_), Dw(ERROR_SUCCESS));
  EXPECT_EQ(ReadOrderString(kOrderKey).second, L"");
  HKEY missing_np = nullptr;
  EXPECT_EQ(
      ::RegOpenKeyExW(root_, kServiceNpKey, 0, KEY_QUERY_VALUE, &missing_np),
      ERROR_FILE_NOT_FOUND);
}

} // namespace
} // namespace dokan_np_test
