// Native Win32/NT helpers loaded in-process by scripts/ci/vm/run_guest_tests.ps1
// via Add-Type -Path. Kept in C# 5 syntax for Windows PowerShell 5.1 compatibility.
//
// TokenPrivileges must execute inside the PowerShell process so child test processes
// inherit the trimmed token; CrashTrigger implements the optional -SimulateBugCheck
// crash-capture self-test.

using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;

public static class CrashTrigger {
    [DllImport("ntdll.dll")]
    static extern uint RtlAdjustPrivilege(
        int privilege, bool enable, bool currentThread, out bool enabled);

    [DllImport("ntdll.dll")]
    static extern uint NtRaiseHardError(
        uint status, uint parameterCount, uint stringMask, IntPtr parameters,
        uint responseOption, out uint response);

    public static void BugCheck() {
        bool enabled;
        uint response;
        RtlAdjustPrivilege(19 /* SeShutdownPrivilege */, true, false, out enabled);
        NtRaiseHardError(
            0xDEADDEAD, 0, 0, IntPtr.Zero, 6 /* OptionShutdownSystem */, out response);
    }
}

public static class TokenPrivileges {
    const uint SE_PRIVILEGE_ENABLED = 0x2;
    const uint TOKEN_ADJUST_PRIVILEGES = 0x20;
    const uint TOKEN_QUERY = 0x8;
    const int TokenPrivilegesClass = 3;
    const int ERROR_INSUFFICIENT_BUFFER = 122;

    [DllImport("kernel32.dll")]
    static extern IntPtr GetCurrentProcess();

    [DllImport("kernel32.dll")]
    static extern bool CloseHandle(IntPtr handle);

    [DllImport("advapi32.dll", SetLastError = true)]
    static extern bool OpenProcessToken(IntPtr process, uint access, out IntPtr token);

    [DllImport("advapi32.dll", SetLastError = true)]
    static extern bool GetTokenInformation(
        IntPtr token, int infoClass, IntPtr info, int length, out int returnLength);

    [DllImport("advapi32.dll", SetLastError = true)]
    static extern bool AdjustTokenPrivileges(
        IntPtr token, bool disableAll, IntPtr newState, int length,
        IntPtr previous, IntPtr returnLength);

    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool LookupPrivilegeNameW(
        string system, ref long luid, StringBuilder name, ref int length);

    // Disables every enabled privilege whose name is not in 'keep'; returns the names it disabled.
    public static string[] DisableAllExcept(string[] keep) {
        IntPtr token;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, out token)) {
            throw new Win32Exception();
        }
        var disabled = new List<string>();
        IntPtr info = IntPtr.Zero;
        try {
            int length;
            if (!GetTokenInformation(token, TokenPrivilegesClass, IntPtr.Zero, 0, out length)) {
                int err = Marshal.GetLastWin32Error();
                if (err != ERROR_INSUFFICIENT_BUFFER || length <= 0) {
                    throw new Win32Exception(err);
                }
            }
            info = Marshal.AllocHGlobal(length);
            if (!GetTokenInformation(token, TokenPrivilegesClass, info, length, out length)) {
                throw new Win32Exception();
            }
            int count = Marshal.ReadInt32(info);
            for (int i = 0; i < count; i++) {
                // TOKEN_PRIVILEGES: DWORD PrivilegeCount, followed by LUID_AND_ATTRIBUTES[] (12 bytes each).
                IntPtr entry = IntPtr.Add(info, 4 + i * 12);
                long luid = Marshal.ReadInt64(entry);
                uint attributes = (uint)Marshal.ReadInt32(IntPtr.Add(entry, 8));
                if ((attributes & SE_PRIVILEGE_ENABLED) == 0) {
                    continue;
                }
                var name = new StringBuilder(64);
                int nameLength = name.Capacity;
                string privilege = LookupPrivilegeNameW(null, ref luid, name, ref nameLength)
                    ? name.ToString()
                    : luid.ToString();
                if (Array.IndexOf(keep, privilege) >= 0) {
                    continue;
                }
                IntPtr state = Marshal.AllocHGlobal(16);
                try {
                    Marshal.WriteInt32(state, 1);
                    Marshal.WriteInt64(IntPtr.Add(state, 4), luid);
                    Marshal.WriteInt32(IntPtr.Add(state, 12), 0);
                    if (!AdjustTokenPrivileges(token, false, state, 0, IntPtr.Zero, IntPtr.Zero)) {
                        throw new Win32Exception();
                    }
                    int adjustErr = Marshal.GetLastWin32Error();
                    if (adjustErr != 0) {
                        throw new Win32Exception(adjustErr);
                    }
                } finally {
                    Marshal.FreeHGlobal(state);
                }
                disabled.Add(privilege);
            }
        } finally {
            if (info != IntPtr.Zero) {
                Marshal.FreeHGlobal(info);
            }
            CloseHandle(token);
        }
        return disabled.ToArray();
    }
}
