#!/usr/bin/env bash
# Boots a baked Windows Server Core image under QEMU/KVM, disables Driver Verifier
# with a clean reboot, installs Dokan 3.x (and offline-cached Dokan 2.x MSI when
# selected), executes scripts/run_bench.ps1, and collects raw JSON reports and logs.
#
# Usage: run_vm_bench.sh <image_dir> <payload_dir> <results_dir>
#
# <payload_dir> must contain:
#   - dokan_bench.exe
#   - dokan3/{dokan3.sys,dokan3.dll,dokannp3.dll,dokanctl.exe,memfs.exe,mirror.exe}
#     (when BENCH_TARGETS includes dokan3_*)
#   - bench-cache/<pinned Dokan 2.x MSI filename from tests/bench/v2_baseline.json>
#     (when BENCH_TARGETS includes dokan2_*)
#
# Environment:
#   BENCH_PROFILE                 quick | standard | full (default: quick)
#   BENCH_TARGETS                 comma-separated target list (default: all 5 targets)
#   BENCH_FILTER                  optional dokan_bench --filter glob pattern
#   BENCH_REPS                    optional positive integer override
#   BENCH_WARMUP_REPS             optional non-negative integer override
#   BENCH_TARGET_REP_MS           optional positive integer override
#   BENCH_IO_FILE_MB              optional positive integer override
#   BENCH_SEED                    optional hex or decimal uint64 seed
#   BENCH_MEMFS_CASE_INSENSITIVE  true | false (default: false)
#   BENCH_MIRROR_IMPERSONATE      true | false (default: false)
#   BENCH_DOKAN3_MEMFS_EXTRA_ARGS optional space-separated extra args for v3 memfs A/B
#   BENCH_DOKAN3_MIRROR_EXTRA_ARGS optional space-separated extra args for v3 mirror A/B
#   BENCH_EXTRA_LABEL             label suffix for extra v3 target (default: extra)
#   BENCH_TEST_TIMEOUT            overall guest timeout in seconds (default: 5400)
#   BENCH_IDLE_TIMEOUT            SSH output silence timeout in seconds (default: 600; 0 disables)
#   SSH_PORT                      loopback port forwarded to guest SSH (default: 2222)
#   BOOT_MAX_ATTEMPTS             boot and verifier-reset reboot retries (default: 4)
#   BOOT_ATTEMPT_TIMEOUT          seconds per boot attempt (default: 60)
#   REBOOT_TIMEOUT                seconds to wait for SSH after verifier-reset reboot (default: 180)
#
# Guest network: user-mode NAT with restrict=on (no outbound access); only SSH is forwarded to localhost.
set -euo pipefail

usage='usage: run_vm_bench.sh <image_dir> <payload_dir> <results_dir>'
IMAGE_DIR="${1:?$usage}"
PAYLOAD_DIR="${2:?$usage}"
RESULTS_DIR="${3:?$usage}"

BENCH_PROFILE="${BENCH_PROFILE:-quick}"
BENCH_TARGETS="${BENCH_TARGETS:-ntfs,dokan2_memfs,dokan2_mirror,dokan3_memfs,dokan3_mirror}"
BENCH_FILTER="${BENCH_FILTER:-}"
BENCH_REPS="${BENCH_REPS:-}"
BENCH_WARMUP_REPS="${BENCH_WARMUP_REPS:-}"
BENCH_TARGET_REP_MS="${BENCH_TARGET_REP_MS:-}"
BENCH_IO_FILE_MB="${BENCH_IO_FILE_MB:-}"
BENCH_SEED="${BENCH_SEED:-}"
BENCH_MEMFS_CASE_INSENSITIVE="${BENCH_MEMFS_CASE_INSENSITIVE:-false}"
BENCH_MIRROR_IMPERSONATE="${BENCH_MIRROR_IMPERSONATE:-false}"
BENCH_DOKAN3_MEMFS_EXTRA_ARGS="${BENCH_DOKAN3_MEMFS_EXTRA_ARGS:-}"
BENCH_DOKAN3_MIRROR_EXTRA_ARGS="${BENCH_DOKAN3_MIRROR_EXTRA_ARGS:-}"
BENCH_EXTRA_LABEL="${BENCH_EXTRA_LABEL:-extra}"

BENCH_TEST_TIMEOUT="${BENCH_TEST_TIMEOUT:-5400}"
BENCH_IDLE_TIMEOUT="${BENCH_IDLE_TIMEOUT:-600}"
SSH_PORT="${SSH_PORT:-2222}"
BOOT_MAX_ATTEMPTS="${BOOT_MAX_ATTEMPTS:-4}"
BOOT_ATTEMPT_TIMEOUT="${BOOT_ATTEMPT_TIMEOUT:-60}"
REBOOT_TIMEOUT="${REBOOT_TIMEOUT:-180}"

case "$BENCH_PROFILE" in
  quick|standard|full) ;;
  *) echo "ERROR: invalid BENCH_PROFILE '$BENCH_PROFILE' (expected quick|standard|full)." >&2; exit 2 ;;
esac
case "$BENCH_MEMFS_CASE_INSENSITIVE" in
  true|false) ;;
  *) echo "ERROR: invalid BENCH_MEMFS_CASE_INSENSITIVE '$BENCH_MEMFS_CASE_INSENSITIVE' (expected true|false)." >&2; exit 2 ;;
esac
case "$BENCH_MIRROR_IMPERSONATE" in
  true|false) ;;
  *) echo "ERROR: invalid BENCH_MIRROR_IMPERSONATE '$BENCH_MIRROR_IMPERSONATE' (expected true|false)." >&2; exit 2 ;;
esac
if [[ ! "$BENCH_EXTRA_LABEL" =~ ^[A-Za-z0-9_-]+$ ]]; then
  echo "ERROR: invalid BENCH_EXTRA_LABEL '$BENCH_EXTRA_LABEL'." >&2
  exit 2
fi
if [[ ! "$BENCH_FILTER" =~ ^[A-Za-z0-9_.*,?-]*$ ]]; then
  echo "ERROR: invalid BENCH_FILTER '$BENCH_FILTER'." >&2
  exit 2
fi
if [[ -n "$BENCH_REPS" && ! "$BENCH_REPS" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: BENCH_REPS must be a positive integer." >&2
  exit 2
fi
if [[ -n "$BENCH_WARMUP_REPS" && ! "$BENCH_WARMUP_REPS" =~ ^[0-9]+$ ]]; then
  echo "ERROR: BENCH_WARMUP_REPS must be a non-negative integer." >&2
  exit 2
fi
if [[ -n "$BENCH_TARGET_REP_MS" && ! "$BENCH_TARGET_REP_MS" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: BENCH_TARGET_REP_MS must be a positive integer." >&2
  exit 2
fi
if [[ -n "$BENCH_IO_FILE_MB" && ! "$BENCH_IO_FILE_MB" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: BENCH_IO_FILE_MB must be a positive integer." >&2
  exit 2
fi
if [[ -n "$BENCH_SEED" && ! "$BENCH_SEED" =~ ^(0x[0-9a-fA-F]+|[0-9]+)$ ]]; then
  echo "ERROR: invalid BENCH_SEED '$BENCH_SEED'." >&2
  exit 2
fi
if [[ ! "$BENCH_TEST_TIMEOUT" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$BENCH_IDLE_TIMEOUT" =~ ^[0-9]+$ ]] \
    || [[ ! "$BOOT_MAX_ATTEMPTS" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$BOOT_ATTEMPT_TIMEOUT" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$REBOOT_TIMEOUT" =~ ^[1-9][0-9]*$ ]] \
    || [[ ! "$SSH_PORT" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: timeout/retry/port environment variables must be valid integers." >&2
  exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
# shellcheck source=scripts/ci/vm/common.sh
source "$SCRIPT_DIR/common.sh"

WORK_DIR="$(mktemp -d "${RUNNER_TEMP:-/tmp}/vm-bench.XXXXXX")"
chmod 700 "$WORK_DIR"
mkdir -p "$RESULTS_DIR"

CONFIG_JSON="$WORK_DIR/bench_config.json"
NEED_V2=false
NEED_V3=false

# Validate targets and extra args strictly and materialize bench_config.json so
# guest execution needs zero shell/PowerShell argument interpolation.
build_bench_config() {
  local summary
  summary="$(
    BENCH_PROFILE="$BENCH_PROFILE" \
    BENCH_TARGETS="$BENCH_TARGETS" \
    BENCH_FILTER="$BENCH_FILTER" \
    BENCH_REPS="$BENCH_REPS" \
    BENCH_WARMUP_REPS="$BENCH_WARMUP_REPS" \
    BENCH_TARGET_REP_MS="$BENCH_TARGET_REP_MS" \
    BENCH_IO_FILE_MB="$BENCH_IO_FILE_MB" \
    BENCH_SEED="$BENCH_SEED" \
    BENCH_MEMFS_CASE_INSENSITIVE="$BENCH_MEMFS_CASE_INSENSITIVE" \
    BENCH_MIRROR_IMPERSONATE="$BENCH_MIRROR_IMPERSONATE" \
    BENCH_DOKAN3_MEMFS_EXTRA_ARGS="$BENCH_DOKAN3_MEMFS_EXTRA_ARGS" \
    BENCH_DOKAN3_MIRROR_EXTRA_ARGS="$BENCH_DOKAN3_MIRROR_EXTRA_ARGS" \
    BENCH_EXTRA_LABEL="$BENCH_EXTRA_LABEL" \
    python3 -B - "$CONFIG_JSON" <<'PY'
import json
import os
import re
import sys

out_path = sys.argv[1]
allowed_targets = {
    'ntfs',
    'dokan2_memfs',
    'dokan2_mirror',
    'dokan3_memfs',
    'dokan3_mirror',
}
raw_targets = [t.strip() for t in os.environ['BENCH_TARGETS'].split(',') if t.strip()]
targets = []
seen = set()
for t in raw_targets:
  if t not in allowed_targets:
    print(f"ERROR: invalid benchmark target '{t}'", file=sys.stderr)
    sys.exit(2)
  if t not in seen:
    seen.add(t)
    targets.append(t)
if not targets:
  print('ERROR: BENCH_TARGETS must contain at least one valid target.', file=sys.stderr)
  sys.exit(2)

token_re = re.compile(r'^[A-Za-z0-9_/:.=-]+$')

def parse_extra(env_name: str) -> list[str]:
  raw = os.environ.get(env_name, '').strip()
  if not raw:
    return []
  tokens = raw.split()
  for tok in tokens:
    if not token_re.match(tok):
      print(f"ERROR: unsafe token '{tok}' in {env_name}", file=sys.stderr)
      sys.exit(2)
  return tokens

def opt_int(env_name: str) -> int | None:
  val = os.environ.get(env_name, '').strip()
  return int(val) if val else None

cfg = {
    'profile': os.environ['BENCH_PROFILE'],
    'targets': targets,
    'filter': os.environ['BENCH_FILTER'],
    'reps': opt_int('BENCH_REPS'),
    'warmup_reps': opt_int('BENCH_WARMUP_REPS'),
    'target_rep_ms': opt_int('BENCH_TARGET_REP_MS'),
    'io_file_mb': opt_int('BENCH_IO_FILE_MB'),
    'seed': os.environ['BENCH_SEED'],
    'memfs_case_insensitive': os.environ['BENCH_MEMFS_CASE_INSENSITIVE'] == 'true',
    'mirror_impersonate': os.environ['BENCH_MIRROR_IMPERSONATE'] == 'true',
    'dokan3_memfs_extra_args': parse_extra('BENCH_DOKAN3_MEMFS_EXTRA_ARGS'),
    'dokan3_mirror_extra_args': parse_extra('BENCH_DOKAN3_MIRROR_EXTRA_ARGS'),
    'extra_target_label': os.environ['BENCH_EXTRA_LABEL'],
}
with open(out_path, 'w', encoding='utf-8') as f:
  json.dump(cfg, f, indent=2)
  f.write('\n')

need_v2 = any(t.startswith('dokan2_') for t in targets)
need_v3 = any(t.startswith('dokan3_') for t in targets)
print(f"{'true' if need_v2 else 'false'} {'true' if need_v3 else 'false'}")
PY
  )"
  read -r NEED_V2 NEED_V3 <<< "$summary"
}

validate_payload() {
  if [[ ! -f "$PAYLOAD_DIR/dokan_bench.exe" ]]; then
    echo "ERROR: payload is missing $PAYLOAD_DIR/dokan_bench.exe." >&2
    exit 1
  fi
  if [[ "$NEED_V3" == true ]]; then
    local f
    for f in dokan3.sys dokan3.dll dokannp3.dll dokanctl.exe memfs.exe mirror.exe; do
      if [[ ! -f "$PAYLOAD_DIR/dokan3/$f" ]]; then
        echo "ERROR: payload is missing $PAYLOAD_DIR/dokan3/$f." >&2
        exit 1
      fi
    done
  fi
  if [[ "$NEED_V2" == true ]]; then
    local v2_filename
    v2_filename="$(python3 -B -c "
import json, sys
with open(sys.argv[1], encoding='utf-8') as f:
    print(json.load(f)['dokan2_x64_msi']['filename'])
" "$REPO_ROOT/tests/bench/v2_baseline.json")"
    if [[ ! -f "$PAYLOAD_DIR/bench-cache/$v2_filename" ]]; then
      echo "ERROR: payload is missing offline-cached Dokan 2.x MSI $PAYLOAD_DIR/bench-cache/$v2_filename." >&2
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

# shellcheck disable=SC2329 # Invoked via trap cleanup EXIT.
cleanup() {
  stop_qemu
  rm -rf "$WORK_DIR"
}
trap cleanup EXIT

BASE_IMG="$IMAGE_DIR/base.qcow2"
SSH_KEY="$IMAGE_DIR/id_ed25519"
OVERLAY_IMG="$WORK_DIR/overlay.qcow2"
MON_SOCK="$WORK_DIR/monitor.sock"
SERIAL_LOG="$RESULTS_DIR/serial.log"

build_bench_config
validate_payload

chmod 600 "$SSH_KEY"
: > "$SERIAL_LOG"

log "Host CPU: $(host_cpu_model); QEMU CPU model: $QEMU_CPU"

start_qemu() {
  stop_qemu
  rm -f "$OVERLAY_IMG" "$MON_SOCK"
  qemu-img create -q -f qcow2 -b "$BASE_IMG" -F qcow2 "$OVERLAY_IMG"
  qemu-system-x86_64 \
    -enable-kvm \
    -machine q35,accel=kvm \
    -cpu "$QEMU_CPU" \
    -smp 4 \
    -m 6G \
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

wait_for_ssh() {
  local max_wait="$1" prev_boot="${2:-}" start attempt=0 err="" cur_boot="" poll_sleep=3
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
      echo "ERROR: no SSH after ${max_wait}s; saving screenshot." >&2
      qemu_monitor "screendump $RESULTS_DIR/no-ssh-screen.ppm"
      return 1
    fi
    sleep "$poll_sleep"
  done
}

stage_guest_files() {
  local stage="$WORK_DIR/guest-ci"
  rm -rf "$stage"
  mkdir -p "$stage/repo/scripts" "$stage/repo/tests/bench" "$stage/bench-cache"
  cp "$PAYLOAD_DIR/dokan_bench.exe" "$stage/"
  if [[ -d "$PAYLOAD_DIR/dokan3" ]]; then
    cp -r "$PAYLOAD_DIR/dokan3" "$stage/"
  fi
  if [[ -d "$PAYLOAD_DIR/bench-cache" ]]; then
    cp -r "$PAYLOAD_DIR/bench-cache"/. "$stage/bench-cache/"
  fi
  cp "$CONFIG_JSON" "$stage/bench_config.json"
  cp "$SCRIPT_DIR/run_guest_bench.ps1" "$SCRIPT_DIR/collect_guest_diagnostics.ps1" "$stage/"
  cp "$REPO_ROOT/scripts/build_helper.ps1" \
     "$REPO_ROOT/scripts/cmake_test_helper.ps1" \
     "$REPO_ROOT/scripts/fstest_common.ps1" \
     "$REPO_ROOT/scripts/run_bench.ps1" \
     "$stage/repo/scripts/"
  cp "$REPO_ROOT/tests/bench/v2_baseline.json" "$stage/repo/tests/bench/"
  guest_ssh 'Remove-Item -Recurse -Force C:\ci -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force -Path C:\ci | Out-Null'
  scp "${SCP_OPTS[@]}" -r "$stage"/* "Administrator@127.0.0.1:C:/ci/"
}

run_guest_with_watchdog() {
  local guest_cmd="$1"
  local rc=0
  set +e
  python3 -B - "$BENCH_TEST_TIMEOUT" "$BENCH_IDLE_TIMEOUT" -- \
      ssh "${SSH_OPTS[@]}" Administrator@127.0.0.1 "$guest_cmd" <<'PY'
import os
import select
import subprocess
import sys
import time

overall_timeout = int(sys.argv[1])
idle_timeout = int(sys.argv[2])
assert sys.argv[3] == '--'
cmd = sys.argv[4:]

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
timed_out = None

try:
  while True:
    now = time.monotonic()
    elapsed = now - start
    idle = now - last_output
    if elapsed >= overall_timeout:
      timed_out = f'overall timeout ({overall_timeout}s)'
      break
    if idle_timeout > 0 and idle >= idle_timeout:
      timed_out = f'idle timeout ({idle_timeout}s without guest output)'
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
  if timed_out is not None:
    print(f'ERROR: benchmark VM timed out: {timed_out}', file=sys.stderr)
    proc.terminate()
    try:
      proc.wait(timeout=2)
    except subprocess.TimeoutExpired:
      proc.kill()
      proc.wait()
  proc.stdout.close()

if timed_out is not None:
  sys.exit(124)
rc = proc.wait()
sys.exit(rc if rc >= 0 else 128 + (-rc))
PY
  rc=$?
  set -e
  return "$rc"
}

rm -rf "$RESULTS_DIR/json" "$RESULTS_DIR/no-ssh-screen.ppm" "$RESULTS_DIR/guest_diagnostics.txt" \
  "$RESULTS_DIR"/dokan2_install_*.log
mkdir -p "$RESULTS_DIR/json"

log "Booting benchmark VM (profile=$BENCH_PROFILE, targets=$BENCH_TARGETS)"
t_boot=$(date +%s)
boot_ok=false
for (( boot_attempt = 1; boot_attempt <= BOOT_MAX_ATTEMPTS; boot_attempt++ )); do
  start_qemu
  if wait_for_ssh "$BOOT_ATTEMPT_TIMEOUT"; then
    boot_ok=true
    break
  fi
  if (( boot_attempt < BOOT_MAX_ATTEMPTS )); then
    echo "WARNING: guest not reachable after ${BOOT_ATTEMPT_TIMEOUT}s (attempt ${boot_attempt}/${BOOT_MAX_ATTEMPTS}); retrying." >&2
  fi
done
if [[ "$boot_ok" != true ]]; then
  echo "ERROR: guest failed to boot after ${BOOT_MAX_ATTEMPTS} attempts." >&2
  exit 1
fi
log "Guest reachable over SSH after $(( $(date +%s) - t_boot ))s"

stage_guest_files

log "Resetting Driver Verifier inside guest and rebooting cleanly"
pre_boot_time="$(get_guest_boot_time || true)"
if [[ -z "$pre_boot_time" ]]; then
  echo "ERROR: failed to query guest LastBootUpTime before verifier-reset reboot." >&2
  exit 1
fi
timeout 300 ssh "${SSH_OPTS[@]}" Administrator@127.0.0.1 '& C:\ci\run_guest_bench.ps1 -Phase ResetVerifier'
guest_ssh 'Restart-Computer -Force' >/dev/null 2>&1 || true
sleep 5
reboot_ok=false
for (( reboot_attempt = 1; reboot_attempt <= BOOT_MAX_ATTEMPTS; reboot_attempt++ )); do
  if wait_for_ssh "$REBOOT_TIMEOUT" "$pre_boot_time"; then
    reboot_ok=true
    break
  fi
  if (( reboot_attempt < BOOT_MAX_ATTEMPTS )); then
    echo "WARNING: guest did not complete verifier-reset reboot within ${REBOOT_TIMEOUT}s (attempt ${reboot_attempt}/${BOOT_MAX_ATTEMPTS}); issuing QEMU system_reset on persisted overlay." >&2
    qemu_monitor "system_reset"
    sleep 5
  fi
done
if [[ "$reboot_ok" != true ]]; then
  echo "ERROR: guest did not come back over SSH after verifier-reset reboot (${BOOT_MAX_ATTEMPTS} attempts)." >&2
  exit 1
fi
log "Guest rebooted cleanly with Driver Verifier cleared"

log "Running guest benchmarks (timeout=${BENCH_TEST_TIMEOUT}s, idle=${BENCH_IDLE_TIMEOUT}s)"
t_bench=$(date +%s)
bench_rc=0
run_guest_with_watchdog '& C:\ci\run_guest_bench.ps1 -Phase RunBenchmarks -ConfigPath C:\ci\bench_config.json' || bench_rc=$?
log "Guest benchmark script exited with code $bench_rc after $(( $(date +%s) - t_bench ))s"

if wait_for_ssh 60; then
  has_rounds="$(guest_ssh 'if (Test-Path -LiteralPath C:\ci\bench-results\rounds -PathType Container) { Write-Output yes }' 2>/dev/null | tr -d '\r\n' || true)"
  scp_rc=0
  if [[ "$has_rounds" == "yes" ]]; then
    if [[ $bench_rc -eq 0 ]]; then
      scp "${SCP_OPTS[@]}" -r "Administrator@127.0.0.1:C:/ci/bench-results/rounds" "$RESULTS_DIR/json/" || scp_rc=$?
    else
      scp "${SCP_OPTS[@]}" -r "Administrator@127.0.0.1:C:/ci/bench-results/rounds" "$RESULTS_DIR/json/" 2>/dev/null || scp_rc=$?
    fi
  elif [[ $bench_rc -eq 0 ]]; then
    scp "${SCP_OPTS[@]}" "Administrator@127.0.0.1:C:/ci/bench-results/*.json" "$RESULTS_DIR/json/" || scp_rc=$?
  else
    scp "${SCP_OPTS[@]}" "Administrator@127.0.0.1:C:/ci/bench-results/*.json" "$RESULTS_DIR/json/" 2>/dev/null || scp_rc=$?
  fi
  scp "${SCP_OPTS[@]}" "Administrator@127.0.0.1:C:/ci/bench-cache/dokan2_install_*.log" "$RESULTS_DIR/" 2>/dev/null || true

  shopt -s nullglob
  collected_jsons=("$RESULTS_DIR/json"/*.json "$RESULTS_DIR/json"/rounds/round_*/*.json)
  shopt -u nullglob
  if [[ $bench_rc -eq 0 && ( $scp_rc -ne 0 || ${#collected_jsons[@]} -eq 0 ) ]]; then
    echo "ERROR: guest benchmark exited 0 but JSON result collection failed (scp_rc=$scp_rc, collected=${#collected_jsons[@]})." >&2
    bench_rc=1
  fi

  if [[ $bench_rc -ne 0 ]]; then
    timeout 45 ssh "${SSH_OPTS[@]}" Administrator@127.0.0.1 '& C:\ci\collect_guest_diagnostics.ps1' > "$RESULTS_DIR/guest_diagnostics.txt" 2>&1 || true
  fi
  guest_ssh 'Stop-Computer -Force' >/dev/null 2>&1 || true
  for _ in $(seq 1 5); do
    kill -0 "$QEMU_PID" 2>/dev/null || break
    sleep 1
  done
else
  echo "ERROR: guest unreachable during result collection." >&2
  if [[ $bench_rc -eq 0 ]]; then
    bench_rc=1
  fi
fi
stop_qemu

exit "$bench_rc"
