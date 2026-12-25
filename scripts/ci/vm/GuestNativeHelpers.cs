// Native Win32/NT helpers loaded in-process by scripts/ci/vm/run_guest_tests.ps1
// via Add-Type -Path. Kept in C# 5 syntax for Windows PowerShell 5.1 compatibility.
//
// TokenPrivileges must execute inside the PowerShell process so child test processes
// inherit the trimmed token; CrashTrigger implements the optional -SimulateBugCheck
// crash-capture self-test; KernelModules snapshots loaded kernel driver bases for
// triaging bugchecks that fail to produce a memory dump.

using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Globalization;
using System.IO;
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

public sealed class PrivilegeRestoreException : InvalidOperationException {
    public PrivilegeRestoreException(string message, Exception innerException)
        : base(message, innerException) {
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

    [DllImport("advapi32.dll", EntryPoint = "AdjustTokenPrivileges", SetLastError = true)]
    static extern bool AdjustTokenPrivilegesWithPrevious(
        IntPtr token, bool disableAll, IntPtr newState, int bufferLength,
        IntPtr previous, out int returnLength);

    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool LookupPrivilegeNameW(
        string system, ref long luid, StringBuilder name, ref int length);

    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool LookupPrivilegeValueW(
        string system, string name, out long luid);

    // Temporarily enables privilegeName on the current process token while running
    // action, keeping the token handle and previous-state buffer open so
    // restoration needs no lookup, reopen, or allocation. If enabling fails (for
    // example, the privilege is absent), action still runs so the caller can
    // report the underlying result. Throws PrivilegeRestoreException if a
    // privilege enabled here cannot be restored.
    internal static T RunWithPrivilege<T>(string privilegeName, Func<T> action) {
        long luid;
        if (!LookupPrivilegeValueW(null, privilegeName, out luid)) {
            return action();
        }
        IntPtr token;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, out token)) {
            return action();
        }
        IntPtr state = IntPtr.Zero;
        IntPtr previous = IntPtr.Zero;
        bool needRestore = false;
        try {
            state = Marshal.AllocHGlobal(16);
            previous = Marshal.AllocHGlobal(16);
            Marshal.WriteInt32(state, 1);
            Marshal.WriteInt64(IntPtr.Add(state, 4), luid);
            Marshal.WriteInt32(IntPtr.Add(state, 12), (int)SE_PRIVILEGE_ENABLED);
            Marshal.WriteInt32(previous, 0);
            Marshal.WriteInt64(IntPtr.Add(previous, 4), 0);
            Marshal.WriteInt32(IntPtr.Add(previous, 12), 0);

            int returnLength;
            if (AdjustTokenPrivilegesWithPrevious(token, false, state, 16, previous, out returnLength) &&
                Marshal.GetLastWin32Error() == 0) {
                // AdjustTokenPrivileges writes only privileges whose state changed.
                int prevCount = Marshal.ReadInt32(previous);
                if (prevCount > 0) {
                    uint prevAttr = (uint)Marshal.ReadInt32(IntPtr.Add(previous, 12));
                    needRestore = (prevAttr & SE_PRIVILEGE_ENABLED) == 0;
                }
            }
            return action();
        } finally {
            bool restoreFailed = false;
            int restoreErr = 0;
            if (needRestore) {
                bool restored = AdjustTokenPrivileges(token, false, previous, 0, IntPtr.Zero, IntPtr.Zero);
                restoreErr = Marshal.GetLastWin32Error();
                restoreFailed = !restored || restoreErr != 0;
            }
            if (previous != IntPtr.Zero) {
                Marshal.FreeHGlobal(previous);
            }
            if (state != IntPtr.Zero) {
                Marshal.FreeHGlobal(state);
            }
            CloseHandle(token);
            if (restoreFailed) {
                throw new PrivilegeRestoreException(
                    string.Format(
                        CultureInfo.InvariantCulture,
                        "Failed to restore {0} on the process token (Win32 error {1}).",
                        privilegeName,
                        restoreErr),
                    new Win32Exception(restoreErr));
            }
        }
    }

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

public static class KernelModules {
    const int InitialCapacity = 1024;
    const int MaxCapacity = 65536;
    const ushort DosSignature = 0x5A4D;
    const uint PeSignature = 0x00004550;
    const ushort Pe32Magic = 0x010B;
    const ushort Pe32PlusMagic = 0x020B;
    const int PeOptionalHeaderOffset = 24;
    const int PeSizeOfImageOffset = 56;
    const int MinOptionalHeaderSize = PeSizeOfImageOffset + 4;

    struct ModuleEntry {
        public ulong BaseAddress;
        public string Line;
    }

    [DllImport("psapi.dll", SetLastError = true)]
    static extern bool EnumDeviceDrivers([Out] IntPtr[] imageBases, uint cb, out uint cbNeeded);

    [DllImport("psapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern uint GetDeviceDriverBaseNameW(IntPtr imageBase, StringBuilder baseName, uint size);

    [DllImport("psapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern uint GetDeviceDriverFileNameW(IntPtr imageBase, StringBuilder fileName, uint size);

    // Returns loaded kernel modules sorted by ascending base address as
    // "<base> <size> <timestamp> <name> <path>". Size and timestamp are "-"
    // when the on-disk PE header cannot be read (for example, dump_* aliases).
    public static string[] GetLoadedModules() {
        // Windows 11 24H2 and Server 2025 require SeDebugPrivilege to obtain
        // kernel driver base addresses; restore it before returning.
        return TokenPrivileges.RunWithPrivilege<string[]>("SeDebugPrivilege", GetLoadedModulesCore);
    }

    static string[] GetLoadedModulesCore() {
        int count;
        IntPtr[] bases = EnumerateDriverBases(out count);
        var entries = new List<ModuleEntry>(count);
        var nameBuf = new StringBuilder(260);
        var pathBuf = new StringBuilder(1024);
        int zeroCount = 0;
        for (int i = 0; i < count; i++) {
            IntPtr basePtr = bases[i];
            if (basePtr == IntPtr.Zero) {
                zeroCount++;
                continue;
            }
            entries.Add(BuildEntry(basePtr, nameBuf, pathBuf));
        }
        if (count > 0 && entries.Count == 0 && zeroCount > 0) {
            throw new InvalidOperationException(
                string.Format(
                    CultureInfo.InvariantCulture,
                    "EnumDeviceDrivers returned only NULL base addresses ({0} entries); SeDebugPrivilege may be unavailable.",
                    zeroCount));
        }
        entries.Sort(CompareEntries);
        var lines = new string[entries.Count];
        for (int i = 0; i < entries.Count; i++) {
            lines[i] = entries[i].Line;
        }
        return lines;
    }

    static int CompareEntries(ModuleEntry a, ModuleEntry b) {
        return a.BaseAddress.CompareTo(b.BaseAddress);
    }

    static IntPtr[] EnumerateDriverBases(out int count) {
        int capacity = InitialCapacity;
        while (true) {
            var bases = new IntPtr[capacity];
            uint cb = (uint)(capacity * IntPtr.Size);
            uint needed;
            if (!EnumDeviceDrivers(bases, cb, out needed)) {
                throw new Win32Exception();
            }
            if (needed < cb || capacity >= MaxCapacity) {
                count = (int)Math.Min((uint)bases.Length, needed / (uint)IntPtr.Size);
                return bases;
            }
            long next = Math.Max((long)capacity * 2, (long)(needed / (uint)IntPtr.Size) + 64);
            capacity = (int)Math.Min(next, MaxCapacity);
        }
    }

    static ModuleEntry BuildEntry(IntPtr basePtr, StringBuilder nameBuf, StringBuilder pathBuf) {
        ulong addr = IntPtr.Size == 8
            ? unchecked((ulong)basePtr.ToInt64())
            : unchecked((uint)basePtr.ToInt32());
        nameBuf.Length = 0;
        uint nameLen = GetDeviceDriverBaseNameW(basePtr, nameBuf, (uint)nameBuf.Capacity);
        string baseName = nameLen > 0 ? nameBuf.ToString() : "<unknown>";

        pathBuf.Length = 0;
        uint pathLen = GetDeviceDriverFileNameW(basePtr, pathBuf, (uint)pathBuf.Capacity);
        string ntPath = pathLen > 0 ? pathBuf.ToString() : string.Empty;

        uint sizeOfImage;
        uint timeDateStamp;
        string sizeStr = "-";
        string tsStr = "-";
        if (TryReadPeIdentity(ntPath, out sizeOfImage, out timeDateStamp)) {
            sizeStr = string.Format(CultureInfo.InvariantCulture, "0x{0:x8}", sizeOfImage);
            tsStr = string.Format(CultureInfo.InvariantCulture, "0x{0:x8}", timeDateStamp);
        }

        string addrFmt = IntPtr.Size == 8 ? "0x{0:x16}" : "0x{0:x8}";
        string addrStr = string.Format(CultureInfo.InvariantCulture, addrFmt, addr);
        string pathStr = ntPath.Length > 0 ? ntPath : "-";
        return new ModuleEntry {
            BaseAddress = addr,
            Line = string.Format(
                CultureInfo.InvariantCulture,
                "{0} {1} {2} {3} {4}",
                addrStr, sizeStr, tsStr, baseName, pathStr)
        };
    }

    static bool IsDrivePath(string path) {
        if (path.Length < 3 || path[1] != ':' || path[2] != '\\') {
            return false;
        }
        char drive = path[0];
        return (drive >= 'A' && drive <= 'Z') || (drive >= 'a' && drive <= 'z');
    }

    static string ResolveDriverPath(string ntPath) {
        if (string.IsNullOrEmpty(ntPath)) {
            return null;
        }
        const string sysRootPrefix = @"\SystemRoot\";
        if (ntPath.StartsWith(sysRootPrefix, StringComparison.OrdinalIgnoreCase)) {
            string winDir = Environment.GetFolderPath(Environment.SpecialFolder.Windows);
            if (string.IsNullOrEmpty(winDir)) {
                return null;
            }
            return Path.Combine(winDir, ntPath.Substring(sysRootPrefix.Length));
        }
        const string dosPrefix = @"\??\";
        if (ntPath.StartsWith(dosPrefix, StringComparison.Ordinal)) {
            string rest = ntPath.Substring(dosPrefix.Length);
            return IsDrivePath(rest) ? rest : null;
        }
        return IsDrivePath(ntPath) ? ntPath : null;
    }

    static bool TryReadPeIdentity(string ntPath, out uint sizeOfImage, out uint timeDateStamp) {
        sizeOfImage = 0;
        timeDateStamp = 0;
        try {
            // Keep ResolveDriverPath inside try because Path.Combine throws
            // ArgumentException on invalid path characters in .NET Framework 4.x.
            string winPath = ResolveDriverPath(ntPath);
            if (winPath == null || !File.Exists(winPath)) {
                return false;
            }
            using (var fs = new FileStream(
                winPath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            using (var br = new BinaryReader(fs)) {
                if (fs.Length < 64 || br.ReadUInt16() != DosSignature) {
                    return false;
                }
                fs.Position = 0x3C;
                long peOffset = br.ReadInt32();
                if (peOffset < 64 || peOffset + PeOptionalHeaderOffset + MinOptionalHeaderSize > fs.Length) {
                    return false;
                }
                fs.Position = peOffset;
                if (br.ReadUInt32() != PeSignature) {
                    return false;
                }
                fs.Position = peOffset + 8;
                uint ts = br.ReadUInt32();
                fs.Position = peOffset + 20;
                ushort optSize = br.ReadUInt16();
                if (optSize < MinOptionalHeaderSize) {
                    return false;
                }
                fs.Position = peOffset + PeOptionalHeaderOffset;
                ushort magic = br.ReadUInt16();
                if (magic != Pe32Magic && magic != Pe32PlusMagic) {
                    return false;
                }
                // SizeOfImage sits at optional-header offset 56 in both PE32 and PE32+.
                fs.Position = peOffset + PeOptionalHeaderOffset + PeSizeOfImageOffset;
                sizeOfImage = br.ReadUInt32();
                timeDateStamp = ts;
                return true;
            }
        } catch (IOException) {
            return false;
        } catch (UnauthorizedAccessException) {
            return false;
        } catch (ArgumentException) {
            return false;
        } catch (NotSupportedException) {
            return false;
        }
    }
}
