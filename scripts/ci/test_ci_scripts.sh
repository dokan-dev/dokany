#!/usr/bin/env bash
# Behavioral unit tests for CI failure/post-merge paths that green CI runs never
# exercise directly:
#   1. scripts/ci/test_cleanup_pr_caches.py (cleanup-pr-caches.yml jq & PR-state guard)
#   2. scripts/ci/test_ifstest_baseline.ps1 (HLK IFSTest parser, baseline
#      resolver, evaluator, expected_groups, fstest_common.ps1 helpers, AST
#      -t/-g/$Configs cross-check, & live scorecard emission; StrictMode v2)
#   3. scripts/ci/test_ci_powershell.ps1 (install_cygwin, Verifier, run_guest_tests
#      trampoline/unload gate/GuestNativeHelpers.cs C# 5 compile, collect_guest_diagnostics,
#      run_bench, set_assembly_version, & local-release contracts)
#   4. scripts/ci/test_vm_helpers.py (vm/run_with_watchdog.py & vm/write_bench_config.py)
#      plus mock-QEMU tests for vm/run_vm_tests.sh, vm/image_cache_key.sh, and vm/bake_image.sh
#   5. scripts/ci/test_classify_changes.py (classify_changes.py path modes & git diff)
#   6. scripts/ci/test_codeql_sarif.py (codeql-driver.yml SARIF normalizer & filter_codeql_sarif.py)
#   7. scripts/ci/lint_ifstest_baselines.py (strict RFC 8259 formatting lints)
#   8. scripts/ci/test_summarize_vm_results.py (Markdown summary & PS/C++ contract tests)
#   9. tests/driver_test/scripts/check_known_issues.py (baseline/KNOWN_ISSUES.md sync)
#  10. sys/tools/ci_hygiene_check.py (Layer 1 & manifest hygiene self-tests)
#  11. tests/bench/scripts/test_compare_bench.py, scripts/ci/test_bench_baseline.py, & vm/run_vm_bench.sh
# Uses only tools preinstalled on ubuntu-latest (jq, pwsh, python3 stdlib).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
cd "$REPO_ROOT"

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

echo "=== 1. cleanup-pr-caches.yml jq filters & cleanup PR-state guard ==="
python3 -B scripts/ci/test_cleanup_pr_caches.py

echo "=== 2a. HLK IFSTest baseline module, harness helpers & AST contract tests ==="
pwsh -NoProfile -File scripts/ci/test_ifstest_baseline.ps1 -EmitScorecardDir "$WORK_DIR/ps_scorecards"

echo "=== 2b. PowerShell unit tests (install_cygwin, Verifier, release/build_helper, sign.ps1, dokan.ddf, shards, version stamper, trampoline) ==="
pwsh -NoProfile -File scripts/ci/test_ci_powershell.ps1

echo "=== 3. VM helper scripts, boot retries & QEMU monitor stall diagnostics ==="
python3 -B scripts/ci/test_vm_helpers.py
VM_TEST_DIR="$WORK_DIR/vm-boot-test"
MOCK_BIN="$VM_TEST_DIR/bin"
MOCK_IMG="$VM_TEST_DIR/image"
MOCK_PAY="$VM_TEST_DIR/payload"
mkdir -p "$MOCK_BIN" "$MOCK_IMG" "$MOCK_PAY/fstest" "$MOCK_PAY/driver_test"
: > "$MOCK_IMG/base.qcow2"
: > "$MOCK_IMG/id_ed25519"
: > "$MOCK_PAY/DokanSetup.exe"
: > "$MOCK_PAY/fsx.exe"
: > "$MOCK_PAY/fstest/dokan_fstest.exe"
: > "$MOCK_PAY/driver_test/dokan_driver_test.exe"

cat <<'STUB' > "$MOCK_BIN/lscpu"
#!/usr/bin/env bash
echo "Model name:             AMD EPYC 7763 64-Core Processor"
STUB

cat <<'STUB' > "$MOCK_BIN/qemu-img"
#!/usr/bin/env bash
: > "${@: -1}"
STUB

cat <<'STUB' > "$MOCK_BIN/qemu-system-x86_64"
#!/usr/bin/env bash
if [[ "${1:-}" == "--version" ]]; then
  echo "QEMU emulator version 10.2.1 (stub)"
  exit 0
fi
printf '%s\n' "$@" > "$MOCK_STATE/qemu_args"
prev_arg=""
for arg in "$@"; do
  if [[ "$prev_arg" == "-D" && -n "${MOCK_HV_CRASH_LINE:-}" ]]; then
    printf '%s\n' "$MOCK_HV_CRASH_LINE" > "$arg"
  fi
  prev_arg="$arg"
done
count=0
if [[ -f "$MOCK_STATE/qemu_starts" ]]; then
  count="$(cat "$MOCK_STATE/qemu_starts")"
fi
echo $((count + 1)) > "$MOCK_STATE/qemu_starts"
echo "$$" > "$MOCK_STATE/qemu.pid"
exec sleep 60
STUB

cat <<'STUB' > "$MOCK_BIN/socat"
#!/usr/bin/env bash
printf 'QEMU 10.2.1 monitor - type '\''help'\'' for more information\r\n'
while IFS= read -r line; do
  if [[ -n "$line" && -n "${MOCK_STATE:-}" ]]; then
    printf '%s\n' "$line" >> "$MOCK_STATE/monitor_cmds"
  fi
  if [[ "$line" == screendump\ * ]]; then
    out_path="${line#screendump }"
    seq_num=0
    if [[ -n "${MOCK_STATE:-}" && -f "$MOCK_STATE/screen_seq" ]]; then
      seq_num="$(cat "$MOCK_STATE/screen_seq")"
    fi
    seq_num=$((seq_num + 1))
    if [[ -n "${MOCK_STATE:-}" ]]; then
      echo "$seq_num" > "$MOCK_STATE/screen_seq"
    fi
    printf 'P6\n# seq=%d\n1 1\n255\n000' "$seq_num" > "$out_path"
  elif [[ "$line" == "nmi" ]]; then
    if [[ -n "${MOCK_STATE:-}" ]]; then
      : > "$MOCK_STATE/nmi_sent"
    fi
    printf '\x1b[K(qemu) nmi\r\n'
  elif [[ "$line" == "system_reset" ]]; then
    rcount=0
    if [[ -n "${MOCK_STATE:-}" && -f "$MOCK_STATE/reset_count" ]]; then
      rcount="$(cat "$MOCK_STATE/reset_count")"
    fi
    if [[ -n "${MOCK_STATE:-}" ]]; then
      echo $((rcount + 1)) > "$MOCK_STATE/reset_count"
    fi
    printf '\x1b[K(qemu) system_reset\r\n'
  elif [[ "$line" == "info blockstats" ]]; then
    bidx=0
    if [[ -n "${MOCK_STATE:-}" && -f "$MOCK_STATE/blockstats_seq" ]]; then
      bidx="$(cat "$MOCK_STATE/blockstats_seq")"
    fi
    if [[ -n "${MOCK_STATE:-}" ]]; then
      echo $((bidx + 1)) > "$MOCK_STATE/blockstats_seq"
    fi
    wr_bytes=0
    wr_ops=0
    if [[ "${MOCK_BLOCKSTATS_INC:-0}" == "1" ]]; then
      wr_bytes=$(( (bidx + 1) * 512 ))
      wr_ops=$((bidx + 1))
    elif [[ -n "${MOCK_BLOCKSTATS_SEQ:-}" ]]; then
      IFS=',' read -r -a bseq <<< "$MOCK_BLOCKSTATS_SEQ"
      if (( bidx >= ${#bseq[@]} )); then
        entry="${bseq[$((${#bseq[@]} - 1))]}"
      else
        entry="${bseq[$bidx]}"
      fi
      wr_bytes="${entry%%:*}"
      wr_ops="${entry#*:}"
    fi
    printf '\x1b[K(qemu) info blockstats\r\nhd0: rd_bytes=1024 wr_bytes=%s rd_operations=4 wr_operations=%s flush_operations=0\r\n' "$wr_bytes" "$wr_ops"
  else
    printf '\x1b[K(qemu) %s\r\nstub-out: %s\r\n' "$line" "$line"
  fi
done
STUB

cat <<'STUB' > "$MOCK_BIN/ssh"
#!/usr/bin/env bash
boot_num=0
if [[ -f "$MOCK_STATE/qemu_starts" ]]; then
  boot_num="$(cat "$MOCK_STATE/qemu_starts")"
fi
cmd="${@: -1}"
if (( boot_num < MOCK_SUCCEED_ON_BOOT )); then
  echo "ssh: connect to host 127.0.0.1 port 2222: Connection refused" >&2
  exit 255
fi
if [[ -n "${MOCK_SSH_FAIL_UNTIL_RESET:-}" && -f "$MOCK_STATE/test_started" ]]; then
  rcount=0
  if [[ -f "$MOCK_STATE/reset_count" ]]; then
    rcount="$(cat "$MOCK_STATE/reset_count")"
  fi
  if (( rcount < MOCK_SSH_FAIL_UNTIL_RESET )); then
    echo "ssh: connect to host 127.0.0.1 port 2222: Connection timed out" >&2
    exit 255
  fi
fi
case "$cmd" in
  *"Write-Output ready"*)
    echo "ready"
    ;;
  *"LastBootUpTime"*)
    if [[ -f "$MOCK_STATE/reset_count" ]]; then
      echo "2026-11-27T19:1$(cat "$MOCK_STATE/reset_count"):00.0000000Z"
    elif [[ -f "$MOCK_STATE/nmi_sent" ]]; then
      echo "2026-11-27T19:05:00.0000000Z"
    elif [[ -f "$MOCK_STATE/reboot_count" ]]; then
      echo "2026-11-27T19:0$(cat "$MOCK_STATE/reboot_count"):00.0000000Z"
    else
      echo "2026-11-27T19:00:00.0000000Z"
    fi
    ;;
  *"ClearPageFileAtShutdown"*)
    printf '%s\n' "$cmd" >> "$MOCK_STATE/clear_pagefile_cmds"
    ;;
  *"verify_installer_coexistence.ps1"*)
    printf '%s\n' "$cmd" >> "$MOCK_STATE/installer_cmds"
    if [[ "${MOCK_UNEXPECTED_REBOOT:-0}" == "1" && "$cmd" == *"-Phase PreReboot"* ]]; then
      echo "9" > "$MOCK_STATE/reboot_count"
    fi
    ;;
  *"shutdown.exe /r"*)
    printf '%s\n' "$cmd" >> "$MOCK_STATE/installer_cmds"
    rcount=0
    if [[ -f "$MOCK_STATE/reboot_count" ]]; then
      rcount="$(cat "$MOCK_STATE/reboot_count")"
    fi
    echo $((rcount + 1)) > "$MOCK_STATE/reboot_count"
    ;;
  *"run_guest_tests.ps1"*)
    if [[ -n "${MOCK_STATE:-}" ]]; then
      : > "$MOCK_STATE/test_started"
      printf '%s\n' "$cmd" >> "$MOCK_STATE/guest_test_cmds"
    fi
    if [[ "${MOCK_HANG_GUEST:-0}" == "1" ]]; then
      echo "starting guest tests..."
      sleep 30
    fi
    exit "${MOCK_GUEST_EXIT_CODE:-0}"
    ;;
  *'C:\Windows\MEMORY.DMP'*)
    if [[ -n "${MOCK_BUGCHECK_EVENT:-}" ]]; then
      printf '%s\n' "$MOCK_BUGCHECK_EVENT"
    fi
    if [[ "${MOCK_HAS_DUMP:-0}" == "1" ]]; then
      exit 42
    elif [[ -n "${MOCK_MINIDUMP_NAME:-}" ]]; then
      exit 43
    fi
    ;;
  *'C:\Windows\Minidump'*)
    if [[ -n "${MOCK_MINIDUMP_NAME:-}" ]]; then
      printf '%s\n' "$MOCK_MINIDUMP_NAME"
    fi
    ;;
  *"collect_guest_diagnostics.ps1 -MissingDumpOnly"*)
    : > "$MOCK_STATE/missing_dump_diag_ran"
    printf '%s\n' "$cmd" >> "$MOCK_STATE/diag_cmds"
    printf 'C: FreeBytes=10000000000 UsedBytes=10000000000\n'
    printf '[2026-12-13T00:00:00Z] Id=162 Level=Information Provider=volmgr :: stub\n'
    ;;
  *'& C:\ci\collect_guest_diagnostics.ps1'*)
    printf '%s\n' "$cmd" >> "$MOCK_STATE/diag_cmds"
    ;;
  *"Stop-Computer"*)
    if [[ -f "$MOCK_STATE/qemu.pid" ]]; then
      kill "$(cat "$MOCK_STATE/qemu.pid")" 2>/dev/null || true
    fi
    ;;
  *)
    ;;
esac
exit 0
STUB

cat <<'STUB' > "$MOCK_BIN/scp"
#!/usr/bin/env bash
if [[ -n "${MOCK_STATE:-}" ]]; then
  last_arg="${@: -1}"
  for arg in "$@"; do
    if [[ -d "$arg" && "${arg##*/}" == "repo" ]]; then
      (cd "$arg" && find . -type f | sort) > "$MOCK_STATE/staged_repo_files"
    elif [[ -d "$arg" && "${arg##*/}" == "driver_test" ]]; then
      (cd "$arg" && find . -type f | sort) > "$MOCK_STATE/staged_driver_test_files"
    elif [[ "$arg" == *":C:/ci/"* && "${MOCK_FAIL_SCP:-0}" == "1" ]]; then
      echo "scp: simulated failure" >&2
      exit 1
    elif [[ "$arg" == *":C:/Windows/MEMORY.DMP" && "${MOCK_HAS_DUMP:-0}" == "1" ]]; then
      if [[ "${MOCK_FAIL_DUMP_SCP:-0}" == "1" ]]; then
        echo "scp: simulated MEMORY.DMP copy failure" >&2
        exit 1
      fi
      printf 'PAGEDU64-stub-dump\n' > "$last_arg"
    elif [[ "$arg" == *":C:/Windows/Minidump/"* ]]; then
      printf '%s\n' "$arg" >> "$MOCK_STATE/scp_minidump_srcs"
      printf 'MDMP-stub-minidump\n' > "$last_arg"
    elif [[ "$arg" == *":C:/ci/guest_tests.log" && "${MOCK_WRITE_GUEST_LOG:-0}" == "1" ]]; then
      printf 'stub guest log\n' > "${last_arg%/}/guest_tests.log"
    elif [[ -f "$arg" ]]; then
      printf '%s\n' "${arg##*/}" >> "$MOCK_STATE/staged_top_files"
      if [[ "${arg##*/}" == "verifier_config.env" ]]; then
        cp "$arg" "$MOCK_STATE/staged_verifier_config.env"
      fi
    fi
  done
fi
exit 0
STUB

cat <<'STUB' > "$MOCK_BIN/lsmod"
#!/usr/bin/env bash
printf 'Module                  Size  Used by\nkvm_amd               204800  0\nkvm                  1413120  1 kvm_amd\n'
STUB

cat <<'STUB' > "$MOCK_BIN/7z"
#!/usr/bin/env bash
if [[ "${1:-}" != "a" ]]; then
  echo "7z stub: unsupported command '${1:-}'" >&2
  exit 1
fi
shift
args=()
for arg in "$@"; do
  case "$arg" in
    -*) ;;
    *) args+=("$arg") ;;
  esac
done
if [[ ${#args[@]} -ne 2 || ! -f "${args[1]}" ]]; then
  echo "7z stub: expected <archive> <existing-file>, got ${args[*]}" >&2
  exit 1
fi
cp "${args[1]}" "${args[0]}"
STUB

chmod +x "$MOCK_BIN"/*

# 3a. Transient boot stall on attempt 1, recovery on attempt 2: preserves boot-stall-diag.txt & screenshot,
# and verifies the default QEMU_CPU from common.sh omits hv_time (non-AMD host uses host pass-through;
# AMD kvm_amd host selects Broadwell-noTSX,vendor=GenuineIntel,-vmx to prevent PatchGuard 0x109/0x115).
STATE_3A="$VM_TEST_DIR/state-3a"
RES_3A="$VM_TEST_DIR/results-3a"
MOCK_KVM_AMD="$VM_TEST_DIR/mock-kvm-amd"
mkdir -p "$STATE_3A" "$RES_3A" "$MOCK_KVM_AMD/parameters"
printf 'N\n' > "$MOCK_KVM_AMD/parameters/avic"
printf 'Y\n' > "$MOCK_KVM_AMD/parameters/npt"
if [[ $EUID -ne 0 ]]; then
  printf 'hidden\n' > "$MOCK_KVM_AMD/parameters/restricted"
  chmod 000 "$MOCK_KVM_AMD/parameters/restricted"
fi
OUT_3A="$VM_TEST_DIR/out-3a.log"
PATH="$MOCK_BIN:$PATH" \
  KVM_AMD_SYSFS="$VM_TEST_DIR/no-kvm-amd" \
  QEMU_CPU="" \
  OS_ID="server2022" \
  MOCK_STATE="$STATE_3A" \
  MOCK_SUCCEED_ON_BOOT=2 \
  BOOT_MAX_ATTEMPTS=4 \
  BOOT_ATTEMPT_TIMEOUT=2 \
  BOOT_STALL_DIAG_DELAY=0 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3A" shard1 > "$OUT_3A" 2>&1

if [[ "$(cat "$STATE_3A/qemu_starts")" != "2" ]]; then
  echo "FAIL (3a): expected 2 QEMU starts, got $(cat "$STATE_3A/qemu_starts")" >&2
  cat "$OUT_3A" >&2
  exit 1
fi
for staged in \
    "./scripts/fstest_common.ps1" \
    "./scripts/ifstest_baseline.ps1" \
    "./tests/ifstest/baselines/dokan_common.json" \
    "./tests/ifstest/baselines/dokan_memfs.json" \
    "./tests/ifstest/baselines/dokan_mirror.json"; do
  grep -Fxq "$staged" "$STATE_3A/staged_repo_files" || {
    echo "FAIL (3a): stage_guest_files did not stage '$staged'" >&2
    cat "$STATE_3A/staged_repo_files" >&2
    exit 1
  }
done
grep -Fxq './dokan_driver_test.exe' "$STATE_3A/staged_driver_test_files" || {
  echo "FAIL (3a): stage_guest_files did not stage driver_test/dokan_driver_test.exe" >&2
  exit 1
}
if ! grep -Fxq 'verifier_config.env' "$STATE_3A/staged_top_files" || \
   ! grep -Fxq 'VERIFIER_REQUIRED_MASK="0x021a4bbb"' "$STATE_3A/staged_verifier_config.env"; then
  echo "FAIL (3a): stage_guest_files did not stage server2022 verifier_config.env" >&2
  exit 1
fi
bad_os_out="$STATE_3A/bad_os_id.out"
bad_os_rc=0
OS_ID="nonexistent_os" ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3A" shard1 >"$bad_os_out" 2>&1 || bad_os_rc=$?
if [[ $bad_os_rc -ne 2 ]] || ! grep -Fq "unsupported OS_ID 'nonexistent_os'" "$bad_os_out"; then
  echo "FAIL (3a): run_vm_tests.sh invalid OS_ID expected rc=2 and error message (got rc=$bad_os_rc)" >&2
  cat "$bad_os_out" >&2
  exit 1
fi
for top_staged in run_guest_tests.ps1 GuestNativeHelpers.cs collect_guest_diagnostics.ps1 verifier_helpers.ps1; do
  grep -Fxq "$top_staged" "$STATE_3A/staged_top_files" || {
    echo "FAIL (3a): stage_guest_files did not stage top-level '$top_staged'" >&2
    cat "$STATE_3A/staged_top_files" >&2
    exit 1
  }
done
grep -Fq 'Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force; & C:\ci\run_guest_tests.ps1 -Shard ' "$STATE_3A/guest_test_cmds" || {
  echo "FAIL (3a): run_guest_tests.ps1 must run with process-scoped ExecutionPolicy Bypass" >&2
  cat "$STATE_3A/guest_test_cmds" >&2
  exit 1
}
grep -Fxq 'host,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic,hv_vpindex,hv_tlbflush,hv_crash' "$STATE_3A/qemu_args" || {
  echo "FAIL (3a): expected non-AMD default QEMU_CPU with scoped hv_crash (without hv_time) in qemu args" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
}
for qarg in "-action" "panic=none" "-d" "guest_errors" "-D" "$RES_3A/qemu-guest-errors.log"; do
  grep -Fxq -- "$qarg" "$STATE_3A/qemu_args" || {
    echo "FAIL (3a): expected '$qarg' in qemu args" >&2
    cat "$STATE_3A/qemu_args" >&2
    exit 1
  }
done
if grep -Fq 'hv_time' "$STATE_3A/qemu_args"; then
  echo "FAIL (3a): default QEMU_CPU unexpectedly included hv_time" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
fi
# Ensure common.sh itself stays free of hv_crash so bake_image.sh and run_vm_bench.sh cannot hit panic=shutdown.
if grep -Fq 'hv_crash' scripts/ci/vm/common.sh; then
  echo "FAIL (3a): common.sh must not enable hv_crash globally" >&2
  exit 1
fi

# 3a-amd. On AMD kvm_amd hosts, default QEMU_CPU selects Broadwell-noTSX with vendor=GenuineIntel and -vmx
# (without hv_time) so Windows clears PF_VIRT_FIRMWARE_ENABLED and never arms the broken int1 check.
STATE_3A_AMD="$VM_TEST_DIR/state-3a-amd"
RES_3A_AMD="$VM_TEST_DIR/results-3a-amd"
MOCK_IMG_ID="$VM_TEST_DIR/img-with-uuid"
mkdir -p "$STATE_3A_AMD" "$RES_3A_AMD" "$MOCK_IMG_ID"
cp "$MOCK_IMG/base.qcow2" "$MOCK_IMG/id_ed25519" "$MOCK_IMG_ID/"
TEST_VM_UUID="11223344-5566-4777-8899-aabbccddeeff"
printf '%s\n' "$TEST_VM_UUID" > "$MOCK_IMG_ID/vm_uuid"
OUT_3A_AMD="$VM_TEST_DIR/out-3a-amd.log"
PATH="$MOCK_BIN:$PATH" \
  KVM_AMD_SYSFS="$MOCK_KVM_AMD" \
  QEMU_CPU="" \
  MOCK_STATE="$STATE_3A_AMD" \
  MOCK_SUCCEED_ON_BOOT=1 \
  BOOT_MAX_ATTEMPTS=2 \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG_ID" "$MOCK_PAY" "$RES_3A_AMD" shard1 > "$OUT_3A_AMD" 2>&1
grep -Fxq 'Broadwell-noTSX,vendor=GenuineIntel,-vmx,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic,hv_vpindex,hv_tlbflush,hv_crash' "$STATE_3A_AMD/qemu_args" || {
  echo "FAIL (3a-amd): expected AMD kvm_amd default QEMU_CPU with scoped hv_crash in qemu args" >&2
  cat "$STATE_3A_AMD/qemu_args" >&2
  exit 1
}
if grep -Fq 'hv_time' "$STATE_3A_AMD/qemu_args"; then
  echo "FAIL (3a-amd): AMD default QEMU_CPU unexpectedly included hv_time" >&2
  cat "$STATE_3A_AMD/qemu_args" >&2
  exit 1
fi
if grep -Fq 'Host KVM diagnostics (guest crash):' "$OUT_3A_AMD" \
    || grep -Fq -- '--- /sys/module/kvm_amd/parameters/* ---' "$OUT_3A_AMD" \
    || [[ -e "$RES_3A_AMD/guest_diagnostics.txt" ]]; then
  echo "FAIL (3a-amd): clean green run unexpectedly emitted crash host KVM diagnostics" >&2
  cat "$OUT_3A_AMD" >&2
  exit 1
fi
grep -Fq 'cache=unsafe,discard=unmap' "$STATE_3A/qemu_args" || {
  echo "FAIL (3a): expected cache=unsafe,discard=unmap on throw-away overlay in qemu args" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
}
grep -Fxq 'ide-hd,drive=hd0,bus=ahci.0,rotation_rate=1' "$STATE_3A/qemu_args" || {
  echo "FAIL (3a): expected rotation_rate=1 on AHCI ide-hd for guest TRIM (no serial without vm_uuid) in qemu args" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
}
if grep -Fxq -- '-uuid' "$STATE_3A/qemu_args" || grep -Fxq -- '-smbios' "$STATE_3A/qemu_args" || ! grep -Fxq 'e1000e,netdev=net0' "$STATE_3A/qemu_args"; then
  echo "FAIL (3a): expected no identity flags when vm_uuid is absent" >&2
  cat "$STATE_3A/qemu_args" >&2
  exit 1
fi
for id_arg in \
    '-uuid' \
    "$TEST_VM_UUID" \
    'type=1,manufacturer=DokanCI,product=DokanCI-Q35,version=1.0,serial=DK-11223344556647778899AABBCCDDEEFF,sku=DokanCI-VM,family=DokanCI' \
    'type=2,manufacturer=DokanCI,product=DokanCI-Board,version=1.0,serial=DKB-11223344556647778899AABBCCDDEEFF' \
    'type=3,manufacturer=DokanCI,version=1.0,serial=DKC-11223344556647778899AABBCCDDEEFF' \
    'ide-hd,drive=hd0,bus=ahci.0,rotation_rate=1,serial=DKD112233445566AABB' \
    'e1000e,netdev=net0,mac=52:54:00:dd:ee:ff'; do
  grep -Fxq -- "$id_arg" "$STATE_3A_AMD/qemu_args" || {
    echo "FAIL (3a-amd): missing expected vm_uuid QEMU arg: $id_arg" >&2
    cat "$STATE_3A_AMD/qemu_args" >&2
    exit 1
  }
done
MOCK_IMG_BAD_ID="$VM_TEST_DIR/img-bad-uuid"
mkdir -p "$MOCK_IMG_BAD_ID"
cp "$MOCK_IMG/base.qcow2" "$MOCK_IMG/id_ed25519" "$MOCK_IMG_BAD_ID/"
for bad_uuid in '' '00000000-0000-0000-0000-000000000000' 'not-a-uuid' '11223344-5566-4777-8899-AABBCCDDEEFF' $'11223344-5566-4777-8899-aabbccddeeff\nextra'; do
  printf '%s\n' "$bad_uuid" > "$MOCK_IMG_BAD_ID/vm_uuid"
  rc_bad_id=0
  err_bad_id="$VM_TEST_DIR/bad-id.err"
  PATH="$MOCK_BIN:$PATH" ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG_BAD_ID" "$MOCK_PAY" "$VM_TEST_DIR/res-bad-id" shard1 >/dev/null 2>"$err_bad_id" || rc_bad_id=$?
  if [[ $rc_bad_id -ne 2 ]]; then
    echo "FAIL (3a-id): expected exit 2 for invalid vm_uuid '$bad_uuid', got $rc_bad_id" >&2
    exit 1
  fi
  if [[ -n "$bad_uuid" ]] && grep -Fq -- "${bad_uuid%%$'\n'*}" "$err_bad_id"; then
    echo "FAIL (3a-id): invalid vm_uuid value leaked to stderr" >&2
    cat "$err_bad_id" >&2
    exit 1
  fi
done
rm -f "$MOCK_IMG_BAD_ID/vm_uuid"
ln -s "$MOCK_IMG_ID/vm_uuid" "$MOCK_IMG_BAD_ID/vm_uuid"
rc_bad_id=0
PATH="$MOCK_BIN:$PATH" ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG_BAD_ID" "$MOCK_PAY" "$VM_TEST_DIR/res-bad-id" shard1 >/dev/null 2>&1 || rc_bad_id=$?
if [[ $rc_bad_id -ne 2 ]]; then
  echo "FAIL (3a-id): expected exit 2 for symlinked vm_uuid, got $rc_bad_id" >&2
  exit 1
fi
if [[ $EUID -ne 0 ]]; then
  rm -f "$MOCK_IMG_BAD_ID/vm_uuid"
  printf '%s\n' "$TEST_VM_UUID" > "$MOCK_IMG_BAD_ID/vm_uuid"
  chmod 000 "$MOCK_IMG_BAD_ID/vm_uuid"
  rc_bad_id=0
  PATH="$MOCK_BIN:$PATH" ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG_BAD_ID" "$MOCK_PAY" "$VM_TEST_DIR/res-bad-id" shard1 >/dev/null 2>&1 || rc_bad_id=$?
  chmod 600 "$MOCK_IMG_BAD_ID/vm_uuid"
  if [[ $rc_bad_id -ne 2 ]]; then
    echo "FAIL (3a-id): expected exit 2 for unreadable vm_uuid, got $rc_bad_id" >&2
    exit 1
  fi
  mkdir -p "$VM_TEST_DIR/unreadable-env/os" "$VM_TEST_DIR/unreadable-env/provisioning"
  : > "$VM_TEST_DIR/unreadable-env/provisioning/autounattend.xml"
  printf 'ISO_URL="https://example.invalid/x.iso"\nIMAGE_INDEX=1\n' > "$VM_TEST_DIR/unreadable-env/os/bad.env"
  chmod 000 "$VM_TEST_DIR/unreadable-env/os/bad.env"
  rc_bad_env=0
  bash -c 'set -euo pipefail; source ./scripts/ci/vm/os_env.sh; load_vm_os_env "$1" bad || exit $?' \
    _ "$VM_TEST_DIR/unreadable-env" 2>/dev/null || rc_bad_env=$?
  chmod 600 "$VM_TEST_DIR/unreadable-env/os/bad.env"
  if [[ $rc_bad_env -ne 2 ]]; then
    echo "FAIL (3a-id): expected exit 2 for unreadable os env under ||, got $rc_bad_env" >&2
    exit 1
  fi
fi
grep -q 'Boot to SSH:.*(retries: 1)' "$OUT_3A" || { echo "FAIL (3a): missing retries: 1 in summary" >&2; cat "$OUT_3A" >&2; exit 1; }
[[ -s "$RES_3A/no-ssh-boot-attempt-1.ppm" ]] || { echo "FAIL (3a): no-ssh-boot-attempt-1.ppm was not retained on retry recovery" >&2; exit 1; }
[[ -s "$RES_3A/boot-stall-diag.txt" ]] || { echo "FAIL (3a): boot-stall-diag.txt missing after transient stall" >&2; exit 1; }
for expected in \
    "boot attempt 1/4" \
    "QEMU emulator version 10.2.1 (stub)" \
    "kvm_amd" \
    "(kvm_amd parameters not present)" \
    "QEMU Monitor Snapshot 1" \
    "QEMU Monitor Snapshot 2" \
    "stub-out: info status" \
    "stub-out: info cpus" \
    "stub-out: info registers -a" \
    "stub-out: info lapic 0" \
    "stub-out: info lapic 3" \
    "stub-out: info irq" \
    "stub-out: info pic" \
    "hd0: rd_bytes=1024 wr_bytes=0"; do
  grep -Fq "$expected" "$RES_3A/boot-stall-diag.txt" || {
    echo "FAIL (3a): boot-stall-diag.txt missing '$expected'" >&2
    cat "$RES_3A/boot-stall-diag.txt" >&2
    exit 1
  }
done
python3 - "$RES_3A/boot-stall-diag.txt" <<'PY'
import sys
with open(sys.argv[1], 'rb') as f:
    raw = f.read()
assert b'\r' not in raw, 'CR bytes were not stripped from boot-stall-diag.txt'
assert b'\x1b[' not in raw, 'ANSI CSI escapes were not stripped from boot-stall-diag.txt'
PY

# 3b. Exhausting all 4 boot attempts fails cleanly, records 4 stalls (8 monitor snapshots),
# and honors an explicit QEMU_CPU override.
STATE_3B="$VM_TEST_DIR/state-3b"
RES_3B="$VM_TEST_DIR/results-3b"
mkdir -p "$STATE_3B" "$RES_3B"
OUT_3B="$VM_TEST_DIR/out-3b.log"
rc_3b=0
PATH="$MOCK_BIN:$PATH" \
  KVM_AMD_SYSFS="$MOCK_KVM_AMD" \
  QEMU_CPU="host,hv_relaxed" \
  MOCK_STATE="$STATE_3B" \
  MOCK_SUCCEED_ON_BOOT=99 \
  BOOT_MAX_ATTEMPTS=4 \
  BOOT_ATTEMPT_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3B" shard2 > "$OUT_3B" 2>&1 || rc_3b=$?

if [[ $rc_3b -eq 0 ]]; then
  echo "FAIL (3b): expected non-zero exit when all 4 boot attempts stall" >&2
  exit 1
fi
if [[ "$(cat "$STATE_3B/qemu_starts")" != "4" ]]; then
  echo "FAIL (3b): expected 4 QEMU starts, got $(cat "$STATE_3B/qemu_starts")" >&2
  exit 1
fi
grep -Fxq 'host,hv_relaxed,hv_crash' "$STATE_3B/qemu_args" || {
  echo "FAIL (3b): explicit QEMU_CPU override with scoped hv_crash was not passed to QEMU" >&2
  cat "$STATE_3B/qemu_args" >&2
  exit 1
}
grep -Fq 'QEMU CPU: host,hv_relaxed,hv_crash' "$RES_3B/boot-stall-diag.txt" || {
  echo "FAIL (3b): boot-stall-diag.txt did not record overridden QEMU_CPU" >&2
  cat "$RES_3B/boot-stall-diag.txt" >&2
  exit 1
}
if ! grep -Fxq 'avic=N' "$RES_3B/boot-stall-diag.txt" \
    || ! grep -Fxq 'npt=Y' "$RES_3B/boot-stall-diag.txt"; then
  echo "FAIL (3b): boot-stall-diag.txt missing mock kvm_amd parameters" >&2
  cat "$RES_3B/boot-stall-diag.txt" >&2
  exit 1
fi
for n in 1 2 3 4; do
  [[ -s "$RES_3B/no-ssh-boot-attempt-${n}.ppm" ]] || {
    echo "FAIL (3b): no-ssh-boot-attempt-${n}.ppm missing" >&2
    exit 1
  }
done
snap_count="$(grep -c -- '--- QEMU Monitor Snapshot ' "$RES_3B/boot-stall-diag.txt")"
if [[ "$snap_count" != "8" ]]; then
  echo "FAIL (3b): expected 8 monitor snapshots across 4 failed boots, got $snap_count" >&2
  exit 1
fi
for n in 1 2 3 4; do
  grep -Fq "boot attempt ${n}/4" "$RES_3B/boot-stall-diag.txt" || {
    echo "FAIL (3b): missing boot attempt ${n}/4 in boot-stall-diag.txt" >&2
    exit 1
  }
done

# 3c. Invalid retry/timeout env vars are rejected immediately with exit code 2.
for bad_vm_env in \
    "BOOT_MAX_ATTEMPTS=0" \
    "GUEST_IDLE_TIMEOUT=-1" \
    "POST_CRASH_SSH_TIMEOUT=0" \
    "POST_NMI_SSH_TIMEOUT=0" \
    "DISK_QUIESCE_TIMEOUT=-1" \
    "DISK_QUIESCE_INTERVAL=0" \
    "CRASH_RESET_ATTEMPTS=0" \
    "CRASH_RESET_TIMEOUT=0"; do
  rc_3c=0
  env "$bad_vm_env" ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3B" shard1 >/dev/null 2>&1 || rc_3c=$?
  if [[ $rc_3c -ne 2 ]]; then
    echo "FAIL (3c): expected exit code 2 for ${bad_vm_env}, got $rc_3c" >&2
    exit 1
  fi
done

# 3d. Idle SSH watchdog fires before GUEST_TEST_TIMEOUT, captures pre-NMI QEMU monitor diagnostics,
# saves hang-screen.ppm, and injects NMI.
STATE_3D="$VM_TEST_DIR/state-3d"
RES_3D="$VM_TEST_DIR/results-3d"
mkdir -p "$STATE_3D" "$RES_3D"
OUT_3D="$VM_TEST_DIR/out-3d.log"
rc_3d=0
PATH="$MOCK_BIN:$PATH" \
  MOCK_STATE="$STATE_3D" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_HANG_GUEST=1 \
  GUEST_TEST_TIMEOUT=60 \
  GUEST_IDLE_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  BOOT_STALL_DIAG_DELAY=0 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3D" shard1 > "$OUT_3D" 2>&1 || rc_3d=$?
if [[ $rc_3d -eq 0 ]]; then
  echo "FAIL (3d): expected non-zero exit when guest hits idle watchdog" >&2
  cat "$OUT_3D" >&2
  exit 1
fi
grep -Fq 'idle timeout (1s without guest output)' "$OUT_3D" || {
  echo "FAIL (3d): expected idle timeout reason in output" >&2
  cat "$OUT_3D" >&2
  exit 1
}
[[ -f "$STATE_3D/nmi_sent" ]] || { echo "FAIL (3d): NMI was not injected on idle timeout" >&2; exit 1; }
[[ -s "$RES_3D/hang-screen.ppm" ]] || { echo "FAIL (3d): hang-screen.ppm missing on idle timeout" >&2; exit 1; }
[[ -s "$RES_3D/boot-stall-diag.txt" ]] || { echo "FAIL (3d): pre-NMI boot-stall-diag.txt missing" >&2; exit 1; }
grep -Fq 'pre-NMI (idle timeout (1s without guest output))' "$RES_3D/boot-stall-diag.txt" || {
  echo "FAIL (3d): boot-stall-diag.txt missing pre-NMI context" >&2
  cat "$RES_3D/boot-stall-diag.txt" >&2
  exit 1
}
# 3e. Installer shard runs All and CoexistenceUninstall2First on separate fresh overlays
# with a guest reboot between PreReboot and PostReboot, without requiring fstest/fsx binaries.
MOCK_INST_PAY="$VM_TEST_DIR/installer-payload"
mkdir -p "$MOCK_INST_PAY"
: > "$MOCK_INST_PAY/DokanSetup.exe"
rc_3e_missing=0
./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$VM_TEST_DIR/results-3e-miss" installer >/dev/null 2>&1 || rc_3e_missing=$?
if [[ $rc_3e_missing -ne 1 ]]; then
  echo "FAIL (3e): expected exit code 1 when DokanSetup_v2.exe is missing, got $rc_3e_missing" >&2
  exit 1
fi
: > "$MOCK_INST_PAY/DokanSetup_v2.exe"
rc_3e_sim=0
./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$VM_TEST_DIR/results-3e-sim" installer bugcheck >/dev/null 2>&1 || rc_3e_sim=$?
if [[ $rc_3e_sim -ne 2 ]]; then
  echo "FAIL (3e): expected exit code 2 for installer + bugcheck, got $rc_3e_sim" >&2
  exit 1
fi
rc_3e_rbt=0
INSTALLER_REBOOT_TIMEOUT=0 ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$VM_TEST_DIR/results-3e-rbt" installer >/dev/null 2>&1 || rc_3e_rbt=$?
if [[ $rc_3e_rbt -ne 2 ]]; then
  echo "FAIL (3e): expected exit code 2 for INSTALLER_REBOOT_TIMEOUT=0, got $rc_3e_rbt" >&2
  exit 1
fi

STATE_3E="$VM_TEST_DIR/state-3e"
RES_3E="$VM_TEST_DIR/results-3e"
mkdir -p "$STATE_3E" "$RES_3E"
OUT_3E="$VM_TEST_DIR/out-3e.log"
PATH="$MOCK_BIN:$PATH" \
  MOCK_STATE="$STATE_3E" \
  MOCK_SUCCEED_ON_BOOT=1 \
  BOOT_MAX_ATTEMPTS=2 \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  INSTALLER_REBOOT_TIMEOUT=5 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$RES_3E" installer > "$OUT_3E" 2>&1
if [[ "$(cat "$STATE_3E/qemu_starts")" != "2" ]]; then
  echo "FAIL (3e): expected 2 fresh-overlay QEMU starts for installer shard, got $(cat "$STATE_3E/qemu_starts")" >&2
  cat "$OUT_3E" >&2
  exit 1
fi
for staged in DokanSetup.exe DokanSetup_v2.exe verify_installer_coexistence.ps1 collect_guest_diagnostics.ps1; do
  grep -Fxq "$staged" "$STATE_3E/staged_top_files" || {
    echo "FAIL (3e): installer shard did not stage '$staged'" >&2
    exit 1
  }
done
python3 - "$STATE_3E/installer_cmds" <<'PY'
import sys
with open(sys.argv[1], encoding='utf-8') as f:
    lines = [line.strip() for line in f if line.strip()]
assert len(lines) == 6, f'Expected 6 guest commands (Pre/reboot/Post x2), got {len(lines)}: {lines}'
ps_prefix = 'Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force; & C:\\ci\\verify_installer_coexistence.ps1 '
for idx in (0, 2, 3, 5):
    assert lines[idx].startswith(ps_prefix), f'Missing process-scoped ExecutionPolicy Bypass: {lines[idx]}'
assert '-Scenario All ' in lines[0] and '-Phase PreReboot' in lines[0], lines[0]
assert 'shutdown.exe /r /t 2 /f' in lines[1], lines[1]
assert '-Scenario All ' in lines[2] and '-Phase PostReboot' in lines[2], lines[2]
assert '-Scenario CoexistenceUninstall2First ' in lines[3] and '-Phase PreReboot' in lines[3], lines[3]
assert 'shutdown.exe /r /t 2 /f' in lines[4], lines[4]
assert '-Scenario CoexistenceUninstall2First ' in lines[5] and '-Phase PostReboot' in lines[5], lines[5]
PY
[[ -f "$RES_3E/serial-All.log" && -f "$RES_3E/serial-CoexistenceUninstall2First.log" ]] || {
  echo "FAIL (3e): expected per-scenario serial logs in $RES_3E" >&2
  exit 1
}
clear_pf_count="$(wc -l < "$STATE_3E/clear_pagefile_cmds" 2>/dev/null || echo 0)"
if [[ "$clear_pf_count" != "2" ]]; then
  echo "FAIL (3e): expected ClearPageFileAtShutdown reset once per scenario (2), got $clear_pf_count" >&2
  exit 1
fi
always_keep_count="$(grep -Fc 'AlwaysKeepMemoryDump' "$STATE_3E/clear_pagefile_cmds" 2>/dev/null || true)"
if [[ "${always_keep_count:-0}" != "2" ]]; then
  echo "FAIL (3e): expected AlwaysKeepMemoryDump set once per scenario (2), got ${always_keep_count:-0}" >&2
  exit 1
fi

# 3f. Unexpected reboot during PreReboot fails the installer shard before PostReboot.
STATE_3F="$VM_TEST_DIR/state-3f"
RES_3F="$VM_TEST_DIR/results-3f"
mkdir -p "$STATE_3F" "$RES_3F"
OUT_3F="$VM_TEST_DIR/out-3f.log"
rc_3f=0
PATH="$MOCK_BIN:$PATH" \
  MOCK_STATE="$STATE_3F" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_UNEXPECTED_REBOOT=1 \
  BOOT_MAX_ATTEMPTS=2 \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  INSTALLER_REBOOT_TIMEOUT=5 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$RES_3F" installer > "$OUT_3F" 2>&1 || rc_3f=$?
if [[ $rc_3f -eq 0 ]]; then
  echo "FAIL (3f): expected non-zero exit when guest unexpectedly reboots during PreReboot" >&2
  exit 1
fi
grep -Fq 'unexpectedly rebooted during All PreReboot' "$OUT_3F" || {
  echo "FAIL (3f): missing unexpected reboot diagnostic" >&2
  cat "$OUT_3F" >&2
  exit 1
}
grep -Fxq "Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force; & C:\\ci\\collect_guest_diagnostics.ps1 -SinceBootUtc '2026-11-27T19:00:00.0000000Z'" "$STATE_3F/diag_cmds" || {
  echo "FAIL (3f): expected diagnostics -SinceBootUtc to preserve initial pre-reboot boot time" >&2
  cat "$STATE_3F/diag_cmds" >&2
  exit 1
}

# 3g. Staging (scp) failure inside installer shard fails fast without running PreReboot.
STATE_3G="$VM_TEST_DIR/state-3g"
RES_3G="$VM_TEST_DIR/results-3g"
mkdir -p "$STATE_3G" "$RES_3G"
OUT_3G="$VM_TEST_DIR/out-3g.log"
rc_3g=0
PATH="$MOCK_BIN:$PATH" \
  MOCK_STATE="$STATE_3G" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_FAIL_SCP=1 \
  BOOT_MAX_ATTEMPTS=2 \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_INST_PAY" "$RES_3G" installer > "$OUT_3G" 2>&1 || rc_3g=$?
if [[ $rc_3g -eq 0 ]]; then
  echo "FAIL (3g): expected non-zero exit when installer file staging fails" >&2
  exit 1
fi
if [[ -f "$STATE_3G/installer_cmds" ]]; then
  echo "FAIL (3g): installer commands ran despite staging failure" >&2
  cat "$STATE_3G/installer_cmds" >&2
  exit 1
fi
if grep -Fq 'Host KVM diagnostics (guest crash):' "$OUT_3G"; then
  echo "FAIL (3g): non-crash staging failure unexpectedly logged guest-crash host KVM diagnostics" >&2
  cat "$OUT_3G" >&2
  exit 1
fi
grep -Fq "Kernel: $(uname -r)" "$RES_3G/guest_diagnostics-All.txt" || {
  echo "FAIL (3g): guest_diagnostics-All.txt missing host kernel context" >&2
  cat "$RES_3G/guest_diagnostics-All.txt" >&2
  exit 1
}
# 3h. Wedged post-crash guest without HV crash MSR entry: preserves distinct pre-NMI, hang, post-NMI,
# and reset-attempt screenshots, waits for hd0 info blockstats writes to quiesce before each system_reset,
# retries system_reset on the same persisted overlay (without restarting QEMU), and recovers MEMORY.DMP.7z
# and guest_tests.log.
# Launch 3h-3p concurrently (disjoint state/results dirs and SSH ports) to keep suite latency low.
# Use BOOT_ATTEMPT_TIMEOUT=10 on MOCK_SUCCEED_ON_BOOT=1 cases so the first SSH probe cannot race
# the backgrounded qemu-system-x86_64 stub writing qemu_starts across a 1-second clock boundary.
STATE_3H="$VM_TEST_DIR/state-3h"
RES_3H="$VM_TEST_DIR/results-3h"
mkdir -p "$STATE_3H" "$RES_3H"
OUT_3H="$VM_TEST_DIR/out-3h.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2231 \
  KVM_AMD_SYSFS="$MOCK_KVM_AMD" \
  MOCK_STATE="$STATE_3H" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_SSH_FAIL_UNTIL_RESET=2 \
  MOCK_HAS_DUMP=1 \
  MOCK_WRITE_GUEST_LOG=1 \
  MOCK_BLOCKSTATS_SEQ="0:0,0:0,0:0,0:0,0:0,0:0,100:1,200:2,200:2,200:2" \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  DISK_QUIESCE_TIMEOUT=15 \
  DISK_QUIESCE_INTERVAL=1 \
  CRASH_RESET_ATTEMPTS=3 \
  CRASH_RESET_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3H" shard2 > "$OUT_3H" 2>&1 &
pid_3h=$!

STATE_3I="$VM_TEST_DIR/state-3i"
RES_3I="$VM_TEST_DIR/results-3i"
mkdir -p "$STATE_3I" "$RES_3I"
OUT_3I="$VM_TEST_DIR/out-3i.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2232 \
  KVM_AMD_SYSFS="$MOCK_KVM_AMD" \
  MOCK_STATE="$STATE_3I" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_SSH_FAIL_UNTIL_RESET=99 \
  MOCK_BLOCKSTATS_INC=1 \
  MOCK_HV_CRASH_LINE="HV crash parameters: (0xdeaddead 0x0 0x0 0x0 0x0)" \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  DISK_QUIESCE_TIMEOUT=2 \
  DISK_QUIESCE_INTERVAL=1 \
  CRASH_RESET_ATTEMPTS=2 \
  CRASH_RESET_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3I" shard1 > "$OUT_3I" 2>&1 &
pid_3i=$!

STATE_3J="$VM_TEST_DIR/state-3j"
RES_3J="$VM_TEST_DIR/results-3j"
mkdir -p "$STATE_3J" "$RES_3J"
OUT_3J="$VM_TEST_DIR/out-3j.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2233 \
  QEMU_CPU="host,-hv_crash" \
  MOCK_STATE="$STATE_3J" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_SSH_FAIL_UNTIL_RESET=1 \
  MOCK_HAS_DUMP=1 \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  DISK_QUIESCE_TIMEOUT=0 \
  CRASH_RESET_ATTEMPTS=2 \
  CRASH_RESET_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3J" shard1 bugcheck > "$OUT_3J" 2>&1 &
pid_3j=$!

STATE_3K="$VM_TEST_DIR/state-3k"
RES_3K="$VM_TEST_DIR/results-3k"
mkdir -p "$STATE_3K" "$RES_3K"
OUT_3K="$VM_TEST_DIR/out-3k.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2234 \
  MOCK_STATE="$STATE_3K" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_SSH_FAIL_UNTIL_RESET=1 \
  MOCK_MINIDUMP_NAME="121326-5703-01.dmp" \
  MOCK_HV_CRASH_LINE="HV crash parameters: (0xdeaddead 0x0 0x0 0x0 0x0)" \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  DISK_QUIESCE_TIMEOUT=0 \
  CRASH_RESET_ATTEMPTS=2 \
  CRASH_RESET_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3K" shard2 > "$OUT_3K" 2>&1 &
pid_3k=$!

STATE_3L="$VM_TEST_DIR/state-3l"
RES_3L="$VM_TEST_DIR/results-3l"
mkdir -p "$STATE_3L" "$RES_3L"
OUT_3L="$VM_TEST_DIR/out-3l.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2235 \
  KVM_AMD_SYSFS="$MOCK_KVM_AMD" \
  MOCK_STATE="$STATE_3L" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_MINIDUMP_NAME="121326-9999-01.DMP" \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3L" shard1 bugcheck > "$OUT_3L" 2>&1 &
pid_3l=$!

STATE_3M="$VM_TEST_DIR/state-3m"
RES_3M="$VM_TEST_DIR/results-3m"
mkdir -p "$STATE_3M" "$RES_3M"
OUT_3M="$VM_TEST_DIR/out-3m.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2236 \
  MOCK_STATE="$STATE_3M" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_MINIDUMP_NAME="../evil.dmp" \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3M" shard1 > "$OUT_3M" 2>&1 &
pid_3m=$!

STATE_3N="$VM_TEST_DIR/state-3n"
RES_3N="$VM_TEST_DIR/results-3n"
mkdir -p "$STATE_3N" "$RES_3N"
OUT_3N="$VM_TEST_DIR/out-3n.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2237 \
  MOCK_STATE="$STATE_3N" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_SSH_FAIL_UNTIL_RESET=1 \
  MOCK_HAS_DUMP=1 \
  MOCK_FAIL_DUMP_SCP=1 \
  MOCK_MINIDUMP_NAME="121326-7777-01.dmp" \
  MOCK_HV_CRASH_LINE="HV crash parameters: (0xdeaddead 0x0 0x0 0x0 0x0)" \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  DISK_QUIESCE_TIMEOUT=0 \
  CRASH_RESET_ATTEMPTS=2 \
  CRASH_RESET_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3N" shard1 > "$OUT_3N" 2>&1 &
pid_3n=$!

STATE_3O="$VM_TEST_DIR/state-3o"
RES_3O="$VM_TEST_DIR/results-3o"
mkdir -p "$STATE_3O" "$RES_3O"
OUT_3O="$VM_TEST_DIR/out-3o.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2238 \
  KVM_AMD_SYSFS="$MOCK_KVM_AMD" \
  MOCK_STATE="$STATE_3O" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=255 \
  MOCK_HAS_DUMP=1 \
  MOCK_HV_CRASH_LINE="HV crash parameters: (0xc4 0x120010 0x0 0x0 0x0)" \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3O" shard2 > "$OUT_3O" 2>&1 &
pid_3o=$!

STATE_3P="$VM_TEST_DIR/state-3p"
RES_3P="$VM_TEST_DIR/results-3p"
mkdir -p "$STATE_3P" "$RES_3P"
OUT_3P="$VM_TEST_DIR/out-3p.log"
PATH="$MOCK_BIN:$PATH" \
  SSH_PORT=2239 \
  KVM_AMD_SYSFS="$MOCK_KVM_AMD" \
  MOCK_STATE="$STATE_3P" \
  MOCK_SUCCEED_ON_BOOT=1 \
  MOCK_GUEST_EXIT_CODE=1 \
  MOCK_BUGCHECK_EVENT="Message : The computer has rebooted from a bugcheck." \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  POST_CRASH_SSH_TIMEOUT=1 \
  POST_NMI_SSH_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3P" shard2 > "$OUT_3P" 2>&1 &
pid_3p=$!

rc_3h=0
wait "$pid_3h" || rc_3h=$?
rc_3i=0
wait "$pid_3i" || rc_3i=$?
rc_3j=0
wait "$pid_3j" || rc_3j=$?
rc_3k=0
wait "$pid_3k" || rc_3k=$?
rc_3l=0
wait "$pid_3l" || rc_3l=$?
rc_3m=0
wait "$pid_3m" || rc_3m=$?
rc_3n=0
wait "$pid_3n" || rc_3n=$?
rc_3o=0
wait "$pid_3o" || rc_3o=$?
rc_3p=0
wait "$pid_3p" || rc_3p=$?
assert_mock_host_kvm_diag() {
  local case_id="$1" target="$2" expect_header="${3:-0}" count expected
  count="$(grep -Fc 'Host KVM diagnostics (guest crash):' "$target" || true)"
  if [[ "$count" != "$expect_header" ]]; then
    echo "FAIL ($case_id): expected $expect_header crash host KVM diagnostics header(s) in $target, got $count" >&2
    cat "$target" >&2
    exit 1
  fi
  count="$(grep -Fc -- '--- /sys/module/kvm_amd/parameters/* ---' "$target" || true)"
  if [[ "$count" != "1" ]]; then
    echo "FAIL ($case_id): expected 1 kvm_amd parameters block in $target, got $count" >&2
    cat "$target" >&2
    exit 1
  fi
  for expected in \
      "Kernel: $(uname -r)" \
      "QEMU emulator version 10.2.1 (stub)" \
      "--- lsmod | grep kvm ---" \
      "kvm_amd               204800  0" \
      "avic=N" \
      "npt=Y"; do
    grep -Fxq -- "$expected" "$target" || {
      echo "FAIL ($case_id): $target missing line '$expected'" >&2
      cat "$target" >&2
      exit 1
    }
  done
  if [[ $EUID -ne 0 ]]; then
    grep -Fxq 'restricted=<unreadable>' "$target" || {
      echo "FAIL ($case_id): $target missing 'restricted=<unreadable>'" >&2
      cat "$target" >&2
      exit 1
    }
    if grep -Fq "$MOCK_KVM_AMD/parameters/restricted" "$target" \
        || grep -Fq 'Permission denied' "$target"; then
      echo "FAIL ($case_id): $target leaked open error for unreadable kvm_amd parameter" >&2
      cat "$target" >&2
      exit 1
    fi
  fi
}
if [[ $rc_3h -eq 0 ]]; then
  echo "FAIL (3h): expected non-zero exit for shard2 after crash recovery" >&2
  cat "$OUT_3H" >&2
  exit 1
fi
if [[ "$(cat "$STATE_3H/qemu_starts")" != "1" ]]; then
  echo "FAIL (3h): expected persisted overlay (1 QEMU start), got $(cat "$STATE_3H/qemu_starts")" >&2
  cat "$OUT_3H" >&2
  exit 1
fi
if [[ "$(cat "$STATE_3H/reset_count")" != "2" ]]; then
  echo "FAIL (3h): expected 2 system_reset attempts, got $(cat "$STATE_3H/reset_count" 2>/dev/null || echo 0)" >&2
  cat "$OUT_3H" >&2
  exit 1
fi
for expected in \
    "hd0 still writing (wr_bytes:wr_operations 100:1 -> 200:2)" \
    "hd0 writes quiesced at wr_bytes:wr_operations=200:2" \
    "NMI injected:          true" \
    "System reset used:     true" \
    "Crash dump collected:  true"; do
  grep -Fq "$expected" "$OUT_3H" || {
    echo "FAIL (3h): output missing '$expected'" >&2
    cat "$OUT_3H" >&2
    exit 1
  }
done
[[ -s "$RES_3H/MEMORY.DMP.7z" ]] || { echo "FAIL (3h): MEMORY.DMP.7z was not recovered" >&2; exit 1; }
[[ ! -e "$RES_3H/MINIDUMP.DMP.7z" && ! -e "$STATE_3H/missing_dump_diag_ran" ]] || { echo "FAIL (3h): unexpected minidump fallback or missing-dump diagnostics when MEMORY.DMP succeeded" >&2; exit 1; }
[[ -s "$RES_3H/guest_tests.log" ]] || { echo "FAIL (3h): guest_tests.log was not recovered" >&2; exit 1; }
[[ ! -e "$RES_3H/no-ssh-reset-attempt-2.ppm" ]] || { echo "FAIL (3h): unexpected screenshot for successful reset attempt 2" >&2; exit 1; }
assert_mock_host_kvm_diag "3h" "$OUT_3H" 1
python3 -B - "$RES_3H" "$STATE_3H/monitor_cmds" <<'PY'
import os, sys
res_dir, mon_log = sys.argv[1], sys.argv[2]
screens = [
    'no-ssh-pre-nmi.ppm',
    'hang-screen.ppm',
    'no-ssh-post-nmi.ppm',
    'no-ssh-reset-attempt-1.ppm',
]
contents = {}
for name in screens:
    path = os.path.join(res_dir, name)
    assert os.path.isfile(path) and os.path.getsize(path) > 0, f'missing {name}'
    with open(path, 'rb') as f:
        contents[name] = f.read()
assert len(set(contents.values())) == len(screens), f'screenshots overwrote each other: {contents}'
with open(mon_log, encoding='utf-8') as f:
    cmds = [line.strip() for line in f if line.strip()]
nmi_idx = cmds.index('nmi')
reset_indices = [i for i, c in enumerate(cmds) if c == 'system_reset']
assert len(reset_indices) == 2, f'expected 2 system_reset cmds, got {reset_indices}'
between = [c for c in cmds[nmi_idx + 1:reset_indices[0]] if c == 'info blockstats']
# 2 snapshots from post-NMI wait_for_ssh diagnostics + 4 quiesce polls (100, 200, 200, 200).
assert len(between) == 6, f'expected 6 info blockstats calls between nmi and system_reset, got {len(between)}'
between_resets = [c for c in cmds[reset_indices[0] + 1:reset_indices[1]] if c == 'info blockstats']
# 2 snapshots from reset-attempt-1 wait_for_ssh diagnostics + 3 quiesce polls (200, 200, 200).
assert len(between_resets) == 5, f'expected 5 info blockstats calls between reset 1 and reset 2, got {len(between_resets)}'
PY

# 3i. When HV crash MSR parameters are already logged after a non-zero exit, skips the redundant NMI
# and post-NMI wait, still proceeds past quiesce timeouts across all CRASH_RESET_ATTEMPTS, and echoes
# HV crash MSR parameters.
if [[ $rc_3i -eq 0 ]]; then
  echo "FAIL (3i): expected non-zero exit when all system_reset attempts fail" >&2
  exit 1
fi
if [[ -f "$STATE_3I/nmi_sent" ]] || grep -Fxq 'nmi' "$STATE_3I/monitor_cmds"; then
  echo "FAIL (3i): expected NMI to be skipped when HV crash parameters are already logged" >&2
  cat "$OUT_3I" >&2
  exit 1
fi
grep -Fq 'NMI injected:          false' "$OUT_3I" || {
  echo "FAIL (3i): expected NMI injected: false when HV crash MSR entry skipped NMI" >&2
  cat "$OUT_3I" >&2
  exit 1
}
if [[ "$(cat "$STATE_3I/reset_count")" != "2" ]]; then
  echo "FAIL (3i): expected 2 system_reset attempts, got $(cat "$STATE_3I/reset_count" 2>/dev/null || echo 0)" >&2
  exit 1
fi
[[ -s "$RES_3I/no-ssh-pre-nmi.ppm" && ! -e "$RES_3I/no-ssh-post-nmi.ppm" ]] || {
  echo "FAIL (3i): expected no-ssh-pre-nmi.ppm without no-ssh-post-nmi.ppm when NMI is skipped" >&2
  exit 1
}
[[ -s "$RES_3I/no-ssh-reset-attempt-1.ppm" && -s "$RES_3I/no-ssh-reset-attempt-2.ppm" ]] || {
  echo "FAIL (3i): missing per-attempt reset screenshots" >&2
  exit 1
}
quiesce_warns="$(grep -Fc 'hd0 writes did not quiesce within 2s' "$OUT_3I" || true)"
if [[ "$quiesce_warns" != "2" ]]; then
  echo "FAIL (3i): expected 2 quiesce timeout warnings (one per reset attempt), got $quiesce_warns" >&2
  cat "$OUT_3I" >&2
  exit 1
fi
grep -Fq 'HV crash parameters: (0xdeaddead 0x0 0x0 0x0 0x0)' "$OUT_3I" || {
  echo "FAIL (3i): missing HV crash parameters output on unrecovered guest" >&2
  cat "$OUT_3I" >&2
  exit 1
}
assert_mock_host_kvm_diag "3i" "$OUT_3I" 1

# 3i-off. Explicit hv_crash=off override is preserved without appending a duplicate flag.
STATE_3I_OFF="$VM_TEST_DIR/state-3i-off"
RES_3I_OFF="$VM_TEST_DIR/results-3i-off"
mkdir -p "$STATE_3I_OFF" "$RES_3I_OFF"
PATH="$MOCK_BIN:$PATH" \
  QEMU_CPU="host,hv_crash=off" \
  MOCK_STATE="$STATE_3I_OFF" \
  MOCK_SUCCEED_ON_BOOT=1 \
  BOOT_ATTEMPT_TIMEOUT=10 \
  BOOT_STALL_DIAG_DELAY=0 \
  ./scripts/ci/vm/run_vm_tests.sh "$MOCK_IMG" "$MOCK_PAY" "$RES_3I_OFF" shard1 >/dev/null 2>&1
grep -Fxq 'host,hv_crash=off' "$STATE_3I_OFF/qemu_args" || {
  echo "FAIL (3i-off): explicit hv_crash=off override was altered" >&2
  cat "$STATE_3I_OFF/qemu_args" >&2
  exit 1
}

# 3j. simulate=bugcheck exits 0 when MEMORY.DMP.7z is recovered via system_reset, and
# build-and-test.yml parameterizes per-OS vm-image-* and crash-selftest on inputs.os (defaulting to server2022).
if [[ $rc_3j -ne 0 ]]; then
  echo "FAIL (3j): expected exit code 0 for simulate=bugcheck after dump recovery, got $rc_3j" >&2
  cat "$OUT_3J" >&2
  exit 1
fi
[[ -s "$RES_3J/MEMORY.DMP.7z" ]] || { echo "FAIL (3j): simulate=bugcheck did not collect MEMORY.DMP.7z" >&2; exit 1; }
grep -Fxq 'host,-hv_crash' "$STATE_3J/qemu_args" || {
  echo "FAIL (3j): explicit -hv_crash override was altered" >&2
  cat "$STATE_3J/qemu_args" >&2
  exit 1
}
python3 -B - <<'PY'
import os
import re
import subprocess
import textwrap
import xml.etree.ElementTree as ET

with open('.github/workflows/build-and-test.yml', encoding='utf-8') as f:
    wf = f.read()
with open('.github/actions/prepare-vm-image/action.yml', encoding='utf-8') as f:
    prep_action = f.read()
with open('.github/actions/run-vm-test/action.yml', encoding='utf-8') as f:
    run_action = f.read()

def job_block(name: str) -> str:
    m = re.search(rf'^  {re.escape(name)}:\r?\n(.*?)(?=^  [A-Za-z0-9_-]+:|\Z)', wf, re.M | re.S)
    assert m, f'Missing job {name} in build-and-test.yml'
    return m.group(1)

oses = ('win11-26h2', 'server2016', 'server2019', 'server2022', 'server2025')
img_positions = [wf.index(f'\n  vm-image-{os_id}:\n') for os_id in oses]
test_positions = [wf.index(f'\n  vm-test-{os_id}:\n') for os_id in oses]
assert img_positions == sorted(img_positions), 'vm-image-* jobs must list win11-26h2 first in expected order'
assert test_positions == sorted(test_positions), 'vm-test-* jobs must list win11-26h2 first in expected order'
selftest_block = job_block('crash-selftest')
find_block = job_block('find-crash-dumps')
assert 'always() && !cancelled()' in selftest_block
assert '      - changes\n' in selftest_block and '      - build\n' in selftest_block
assert 'always() && !cancelled()' in find_block
assert '      - vm-installer-test\n' in find_block and "needs.vm-installer-test.result != 'skipped'" in find_block
assert '      - crash-selftest\n' in find_block and "needs.crash-selftest.result != 'skipped'" in find_block
for os_id in oses:
    ib = job_block(f'vm-image-{os_id}')
    assert f'    name: Prepare VM image ({os_id})\n' in ib, os_id
    assert '    needs: [changes]\n' in ib, os_id
    want_img_to = 90 if os_id == 'win11-26h2' else 60
    assert f'    timeout-minutes: {want_img_to}\n' in ib, os_id
    assert 'uses: ./.github/actions/prepare-vm-image' in ib and f'os: {os_id}\n' in ib, os_id
    if os_id == 'server2022':
        assert "    if: needs.changes.outputs.code == 'true' && (inputs.os == '' || inputs.os == 'all' || inputs.os == 'server2022')\n" in ib
    else:
        assert (
            f"    if: needs.changes.outputs.code == 'true' && (inputs.os == '{os_id}' || "
            "((inputs.os == '' || inputs.os == 'all') && inputs.crash_selftest != 'bugcheck' && "
            "inputs.crash_selftest != 'hang'))\n"
        ) in ib, os_id

    tb = job_block(f'vm-test-{os_id}')
    assert f'    name: Test ({os_id}, ${{{{ matrix.shard }}}})\n' in tb, os_id
    assert f'    needs: [changes, sys-core-test, vm-image-{os_id}, build, build-test-tools, build-driver-test]\n' in tb, os_id
    assert (
        "    if: needs.changes.outputs.code == 'true' && github.event_name != 'schedule' && "
        "inputs.crash_selftest != 'bugcheck' && inputs.crash_selftest != 'hang' && "
        f"(inputs.os == '' || inputs.os == 'all' || inputs.os == '{os_id}')\n"
    ) in tb, os_id
    for other in oses:
        if other != os_id:
            assert f'vm-image-{other}' not in tb, f'vm-test-{os_id} must not depend on vm-image-{other}'
    want_test_to = 90 if os_id == 'win11-26h2' else 75
    assert f'    timeout-minutes: {want_test_to}\n' in tb, os_id
    assert re.search(r'^        shard: \[[^\]]+\]\n', tb, re.M), os_id
    assert 'uses: ./.github/actions/run-vm-test' in tb and f'os: {os_id}\n' in tb, os_id

    assert f'      - vm-image-{os_id}\n' in selftest_block, os_id
    if os_id == 'server2022':
        assert "((inputs.os == '' || inputs.os == 'all' || inputs.os == 'server2022') && needs.vm-image-server2022.result == 'success')" in selftest_block
    else:
        assert f"(inputs.os == '{os_id}' && needs.vm-image-{os_id}.result == 'success')" in selftest_block, os_id
    assert f'      - vm-test-{os_id}\n' in find_block, os_id
    assert f"needs.vm-test-{os_id}.result != 'skipped'" in find_block, os_id

inst_block = job_block('vm-installer-test')
assert '    needs: [changes, vm-image-server2022, build]\n' in inst_block
assert '          - win11-26h2\n' in wf, 'workflow_dispatch inputs.os.options must include win11-26h2'

# Critical-path split & cache ownership contracts.
build_block = job_block('build')
smoke_block = job_block('smoke-test-packages')
assert 'Smoke-test CMake package config' not in build_block and 'Smoke-test Chocolatey package build' not in build_block
assert 'name: dokan-msi-packages' in build_block and 'version: ${{ steps.build.outputs.version }}' in build_block
assert '    needs: [changes, build]\n' in smoke_block
assert 'Smoke-test CMake package config' in smoke_block and 'Smoke-test Chocolatey package build' in smoke_block
assert 'DOKAN_VERSION: ${{ needs.build.outputs.version }}' in smoke_block
tools_block = job_block('build-test-tools')
dt_block = job_block('build-driver-test')
bench_block = job_block('build-bench')
assert re.search(r"\bComponent\s*=\s*'fstest'", tools_block), 'build-test-tools must pass Component = fstest'
tools_saves = re.findall(r'uses:\s*actions/cache/save@[^\n]+\n\s+with:\n\s+path:\s*([^\n]+)', tools_block)
assert '${{ runner.temp }}/fstest-deps' in tools_saves, tools_saves
assert re.search(r"\bComponent\s*=\s*'driver_test'", dt_block), 'build-driver-test must pass Component = driver_test'
dt_saves = re.findall(r'uses:\s*actions/cache/save@[^\n]+\n\s+with:\n\s+path:\s*([^\n]+)', dt_block)
assert dt_block.count('actions/cache/save') == 1 and dt_saves == ['${{ runner.temp }}/driver-test-bin'], dt_saves
assert 'actions/cache/save' not in bench_block and 'build_bench.ps1' in bench_block
assert "needs.changes.outputs.validate == 'true'" in job_block('validate-ci')
assert "needs.changes.outputs.bench == 'true'" in bench_block

# Composite action contracts.
assert "BOOT_ATTEMPT_TIMEOUT: ${{ inputs.os == 'win11-26h2' && '120' || '60' }}" in run_action
assert "GUEST_TEST_TIMEOUT: ${{ inputs.os == 'win11-26h2' && '2400' || '1800' }}" in run_action
for art in ('dokan-test-payload', 'dokan-test-tools', 'dokan-driver-test'):
    assert f'name: {art}\n' in run_action, f'run-vm-test missing artifact {art}'
assert "BOOT_ATTEMPT_TIMEOUT: ${{ env.SELFTEST_OS == 'win11-26h2' && '120' || '60' }}" in wf, 'crash-selftest must give win11-26h2 a 120s boot timeout'
assert "lookup-only: ${{ github.event_name != 'schedule' }}" in prep_action
save_idx = prep_action.index('- name: Save image to cache')
assert "ZSTD_CLEVEL: '9'" in prep_action[save_idx:], 'prepare-vm-image Save image to cache must set ZSTD_CLEVEL=9'

# Behavioral tests for ci-gate Evaluate CI results script.
gate_block = job_block('ci-gate')
jobs_section = wf.split('\njobs:\n', 1)[1]
all_jobs = set(re.findall(r'^  ([A-Za-z0-9_-]+):\r?$', jobs_section, re.M))
gate_needs_m = re.search(r'^    needs:\r?\n((?:      - [^\r\n]+\r?\n)+)', gate_block, re.M)
assert gate_needs_m, 'ci-gate must declare a block-style needs list'
gate_needs = set(re.findall(r'^      - ([A-Za-z0-9_-]+)\r?$', gate_needs_m.group(1), re.M))
assert gate_needs == all_jobs - {'ci-gate'}, f'ci-gate needs mismatch: missing={all_jobs - {"ci-gate"} - gate_needs} extra={gate_needs - all_jobs}'
gate_lines = gate_block.splitlines()
run_idx = next(i for i, l in enumerate(gate_lines) if l.strip() == 'run: |')
run_indent = len(gate_lines[run_idx]) - len(gate_lines[run_idx].lstrip(' '))
gate_body = []
for l in gate_lines[run_idx + 1:]:
    if l.strip() and (len(l) - len(l.lstrip(' '))) <= run_indent:
        break
    gate_body.append(l)
gate_script = textwrap.dedent('\n'.join(gate_body)) + '\n'
subprocess.run(['bash', '-n'], input=gate_script, text=True, check=True)

def run_gate(**overrides: str) -> subprocess.CompletedProcess[str]:
    env = {
        'PATH': os.environ.get('PATH', '/usr/bin:/bin'),
        'LC_ALL': 'C',
        'GITHUB_EVENT_NAME': 'pull_request',
        'VALIDATE_CHANGED': 'false',
        'CODE_CHANGED': 'false',
        'BENCH_CHANGED': 'false',
        'CRASH_SELFTEST': 'none',
        'TARGET_OS': 'all',
        'RES_CHANGES': 'success',
        'RES_VALIDATE': 'skipped',
        'RES_SYS_CORE': 'skipped',
        'RES_BUILD': 'skipped',
        'RES_SMOKE_PACKAGES': 'skipped',
        'RES_BUILD_DEBUG': 'skipped',
        'RES_TOOLS': 'skipped',
        'RES_DRIVER_TEST': 'skipped',
        'RES_BENCH': 'skipped',
        'RES_VM_IMAGE_WIN11_26H2': 'skipped',
        'RES_VM_IMAGE_SERVER2016': 'skipped',
        'RES_VM_IMAGE_SERVER2019': 'skipped',
        'RES_VM_IMAGE_SERVER2022': 'skipped',
        'RES_VM_IMAGE_SERVER2025': 'skipped',
        'RES_VM_TEST_WIN11_26H2': 'skipped',
        'RES_VM_TEST_SERVER2016': 'skipped',
        'RES_VM_TEST_SERVER2019': 'skipped',
        'RES_VM_TEST_SERVER2022': 'skipped',
        'RES_VM_TEST_SERVER2025': 'skipped',
        'RES_VM_INSTALLER': 'skipped',
        'RES_CRASH_SELFTEST': 'skipped',
        'RES_FIND_DUMPS': 'skipped',
        'RES_ANALYZE_DUMPS': 'skipped',
    }
    env.update(overrides)
    return subprocess.run(
        ['bash', '--noprofile', '--norc', '-e', '-u', '-o', 'pipefail', '-c', gate_script],
        env=env, capture_output=True, text=True, timeout=15, check=False,
    )

assert run_gate().returncode == 0
assert run_gate(RES_CHANGES='failure').returncode == 1
assert run_gate(BENCH_CHANGED='').returncode == 1
assert run_gate(VALIDATE_CHANGED='true', RES_VALIDATE='success').returncode == 0
assert run_gate(VALIDATE_CHANGED='true', RES_VALIDATE='skipped').returncode == 1
assert run_gate(VALIDATE_CHANGED='true', RES_VALIDATE='failure').returncode == 1
assert run_gate(VALIDATE_CHANGED='true', BENCH_CHANGED='true', RES_VALIDATE='success', RES_BENCH='success').returncode == 0
assert run_gate(VALIDATE_CHANGED='true', BENCH_CHANGED='true', RES_VALIDATE='success', RES_BENCH='skipped').returncode == 1
all_img_ok = {f'RES_VM_IMAGE_{o.upper().replace("-", "_")}': 'success' for o in oses}
all_test_ok = {f'RES_VM_TEST_{o.upper().replace("-", "_")}': 'success' for o in oses}
full_ok = {
    'VALIDATE_CHANGED': 'true', 'CODE_CHANGED': 'true',
    'RES_VALIDATE': 'success', 'RES_SYS_CORE': 'success', 'RES_BUILD': 'success',
    'RES_SMOKE_PACKAGES': 'success', 'RES_BUILD_DEBUG': 'success',
    'RES_TOOLS': 'success', 'RES_DRIVER_TEST': 'success',
    'RES_VM_INSTALLER': 'success', 'RES_FIND_DUMPS': 'success',
    **all_img_ok, **all_test_ok,
}
assert run_gate(**full_ok).returncode == 0
for missing_key in ('RES_SMOKE_PACKAGES', 'RES_DRIVER_TEST', 'RES_SYS_CORE', 'RES_VM_TEST_WIN11_26H2', 'RES_VM_IMAGE_SERVER2016', 'RES_VM_INSTALLER'):
    assert run_gate(**{**full_ok, missing_key: 'skipped'}).returncode == 1, missing_key
assert run_gate(**{**full_ok, 'RES_FIND_DUMPS': 'failure'}).returncode == 1
# Multi-failure accumulation: report every invalid flag and every failed/skipped job without duplicates.
bad_flags = run_gate(VALIDATE_CHANGED='maybe', CODE_CHANGED='', BENCH_CHANGED='false')
assert bad_flags.returncode == 1
assert "::error::Unexpected changes output 'validate=maybe'" in bad_flags.stdout, bad_flags.stdout
assert "::error::Unexpected changes output 'code='" in bad_flags.stdout, bad_flags.stdout
assert 'Non-code/docs-only' not in bad_flags.stdout, bad_flags.stdout
mixed_fail = run_gate(VALIDATE_CHANGED='true', CODE_CHANGED='', BENCH_CHANGED='false', RES_VALIDATE='failure')
assert mixed_fail.returncode == 1
assert [ln for ln in mixed_fail.stdout.splitlines() if ln.startswith('::error::')] == [
    "::error::Unexpected changes output 'code='",
    "::error::Job 'validate-ci' ended with status 'failure'",
], mixed_fail.stdout
multi_fail = run_gate(**{
    **full_ok,
    'RES_VM_TEST_WIN11_26H2': 'failure',
    'RES_VM_TEST_SERVER2019': 'failure',
    'RES_VM_TEST_SERVER2022': 'cancelled',
    'RES_VM_INSTALLER': 'skipped',
})
assert multi_fail.returncode == 1
err_lines = [ln for ln in multi_fail.stdout.splitlines() if ln.startswith('::error::')]
assert err_lines == [
    "::error::Job 'vm-test-win11-26h2' ended with status 'failure'",
    "::error::Job 'vm-test-server2019' ended with status 'failure'",
    "::error::Job 'vm-test-server2022' ended with status 'cancelled'",
    "::error::Required CI job 'vm-installer-test' did not succeed (skipped)",
], err_lines
assert run_gate(**{**full_ok, 'BENCH_CHANGED': 'true'}).returncode == 1
assert run_gate(**{**full_ok, 'BENCH_CHANGED': 'true', 'RES_BENCH': 'success'}).returncode == 0
# Single-OS dispatch: win11-26h2 does not require other OSes or vm-installer-test.
single_win11 = {
    'GITHUB_EVENT_NAME': 'workflow_dispatch', 'TARGET_OS': 'win11-26h2',
    'VALIDATE_CHANGED': 'true', 'CODE_CHANGED': 'true', 'BENCH_CHANGED': 'true',
    'RES_VALIDATE': 'success', 'RES_BENCH': 'success', 'RES_SYS_CORE': 'success',
    'RES_BUILD': 'success', 'RES_SMOKE_PACKAGES': 'success', 'RES_BUILD_DEBUG': 'success',
    'RES_TOOLS': 'success', 'RES_DRIVER_TEST': 'success',
    'RES_VM_IMAGE_WIN11_26H2': 'success', 'RES_VM_TEST_WIN11_26H2': 'success',
    'RES_FIND_DUMPS': 'success',
}
assert run_gate(**single_win11).returncode == 0
assert run_gate(**{**single_win11, 'TARGET_OS': 'server2022', 'RES_VM_IMAGE_SERVER2022': 'success', 'RES_VM_TEST_SERVER2022': 'success'}).returncode == 1
assert run_gate(**{**single_win11, 'TARGET_OS': 'bogus'}).returncode == 1
# Schedule requires all 5 vm-image-* jobs.
sched_ok = {'GITHUB_EVENT_NAME': 'schedule', 'VALIDATE_CHANGED': 'true', 'CODE_CHANGED': 'true', 'BENCH_CHANGED': 'true', **all_img_ok}
assert run_gate(**sched_ok).returncode == 0
assert run_gate(**{**sched_ok, 'RES_VM_IMAGE_SERVER2025': 'skipped'}).returncode == 1
# crash_selftest checks selected OS (default server2022 when TARGET_OS=all).
selftest_ok = {
    'GITHUB_EVENT_NAME': 'workflow_dispatch', 'CRASH_SELFTEST': 'bugcheck', 'TARGET_OS': 'all',
    'VALIDATE_CHANGED': 'true', 'CODE_CHANGED': 'true', 'BENCH_CHANGED': 'true',
    'RES_BUILD': 'success', 'RES_VM_IMAGE_SERVER2022': 'success',
    'RES_CRASH_SELFTEST': 'success', 'RES_FIND_DUMPS': 'success', 'RES_ANALYZE_DUMPS': 'success',
}
assert run_gate(**selftest_ok).returncode == 0
assert run_gate(**{**selftest_ok, 'RES_ANALYZE_DUMPS': 'skipped'}).returncode == 1
assert run_gate(**{**selftest_ok, 'TARGET_OS': 'win11-26h2'}).returncode == 1
assert run_gate(**{**selftest_ok, 'TARGET_OS': 'win11-26h2', 'RES_VM_IMAGE_SERVER2022': 'skipped', 'RES_VM_IMAGE_WIN11_26H2': 'success'}).returncode == 0
ns = {'u': 'urn:schemas-microsoft-com:unattend'}
for unattend in (
    'scripts/ci/vm/provisioning/autounattend.xml',
    'scripts/ci/vm/os/win11-26h2.autounattend.xml',
):
    with open(unattend, encoding='utf-8') as uf:
        xml_text = uf.read()
    assert '@IMAGE_INDEX@' in xml_text, f'{unattend} missing @IMAGE_INDEX@ placeholder'
    root = ET.fromstring(xml_text.replace('@IMAGE_INDEX@', '1'))
    for elem in root.findall('.//u:RunSynchronousCommand/u:Path', ns):
        assert len(elem.text or '') <= 259, f'{unattend} RunSynchronousCommand/Path exceeds 259 chars: {elem.text}'
    for elem in root.findall('.//u:FirstLogonCommands/u:SynchronousCommand/u:CommandLine', ns):
        assert len(elem.text or '') <= 259, f'{unattend} FirstLogonCommands/CommandLine exceeds 259 chars: {elem.text}'
with open('scripts/ci/vm/os/win11-26h2.autounattend.xml', encoding='utf-8') as uf:
    win11_xml = uf.read()
for key in ('BypassTPMCheck', 'BypassSecureBootCheck', 'BypassCPUCheck'):
    assert key in win11_xml, f'win11-26h2.autounattend.xml missing {key}'
win11_root = ET.fromstring(win11_xml.replace('@IMAGE_INDEX@', '1'))
spec_paths = [
    (e.text or '')
    for e in win11_root.findall("./u:settings[@pass='specialize']//u:RunSynchronousCommand/u:Path", ns)
]
disable_cmds = [p for p in spec_paths if 'extra_provision.ps1 -Phase DisableNetwork' in p]
assert len(disable_cmds) == 1, 'win11-26h2 specialize must invoke extra_provision.ps1 -Phase DisableNetwork once'
assert disable_cmds[0].endswith('& exit /b 0"'), f'win11-26h2 DisableNetwork must end with & exit /b 0: {disable_cmds[0]}'
assert all('COM1:' not in p for p in spec_paths), 'win11-26h2 specialize must not write to COM1: (breaks OOBE screenshot stall check)'
first_logon = [
    (int(cmd.findtext('u:Order', namespaces=ns)), cmd.findtext('u:CommandLine', default='', namespaces=ns))
    for cmd in win11_root.findall("./u:settings[@pass='oobeSystem']//u:FirstLogonCommands/u:SynchronousCommand", ns)
]
assert len(first_logon) == 1, f'win11-26h2 FirstLogonCommands must use one sequential command: {first_logon}'
fl_cmd = first_logon[0][1]
enable_pos = fl_cmd.find('extra_provision.ps1 -Phase EnableNetwork > COM1: 2>&1')
prov_pos = fl_cmd.find('& call %i:\\run_provisioning.cmd %i:')
assert enable_pos != -1 and prov_pos != -1 and enable_pos < prov_pos and '&& call' not in fl_cmd, (
    f'win11-26h2 FirstLogonCommands must run EnableNetwork, release COM1:, then unconditionally call run_provisioning.cmd: {fl_cmd}'
)
assert "SELFTEST_OS: ${{ (inputs.os != '' && inputs.os != 'all') && inputs.os || 'server2022' }}" in wf
assert 'image_cache_key.sh "$SELFTEST_OS"' in wf
assert 'image_cache_key.sh server2022' in wf  # vm-installer-test only
assert wf.count('image_cache_key.sh server2022') == 1, 'crash-selftest must not hardcode server2022'
assert wf.count('!${{ runner.temp }}/vm-results/MINIDUMP.DMP.7z') == 2 and run_action.count('!${{ runner.temp }}/vm-results/MINIDUMP.DMP.7z') == 1, 'vm-logs uploads must exclude MINIDUMP.DMP.7z'
assert wf.count('for dump_archive in MEMORY.DMP.7z MINIDUMP.DMP.7z; do') == 2 and run_action.count('for dump_archive in MEMORY.DMP.7z MINIDUMP.DMP.7z; do') == 1, 'all 3 VM runners must stage MINIDUMP.DMP.7z'
with open('scripts/ci/vm/run_guest_tests.ps1', encoding='utf-8') as f:
    guest_ps = f.read()
assert "'AlwaysKeepMemoryDump' -Type DWord -Value 1" in guest_ps, 'run_guest_tests.ps1 must set AlwaysKeepMemoryDump=1'
PY

# 3k. Missing MEMORY.DMP with a fallback minidump after system_reset collects MINIDUMP.DMP.7z,
# logs missing-dump diagnostics, preserves the missing-MEMORY.DMP error, and fails the shard.
if [[ $rc_3k -eq 0 ]]; then
  echo "FAIL (3k): expected non-zero exit when only a fallback minidump is collected" >&2
  cat "$OUT_3K" >&2
  exit 1
fi
[[ ! -e "$RES_3K/MEMORY.DMP.7z" && -s "$RES_3K/MINIDUMP.DMP.7z" ]] || {
  echo "FAIL (3k): expected MINIDUMP.DMP.7z without MEMORY.DMP.7z" >&2
  cat "$OUT_3K" >&2
  exit 1
}
[[ -f "$STATE_3K/missing_dump_diag_ran" ]] || {
  echo "FAIL (3k): expected missing-dump diagnostics when MEMORY.DMP is absent" >&2
  cat "$OUT_3K" >&2
  exit 1
}
for diag_cmd in \
    'Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force; & C:\ci\collect_guest_diagnostics.ps1 -MissingDumpOnly' \
    "Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force; & C:\\ci\\collect_guest_diagnostics.ps1 -SinceBootUtc '2026-11-27T19:00:00.0000000Z'"; do
  grep -Fxq "$diag_cmd" "$STATE_3K/diag_cmds" || {
    echo "FAIL (3k): expected process-scoped ExecutionPolicy Bypass on '$diag_cmd'" >&2
    cat "$STATE_3K/diag_cmds" >&2
    exit 1
  }
done
for expected in \
    "MINIDUMP.DMP.7z:" \
    "121326-5703-01.dmp" \
    "guest required system_reset recovery but Windows wrote no MEMORY.DMP." \
    "Provider=volmgr :: stub" \
    "Crash dump collected:  false" \
    "Minidump collected:    true"; do
  grep -Fq "$expected" "$OUT_3K" || {
    echo "FAIL (3k): output missing '$expected'" >&2
    cat "$OUT_3K" >&2
    exit 1
  }
done

# 3l. simulate=bugcheck still fails when only a fallback minidump is present (never masks missing
# MEMORY.DMP), while still collecting MINIDUMP.DMP.7z and logging missing-dump diagnostics.
if [[ $rc_3l -eq 0 ]]; then
  echo "FAIL (3l): expected simulate=bugcheck to fail when only a minidump was collected" >&2
  cat "$OUT_3L" >&2
  exit 1
fi
[[ ! -e "$RES_3L/MEMORY.DMP.7z" && -s "$RES_3L/MINIDUMP.DMP.7z" && -f "$STATE_3L/missing_dump_diag_ran" ]] || {
  echo "FAIL (3l): expected MINIDUMP.DMP.7z and missing-dump diagnostics on self-test" >&2
  cat "$OUT_3L" >&2
  exit 1
}
grep -Fq 'Minidump collected:    true' "$OUT_3L" || {
  echo "FAIL (3l): output missing Minidump collected: true" >&2
  cat "$OUT_3L" >&2
  exit 1
}
[[ ! -e "$RES_3L/boot-stall-diag.txt" ]] || {
  echo "FAIL (3l): unexpected boot-stall-diag.txt on clean-reboot minidump case" >&2
  exit 1
}
assert_mock_host_kvm_diag "3l" "$OUT_3L" 1

# 3m. Unsafe minidump filename from the guest is rejected before calling scp.
if [[ $rc_3m -eq 0 ]]; then
  echo "FAIL (3m): expected non-zero exit when minidump filename is rejected" >&2
  exit 1
fi
[[ ! -e "$RES_3M/MINIDUMP.DMP.7z" && ! -e "$STATE_3M/scp_minidump_srcs" && -f "$STATE_3M/missing_dump_diag_ran" ]] || {
  echo "FAIL (3m): expected unsafe minidump name to be skipped without invoking scp" >&2
  cat "$OUT_3M" >&2
  exit 1
}

# 3n. When MEMORY.DMP exists (dump_rc=42) but scp fails, falls back to MINIDUMP.DMP.7z and logs
# missing-dump diagnostics without falsely claiming Windows wrote no MEMORY.DMP.
if [[ $rc_3n -eq 0 ]]; then
  echo "FAIL (3n): expected non-zero exit when MEMORY.DMP scp fails" >&2
  cat "$OUT_3N" >&2
  exit 1
fi
[[ ! -e "$RES_3N/MEMORY.DMP.7z" && -s "$RES_3N/MINIDUMP.DMP.7z" && -f "$STATE_3N/missing_dump_diag_ran" ]] || {
  echo "FAIL (3n): expected fallback MINIDUMP.DMP.7z and diagnostics after MEMORY.DMP scp failure" >&2
  cat "$OUT_3N" >&2
  exit 1
}
if grep -Fq 'Windows wrote no MEMORY.DMP.' "$OUT_3N"; then
  echo "FAIL (3n): must not claim Windows wrote no MEMORY.DMP when dump_rc=42" >&2
  cat "$OUT_3N" >&2
  exit 1
fi

# 3o. Spontaneous guest crash with clean reboot (HV crash MSR + MEMORY.DMP, no SSH stall or NMI)
# logs host KVM diagnostics once to stdout and records them in guest_diagnostics.txt without
# creating boot-stall-diag.txt or querying the QEMU monitor.
if [[ $rc_3o -eq 0 ]]; then
  echo "FAIL (3o): expected non-zero exit after spontaneous guest crash" >&2
  cat "$OUT_3O" >&2
  exit 1
fi
[[ -s "$RES_3O/MEMORY.DMP.7z" && -s "$RES_3O/guest_diagnostics.txt" ]] || {
  echo "FAIL (3o): expected MEMORY.DMP.7z and guest_diagnostics.txt" >&2
  cat "$OUT_3O" >&2
  exit 1
}
[[ ! -e "$RES_3O/boot-stall-diag.txt" && ! -e "$STATE_3O/nmi_sent" && ! -e "$STATE_3O/reset_count" && ! -e "$STATE_3O/monitor_cmds" ]] || {
  echo "FAIL (3o): expected no boot-stall-diag.txt, NMI, system_reset, or monitor commands on clean reboot" >&2
  cat "$OUT_3O" >&2
  exit 1
}
grep -Fq 'HV crash parameters: (0xc4 0x120010 0x0 0x0 0x0)' "$OUT_3O" || {
  echo "FAIL (3o): missing HV crash parameters output on spontaneous crash" >&2
  cat "$OUT_3O" >&2
  exit 1
}
assert_mock_host_kvm_diag "3o" "$OUT_3O" 1
assert_mock_host_kvm_diag "3o-diag" "$RES_3O/guest_diagnostics.txt" 0

# 3p. Dumpless bugcheck reported only via WER Event 1001 (no HV crash MSR entry, dump_rc=0)
# still logs host KVM diagnostics once and records them in guest_diagnostics.txt.
if [[ $rc_3p -eq 0 ]]; then
  echo "FAIL (3p): expected non-zero exit after dumpless bugcheck" >&2
  cat "$OUT_3P" >&2
  exit 1
fi
[[ ! -e "$RES_3P/boot-stall-diag.txt" && ! -e "$RES_3P/MEMORY.DMP.7z" && ! -e "$RES_3P/MINIDUMP.DMP.7z" ]] || {
  echo "FAIL (3p): expected no boot-stall-diag.txt or dump archives" >&2
  cat "$OUT_3P" >&2
  exit 1
}
[[ -s "$RES_3P/guest_diagnostics.txt" ]] || {
  echo "FAIL (3p): expected guest_diagnostics.txt" >&2
  cat "$OUT_3P" >&2
  exit 1
}
assert_mock_host_kvm_diag "3p" "$OUT_3P" 1
assert_mock_host_kvm_diag "3p-diag" "$RES_3P/guest_diagnostics.txt" 0
if [[ $EUID -ne 0 ]]; then
  chmod 600 "$MOCK_KVM_AMD/parameters/restricted"
fi

echo "run_vm_tests.sh boot retry, idle watchdog, crash reset recovery, installer shard, & monitor stall diagnostics unit tests passed."

echo "=== 4. image_cache_key.sh determinism & independence from common.sh ==="
KEY_COPY="$WORK_DIR/repo-copy"
mkdir -p "$KEY_COPY/scripts/ci/vm" "$KEY_COPY/scripts" "$KEY_COPY/cert"
cp -r scripts/ci/vm/os scripts/ci/vm/provisioning "$KEY_COPY/scripts/ci/vm/"
cp scripts/ci/vm/image_cache_key.sh scripts/ci/vm/bake_image.sh scripts/ci/vm/os_env.sh scripts/ci/vm/vm_identity.sh scripts/ci/vm/common.sh "$KEY_COPY/scripts/ci/vm/"
cp scripts/install_wlk_ifstest.ps1 "$KEY_COPY/scripts/"
cp cert/DokanCA.cer "$KEY_COPY/cert/"
key_before="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
echo "# runtime-only comment" >> "$KEY_COPY/scripts/ci/vm/common.sh"
key_after_common="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
if [[ "$key_before" != "$key_after_common" ]]; then
  echo "FAIL (4): image_cache_key.sh changed when runtime-only common.sh changed ($key_before vs $key_after_common)" >&2
  exit 1
fi
echo "# provisioning change" >> "$KEY_COPY/scripts/ci/vm/provisioning/provision_guest.ps1"
key_after_prov="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
if [[ "$key_before" == "$key_after_prov" ]]; then
  echo "FAIL (4): image_cache_key.sh did not change when provisioning/provision_guest.ps1 changed" >&2
  exit 1
fi
echo "# os_env default change" >> "$KEY_COPY/scripts/ci/vm/os_env.sh"
key_after_os_env="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
if [[ "$key_after_prov" == "$key_after_os_env" ]]; then
  echo "FAIL (4): image_cache_key.sh did not change when os_env.sh changed" >&2
  exit 1
fi
echo "# vm_identity change" >> "$KEY_COPY/scripts/ci/vm/vm_identity.sh"
key_after_vm_id="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
if [[ "$key_after_os_env" == "$key_after_vm_id" ]]; then
  echo "FAIL (4): image_cache_key.sh did not change when vm_identity.sh changed" >&2
  exit 1
fi
key_2016_before="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2016)"
key_2019_before="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2019)"
key_2022_before="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
key_2025_before="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2025)"
key_win11_before="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" win11-26h2)"
# Caller env vars must not spoof per-OS unattend or extra provisioning paths.
key_2022_spoof="$(UNATTEND_FILE="os/win11-26h2.autounattend.xml" EXTRA_PROVISION_SCRIPT="os/win11-26h2.provision.ps1" "$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
if [[ "$key_2022_before" != "$key_2022_spoof" ]]; then
  echo "FAIL (4): caller env vars altered image_cache_key.sh output for server2022" >&2
  exit 1
fi
echo "# per-OS verifier tweak" >> "$KEY_COPY/scripts/ci/vm/os/server2022.env"
key_2016_after="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2016)"
key_2019_after="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2019)"
key_2022_after="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2022)"
key_2025_after="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2025)"
key_win11_after="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" win11-26h2)"
if [[ "$key_2022_before" == "$key_2022_after" ]]; then
  echo "FAIL (4): image_cache_key.sh did not change for server2022 when os/server2022.env changed" >&2
  exit 1
fi
if [[ "$key_2016_before" != "$key_2016_after" || "$key_2019_before" != "$key_2019_after" || "$key_2025_before" != "$key_2025_after" || "$key_win11_before" != "$key_win11_after" ]]; then
  echo "FAIL (4): editing os/server2022.env unexpectedly invalidated another OS cache key" >&2
  exit 1
fi
# Editing win11-26h2's unattend or extra provisioning script invalidates only win11-26h2.
echo "<!-- win11 tweak -->" >> "$KEY_COPY/scripts/ci/vm/os/win11-26h2.autounattend.xml"
key_win11_unattend="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" win11-26h2)"
if [[ "$key_win11_unattend" == "$key_win11_after" ]]; then
  echo "FAIL (4): editing win11-26h2.autounattend.xml did not invalidate win11-26h2 cache key" >&2
  exit 1
fi
echo "# win11 extra tweak" >> "$KEY_COPY/scripts/ci/vm/os/win11-26h2.provision.ps1"
key_win11_extra="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" win11-26h2)"
if [[ "$key_win11_extra" == "$key_win11_unattend" ]]; then
  echo "FAIL (4): editing win11-26h2.provision.ps1 did not invalidate win11-26h2 cache key" >&2
  exit 1
fi
for pair in "server2016:$key_2016_after" "server2019:$key_2019_after" "server2022:$key_2022_after" "server2025:$key_2025_after"; do
  os_name="${pair%%:*}"
  os_prev="${pair#*:}"
  if [[ "$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" "$os_name")" != "$os_prev" ]]; then
    echo "FAIL (4): editing win11-26h2 files unexpectedly invalidated $os_name cache key" >&2
    exit 1
  fi
done
# Editing server2016's extra provisioning script invalidates only server2016.
echo "# server2016 extra tweak" >> "$KEY_COPY/scripts/ci/vm/os/server2016.provision.ps1"
key_2016_extra="$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2016)"
if [[ "$key_2016_extra" == "$key_2016_after" ]]; then
  echo "FAIL (4): editing server2016.provision.ps1 did not invalidate server2016 cache key" >&2
  exit 1
fi
for pair in "server2019:$key_2019_after" "server2022:$key_2022_after" "server2025:$key_2025_after" "win11-26h2:$key_win11_extra"; do
  os_name="${pair%%:*}"
  os_prev="${pair#*:}"
  if [[ "$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" "$os_name")" != "$os_prev" ]]; then
    echo "FAIL (4): editing server2016.provision.ps1 unexpectedly invalidated $os_name cache key" >&2
    exit 1
  fi
done
# Editing the default Server autounattend.xml invalidates Server images, not win11-26h2.
echo "<!-- server tweak -->" >> "$KEY_COPY/scripts/ci/vm/provisioning/autounattend.xml"
if [[ "$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" server2025)" == "$key_2025_after" ]]; then
  echo "FAIL (4): editing provisioning/autounattend.xml did not invalidate server2025 cache key" >&2
  exit 1
fi
if [[ "$("$KEY_COPY/scripts/ci/vm/image_cache_key.sh" win11-26h2)" != "$key_win11_extra" ]]; then
  echo "FAIL (4): editing provisioning/autounattend.xml unexpectedly invalidated win11-26h2 cache key" >&2
  exit 1
fi
# Reject traversal, absolute, missing, and symlinked UNATTEND_FILE / EXTRA_PROVISION_SCRIPT.
ln -s "$KEY_COPY/scripts/ci/vm/provisioning/autounattend.xml" "$KEY_COPY/scripts/ci/vm/os/link.xml"
ln -s "$KEY_COPY/scripts/ci/vm/provisioning" "$KEY_COPY/scripts/ci/vm/os/linkdir"
# shellcheck disable=SC2016 # intentional literal $(id) rejection test
for bad_line in \
    'UNATTEND_FILE="../README.md"' \
    'UNATTEND_FILE="/etc/passwd"' \
    'UNATTEND_FILE="os/missing.xml"' \
    'UNATTEND_FILE="os/link.xml"' \
    'UNATTEND_FILE="os/linkdir/autounattend.xml"' \
    'EXTRA_PROVISION_SCRIPT="../README.md"' \
    'EXTRA_PROVISION_SCRIPT="os/missing.ps1"' \
    'UNATTEND_FILE="os/unterminated.xml' \
    $'DISK_SIZE = "64G"\nINSTALL_TIMEOUT=1500' \
    'DISK_SIZE="$(id)"' \
    'PATH="/tmp"'; do
  cp "$KEY_COPY/scripts/ci/vm/os/server2025.env" "$KEY_COPY/scripts/ci/vm/os/badcfg.env"
  printf '%s\n' "$bad_line" >> "$KEY_COPY/scripts/ci/vm/os/badcfg.env"
  rc_bad_key=0
  "$KEY_COPY/scripts/ci/vm/image_cache_key.sh" badcfg >/dev/null 2>&1 || rc_bad_key=$?
  if [[ $rc_bad_key -ne 2 ]]; then
    echo "FAIL (4): image_cache_key.sh expected exit 2 for $bad_line, got $rc_bad_key" >&2
    exit 1
  fi
done
rm -f "$KEY_COPY/scripts/ci/vm/os/badcfg.env" "$KEY_COPY/scripts/ci/vm/os/link.xml" "$KEY_COPY/scripts/ci/vm/os/linkdir"
echo "image_cache_key.sh unit tests passed."

echo "=== 4b. bake_image.sh per-OS config validation, seed staging & cleanup ==="
BAKE_TEST_DIR="$WORK_DIR/bake-test"
BAKE_BIN="$BAKE_TEST_DIR/bin"
mkdir -p "$BAKE_BIN"
cat <<'STUB' > "$BAKE_BIN/lscpu"
#!/usr/bin/env bash
echo "Model name:             AMD EPYC 7763 64-Core Processor"
STUB
cat <<'STUB' > "$BAKE_BIN/curl"
#!/usr/bin/env bash
out=""
while [[ $# -gt 0 ]]; do
  if [[ "$1" == "-o" ]]; then out="$2"; shift 2; else shift; fi
done
if [[ "$out" == *windows.iso ]]; then
  truncate -s 2147483648 "$out"
  printf 'CD001' | dd of="$out" bs=1 seek=32769 conv=notrunc status=none
else
  printf 'stub-zip' > "$out"
fi
STUB
cat <<'STUB' > "$BAKE_BIN/sha256sum"
#!/usr/bin/env bash
if [[ "${1:-}" == "--check" ]]; then cat >/dev/null; exit 0; fi
printf '%064d  %s\n' 0 "${1:-}"
STUB
cat <<'STUB' > "$BAKE_BIN/ssh-keygen"
#!/usr/bin/env bash
out=""
while [[ $# -gt 0 ]]; do
  if [[ "$1" == "-f" ]]; then out="$2"; shift 2; else shift; fi
done
printf 'priv' > "$out"
printf 'pub' > "${out}.pub"
STUB
cat <<'STUB' > "$BAKE_BIN/xmllint"
#!/usr/bin/env bash
python3 -B -c 'import sys, xml.etree.ElementTree as ET; ET.parse(sys.argv[1])' "${@: -1}"
STUB
cat <<'STUB' > "$BAKE_BIN/genisoimage"
#!/usr/bin/env bash
out=""
seed_dir="${@: -1}"
while [[ $# -gt 0 ]]; do
  if [[ "$1" == "-o" ]]; then out="$2"; shift 2; else shift; fi
done
(cd "$seed_dir" && find . -type f | LC_ALL=C sort) > "$BAKE_MOCK_STATE/seed_files"
cp "$seed_dir/autounattend.xml" "$BAKE_MOCK_STATE/autounattend.xml"
printf 'seed-iso' > "$out"
STUB
cat <<'STUB' > "$BAKE_BIN/qemu-img"
#!/usr/bin/env bash
printf '%s\n' "$*" >> "$BAKE_MOCK_STATE/qemu_img_calls"
if [[ "$1" == "create" ]]; then
  printf 'install-disk' > "${@: -2:1}"
elif [[ "$1" == "convert" ]]; then
  printf 'base-disk' > "${@: -1}"
  if [[ "${BAKE_FAIL_CONVERT:-0}" == "1" ]]; then exit 1; fi
fi
STUB
cat <<'STUB' > "$BAKE_BIN/qemu-system-x86_64"
#!/usr/bin/env bash
printf '%s\n' "$@" > "$BAKE_MOCK_STATE/qemu_args"
serial=""
prev=""
for arg in "$@"; do
  if [[ "$prev" == "-serial" ]]; then serial="${arg#file:}"; fi
  prev="$arg"
done
diag_dir="$(dirname "$serial")/diag"
printf 'ppm' > "$diag_dir/screen-001.ppm"
if [[ "${BAKE_FAIL_QEMU:-0}" == "1" ]]; then
  printf 'PROVISIONING_FAILED: stub\n' > "$serial"
  exit 1
fi
printf 'PROVISIONING_SUCCEEDED\n' > "$serial"
STUB
chmod +x "$BAKE_BIN"/*

# Invalid DISK_SIZE / INSTALL_TIMEOUT / IMAGE_INDEX / UNATTEND_FILE exit 2 before downloading.
# shellcheck disable=SC2016 # intentional literal $(id) rejection test
for bad_line in \
    'DISK_SIZE="0G"' \
    'DISK_SIZE="64X"' \
    'INSTALL_TIMEOUT="0"' \
    'INSTALL_TIMEOUT="30m"' \
    'IMAGE_INDEX="0"' \
    'IMAGE_INDEX="1/foo"' \
    'UNATTEND_FILE="../README.md"' \
    'UNATTEND_FILE="os/unterminated.xml' \
    $'DISK_SIZE = "64G"\nINSTALL_TIMEOUT=1500' \
    'DISK_SIZE="$(id)"' \
    'PATH="/tmp"'; do
  cp "$KEY_COPY/scripts/ci/vm/os/server2025.env" "$KEY_COPY/scripts/ci/vm/os/badbake.env"
  printf '%s\n' "$bad_line" >> "$KEY_COPY/scripts/ci/vm/os/badbake.env"
  rc_bad_bake=0
  PATH="$BAKE_BIN:$PATH" RUNNER_TEMP="$BAKE_TEST_DIR/rt-bad" \
    "$KEY_COPY/scripts/ci/vm/bake_image.sh" badbake "$BAKE_TEST_DIR/out-bad" >/dev/null 2>&1 || rc_bad_bake=$?
  if [[ $rc_bad_bake -ne 2 ]]; then
    echo "FAIL (4b): bake_image.sh expected exit 2 for $bad_line, got $rc_bad_bake" >&2
    exit 1
  fi
done
rm -f "$KEY_COPY/scripts/ci/vm/os/badbake.env"

# Launch the 4 mock bake_image.sh runs concurrently (disjoint state/RUNNER_TEMP/output dirs).
BAKE_S1="$BAKE_TEST_DIR/state-win11"
BAKE_RT1="$BAKE_TEST_DIR/rt-win11"
BAKE_OUT1="$BAKE_TEST_DIR/out-win11"
BAKE_S2="$BAKE_TEST_DIR/state-2025"
BAKE_RT2="$BAKE_TEST_DIR/rt-2025"
BAKE_OUT2="$BAKE_TEST_DIR/out-2025"
BAKE_SF_Q="$BAKE_TEST_DIR/state-fail-qemu"
BAKE_RTF_Q="$BAKE_TEST_DIR/rt-fail-qemu"
BAKE_OUTF_Q="$BAKE_TEST_DIR/out-fail-qemu"
BAKE_SF_C="$BAKE_TEST_DIR/state-fail-convert"
BAKE_RTF_C="$BAKE_TEST_DIR/rt-fail-convert"
BAKE_OUTF_C="$BAKE_TEST_DIR/out-fail-convert"
mkdir -p "$BAKE_S1" "$BAKE_RT1" "$BAKE_S2" "$BAKE_RT2" "$BAKE_SF_Q" "$BAKE_RTF_Q" "$BAKE_SF_C" "$BAKE_RTF_C"

PATH="$BAKE_BIN:$PATH" BAKE_MOCK_STATE="$BAKE_S1" RUNNER_TEMP="$BAKE_RT1" \
  ./scripts/ci/vm/bake_image.sh win11-26h2 "$BAKE_OUT1" > "$BAKE_TEST_DIR/win11.log" 2>&1 &
pid_b1=$!
PATH="$BAKE_BIN:$PATH" BAKE_MOCK_STATE="$BAKE_S2" RUNNER_TEMP="$BAKE_RT2" DISK_SIZE="99G" INSTALL_TIMEOUT="9999" \
  ./scripts/ci/vm/bake_image.sh server2025 "$BAKE_OUT2" > "$BAKE_TEST_DIR/2025.log" 2>&1 &
pid_b2=$!
PATH="$BAKE_BIN:$PATH" BAKE_MOCK_STATE="$BAKE_SF_Q" RUNNER_TEMP="$BAKE_RTF_Q" BAKE_FAIL_QEMU=1 \
  ./scripts/ci/vm/bake_image.sh win11-26h2 "$BAKE_OUTF_Q" > "$BAKE_TEST_DIR/fail-qemu.log" 2>&1 &
pid_bf_q=$!
PATH="$BAKE_BIN:$PATH" BAKE_MOCK_STATE="$BAKE_SF_C" RUNNER_TEMP="$BAKE_RTF_C" BAKE_FAIL_CONVERT=1 \
  ./scripts/ci/vm/bake_image.sh win11-26h2 "$BAKE_OUTF_C" > "$BAKE_TEST_DIR/fail-convert.log" 2>&1 &
pid_bf_c=$!

rc_b1=0; wait "$pid_b1" || rc_b1=$?
rc_b2=0; wait "$pid_b2" || rc_b2=$?
rc_bf_q=0; wait "$pid_bf_q" || rc_bf_q=$?
rc_bf_c=0; wait "$pid_bf_c" || rc_bf_c=$?

# Success path for win11-26h2: 64G disk, Win11 unattend, extra_provision.ps1, df -h logged, WORK_DIR removed.
if [[ $rc_b1 -ne 0 ]]; then
  echo "FAIL (4b): win11-26h2 bake_image.sh failed (rc=$rc_b1)" >&2
  cat "$BAKE_TEST_DIR/win11.log" >&2
  exit 1
fi
grep -Fq 'install.qcow2 64G' "$BAKE_S1/qemu_img_calls" || { echo "FAIL (4b): win11-26h2 did not use 64G disk" >&2; exit 1; }
grep -Fq 'install_timeout=2100s' "$BAKE_TEST_DIR/win11.log" || { echo "FAIL (4b): win11-26h2 did not use 2100s install timeout" >&2; exit 1; }
grep -Fxq './extra_provision.ps1' "$BAKE_S1/seed_files" || { echo "FAIL (4b): win11-26h2 missing extra_provision.ps1" >&2; exit 1; }
grep -Fq 'BypassTPMCheck' "$BAKE_S1/autounattend.xml" || { echo "FAIL (4b): win11-26h2 did not stage Win11 unattend" >&2; exit 1; }
grep -Fq 'Host disk usage (before compaction)' "$BAKE_TEST_DIR/win11.log" || { echo "FAIL (4b): missing df -h log" >&2; exit 1; }
[[ -s "$BAKE_OUT1/base.qcow2" && -s "$BAKE_OUT1/id_ed25519" && -s "$BAKE_OUT1/vm_uuid" && ! -e "$BAKE_OUT1/base.qcow2.tmp" && ! -e "$BAKE_RT1/vm-bake-win11-26h2" ]] || {
  echo "FAIL (4b): win11-26h2 success left temp files or missed outputs" >&2
  exit 1
}
bake_uuid1="$(cat "$BAKE_OUT1/vm_uuid")"
grep -Fxq "$bake_uuid1" "$BAKE_S1/qemu_args" || { echo "FAIL (4b): win11-26h2 QEMU did not receive vm_uuid" >&2; exit 1; }
grep -Fq 'type=1,manufacturer=DokanCI,product=DokanCI-Q35,' "$BAKE_S1/qemu_args" || { echo "FAIL (4b): win11-26h2 QEMU missing SMBIOS type=1" >&2; exit 1; }
grep -Fq ',serial=DKD' "$BAKE_S1/qemu_args" || { echo "FAIL (4b): win11-26h2 QEMU missing ide-hd serial" >&2; exit 1; }
grep -Fq 'e1000e,netdev=net0,mac=52:54:00:' "$BAKE_S1/qemu_args" || { echo "FAIL (4b): win11-26h2 QEMU missing e1000e mac" >&2; exit 1; }
if grep -Fq "$bake_uuid1" "$BAKE_TEST_DIR/win11.log"; then
  echo "FAIL (4b): bake_image.sh must log only the vm_uuid prefix, not the full UUID" >&2
  exit 1
fi

# Success path for server2025: defaults to 20G disk, no extra_provision.ps1, ignores caller DISK_SIZE.
if [[ $rc_b2 -ne 0 ]]; then
  echo "FAIL (4b): server2025 bake_image.sh failed (rc=$rc_b2)" >&2
  cat "$BAKE_TEST_DIR/2025.log" >&2
  exit 1
fi
grep -Fq 'install.qcow2 20G' "$BAKE_S2/qemu_img_calls" || { echo "FAIL (4b): server2025 did not default to 20G disk" >&2; exit 1; }
grep -Fq 'install_timeout=1200s' "$BAKE_TEST_DIR/2025.log" || { echo "FAIL (4b): server2025 did not default to 1200s install timeout" >&2; exit 1; }
if grep -Fxq './extra_provision.ps1' "$BAKE_S2/seed_files"; then
  echo "FAIL (4b): server2025 unexpectedly staged extra_provision.ps1" >&2
  exit 1
fi
[[ -s "$BAKE_OUT2/vm_uuid" && "$(cat "$BAKE_OUT2/vm_uuid")" != "$bake_uuid1" ]] || {
  echo "FAIL (4b): expected distinct per-image vm_uuid across bakes" >&2
  exit 1
}

# Failure paths (QEMU failure and qemu-img convert failure): drop large temp files & partial outputs, keep serial.log + diag/.
for fail_spec in "qemu:$rc_bf_q:$BAKE_RTF_Q:$BAKE_OUTF_Q" "convert:$rc_bf_c:$BAKE_RTF_C:$BAKE_OUTF_C"; do
  IFS=: read -r fail_mode rc_bf BAKE_RTF BAKE_OUTF <<< "$fail_spec"
  if [[ $rc_bf -eq 0 ]]; then
    echo "FAIL (4b): expected non-zero exit on $fail_mode failure" >&2
    exit 1
  fi
  bw="$BAKE_RTF/vm-bake-win11-26h2"
  for gone in windows.iso seed.iso install.qcow2 OpenSSH-Win64.zip seed verifier_config.env id_ed25519 id_ed25519.pub vm_uuid; do
    if [[ -e "$bw/$gone" ]]; then
      echo "FAIL (4b): $fail_mode failure left $gone behind" >&2
      exit 1
    fi
  done
  [[ -s "$bw/serial.log" && -s "$bw/diag/screen-001.ppm" ]] || {
    echo "FAIL (4b): $fail_mode failure did not preserve serial.log and diag/" >&2
    exit 1
  }
  [[ ! -e "$BAKE_OUTF/base.qcow2" && ! -e "$BAKE_OUTF/base.qcow2.tmp" && ! -e "$BAKE_OUTF/id_ed25519" && ! -e "$BAKE_OUTF/vm_uuid" ]] || {
    echo "FAIL (4b): $fail_mode failure left partial output in OUT_DIR" >&2
    exit 1
  }
done
echo "bake_image.sh unit tests passed."

echo "=== 4c. setup-qemu-kvm/action.yml apt-get timeout & retry tests ==="
python3 -B - <<'PY'
import json
import os
import stat
import subprocess
import tempfile
import textwrap

with open('.github/actions/setup-qemu-kvm/action.yml', encoding='utf-8') as f:
    lines = f.read().splitlines()

step_idx = next(i for i, l in enumerate(lines) if l.strip() == '- name: Install QEMU and helper tools')
run_idx = next(i for i in range(step_idx + 1, len(lines)) if lines[i].strip() == 'run: |')
run_indent = len(lines[run_idx]) - len(lines[run_idx].lstrip(' '))
body = []
for line in lines[run_idx + 1:]:
    if line.strip() and (len(line) - len(line.lstrip(' '))) <= run_indent:
        break
    body.append(line)
script = textwrap.dedent('\n'.join(body)) + '\n'
subprocess.run(['bash', '-n'], input=script, text=True, check=True)

sudo_stub = textwrap.dedent("""\
    #!/usr/bin/env python3
    import json
    import os
    import sys

    args = sys.argv[1:]
    if args and args[0] == 'tee':
        sys.stdin.read()
    state = os.environ['MOCK_APT_DIR']
    with open(os.path.join(state, 'sudo.jsonl'), 'a', encoding='utf-8') as f:
        f.write(json.dumps(args) + '\\n')
    with open(os.path.join(state, 'cfg.json'), encoding='utf-8') as f:
        cfg = json.load(f)
    kind = ''
    if 'apt-get' in args and 'update' in args:
        kind = 'update'
    elif 'apt-get' in args and '--download-only' in args:
        kind = 'download'
    elif 'apt-get' in args and '--no-download' in args:
        kind = 'install'
    if kind:
        cnt_path = os.path.join(state, f'cnt_{kind}')
        cnt = int(open(cnt_path, encoding='utf-8').read()) if os.path.exists(cnt_path) else 0
        cnt += 1
        with open(cnt_path, 'w', encoding='utf-8') as f:
            f.write(str(cnt))
        rcs = cfg.get(kind, [])
        if cnt <= len(rcs):
            sys.exit(rcs[cnt - 1])
    sys.exit(0)
""")


def run_case(mode: str, cfg: dict[str, list[int]]):
    with tempfile.TemporaryDirectory() as tmp:
        bin_dir = os.path.join(tmp, 'bin')
        os.makedirs(bin_dir)
        for name, content in (
            ('sudo', sudo_stub),
            ('sleep', '#!/usr/bin/env bash\nexit 0\n'),
        ):
            p = os.path.join(bin_dir, name)
            with open(p, 'w', encoding='utf-8') as f:
                f.write(content)
            os.chmod(p, os.stat(p).st_mode | stat.S_IXUSR)
        with open(os.path.join(tmp, 'cfg.json'), 'w', encoding='utf-8') as f:
            json.dump(cfg, f)
        sudo_path = os.path.join(bin_dir, 'sudo')
        sleep_path = os.path.join(bin_dir, 'sleep')
        # Pass a minimal environment (no inherited BASH_FUNC_*, BASH_ENV, or ENV)
        # and verify sudo/sleep resolve to the exact stubs before executing the
        # extracted APT step on a developer's machine.
        env = {
            'PATH': bin_dir + os.pathsep + os.environ.get('PATH', '/usr/bin:/bin'),
            'HOME': tmp,
            'LC_ALL': 'C',
            'MOCK_APT_DIR': tmp,
            'MODE': mode,
            'EXPECTED_SUDO': sudo_path,
            'EXPECTED_SLEEP': sleep_path,
        }
        guard = (
            'unset -f sudo sleep 2>/dev/null || true\n'
            '[[ "$(type -t sudo)" == "file" && "$(command -v sudo)" == "$EXPECTED_SUDO" ]] '
            '|| { echo "sudo did not resolve to stub" >&2; exit 98; }\n'
            '[[ "$(type -t sleep)" == "file" && "$(command -v sleep)" == "$EXPECTED_SLEEP" ]] '
            '|| { echo "sleep did not resolve to stub" >&2; exit 98; }\n'
        )
        proc = subprocess.run(
            ['bash', '--noprofile', '--norc', '-e', '-u', '-o', 'pipefail', '-c', guard + script],
            env=env, capture_output=True, text=True, timeout=15, check=False,
        )
        log_path = os.path.join(tmp, 'sudo.jsonl')
        calls = []
        if os.path.exists(log_path):
            with open(log_path, encoding='utf-8') as f:
                calls = [json.loads(line) for line in f if line.strip()]
        return proc, calls


clear_cmd = ['sh', '-c', 'rm -rf /var/lib/apt/lists/* /var/cache/apt/archives/partial/*']
dpkg_cmd = ['DEBIAN_FRONTEND=noninteractive', 'dpkg', '--configure', '-a']
fallback_msg = 'Switching APT mirrors to canonical archive.ubuntu.com / security.ubuntu.com...'

# MODE=run happy path: timeout runs inside sudo for update/download, not for --no-download.
proc, calls = run_case('run', {})
assert proc.returncode == 0 and len(calls) == 3, (proc.returncode, proc.stderr, calls)
assert calls[0][:6] == ['DEBIAN_FRONTEND=noninteractive', 'timeout', '--kill-after=15', '90', 'apt-get', 'update'], calls[0]
assert calls[1][:6] == ['DEBIAN_FRONTEND=noninteractive', 'timeout', '--kill-after=15', '120', 'apt-get', 'install'], calls[1]
assert '--download-only' in calls[1] and 'genisoimage' not in calls[1], calls[1]
assert calls[2][:3] == ['DEBIAN_FRONTEND=noninteractive', 'apt-get', 'install'], calls[2]
assert '--no-download' in calls[2] and 'timeout' not in calls[2], calls[2]

# MODE=bake includes genisoimage and libxml2-utils.
proc, calls = run_case('bake', {})
assert proc.returncode == 0 and len(calls) == 3, (proc.returncode, calls)
assert 'genisoimage' in calls[1] and 'libxml2-utils' in calls[1], calls[1]
assert 'genisoimage' in calls[2] and 'libxml2-utils' in calls[2], calls[2]

# Download timeout (124) on attempt 1 clears lists/partial as root and falls back
# to canonical mirrors without calling dpkg --configure -a.
proc, calls = run_case('run', {'download': [124, 0]})
assert proc.returncode == 0, (proc.returncode, proc.stderr)
assert clear_cmd in calls and dpkg_cmd not in calls, calls
assert proc.stderr.count(fallback_msg) == 1, proc.stderr

# Unpack (--no-download) failure runs dpkg --configure -a before clearing and retrying.
proc, calls = run_case('run', {'install': [100, 0]})
assert proc.returncode == 0, (proc.returncode, proc.stderr)
assert calls.index(dpkg_cmd) < calls.index(clear_cmd), calls

# Exhausting all 3 attempts exits 1 and switches mirrors only once.
proc, calls = run_case('run', {'update': [124, 124, 124]})
assert proc.returncode == 1 and 'ERROR: apt-get failed after 3 attempts' in proc.stderr, proc.stderr
assert proc.stderr.count(fallback_msg) == 1, proc.stderr

# Invalid mode exits 2 with zero sudo calls.
proc, calls = run_case('invalid', {})
assert proc.returncode == 2 and not calls, (proc.returncode, calls)

# Inherited exported sudo function and BASH_ENV must not bypass the stub.
with tempfile.NamedTemporaryFile('w', encoding='utf-8', suffix='.sh') as hook:
    hook.write('echo SENTINEL_BASH_ENV_LEAK >&2\nexit 96\n')
    hook.flush()
    saved = {k: os.environ.get(k) for k in ('BASH_FUNC_sudo%%', 'BASH_ENV', 'ENV')}
    try:
        os.environ['BASH_FUNC_sudo%%'] = '() { echo SENTINEL_SUDO_LEAK >&2; exit 97; }'
        os.environ['BASH_ENV'] = hook.name
        os.environ['ENV'] = hook.name
        proc, calls = run_case('run', {})
    finally:
        for k, v in saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
    assert proc.returncode == 0 and len(calls) == 3, (proc.returncode, proc.stderr, calls)
    assert 'SENTINEL_' not in proc.stdout and 'SENTINEL_' not in proc.stderr, (proc.stdout, proc.stderr)
PY
echo "setup-qemu-kvm/action.yml unit tests passed."

echo "=== 5. Shared scripts/ci/classify_changes.py path classifier ==="
python3 -B scripts/ci/test_classify_changes.py

echo "=== 6. codeql-driver.yml SARIF %SRCROOT% path normalizer ==="
python3 -B scripts/ci/test_codeql_sarif.py

echo "=== 7. tests/ifstest/baselines strict RFC 8259 lints ==="
python3 -B scripts/ci/lint_ifstest_baselines.py --check --self-test

echo "=== 8. scripts/ci/summarize_vm_results.py unit & PS/C++ contract tests ==="
python3 -B scripts/ci/test_summarize_vm_results.py --ps-scorecard-dir "$WORK_DIR/ps_scorecards"

echo "=== 9. tests/driver_test baseline and KNOWN_ISSUES.md validation ==="
python3 -B tests/driver_test/scripts/check_known_issues.py --self-test

echo "=== 10. sys/tools/ci_hygiene_check.py Layer 1 & manifest hygiene ==="
python3 -B sys/tools/ci_hygiene_check.py --self-test

echo "=== 10b. scripts/ci/check_dokan_exports.py export parity ==="
python3 -B scripts/ci/check_dokan_exports.py --strict-lf --self-test

echo "=== 11. tests/bench comparator unit tests, v2_baseline.json schema & run_vm_bench.sh ==="
python3 -B -m unittest discover -s tests/bench/scripts -v
python3 -B scripts/ci/test_bench_baseline.py

BENCH_VM_DIR="$WORK_DIR/bench-vm-test"
BENCH_BIN="$BENCH_VM_DIR/bin"
BENCH_IMG="$BENCH_VM_DIR/img"
BENCH_PAY="$BENCH_VM_DIR/pay"
BENCH_STATE="$BENCH_VM_DIR/state"
BENCH_RES="$BENCH_VM_DIR/res"
mkdir -p "$BENCH_BIN" "$BENCH_IMG" "$BENCH_PAY/dokan3" "$BENCH_PAY/bench-cache" "$BENCH_STATE" "$BENCH_RES"
: > "$BENCH_IMG/base.qcow2"
: > "$BENCH_IMG/id_ed25519"
printf '%s\n' "$TEST_VM_UUID" > "$BENCH_IMG/vm_uuid"
: > "$BENCH_PAY/dokan_bench.exe"
for f in dokan3.sys dokan3.dll dokannp3.dll dokanctl.exe memfs.exe mirror.exe; do
  : > "$BENCH_PAY/dokan3/$f"
done
v2_msi_name="$(python3 -B -c "import json; print(json.load(open('tests/bench/v2_baseline.json'))['dokan2_x64_msi']['filename'])")"
: > "$BENCH_PAY/bench-cache/$v2_msi_name"

cat <<'STUB' > "$BENCH_BIN/qemu-img"
#!/usr/bin/env bash
: > "${@: -1}"
STUB
cat <<'STUB' > "$BENCH_BIN/qemu-system-x86_64"
#!/usr/bin/env bash
printf '%s\n' "$@" > "$BENCH_MOCK_STATE/qemu_args"
echo "$$" > "$BENCH_MOCK_STATE/qemu.pid"
exec sleep 60
STUB
cat <<'STUB' > "$BENCH_BIN/socat"
#!/usr/bin/env bash
while IFS= read -r line; do
  if [[ "$line" == "system_reset" && -n "${BENCH_MOCK_STATE:-}" ]]; then
    : > "$BENCH_MOCK_STATE/system_reset_sent"
  fi
done
exit 0
STUB
cat <<'STUB' > "$BENCH_BIN/ssh"
#!/usr/bin/env bash
cmd="${@: -1}"
printf '%s\n' "$cmd" >> "$BENCH_MOCK_STATE/ssh_cmds"
case "$cmd" in
  *"Write-Output ready"*) echo "ready" ;;
  *"LastBootUpTime"*)
    if [[ -f "$BENCH_MOCK_STATE/rebooted" ]]; then
      if [[ "${BENCH_STALL_FIRST_REBOOT:-0}" == "1" && ! -f "$BENCH_MOCK_STATE/system_reset_sent" ]]; then
        echo "2026-12-12T00:00:00.0000000Z"
      else
        echo "2026-12-12T00:05:00.0000000Z"
      fi
    else
      echo "2026-12-12T00:00:00.0000000Z"
    fi
    ;;
  *"Restart-Computer"*)
    : > "$BENCH_MOCK_STATE/rebooted"
    ;;
  *"bench-results\\rounds"*)
    if [[ "${BENCH_USE_ROUNDS:-0}" == "1" ]]; then
      echo "yes"
    fi
    ;;
  *"Stop-Computer"*)
    if [[ -f "$BENCH_MOCK_STATE/qemu.pid" ]]; then
      kill "$(cat "$BENCH_MOCK_STATE/qemu.pid")" 2>/dev/null || true
    fi
    ;;
esac
exit 0
STUB
cat <<'STUB' > "$BENCH_BIN/scp"
#!/usr/bin/env bash
last_arg="${@: -1}"
for arg in "$@"; do
  if [[ -f "$arg" && "${arg##*/}" == "bench_config.json" ]]; then
    cp "$arg" "$BENCH_MOCK_STATE/staged_bench_config.json"
  elif [[ "$arg" == *"bench-results/rounds" && "${BENCH_EMPTY_SCP:-0}" != "1" ]]; then
    mkdir -p "$last_arg/rounds/round_01"
    printf '{"schema_version":1}\n' > "$last_arg/rounds/round_01/ntfs.json"
  elif [[ "$arg" == *"bench-results/*.json" && "${BENCH_EMPTY_SCP:-0}" != "1" ]]; then
    mkdir -p "$last_arg"
    printf '{"schema_version":1}\n' > "$last_arg/ntfs.json"
  fi
done
exit 0
STUB
chmod +x "$BENCH_BIN"/*

# 11a. Validation rejects invalid inputs with exit 2.
for bad_env in \
    "BENCH_PROFILE=bogus" \
    "BENCH_TARGETS=ntfs,unknown" \
    "BENCH_FILTER=meta;rm" \
    "BENCH_REPS=0" \
    "BENCH_EXTRA_LABEL=bad/label" \
    "BENCH_DOKAN3_MEMFS_EXTRA_ARGS=/b;whoami"; do
  rc_bad=0
  env "$bad_env" ./scripts/ci/vm/run_vm_bench.sh "$BENCH_IMG" "$BENCH_PAY" "$BENCH_RES" >/dev/null 2>&1 || rc_bad=$?
  if [[ $rc_bad -ne 2 ]]; then
    echo "FAIL (11a): expected exit 2 for $bad_env, got $rc_bad" >&2
    exit 1
  fi
done

# Launch 11b-11d concurrently (disjoint state/results dirs and SSH ports) to keep suite latency low.
BENCH_OUT="$BENCH_VM_DIR/out.log"
BENCH_STATE_EMPTY="$BENCH_VM_DIR/state-empty"
BENCH_RES_EMPTY="$BENCH_VM_DIR/res-empty"
BENCH_STATE_RNDS="$BENCH_VM_DIR/state-rounds"
BENCH_RES_RNDS="$BENCH_VM_DIR/res-rounds"
BENCH_OUT_RNDS="$BENCH_VM_DIR/out-rounds.log"
mkdir -p "$BENCH_STATE_EMPTY" "$BENCH_RES_EMPTY" "$BENCH_STATE_RNDS" "$BENCH_RES_RNDS"

PATH="$BENCH_BIN:$PATH" \
  SSH_PORT=2241 \
  BENCH_MOCK_STATE="$BENCH_STATE" \
  BENCH_STALL_FIRST_REBOOT=1 \
  BENCH_PROFILE=quick \
  BENCH_TARGETS='ntfs,dokan2_memfs,dokan3_memfs' \
  BENCH_DOKAN3_MEMFS_EXTRA_ARGS='/i 10000' \
  BENCH_EXTRA_LABEL='ab_test' \
  BOOT_ATTEMPT_TIMEOUT=2 \
  REBOOT_TIMEOUT=1 \
  ./scripts/ci/vm/run_vm_bench.sh "$BENCH_IMG" "$BENCH_PAY" "$BENCH_RES" > "$BENCH_OUT" 2>&1 &
pid_11b=$!
PATH="$BENCH_BIN:$PATH" \
  SSH_PORT=2242 \
  BENCH_MOCK_STATE="$BENCH_STATE_EMPTY" \
  BENCH_EMPTY_SCP=1 \
  BENCH_PROFILE=quick \
  BENCH_TARGETS='ntfs' \
  BOOT_ATTEMPT_TIMEOUT=2 \
  REBOOT_TIMEOUT=5 \
  ./scripts/ci/vm/run_vm_bench.sh "$BENCH_IMG" "$BENCH_PAY" "$BENCH_RES_EMPTY" >/dev/null 2>&1 &
pid_11c=$!
PATH="$BENCH_BIN:$PATH" \
  SSH_PORT=2243 \
  BENCH_MOCK_STATE="$BENCH_STATE_RNDS" \
  BENCH_USE_ROUNDS=1 \
  BENCH_PROFILE=quick \
  BENCH_TARGETS='ntfs,dokan3_memfs' \
  BOOT_ATTEMPT_TIMEOUT=2 \
  REBOOT_TIMEOUT=5 \
  ./scripts/ci/vm/run_vm_bench.sh "$BENCH_IMG" "$BENCH_PAY" "$BENCH_RES_RNDS" > "$BENCH_OUT_RNDS" 2>&1 &
pid_11d=$!

rc_11b=0; wait "$pid_11b" || rc_11b=$?
rc_empty=0; wait "$pid_11c" || rc_empty=$?
rc_11d=0; wait "$pid_11d" || rc_11d=$?

# 11b. Mock happy path with transient reboot stall: verifies offline restrict=on QEMU launch,
# ResetVerifier + system_reset reboot recovery, staged bench_config.json, RunBenchmarks, and JSON collection.
if [[ $rc_11b -ne 0 ]]; then
  echo "FAIL (11b): expected exit 0 for mock happy path, got $rc_11b" >&2
  cat "$BENCH_OUT" >&2
  exit 1
fi
grep -Fq 'restrict=on' "$BENCH_STATE/qemu_args" || { echo "FAIL (11b): QEMU missing restrict=on" >&2; exit 1; }
grep -Fxq "$TEST_VM_UUID" "$BENCH_STATE/qemu_args" || { echo "FAIL (11b): QEMU missing vm_uuid" >&2; exit 1; }
grep -Fxq 'ide-hd,drive=hd0,bus=ahci.0,rotation_rate=1,serial=DKD112233445566AABB' "$BENCH_STATE/qemu_args" || { echo "FAIL (11b): QEMU missing disk serial" >&2; exit 1; }
grep -Fxq 'e1000e,netdev=net0,mac=52:54:00:dd:ee:ff' "$BENCH_STATE/qemu_args" || { echo "FAIL (11b): QEMU missing NIC MAC" >&2; exit 1; }
grep -Fq 'run_guest_bench.ps1 -Phase ResetVerifier' "$BENCH_STATE/ssh_cmds" || { echo "FAIL (11b): missing ResetVerifier phase" >&2; exit 1; }
grep -Fq 'Restart-Computer -Force' "$BENCH_STATE/ssh_cmds" || { echo "FAIL (11b): missing verifier-reset reboot" >&2; exit 1; }
[[ -f "$BENCH_STATE/system_reset_sent" ]] || { echo "FAIL (11b): missing system_reset recovery on reboot stall" >&2; exit 1; }
grep -Fq 'run_guest_bench.ps1 -Phase RunBenchmarks -ConfigPath C:\ci\bench_config.json' "$BENCH_STATE/ssh_cmds" || { echo "FAIL (11b): missing RunBenchmarks phase" >&2; exit 1; }
[[ -s "$BENCH_RES/json/ntfs.json" ]] || { echo "FAIL (11b): expected collected ntfs.json" >&2; exit 1; }
python3 -B - "$BENCH_STATE/staged_bench_config.json" <<'EOF'
import json, sys
with open(sys.argv[1], encoding='utf-8') as f:
    cfg = json.load(f)
assert cfg['profile'] == 'quick'
assert cfg['targets'] == ['ntfs', 'dokan2_memfs', 'dokan3_memfs']
assert cfg['dokan3_memfs_extra_args'] == ['/i', '10000']
assert cfg['extra_target_label'] == 'ab_test'
EOF

# 11c. Fail closed when guest exits 0 but zero JSON files are collected by scp.
if [[ $rc_empty -eq 0 ]]; then
  echo "FAIL (11c): expected non-zero exit when zero benchmark JSON files are collected" >&2
  exit 1
fi
# 11d. Interleaved rounds/ directory collection path.
if [[ $rc_11d -ne 0 ]]; then
  echo "FAIL (11d): expected exit 0 for interleaved rounds path, got $rc_11d" >&2
  cat "$BENCH_OUT_RNDS" >&2
  exit 1
fi
[[ -s "$BENCH_RES_RNDS/json/rounds/round_01/ntfs.json" ]] || { echo "FAIL (11d): expected collected rounds/round_01/ntfs.json" >&2; exit 1; }
echo "run_vm_bench.sh unit tests passed."

echo "=== All CI script unit tests passed ==="
