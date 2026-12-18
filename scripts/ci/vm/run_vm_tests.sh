#!/usr/bin/env bash
# Boots a baked Windows Server Core image under QEMU/KVM, installs Dokan with Driver Verifier armed,
# runs one test shard, and collects logs, fstest scorecards and crash dumps.
#
# Usage: run_vm_tests.sh <image_dir> <payload_dir> <results_dir> [shard] [simulate]
#   shard:    all | shard1 | shard2 | driver | installer (default: all)
#   simulate: none | bugcheck | hang (default: none; crash-capture self-test; disallowed for installer)
#
# <payload_dir> must contain DokanSetup.exe (plus DokanSetup_v2.exe when shard=installer,
# or fsx.exe, fstest/dokan_fstest.exe, and driver_test/dokan_driver_test.exe when simulate=none).
#
# Environment:
#   GUEST_TEST_TIMEOUT       Seconds before a running shard is declared hung (default: 1800; 300 for bugcheck, 120 for hang).
#   GUEST_IDLE_TIMEOUT       Seconds of SSH output silence before a running shard is declared hung
#                            (default: 300; 0 for simulate=hang; set 0 to disable).
#   INSTALLER_REBOOT_TIMEOUT Seconds to wait for the guest reboot between PreReboot and PostReboot phases (default: 240).
#   OS_ID                 Optional OS identifier (e.g. server2022) matching scripts/ci/vm/os/<OS_ID>.env;
#                         when set, stages its VERIFIER_* settings to C:\ci\verifier_config.env.
#   SSH_PORT              Loopback port forwarded to guest SSH (default: 2222; override for concurrent local runs).
#   QEMU_CPU              Override the QEMU -cpu model (for investigations).
#   BOOT_MAX_ATTEMPTS     Number of fresh-overlay boot attempts before failing (default: 4).
#   BOOT_ATTEMPT_TIMEOUT  Seconds per boot attempt to wait for SSH (default: 60).
#   BOOT_STALL_DIAG_DELAY Seconds between the two QEMU monitor snapshots captured on timeout (default: 5).
#   POST_CRASH_SSH_TIMEOUT Seconds to wait for SSH after a non-zero guest exit before injecting an NMI (default: 180).
#   POST_NMI_SSH_TIMEOUT  Seconds to wait for reboot/SSH after injecting an NMI (default: 480).
#   DISK_QUIESCE_TIMEOUT  Max seconds to wait for hd0 writes (info blockstats) to stop before system_reset (default: 120; 0 skips).
#   DISK_QUIESCE_INTERVAL Seconds between info blockstats polls while waiting for hd0 writes to quiesce (default: 5).
#   CRASH_RESET_ATTEMPTS  Number of QEMU system_reset retries on the persisted overlay if SSH stays down (default: 3).
#   CRASH_RESET_TIMEOUT   Seconds per system_reset attempt to wait for reboot/SSH (default: 120).
#
# Guest network: user-mode NAT with restrict=on (no outbound access); only SSH is forwarded to localhost.
# A hung guest gets an NMI (the image sets CrashControl\NMICrashDump=1), turning the hang into MEMORY.DMP.
# If SSH remains down (e.g. a BSOD wedged after finishing the dump), the host waits for hd0 writes to quiesce
# and issues QEMU system_reset on the persisted overlay so SaveDump can flush C:\Windows\MEMORY.DMP.
set -euo pipefail

usage='usage: run_vm_tests.sh <image_dir> <payload_dir> <results_dir> [shard] [none|bugcheck|hang]'
IMAGE_DIR="${1:?$usage}"
PAYLOAD_DIR="${2:?$usage}"
RESULTS_DIR="${3:?$usage}"
SHARD="${4:-all}"
SIMULATE="${5:-none}"
if [[ ! "$SHARD" =~ ^[a-zA-Z0-9_-]+$ ]]; then
  echo "ERROR: invalid shard '$SHARD'. $usage" >&2
  exit 2
fi
case "$SIMULATE" in none|bugcheck|hang) ;; *) echo "ERROR: invalid simulate mode '$SIMULATE'. $usage" >&2; exit 2 ;; esac
if [[ "$SHARD" == "installer" && "$SIMULATE" != "none" ]]; then
  echo "ERROR: simulate mode '$SIMULATE' is not supported with shard 'installer'. $usage" >&2
  exit 2
fi

if [[ "$SIMULATE" == "hang" ]]; then
  GUEST_TEST_TIMEOUT="${GUEST_TEST_TIMEOUT:-120}"
  GUEST_IDLE_TIMEOUT="${GUEST_IDLE_TIMEOUT:-0}"
elif [[ "$SIMULATE" == "bugcheck" ]]; then
  GUEST_TEST_TIMEOUT="${GUEST_TEST_TIMEOUT:-300}"
  GUEST_IDLE_TIMEOUT="${GUEST_IDLE_TIMEOUT:-300}"
else
  GUEST_TEST_TIMEOUT="${GUEST_TEST_TIMEOUT:-1800}"
  GUEST_IDLE_TIMEOUT="${GUEST_IDLE_TIMEOUT:-300}"
fi
SSH_PORT="${SSH_PORT:-2222}"
BOOT_MAX_ATTEMPTS="${BOOT_MAX_ATTEMPTS:-4}"
BOOT_ATTEMPT_TIMEOUT="${BOOT_ATTEMPT_TIMEOUT:-60}"
BOOT_STALL_DIAG_DELAY="${BOOT_STALL_DIAG_DELAY:-5}"
INSTALLER_REBOOT_TIMEOUT="${INSTALLER_REBOOT_TIMEOUT:-240}"
POST_CRASH_SSH_TIMEOUT="${POST_CRASH_SSH_TIMEOUT:-180}"
POST_NMI_SSH_TIMEOUT="${POST_NMI_SSH_TIMEOUT:-480}"
DISK_QUIESCE_TIMEOUT="${DISK_QUIESCE_TIMEOUT:-120}"
DISK_QUIESCE_INTERVAL="${DISK_QUIESCE_INTERVAL:-5}"
CRASH_RESET_ATTEMPTS="${CRASH_RESET_ATTEMPTS:-3}"
CRASH_RESET_TIMEOUT="${CRASH_RESET_TIMEOUT:-120}"
if [[ ! "$GUEST_TEST_TIMEOUT" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$GUEST_IDLE_TIMEOUT" =~ ^[0-9]+$ ]] \
    || [[ ! "$BOOT_MAX_ATTEMPTS" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$BOOT_ATTEMPT_TIMEOUT" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$BOOT_STALL_DIAG_DELAY" =~ ^[0-9]+$ ]] \
    || [[ ! "$INSTALLER_REBOOT_TIMEOUT" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$POST_CRASH_SSH_TIMEOUT" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$POST_NMI_SSH_TIMEOUT" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$DISK_QUIESCE_TIMEOUT" =~ ^[0-9]+$ ]] \
    || [[ ! "$DISK_QUIESCE_INTERVAL" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$CRASH_RESET_ATTEMPTS" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$CRASH_RESET_TIMEOUT" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: timeout/attempt/interval env vars must be positive integers; GUEST_IDLE_TIMEOUT, BOOT_STALL_DIAG_DELAY, and DISK_QUIESCE_TIMEOUT must be non-negative integers." >&2
  exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
# shellcheck source=scripts/ci/vm/common.sh
source "$SCRIPT_DIR/common.sh"

OS_ID="${OS_ID:-}"
OS_ENV=""
if [[ -n "$OS_ID" ]]; then
  if [[ ! "$OS_ID" =~ ^[a-z0-9_-]+$ ]] || [[ ! -f "$SCRIPT_DIR/os/${OS_ID}.env" ]]; then
    echo "ERROR: unsupported OS_ID '$OS_ID' (missing $SCRIPT_DIR/os/${OS_ID}.env)." >&2
    exit 2
  fi
  OS_ENV="$SCRIPT_DIR/os/${OS_ID}.env"
fi

WORK_DIR="$(mktemp -d "${RUNNER_TEMP:-/tmp}/vm-test.XXXXXX")"
chmod 700 "$WORK_DIR"
mkdir -p "$RESULTS_DIR"

VERIFIER_CFG_FILE=""
if [[ -n "$OS_ENV" ]]; then
  VERIFIER_CFG_FILE="$WORK_DIR/verifier_config.env"
  if ! grep -E '^VERIFIER_[A-Z0-9_]+=' "$OS_ENV" > "$VERIFIER_CFG_FILE"; then
    echo "ERROR: $OS_ENV contains no VERIFIER_* settings." >&2
    exit 2
  fi
  if command -v pwsh >/dev/null 2>&1; then
    # shellcheck disable=SC2016
    VERIFIER_HELPERS_PATH="$SCRIPT_DIR/provisioning/verifier_helpers.ps1" \
    VERIFIER_CFG_PATH="$VERIFIER_CFG_FILE" \
      pwsh -NoProfile -Command '. $env:VERIFIER_HELPERS_PATH; [void](Import-DriverVerifierConfig -Path $env:VERIFIER_CFG_PATH)'
  else
    (
      unset VERIFIER_MODE VERIFIER_EXTRA_FLAGS VERIFIER_RULE_CLASSES VERIFIER_REQUIRED_MASK VERIFIER_REQUIRED_RULE_CLASSES
      # shellcheck source=/dev/null
      source "$VERIFIER_CFG_FILE"
      : "${VERIFIER_MODE:?VERIFIER_MODE not set in $OS_ENV}"
      : "${VERIFIER_REQUIRED_MASK:?VERIFIER_REQUIRED_MASK not set in $OS_ENV}"
      if [[ -z "${VERIFIER_REQUIRED_RULE_CLASSES+x}" ]]; then
        echo "ERROR: VERIFIER_REQUIRED_RULE_CLASSES not set in $OS_ENV." >&2
        exit 2
      fi
      case "$VERIFIER_MODE" in
        ruleclasses)
          : "${VERIFIER_RULE_CLASSES:?VERIFIER_RULE_CLASSES not set in $OS_ENV}"
          ;;
        standard_plus_flags)
          : "${VERIFIER_EXTRA_FLAGS:?VERIFIER_EXTRA_FLAGS not set in $OS_ENV}"
          ;;
        *)
          echo "ERROR: unsupported VERIFIER_MODE '$VERIFIER_MODE' in $OS_ENV." >&2
          exit 2
          ;;
      esac
    )
  fi
fi

BASE_IMG="$IMAGE_DIR/base.qcow2"
SSH_KEY="$IMAGE_DIR/id_ed25519"
OVERLAY_IMG="$WORK_DIR/overlay.qcow2"
MON_SOCK="$WORK_DIR/monitor.sock"
SERIAL_LOG="$RESULTS_DIR/serial.log"
QEMU_CRASH_LOG="$RESULTS_DIR/qemu-guest-errors.log"
BUGCHECK_LOG="$WORK_DIR/bugcheck_events.txt"
chmod 600 "$SSH_KEY"
if [[ "$SHARD" != "installer" ]]; then
  : > "$SERIAL_LOG"
fi

# Scope hv_crash strictly to run_vm_tests.sh (paired with -action panic=none and -d guest_errors
# in start_qemu) so bake_image.sh and run_vm_bench.sh cannot inherit QEMU's default panic=shutdown.
QEMU_RUN_CPU="$QEMU_CPU"
if [[ ! "$QEMU_RUN_CPU" =~ (^|,)[+-]?hv[_-]crash(=|,|$) ]]; then
  QEMU_RUN_CPU="${QEMU_RUN_CPU},hv_crash"
fi

log "Host CPU: $(host_cpu_model); QEMU CPU model: $QEMU_RUN_CPU"

validate_payload() {
  if [[ ! -f "$PAYLOAD_DIR/DokanSetup.exe" ]]; then
    echo "ERROR: payload is missing $PAYLOAD_DIR/DokanSetup.exe." >&2
    exit 1
  fi
  if [[ "$SHARD" == "installer" ]]; then
    if [[ ! -f "$PAYLOAD_DIR/DokanSetup_v2.exe" ]]; then
      echo "ERROR: payload is missing $PAYLOAD_DIR/DokanSetup_v2.exe." >&2
      exit 1
    fi
    if [[ ! -f "$REPO_ROOT/tests/installer/verify_installer_coexistence.ps1" ]]; then
      echo "ERROR: missing $REPO_ROOT/tests/installer/verify_installer_coexistence.ps1." >&2
      exit 1
    fi
  elif [[ "$SIMULATE" == "none" ]]; then
    if [[ ! -f "$PAYLOAD_DIR/fsx.exe" || ! -f "$PAYLOAD_DIR/fstest/dokan_fstest.exe" || ! -f "$PAYLOAD_DIR/driver_test/dokan_driver_test.exe" ]]; then
      echo "ERROR: payload is incomplete (need DokanSetup.exe, fsx.exe, fstest/dokan_fstest.exe, driver_test/dokan_driver_test.exe under $PAYLOAD_DIR)." >&2
      exit 1
    fi
  fi
  local symlinks
  symlinks="$(find "$PAYLOAD_DIR" -type l 2>/dev/null | head -n 5 || true)"
  if [[ -n "$symlinks" ]]; then
    echo "ERROR: refusing to stage symlinks found under $PAYLOAD_DIR:" >&2
    echo "$symlinks" >&2
    exit 1
  fi
}

QEMU_PID=""
stop_qemu() {
  if [[ -n "$QEMU_PID" ]] && kill -0 "$QEMU_PID" 2>/dev/null; then
    kill "$QEMU_PID" 2>/dev/null || true
    for _ in $(seq 1 10); do
      kill -0 "$QEMU_PID" 2>/dev/null || break
      sleep 1
    done
    if kill -0 "$QEMU_PID" 2>/dev/null; then
      kill -9 "$QEMU_PID" 2>/dev/null || true
    fi
    wait "$QEMU_PID" 2>/dev/null || true
  fi
  QEMU_PID=""
}

cleanup() {
  stop_qemu
  rm -rf "$WORK_DIR"
}
trap cleanup EXIT

start_qemu() {
  stop_qemu
  rm -f "$OVERLAY_IMG" "$MON_SOCK" || return 1
  # Throw-away copy-on-write overlay: the cached base image is never modified.
  qemu-img create -q -f qcow2 -b "$BASE_IMG" -F qcow2 "$OVERLAY_IMG" || return 1
  qemu-system-x86_64 \
    -enable-kvm \
    -machine q35,accel=kvm \
    -cpu "$QEMU_RUN_CPU" \
    -smp 4 \
    -m 6G \
    -action panic=none \
    -d guest_errors \
    -D "$QEMU_CRASH_LOG" \
    -display none \
    -vga std \
    -monitor "unix:$MON_SOCK,server,nowait" \
    -serial "file:$SERIAL_LOG" \
    -device ahci,id=ahci \
    -drive "file=$OVERLAY_IMG,format=qcow2,if=none,id=hd0,cache=unsafe,discard=unmap" \
    -device ide-hd,drive=hd0,bus=ahci.0,rotation_rate=1 \
    -netdev "user,id=net0,restrict=on,hostfwd=tcp:127.0.0.1:${SSH_PORT}-:22" \
    -device e1000e,netdev=net0 &
  QEMU_PID=$!
}

qemu_monitor() {
  printf '%s\n' "$@" | socat - "UNIX-CONNECT:$MON_SOCK" >/dev/null 2>&1 || true
}

qemu_monitor_query() {
  # Keep stdin open briefly so QEMU HMP flushes queued command output before seeing EOF,
  # and strip CR / readline ANSI escape sequences for clean plain-text diagnostics.
  (
    printf '%s\n' "$@"
    sleep 0.5
  ) | timeout 15 socat -t 2 - "UNIX-CONNECT:$MON_SOCK" 2>&1 \
    | sed -E $'s/\x1b\\[[0-9;?]*[a-zA-Z]//g' \
    | tr -d '\r' || true
}

collect_boot_stall_diagnostics() {
  local context="$1" diag_file="$RESULTS_DIR/boot-stall-diag.txt"
  local snap param val
  local -a monitor_cmds=(
    "info status"
    "info cpus"
    "info registers -a"
    "info lapic 0"
    "info lapic 1"
    "info lapic 2"
    "info lapic 3"
    "info irq"
    "info pic"
    "info blockstats"
  )
  {
    printf '=== Boot/SSH Stall Diagnostics (%s) ===\n' "$context"
    printf 'Host UTC: %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    printf 'Shard: %s\n' "$SHARD"
    printf 'Host CPU: %s\n' "$(host_cpu_model 2>/dev/null || echo '<unknown>')"
    printf 'QEMU CPU: %s\n' "$QEMU_RUN_CPU"
    printf 'Kernel: %s\n' "$(uname -r 2>/dev/null || echo '<unknown>')"
    printf 'QEMU version:\n'
    qemu-system-x86_64 --version 2>&1 || true
    printf '\n--- lsmod | grep kvm ---\n'
    if command -v lsmod >/dev/null 2>&1; then
      lsmod 2>/dev/null | grep -i kvm || echo "(no kvm modules listed)"
    elif [[ -r /proc/modules ]]; then
      grep -i kvm /proc/modules || echo "(no kvm modules listed)"
    else
      echo "(lsmod unavailable)"
    fi
    printf '\n--- /sys/module/kvm_amd/parameters/* ---\n'
    if [[ -d /sys/module/kvm_amd/parameters ]]; then
      for param in /sys/module/kvm_amd/parameters/*; do
        [[ -f "$param" ]] || continue
        val="$(tr '\n' ' ' < "$param" 2>/dev/null || echo '<unreadable>')"
        printf '%s=%s\n' "${param##*/}" "${val% }"
      done
    else
      echo "(kvm_amd parameters not present)"
    fi

    for snap in 1 2; do
      if [[ $snap -eq 2 ]] && (( BOOT_STALL_DIAG_DELAY > 0 )); then
        sleep "$BOOT_STALL_DIAG_DELAY"
      fi
      printf '\n--- QEMU Monitor Snapshot %d (%s) ---\n' "$snap" "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
      if [[ -n "$QEMU_PID" ]] && kill -0 "$QEMU_PID" 2>/dev/null; then
        qemu_monitor_query "${monitor_cmds[@]}"
      else
        echo "(QEMU process not running)"
      fi
    done
    printf '\n'
  } >> "$diag_file" 2>&1 || true
}

SSH_OPTS=(-F /dev/null -i "$SSH_KEY" -o IdentitiesOnly=yes -o ForwardAgent=no -o ForwardX11=no
          -o ClearAllForwardings=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
          -o BatchMode=yes -o ConnectTimeout=15 -o ServerAliveInterval=15 -o ServerAliveCountMax=4
          -p "$SSH_PORT")
SCP_OPTS=(-F /dev/null -i "$SSH_KEY" -o IdentitiesOnly=yes -o ForwardAgent=no -o ForwardX11=no
          -o ClearAllForwardings=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
          -o BatchMode=yes -o ConnectTimeout=10 -P "$SSH_PORT")
# Commands are PowerShell executed by the guest's sshd, so they are meant to be passed through verbatim.
# shellcheck disable=SC2029
guest_ssh() { ssh "${SSH_OPTS[@]}" Administrator@127.0.0.1 "$@"; }

get_guest_boot_time() {
  guest_ssh '(Get-CimInstance Win32_OperatingSystem).LastBootUpTime.ToString("o")' 2>/dev/null | tr -d '\r\n'
}

get_hd0_write_stats() {
  local out line wr_bytes wr_ops
  out="$(qemu_monitor_query "info blockstats")"
  while IFS= read -r line; do
    line="${line##*"(qemu) "}"
    if [[ "$line" == hd0:* ]] && [[ "$line" =~ wr_bytes=([0-9]+) ]]; then
      wr_bytes="${BASH_REMATCH[1]}"
      wr_ops="0"
      if [[ "$line" =~ wr_operations=([0-9]+) ]]; then
        wr_ops="${BASH_REMATCH[1]}"
      fi
      printf '%s:%s\n' "$wr_bytes" "$wr_ops"
      return 0
    fi
  done <<< "$out"
  return 1
}

wait_for_hd0_quiesce() {
  if (( DISK_QUIESCE_TIMEOUT == 0 )); then
    return 0
  fi
  local start prev="" cur="" stable=0 required_stable=2 poll_sleep elapsed
  start=$(date +%s)
  log "Waiting up to ${DISK_QUIESCE_TIMEOUT}s for hd0 writes to quiesce before system_reset"
  while true; do
    if ! kill -0 "$QEMU_PID" 2>/dev/null; then
      echo "WARNING: QEMU exited while waiting for hd0 writes to quiesce." >&2
      return 1
    fi
    cur="$(get_hd0_write_stats || true)"
    if [[ -n "$cur" ]]; then
      if [[ "$cur" == "$prev" ]]; then
        stable=$((stable + 1))
        if (( stable >= required_stable )); then
          log "hd0 writes quiesced at wr_bytes:wr_operations=${cur} after $(( $(date +%s) - start ))s"
          return 0
        fi
      else
        if [[ -n "$prev" ]]; then
          log "hd0 still writing (wr_bytes:wr_operations ${prev} -> ${cur}); waiting"
        fi
        prev="$cur"
        stable=0
      fi
    fi
    elapsed=$(( $(date +%s) - start ))
    if (( elapsed >= DISK_QUIESCE_TIMEOUT )); then
      echo "WARNING: hd0 writes did not quiesce within ${DISK_QUIESCE_TIMEOUT}s (last wr_bytes:wr_operations=${cur:-${prev:-unavailable}}); proceeding with system_reset." >&2
      return 0
    fi
    poll_sleep="$DISK_QUIESCE_INTERVAL"
    if (( DISK_QUIESCE_TIMEOUT - elapsed < poll_sleep )); then
      poll_sleep=$((DISK_QUIESCE_TIMEOUT - elapsed))
    fi
    sleep "$poll_sleep"
  done
}

wait_for_ssh() {
  local max_wait="$1" prev_boot="${2:-}" diag_label="${3:-}" screen_name="${4:-no-ssh-screen.ppm}"
  local start attempt=0 err="" cur_boot="" poll_sleep=3
  if (( max_wait < poll_sleep )); then
    poll_sleep="$max_wait"
  fi
  start=$(date +%s)
  while true; do
    attempt=$((attempt + 1))
    if ! kill -0 "$QEMU_PID" 2>/dev/null; then
      echo "ERROR: QEMU exited while waiting for SSH" >&2
      return 1
    fi
    if [[ -n "$prev_boot" ]]; then
      if cur_boot=$(get_guest_boot_time) && [[ -n "$cur_boot" && "$cur_boot" != "$prev_boot" ]]; then
        return 0
      fi
      err="waiting for reboot (boot time still '${cur_boot:-unreachable}')"
    else
      if err=$(guest_ssh 'Write-Output ready' 2>&1); then
        return 0
      fi
    fi
    if (( attempt % 10 == 1 )); then
      echo "[wait_for_ssh +$(( $(date +%s) - start ))s] $(echo "$err" | tr '\n' ' ' | cut -c1-200)"
    fi
    if (( $(date +%s) - start >= max_wait )); then
      echo "ERROR: no SSH after ${max_wait}s; saving ${screen_name} and monitor diagnostics." >&2
      qemu_monitor "screendump $RESULTS_DIR/${screen_name}"
      local stall_label="$diag_label"
      if [[ -z "$stall_label" ]]; then
        local prev_boot_desc="${prev_boot:-none}"
        stall_label="wait_for_ssh timeout (max_wait=${max_wait}s, prev_boot=${prev_boot_desc})"
      fi
      collect_boot_stall_diagnostics "$stall_label"
      return 1
    fi
    sleep "$poll_sleep"
  done
}

# Stage the guest's C:\ci tree: the installer, run_guest_tests.ps1, the samples\ harnesses as in
# the repository (with fsx.exe where they expect it), and the dokan_fstest / IFSTest runners + baselines.
stage_guest_files() {
  local stage="$WORK_DIR/guest-ci"
  rm -rf "$stage" || return 1
  if [[ "$SHARD" == "installer" ]]; then
    mkdir -p "$stage" || return 1
    cp "$PAYLOAD_DIR/DokanSetup.exe" "$PAYLOAD_DIR/DokanSetup_v2.exe" \
      "$SCRIPT_DIR/collect_guest_diagnostics.ps1" \
      "$REPO_ROOT/tests/installer/verify_installer_coexistence.ps1" "$stage/" || return 1
  else
    mkdir -p "$stage/repo/samples/fstools/src/fsx" "$stage/repo/scripts" "$stage/repo/tests/ifstest/baselines" || return 1
    cp "$PAYLOAD_DIR/DokanSetup.exe" "$stage/" || return 1
    if [[ -f "$PAYLOAD_DIR/fsx.exe" ]]; then
      cp "$PAYLOAD_DIR/fsx.exe" "$stage/repo/samples/fstools/src/fsx/" || return 1
    fi
    if [[ -d "$PAYLOAD_DIR/fstest" ]]; then
      cp -r "$PAYLOAD_DIR/fstest" "$stage/" || return 1
    fi
    if [[ -d "$PAYLOAD_DIR/driver_test" ]]; then
      cp -r "$PAYLOAD_DIR/driver_test" "$stage/" || return 1
    fi
    cp "$SCRIPT_DIR/run_guest_tests.ps1" "$SCRIPT_DIR/collect_guest_diagnostics.ps1" "$SCRIPT_DIR/provisioning/verifier_helpers.ps1" "$stage/" || return 1
    if [[ -n "$VERIFIER_CFG_FILE" ]]; then
      cp "$VERIFIER_CFG_FILE" "$stage/verifier_config.env" || return 1
    fi
    cp "$REPO_ROOT/samples/memfs_test.ps1" "$REPO_ROOT/samples/mirror_test.ps1" "$stage/repo/samples/" || return 1
    cp "$REPO_ROOT/scripts/run_ifstest.ps1" "$REPO_ROOT/scripts/ifstest_baseline.ps1" "$REPO_ROOT/scripts/fstest_common.ps1" "$REPO_ROOT/scripts/build_helper.ps1" "$stage/repo/scripts/" || return 1
    cp "$REPO_ROOT/tests/ifstest/baselines"/*.json "$stage/repo/tests/ifstest/baselines/" || return 1
  fi
  guest_ssh 'Remove-Item -Recurse -Force C:\ci -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force -Path C:\ci | Out-Null' || return 1
  scp "${SCP_OPTS[@]}" -r "$stage"/* "Administrator@127.0.0.1:C:/ci/" || return 1
}

NMI_INJECTED=false
SYSTEM_RESET_USED=false
TEST_TIMEOUT_REASON=""
inject_nmi() {
  local reason="${1:-unresponsive guest}"
  log "Guest is unresponsive ($reason): capturing monitor diagnostics, saving screenshot, and injecting NMI (BugCheck 0x80 -> MEMORY.DMP)"
  collect_boot_stall_diagnostics "pre-NMI ($reason)"
  qemu_monitor "screendump $RESULTS_DIR/hang-screen.ppm" "nmi"
  NMI_INJECTED=true
}

# Streams guest SSH output live while enforcing both overall wall-clock (GUEST_TEST_TIMEOUT)
# and output-silence (GUEST_IDLE_TIMEOUT) watchdogs. Returns 124 on either timeout and records
# the trigger reason in TEST_TIMEOUT_REASON.
run_guest_with_watchdog() {
  local guest_cmd="$1"
  local reason_file="$WORK_DIR/watchdog_reason.txt"
  local rc=0
  rm -f "$reason_file"
  TEST_TIMEOUT_REASON=""

  set +e
  python3 - "$GUEST_TEST_TIMEOUT" "$GUEST_IDLE_TIMEOUT" "$reason_file" -- \
      ssh "${SSH_OPTS[@]}" Administrator@127.0.0.1 "$guest_cmd" <<'PY'
import os
import select
import subprocess
import sys
import time

overall_timeout = int(sys.argv[1])
idle_timeout = int(sys.argv[2])
reason_file = sys.argv[3]
assert sys.argv[4] == '--'
cmd = sys.argv[5:]

proc = subprocess.Popen(
    cmd,
    stdin=subprocess.DEVNULL,
    stdout=subprocess.PIPE,
    stderr=subprocess.STDOUT,
)
assert proc.stdout is not None
fd = proc.stdout.fileno()
start = time.monotonic()
last_output = start
timed_out_reason = None

try:
    while True:
        now = time.monotonic()
        elapsed = now - start
        idle = now - last_output
        if elapsed >= overall_timeout:
            timed_out_reason = f'overall timeout ({overall_timeout}s)'
            break
        if idle_timeout > 0 and idle >= idle_timeout:
            timed_out_reason = f'idle timeout ({idle_timeout}s without guest output)'
            break

        remaining = overall_timeout - elapsed
        if idle_timeout > 0:
            remaining = min(remaining, idle_timeout - idle)
        wait_sec = min(1.0, max(0.05, remaining))

        readable, _, _ = select.select([fd], [], [], wait_sec)
        if readable:
            chunk = os.read(fd, 4096)
            if not chunk:
                break
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
            last_output = time.monotonic()
        elif proc.poll() is not None:
            while True:
                chunk = os.read(fd, 4096)
                if not chunk:
                    break
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
            break
finally:
    if timed_out_reason is not None:
        with open(reason_file, 'w', encoding='utf-8') as f:
            f.write(timed_out_reason)
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    proc.stdout.close()

if timed_out_reason is not None:
    sys.exit(124)

rc = proc.wait()
sys.exit(rc if rc >= 0 else 128 + (-rc))
PY
  rc=$?
  set -e

  if [[ -f "$reason_file" ]]; then
    TEST_TIMEOUT_REASON="$(cat "$reason_file")"
  fi
  return "$rc"
}

DUMP_COLLECTED=false
MINIDUMP_COLLECTED=false
# Failure-only guest diagnostics (System/Application/TaskScheduler/WMI events, live test processes,
# and trampoline files/task state). Runs collect_guest_diagnostics.ps1 staged into C:\ci\ so it
# never slows passing runs or interferes with MEMORY.DMP collection.
collect_failure_diagnostics() {
  local test_rc="$1" dump_rc="$2" scenario_tag="${3:-}"
  local diag_file="$RESULTS_DIR/guest_diagnostics${scenario_tag:+-$scenario_tag}.txt"
  log "Collecting failure diagnostics -> $diag_file"
  {
    printf '=== Host Context ===\nHost UTC: %s\nShard: %s\nTest exit code: %s\nDump check rc: %s\nNMI injected: %s\nSystem reset used: %s\nDump collected: %s\nMinidump collected: %s\n' \
      "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$SHARD" "$test_rc" "$dump_rc" "$NMI_INJECTED" "$SYSTEM_RESET_USED" "$DUMP_COLLECTED" "$MINIDUMP_COLLECTED"
    timeout 45 ssh "${SSH_OPTS[@]}" Administrator@127.0.0.1 '& C:\ci\collect_guest_diagnostics.ps1'
  } > "$diag_file" 2>&1 || true
}

has_hv_crash_log() {
  [[ -s "$QEMU_CRASH_LOG" ]] && grep -Fq 'HV crash parameters:' "$QEMU_CRASH_LOG"
}

# Prints concise C: free space, pagefile, CrashControl, and dump-related System events directly to
# the job log when MEMORY.DMP is not collected after a crash, NMI, reset, or self-test. Queries each
# provider separately so an unregistered provider never suppresses the rest and boot-time event
# volume cannot push early crash-dump entries out of a fixed window.
log_missing_dump_diagnostics() {
  local ps_cmd
  read -r -d '' ps_cmd <<'PS' || true
$drive = Get-PSDrive -Name C -ErrorAction SilentlyContinue
if ($null -ne $drive) {
  Write-Output ('C: FreeBytes={0} UsedBytes={1}' -f $drive.Free, $drive.Used)
}
$pf = @(Get-CimInstance -ClassName Win32_PageFileUsage -ErrorAction SilentlyContinue)
if ($pf.Count -eq 0) {
  Write-Output 'PageFileUsage: (none)'
} else {
  foreach ($p in $pf) {
    Write-Output ('PageFile: {0} AllocatedMB={1} PeakMB={2}' -f $p.Name, $p.AllocatedBaseSize, $p.PeakUsage)
  }
}
$cc = Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl' -ErrorAction SilentlyContinue
if ($null -ne $cc) {
  Write-Output ('CrashControl: CrashDumpEnabled={0} AutoReboot={1} AlwaysKeepMemoryDump={2} DumpFile={3}' -f $cc.CrashDumpEnabled, $cc.AutoReboot, $cc.AlwaysKeepMemoryDump, $cc.DumpFile)
}
$providers = @('volmgr', 'SaveDump', 'Microsoft-Windows-WER-SystemErrorReporting', 'Microsoft-Windows-Kernel-Power')
$rawEvents = foreach ($prov in $providers) {
  Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = $prov } -MaxEvents 25 -ErrorAction SilentlyContinue
}
$events = @($rawEvents | Sort-Object TimeCreated -Descending | Select-Object -First 25)
if ($events.Count -eq 0) {
  Write-Output 'Crash-dump System events: (none)'
} else {
  foreach ($ev in $events) {
    $ts = if ($null -ne $ev.TimeCreated) { $ev.TimeCreated.ToUniversalTime().ToString('o') } else { '<n/a>' }
    $msg = if ($null -ne $ev.Message) { ($ev.Message -replace '\r?\n', ' ').Trim() } else { '' }
    if ($msg.Length -gt 400) { $msg = $msg.Substring(0, 400) + '...' }
    Write-Output ('[{0}] Id={1} Level={2} Provider={3} :: {4}' -f $ts, $ev.Id, $ev.LevelDisplayName, $ev.ProviderName, $msg)
  }
}
PS
  log "Collecting crash-dump System events and C:/CrashControl state (MEMORY.DMP not collected)"
  # shellcheck disable=SC2029 # PowerShell executed verbatim on the guest.
  timeout 30 ssh "${SSH_OPTS[@]}" Administrator@127.0.0.1 "$ps_cmd" || true
}

# Copies and compresses the newest non-empty minidump as MINIDUMP.DMP.7z when MEMORY.DMP is not
# collected. Pass "false" when probing opportunistically after a MEMORY.DMP copy/compression failure
# so an absent minidump prints a note instead of an ERROR.
collect_minidump_fallback() {
  local expect_present="${1:-true}" minidump_name=""
  minidump_name="$(timeout 30 ssh "${SSH_OPTS[@]}" Administrator@127.0.0.1 \
    "Get-ChildItem -LiteralPath 'C:\Windows\Minidump' -Filter '*.dmp' -File -ErrorAction SilentlyContinue | Where-Object { \$_.Length -gt 0 } | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1 -ExpandProperty Name" \
    2>/dev/null | tr -d '\r\n' || true)"
  if [[ -z "$minidump_name" && "$expect_present" != true ]]; then
    echo "No fallback minidump found in C:\\Windows\\Minidump."
    return 0
  fi
  rm -f "$WORK_DIR/MINIDUMP.DMP" "$RESULTS_DIR/MINIDUMP.DMP.7z"
  if [[ "$minidump_name" =~ ^[A-Za-z0-9_][A-Za-z0-9._-]*\.[dD][mM][pP]$ ]] \
      && scp "${SCP_OPTS[@]}" "Administrator@127.0.0.1:C:/Windows/Minidump/${minidump_name}" "$WORK_DIR/MINIDUMP.DMP" \
      && 7z a -t7z -mx=3 "$RESULTS_DIR/MINIDUMP.DMP.7z" "$WORK_DIR/MINIDUMP.DMP" >/dev/null; then
    rm -f "$WORK_DIR/MINIDUMP.DMP"
    echo "MINIDUMP.DMP.7z: $(du -h "$RESULTS_DIR/MINIDUMP.DMP.7z" | cut -f1) (source: C:\\Windows\\Minidump\\${minidump_name}, NMI injected: $NMI_INJECTED)"
    MINIDUMP_COLLECTED=true
  else
    rm -f "$WORK_DIR/MINIDUMP.DMP" "$RESULTS_DIR/MINIDUMP.DMP.7z"
    echo "ERROR: failed to collect or compress fallback minidump '${minidump_name:-<none>}' from C:\\Windows\\Minidump." >&2
  fi
}

# Brings the guest back after a crash or hang if needed, then copies logs, scorecards and MEMORY.DMP.
collect_results() {
  local test_rc="$1" prev_boot="$2" scenario_tag="${3:-}" guest_up=false expect_crash=0 test_rc_zero=0
  local tag_prefix="${scenario_tag:+${scenario_tag}-}"
  local post_crash_settle=8 post_nmi_settle=10 reset_settle=5 reset_attempt
  local nmi_reason="" nmi_diag_tag=""
  if (( POST_CRASH_SSH_TIMEOUT < post_crash_settle )); then post_crash_settle="$POST_CRASH_SSH_TIMEOUT"; fi
  if (( POST_NMI_SSH_TIMEOUT < post_nmi_settle )); then post_nmi_settle="$POST_NMI_SSH_TIMEOUT"; fi
  if (( CRASH_RESET_TIMEOUT < reset_settle )); then reset_settle="$CRASH_RESET_TIMEOUT"; fi
  if [[ $test_rc -eq 0 ]]; then
    test_rc_zero=1
  fi
  if [[ $test_rc -eq 124 ]]; then
    local timeout_msg="$TEST_TIMEOUT_REASON"
    nmi_reason="$TEST_TIMEOUT_REASON"
    if [[ -z "$timeout_msg" ]]; then
      timeout_msg="exceeded ${GUEST_TEST_TIMEOUT}s"
      nmi_reason="timeout ${GUEST_TEST_TIMEOUT}s"
    fi
    echo "Test shard timed out (${timeout_msg})."
    nmi_diag_tag="timeout"
  elif [[ $test_rc -ne 0 ]]; then
    # SSH can drop because of a real BugCheck: give Windows time to write the dump and reboot.
    sleep "$post_crash_settle"
    if [[ $test_rc -eq 255 ]]; then
      expect_crash=1
    fi
    if wait_for_ssh "$POST_CRASH_SSH_TIMEOUT" "" \
        "post-failure wait_for_ssh (rc=${test_rc}, max_wait=${POST_CRASH_SSH_TIMEOUT}s)" \
        "no-ssh-${tag_prefix}pre-nmi.ppm"; then
      guest_up=true
    elif kill -0 "$QEMU_PID" 2>/dev/null; then
      if has_hv_crash_log; then
        log "Hyper-V crash MSR entry already logged in $QEMU_CRASH_LOG; skipping NMI and proceeding to disk quiesce and system_reset"
        expect_crash=1
      else
        nmi_reason="SSH unreachable after exit code ${test_rc}"
        nmi_diag_tag="rc=${test_rc}"
      fi
    fi
  else
    if wait_for_ssh 60 "" "post-test wait_for_ssh (rc=0, max_wait=60s)" "no-ssh-${tag_prefix}post-test.ppm"; then
      guest_up=true
    fi
  fi

  if [[ -n "$nmi_reason" ]]; then
    inject_nmi "$nmi_reason"
    expect_crash=1
    sleep "$post_nmi_settle"
    if wait_for_ssh "$POST_NMI_SSH_TIMEOUT" "$prev_boot" \
        "post-NMI wait_for_ssh (${nmi_diag_tag}, max_wait=${POST_NMI_SSH_TIMEOUT}s)" \
        "no-ssh-${tag_prefix}post-nmi.ppm"; then
      guest_up=true
    fi
  fi

  # If the guest stays wedged (e.g. a BSOD stuck after finishing the pagefile dump), wait for hd0
  # writes to quiesce and reset the same VM in place so SaveDump can flush C:\Windows\MEMORY.DMP.
  # Within one live QEMU process, system_reset drains/cancels in-flight AHCI AIO and keeps completed
  # writes visible in the open BlockBackend even with cache=unsafe.
  if [[ "$guest_up" != true ]] && kill -0 "$QEMU_PID" 2>/dev/null; then
    for (( reset_attempt = 1; reset_attempt <= CRASH_RESET_ATTEMPTS; reset_attempt++ )); do
      if ! wait_for_hd0_quiesce; then
        break
      fi
      if ! kill -0 "$QEMU_PID" 2>/dev/null; then
        echo "ERROR: QEMU exited before system_reset attempt ${reset_attempt}/${CRASH_RESET_ATTEMPTS}." >&2
        break
      fi
      log "Guest still unreachable; issuing QEMU system_reset on persisted overlay (attempt ${reset_attempt}/${CRASH_RESET_ATTEMPTS})"
      SYSTEM_RESET_USED=true
      expect_crash=1
      qemu_monitor "system_reset"
      sleep "$reset_settle"
      if wait_for_ssh "$CRASH_RESET_TIMEOUT" "$prev_boot" \
          "post-reset attempt ${reset_attempt}/${CRASH_RESET_ATTEMPTS} (max_wait=${CRASH_RESET_TIMEOUT}s)" \
          "no-ssh-${tag_prefix}reset-attempt-${reset_attempt}.ppm"; then
        guest_up=true
        break
      fi
    done
  fi

  if has_hv_crash_log; then
    log "Hyper-V crash MSR entries ($QEMU_CRASH_LOG):"
    grep -F 'HV crash parameters:' "$QEMU_CRASH_LOG" | tail -n 10 || true
  fi

  if [[ "$guest_up" != true ]]; then
    echo "ERROR: guest did not come back; no logs or dump can be collected." >&2
    return 1
  fi

  local dump_rc=0
  : > "$BUGCHECK_LOG"
  # After a crash, wait (up to ~45s) for SaveDump to finish copying C:\Windows\MEMORY.DMP from pagefile.sys.
  # On a clean green shard (test_rc == 0, after guest Assert-NoBugCheck), a single check suffices;
  # never break early when a crash/NMI is expected or while MEMORY.DMP is still growing.
  # shellcheck disable=SC2016 # PowerShell variables, expanded by the guest.
  guest_ssh "
    \$expectCrash = ($expect_crash -ne 0)
    \$testRcZero = ($test_rc_zero -ne 0)
    \$dump = 'C:\Windows\MEMORY.DMP'
    for (\$i = 0; \$i -lt 15; \$i++) {
      \$crashed = Get-WinEvent -FilterHashtable @{ LogName = 'System'; Id = 1001; ProviderName = 'Microsoft-Windows-WER-SystemErrorReporting' } -MaxEvents 1 -ErrorAction SilentlyContinue
      \$hasDump = Test-Path -LiteralPath \$dump
      if (-not \$expectCrash -and -not \$crashed -and -not \$hasDump -and (\$testRcZero -or \$i -ge 2)) { break }
      if (\$hasDump) {
        \$size = (Get-Item -LiteralPath \$dump).Length; Start-Sleep -Seconds 3
        if (\$size -gt 0 -and \$size -eq (Get-Item -LiteralPath \$dump).Length) { break }
      } else { Start-Sleep -Seconds 3 }
    }
    Get-WinEvent -FilterHashtable @{ LogName = 'System'; Id = 1001; ProviderName = 'Microsoft-Windows-WER-SystemErrorReporting' } -MaxEvents 3 -ErrorAction SilentlyContinue |
      Format-List TimeCreated, Message
    if (Test-Path -LiteralPath \$dump) { exit 42 }
    if (Get-ChildItem -LiteralPath 'C:\Windows\Minidump' -Filter '*.dmp' -File -ErrorAction SilentlyContinue | Where-Object { \$_.Length -gt 0 } | Select-Object -First 1) { exit 43 }
    exit 0
  " > "$BUGCHECK_LOG" || dump_rc=$?
  cat "$BUGCHECK_LOG"

  if [[ "$SHARD" == "installer" ]]; then
    mkdir -p "$RESULTS_DIR/installer-logs" "$RESULTS_DIR/installer-results"
    rm -rf "$RESULTS_DIR/installer-logs/$scenario_tag"
    scp "${SCP_OPTS[@]}" -r "Administrator@127.0.0.1:C:/ci/installer-logs/$scenario_tag" "$RESULTS_DIR/installer-logs/" 2>/dev/null || true
    scp "${SCP_OPTS[@]}" "Administrator@127.0.0.1:C:/ci/installer-results/*.json" "$RESULTS_DIR/installer-results/" 2>/dev/null || true
  else
    scp "${SCP_OPTS[@]}" "Administrator@127.0.0.1:C:/ci/dokan_install*.log" "$RESULTS_DIR/" 2>/dev/null || true
    scp "${SCP_OPTS[@]}" "Administrator@127.0.0.1:C:/ci/guest_tests.log" "$RESULTS_DIR/" 2>/dev/null || true
    scp "${SCP_OPTS[@]}" -r "Administrator@127.0.0.1:C:/ci/fstest-results" "$RESULTS_DIR/" 2>/dev/null || true
  fi

  if [[ $dump_rc -eq 42 ]]; then
    log "Collecting C:\\Windows\\MEMORY.DMP"
    rm -f "$WORK_DIR/MEMORY.DMP" "$RESULTS_DIR/MEMORY.DMP.7z"
    if scp "${SCP_OPTS[@]}" "Administrator@127.0.0.1:C:/Windows/MEMORY.DMP" "$WORK_DIR/MEMORY.DMP" \
        && 7z a -t7z -mx=3 "$RESULTS_DIR/MEMORY.DMP.7z" "$WORK_DIR/MEMORY.DMP" >/dev/null; then
      rm -f "$WORK_DIR/MEMORY.DMP"
      echo "MEMORY.DMP.7z: $(du -h "$RESULTS_DIR/MEMORY.DMP.7z" | cut -f1) (NMI injected: $NMI_INJECTED)"
      DUMP_COLLECTED=true
    else
      rm -f "$WORK_DIR/MEMORY.DMP" "$RESULTS_DIR/MEMORY.DMP.7z"
      echo "ERROR: failed to collect or compress C:\\Windows\\MEMORY.DMP." >&2
      collect_minidump_fallback false
    fi
  elif [[ $dump_rc -eq 43 ]]; then
    echo "WARNING: C:\\Windows\\MEMORY.DMP is missing; attempting fallback minidump collection from C:\\Windows\\Minidump." >&2
    collect_minidump_fallback true
  fi
  if [[ "$DUMP_COLLECTED" != true ]]; then
    if [[ $dump_rc -ne 42 ]]; then
      if [[ "$NMI_INJECTED" == true ]]; then
        echo "ERROR: an NMI was injected but Windows wrote no MEMORY.DMP." >&2
      elif [[ "$SYSTEM_RESET_USED" == true ]]; then
        echo "ERROR: guest required system_reset recovery but Windows wrote no MEMORY.DMP." >&2
      fi
    fi
    if [[ $dump_rc -eq 42 || $dump_rc -eq 43 || $expect_crash -ne 0 || "$SIMULATE" != "none" ]] \
        || grep -q '[^[:space:]]' "$BUGCHECK_LOG"; then
      log_missing_dump_diagnostics
    fi
  fi

  if [[ "$SIMULATE" == "none" && ( $test_rc -ne 0 || $dump_rc -eq 42 || $dump_rc -eq 43 || "$SYSTEM_RESET_USED" == true ) ]]; then
    collect_failure_diagnostics "$test_rc" "$dump_rc" "$scenario_tag"
  fi

  # Best-effort graceful shutdown with a 5s cap (overlay is throw-away and artifacts are already copied).
  guest_ssh 'Stop-Computer -Force' >/dev/null 2>&1 || true
  for _ in $(seq 1 5); do
    kill -0 "$QEMU_PID" 2>/dev/null || break
    sleep 1
  done
  stop_qemu

  [[ $dump_rc -eq 0 && "$DUMP_COLLECTED" != true && "$MINIDUMP_COLLECTED" != true && "$NMI_INJECTED" != true && "$SYSTEM_RESET_USED" != true ]]
}

validate_payload

NMI_INJECTED=false
SYSTEM_RESET_USED=false
DUMP_COLLECTED=false
MINIDUMP_COLLECTED=false
boot_secs=0
boot_retries=0
test_secs=0
test_rc=0
collect_rc=0

boot_guest() {
  local label="$1" screen_prefix="${2:-}" t_boot boot_ok=false boot_attempt elapsed retries_this=0
  log "Booting guest ($label)"
  t_boot=$(date +%s)
  # Under nested KVM Windows occasionally stalls on the pre-spinner boot logo; retry on a fresh
  # overlay up to BOOT_MAX_ATTEMPTS times (default: 4 x 60s = 240s budget, vs 17-26s normal boot).
  # Retain boot-stall-diag.txt and no-ssh-boot-*.ppm even when a retry succeeds so transient
  # stalls still upload monitor dumps in vm-logs.
  for (( boot_attempt = 1; boot_attempt <= BOOT_MAX_ATTEMPTS; boot_attempt++ )); do
    if ! start_qemu; then
      echo "ERROR: failed to launch QEMU for ${label}." >&2
      return 1
    fi
    if wait_for_ssh "$BOOT_ATTEMPT_TIMEOUT" "" \
        "boot attempt ${boot_attempt}/${BOOT_MAX_ATTEMPTS} (${label}, max_wait=${BOOT_ATTEMPT_TIMEOUT}s)" \
        "no-ssh-boot-${screen_prefix}attempt-${boot_attempt}.ppm"; then
      boot_ok=true
      break
    fi
    if (( boot_attempt < BOOT_MAX_ATTEMPTS )); then
      retries_this=$((retries_this + 1))
      boot_retries=$((boot_retries + 1))
      echo "WARNING: guest not reachable after ${BOOT_ATTEMPT_TIMEOUT}s (boot attempt ${boot_attempt}/${BOOT_MAX_ATTEMPTS}); retrying with a fresh overlay." >&2
    fi
  done
  if [[ "$boot_ok" != true ]]; then
    echo "ERROR: guest failed to boot after ${BOOT_MAX_ATTEMPTS} attempts." >&2
    return 1
  fi
  elapsed=$(( $(date +%s) - t_boot ))
  boot_secs=$((boot_secs + elapsed))
  log "Guest reachable over SSH after ${elapsed}s (boot retries: ${retries_this})"
}

run_installer_scenario() {
  local scenario="$1" pre_boot_time="" reboot_before="" base_cmd="" pre_cmd="" post_cmd=""
  local t_phase scen_rc=0 scen_collect_rc=0 shutdown_rc=0 phase_secs=0
  SERIAL_LOG="$RESULTS_DIR/serial-${scenario}.log"
  QEMU_CRASH_LOG="$RESULTS_DIR/qemu-guest-errors-${scenario}.log"
  : > "$SERIAL_LOG"
  NMI_INJECTED=false
  SYSTEM_RESET_USED=false
  DUMP_COLLECTED=false
  MINIDUMP_COLLECTED=false
  TEST_TIMEOUT_REASON=""

  if ! boot_guest "shard=installer, scenario=${scenario}" "${scenario}-"; then
    test_rc=1
    return 0
  fi

  pre_boot_time="$(get_guest_boot_time || true)"
  if ! stage_guest_files; then
    echo "ERROR: failed to stage installer files for ${scenario}." >&2
    scen_rc=1
  else
    # The baked image clears the pagefile at shutdown only so baking compacts well, and its 20 GiB disk
    # leaves free space below Windows' default auto-delete threshold for MEMORY.DMP.
    guest_ssh "\$ErrorActionPreference = 'Stop'; Set-ItemProperty -Path 'HKLM:\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management' -Name 'ClearPageFileAtShutdown' -Type DWord -Value 0; Set-ItemProperty -Path 'HKLM:\\SYSTEM\\CurrentControlSet\\Control\\CrashControl' -Name 'AlwaysKeepMemoryDump' -Type DWord -Value 1" || echo "WARNING: failed to configure crash-dump preservation registry values." >&2
    base_cmd="& C:\\ci\\verify_installer_coexistence.ps1 -Dokan3Installer C:\\ci\\DokanSetup.exe -Dokan2Installer C:\\ci\\DokanSetup_v2.exe -Scenario ${scenario} -StateFile C:\\ci\\state.json -LogDir C:\\ci\\installer-logs\\${scenario} -InstallDevFiles \$true -CleanupSurvivor"
    pre_cmd="${base_cmd} -Phase PreReboot -ResultsJson C:\\ci\\installer-results\\${scenario}_pre.json"
    log "Running installer scenario ${scenario} (PreReboot, timeout ${GUEST_TEST_TIMEOUT}s, idle timeout ${GUEST_IDLE_TIMEOUT}s)"
    t_phase=$(date +%s)
    run_guest_with_watchdog "$pre_cmd" || scen_rc=$?
    phase_secs=$(( $(date +%s) - t_phase ))
    test_secs=$((test_secs + phase_secs))
    log "Installer scenario ${scenario} PreReboot exited with code ${scen_rc} after ${phase_secs}s"
  fi

  if [[ $scen_rc -eq 0 ]]; then
    reboot_before="$(get_guest_boot_time || true)"
    if [[ -z "$reboot_before" ]]; then
      echo "ERROR: failed to read guest LastBootUpTime before rebooting after ${scenario} PreReboot." >&2
      scen_rc=1
    elif [[ -n "$pre_boot_time" && "$reboot_before" != "$pre_boot_time" ]]; then
      echo "ERROR: guest unexpectedly rebooted during ${scenario} PreReboot (${pre_boot_time} -> ${reboot_before})." >&2
      pre_boot_time="$reboot_before"
      scen_rc=1
    else
      pre_boot_time="$reboot_before"
      log "Rebooting guest after ${scenario} PreReboot (boot time: ${reboot_before})"
      guest_ssh 'shutdown.exe /r /t 2 /f' >/dev/null 2>&1 || shutdown_rc=$?
      if [[ $shutdown_rc -ne 0 && $shutdown_rc -ne 255 ]]; then
        echo "WARNING: shutdown.exe returned exit code ${shutdown_rc}; still waiting for reboot." >&2
      fi
      if wait_for_ssh "$INSTALLER_REBOOT_TIMEOUT" "$reboot_before" \
          "installer ${scenario} reboot (max_wait=${INSTALLER_REBOOT_TIMEOUT}s)" \
          "no-ssh-installer-${scenario}-reboot.ppm"; then
        pre_boot_time="$(get_guest_boot_time || true)"
        post_cmd="${base_cmd} -Phase PostReboot -ResultsJson C:\\ci\\installer-results\\${scenario}_post.json"
        log "Running installer scenario ${scenario} (PostReboot, timeout ${GUEST_TEST_TIMEOUT}s, idle timeout ${GUEST_IDLE_TIMEOUT}s)"
        t_phase=$(date +%s)
        run_guest_with_watchdog "$post_cmd" || scen_rc=$?
        phase_secs=$(( $(date +%s) - t_phase ))
        test_secs=$((test_secs + phase_secs))
        log "Installer scenario ${scenario} PostReboot exited with code ${scen_rc} after ${phase_secs}s"
      elif kill -0 "$QEMU_PID" 2>/dev/null; then
        scen_rc=124
        TEST_TIMEOUT_REASON="reboot timeout after ${scenario} PreReboot (${INSTALLER_REBOOT_TIMEOUT}s)"
      else
        scen_rc=1
      fi
    fi
  fi

  collect_results "$scen_rc" "$pre_boot_time" "$scenario" || scen_collect_rc=$?
  test_rc="$scen_rc"
  collect_rc="$scen_collect_rc"
}

rm -rf "$RESULTS_DIR/fstest-results" "$RESULTS_DIR/installer-logs" \
  "$RESULTS_DIR/installer-results" "$RESULTS_DIR/MEMORY.DMP.7z" \
  "$RESULTS_DIR/MINIDUMP.DMP.7z" \
  "$RESULTS_DIR"/no-ssh-*.ppm "$RESULTS_DIR/hang-screen.ppm" \
  "$RESULTS_DIR/boot-stall-diag.txt" \
  "$RESULTS_DIR"/qemu-guest-errors*.log \
  "$RESULTS_DIR/guest_tests.log" "$RESULTS_DIR/guest_diagnostics.txt" \
  "$RESULTS_DIR"/guest_diagnostics-*.txt "$RESULTS_DIR"/serial-*.log \
  "$RESULTS_DIR"/dokan_install*.log
if [[ "$SHARD" == "installer" ]]; then
  rm -f "$RESULTS_DIR/serial.log"
  for scenario in All CoexistenceUninstall2First; do
    run_installer_scenario "$scenario"
    if [[ $test_rc -ne 0 || $collect_rc -ne 0 ]]; then
      break
    fi
  done
else
  if ! boot_guest "shard=$SHARD, simulate=$SIMULATE"; then
    exit 1
  fi

  pre_boot_time="$(get_guest_boot_time || true)"
  stage_guest_files

  guest_cmd="& C:\\ci\\run_guest_tests.ps1 -Shard $SHARD"
  case "$SIMULATE" in
    bugcheck) guest_cmd+=" -SimulateBugCheck" ;;
    hang) guest_cmd+=" -SimulateHang" ;;
    none|*) ;;
  esac

  log "Running: $guest_cmd (timeout ${GUEST_TEST_TIMEOUT}s, idle timeout ${GUEST_IDLE_TIMEOUT}s)"
  t_test=$(date +%s)
  test_rc=0
  run_guest_with_watchdog "$guest_cmd" || test_rc=$?
  test_secs=$(( $(date +%s) - t_test ))
  log "Guest tests exited with code $test_rc after ${test_secs}s"

  collect_rc=0
  collect_results "$test_rc" "$pre_boot_time" || collect_rc=$?
fi

cat <<EOF
=== Summary ===
Boot to SSH:           ${boot_secs}s (retries: ${boot_retries})
Tests:                 ${test_secs}s (exit code $test_rc)
NMI injected:          $NMI_INJECTED
System reset used:     $SYSTEM_RESET_USED
Crash dump collected:  $DUMP_COLLECTED
Minidump collected:    $MINIDUMP_COLLECTED
EOF

if [[ "$SIMULATE" != "none" ]]; then
  # Self-test: success means a dump was produced and collected.
  [[ "$DUMP_COLLECTED" == true ]]
  exit $?
fi
[[ $test_rc -eq 0 && $collect_rc -eq 0 ]]
