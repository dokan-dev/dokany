#!/usr/bin/env bash
# Bakes a test-ready Windows CI qcow2 image under QEMU/KVM (unattended install + provisioning).
#
# Usage: bake_image.sh <os_id> <output_dir>
#   os_id: must match scripts/ci/vm/os/<os_id>.env (e.g. server2016, server2019, server2022, server2025, win11-26h2)
#
# Output (<output_dir>): base.qcow2 (compacted, uncompressed; actions/cache compresses it with zstd),
# id_ed25519 (the key authorized for SSH into the guest as Administrator), and vm_uuid (the unique
# per-image UUID used to derive matching SMBIOS/disk/NIC identity at bake and test time).
set -euo pipefail

usage='usage: bake_image.sh <os_id> <output_dir>'
OS_ID="${1:?$usage}"
OUT_DIR="${2:?$usage}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
PROVISIONING_DIR="$SCRIPT_DIR/provisioning"
# shellcheck source=scripts/ci/vm/common.sh
source "$SCRIPT_DIR/common.sh"
# shellcheck source=scripts/ci/vm/os_env.sh
source "$SCRIPT_DIR/os_env.sh"
# shellcheck source=scripts/ci/vm/vm_identity.sh
source "$SCRIPT_DIR/vm_identity.sh"

load_vm_os_env "$SCRIPT_DIR" "$OS_ID" "$usage"
: "${ISO_URL:?ISO_URL not set in $OS_ENV}"
: "${IMAGE_INDEX:?IMAGE_INDEX not set in $OS_ENV}"
if [[ ! "$IMAGE_INDEX" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: invalid IMAGE_INDEX '$IMAGE_INDEX' in $OS_ENV (expected positive integer)." >&2
  exit 2
fi
if [[ ! "$DISK_SIZE" =~ ^[1-9][0-9]*[GM]$ ]]; then
  echo "ERROR: invalid DISK_SIZE '$DISK_SIZE' in $OS_ENV (expected e.g. 20G or 64G)." >&2
  exit 2
fi
if [[ ! "$INSTALL_TIMEOUT" =~ ^[1-9][0-9]*$ ]]; then
  echo "ERROR: invalid INSTALL_TIMEOUT '$INSTALL_TIMEOUT' in $OS_ENV (expected positive integer seconds)." >&2
  exit 2
fi

EPHEMERAL_WORK_DIR=false
if [[ -n "${RUNNER_TEMP:-}" ]]; then
  WORK_DIR="${RUNNER_TEMP}/vm-bake-${OS_ID}"
  mkdir -p "$WORK_DIR"
else
  WORK_DIR="$(mktemp -d "/tmp/vm-bake-${OS_ID}.XXXXXX")"
  EPHEMERAL_WORK_DIR=true
fi
chmod 700 "$WORK_DIR"
mkdir -p "$OUT_DIR"

VERIFIER_CFG_FILE="$WORK_DIR/verifier_config.env"
if ! grep -E '^VERIFIER_[A-Z0-9_]+=' "$OS_ENV" > "$VERIFIER_CFG_FILE"; then
  echo "ERROR: failed to extract VERIFIER_* settings from $OS_ENV." >&2
  exit 2
fi
if command -v pwsh >/dev/null 2>&1; then
  # shellcheck disable=SC2016
  VERIFIER_HELPERS_PATH="$PROVISIONING_DIR/verifier_helpers.ps1" \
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

# Win32-OpenSSH 10.x (currently published as Preview by PowerShell/Win32-OpenSSH); pinned by SHA-256.
OPENSSH_URL="https://github.com/PowerShell/Win32-OpenSSH/releases/download/10.4.0.0p1-Preview/OpenSSH-Win64.zip"
OPENSSH_SHA256="b67ff8becd203502190ec42ac7787c24c2cd3325ed7700485fe7a1c83d2a7957"

CURL_OPTS=(
  --proto '=https' --tlsv1.2
  --connect-timeout 30 --speed-limit 102400 --speed-time 60 --max-time 900
  --retry 3 --retry-delay 5 --retry-all-errors
  -fsSL
)

TAIL_PID=""
WATCH_PID=""
BAKE_OK=false
log_disk_usage() {
  echo "--- Host disk usage ($1) ---"
  df -h "$WORK_DIR" "$OUT_DIR"
}
cleanup() {
  if [[ -n "$TAIL_PID" ]]; then kill "$TAIL_PID" 2>/dev/null || true; fi
  if [[ -n "$WATCH_PID" ]]; then kill "$WATCH_PID" 2>/dev/null || true; fi
  pkill -f "qemu-system-x86_64.*$WORK_DIR/install.qcow2" 2>/dev/null || true
  if [[ -n "$TAIL_PID" ]]; then wait "$TAIL_PID" 2>/dev/null || true; fi
  if [[ -n "$WATCH_PID" ]]; then wait "$WATCH_PID" 2>/dev/null || true; fi
  rm -f "$OUT_DIR/base.qcow2.tmp"
  if [[ "$EPHEMERAL_WORK_DIR" == true || "$BAKE_OK" == true ]]; then
    rm -rf "$WORK_DIR"
  else
    # Keep serial.log and diag*/ for the workflow's failure-diagnostics upload,
    # and remove large/temporary bake files so failed runs leave no disk bloat.
    rm -rf "$WORK_DIR/seed"
    rm -f \
      "$WORK_DIR/windows.iso" \
      "$WORK_DIR/seed.iso" \
      "$WORK_DIR/install.qcow2" \
      "$WORK_DIR/OpenSSH-Win64.zip" \
      "$WORK_DIR/verifier_config.env" \
      "$WORK_DIR/id_ed25519" \
      "$WORK_DIR/id_ed25519.pub" \
      "$WORK_DIR/vm_uuid" \
      "$WORK_DIR/monitor.sock" \
      "$WORK_DIR/install-stalled"
  fi
}
trap cleanup EXIT

log "Host CPU: $(host_cpu_model); QEMU CPU model: $QEMU_CPU"
log "Bake config ($OS_ID): disk=$DISK_SIZE install_timeout=${INSTALL_TIMEOUT}s index=$IMAGE_INDEX unattend=$UNATTEND_FILE extra_provision=${EXTRA_PROVISION_SCRIPT:-none}"
VM_UUID="$(tr '[:upper:]' '[:lower:]' < /proc/sys/kernel/random/uuid)"
set_vm_identity_from_uuid "$VM_UUID"
printf '%s\n' "$VM_UUID" > "$WORK_DIR/vm_uuid"
# Log only the prefix so a live public bake log does not expose the full UUID.
log "Generated per-image VM identity (UUID prefix ${VM_UUID:0:8})"
log_disk_usage "start"

log "Downloading Windows evaluation ISO ($OS_ID)"
t0=$(date +%s)
curl "${CURL_OPTS[@]}" -o "$WORK_DIR/windows.iso" "$ISO_URL"
iso_bytes=$(stat -c%s "$WORK_DIR/windows.iso")
iso_magic=$(dd if="$WORK_DIR/windows.iso" bs=1 skip=32769 count=5 2>/dev/null | tr -cd '[:alnum:]' || true)
if (( iso_bytes < 2147483648 )) || [[ "$iso_magic" != "CD001" && "$iso_magic" != "BEA01" ]]; then
  echo "ERROR: downloaded $WORK_DIR/windows.iso does not look like a valid Windows ISO (size=${iso_bytes}B, magic='${iso_magic}')." >&2
  echo "Check whether ISO_URL in $OS_ENV expired or returned an HTML page." >&2
  exit 1
fi
echo "windows.iso: $(du -h "$WORK_DIR/windows.iso" | cut -f1) in $(( $(date +%s) - t0 ))s, magic $iso_magic, sha256 $(sha256sum "$WORK_DIR/windows.iso" | cut -d' ' -f1)"
log_disk_usage "after ISO download"

log "Downloading Win32-OpenSSH"
curl "${CURL_OPTS[@]}" -o "$WORK_DIR/OpenSSH-Win64.zip" "$OPENSSH_URL"
echo "$OPENSSH_SHA256  $WORK_DIR/OpenSSH-Win64.zip" | sha256sum --check --quiet

log "Building seed ISO"
SEED_DIR="$WORK_DIR/seed"
rm -rf "$SEED_DIR"
mkdir -p "$SEED_DIR"
rm -f "$WORK_DIR/id_ed25519" "$WORK_DIR/id_ed25519.pub"
ssh-keygen -q -t ed25519 -N "" -C "dokany-ci" -f "$WORK_DIR/id_ed25519"
cp "$WORK_DIR/id_ed25519.pub" "$SEED_DIR/authorized_keys"
rm -f "$WORK_DIR/id_ed25519.pub"
cp "$WORK_DIR/OpenSSH-Win64.zip" "$REPO_ROOT/cert/DokanCA.cer" "$REPO_ROOT/scripts/install_wlk_ifstest.ps1" \
   "$PROVISIONING_DIR/provision_guest.ps1" "$PROVISIONING_DIR/verifier_helpers.ps1" "$VERIFIER_CFG_FILE" "$SEED_DIR/"
if [[ -n "$EXTRA_PROVISION_SCRIPT" ]]; then
  cp "$SCRIPT_DIR/$EXTRA_PROVISION_SCRIPT" "$SEED_DIR/extra_provision.ps1"
fi
sed "s/@IMAGE_INDEX@/$IMAGE_INDEX/" "$SCRIPT_DIR/$UNATTEND_FILE" > "$SEED_DIR/autounattend.xml"
sed 's/\r$//; s/$/\r/' "$PROVISIONING_DIR/run_provisioning.cmd" > "$SEED_DIR/run_provisioning.cmd"
xmllint --noout "$SEED_DIR/autounattend.xml"
genisoimage -quiet -J -r -V DOKANSEED -o "$WORK_DIR/seed.iso" "$SEED_DIR"

SERIAL_LOG="$WORK_DIR/serial.log"
DIAG_DIR="$WORK_DIR/diag"
MON_SOCK="$WORK_DIR/monitor.sock"
rm -rf "$DIAG_DIR"
mkdir -p "$DIAG_DIR"

stop_bake_qemu() {
  printf 'quit\n' | socat - "UNIX-CONNECT:$MON_SOCK" >/dev/null 2>&1 || true
  sleep 2
  pkill -f "qemu-system-x86_64.*$WORK_DIR/install.qcow2" 2>/dev/null || true
}

# Screenshot every 2 minutes (uploaded on failure). Before provisioning starts (empty serial.log),
# 4 identical screenshots in a row (6-8 minutes) indicate a nested-KVM boot-logo stall; once
# provisioning starts, 5 consecutive ticks (10 minutes) with no new serial output indicate a hang.
watch_install() {
  local i=0 last="" same=0 sum ppm last_serial_size=0 serial_same=0 cur_size sleep_pid=""
  trap '[[ -n "$sleep_pid" ]] && kill "$sleep_pid" 2>/dev/null || true; exit 0' TERM INT
  while true; do
    sleep 120 >/dev/null 2>&1 &
    sleep_pid=$!
    wait "$sleep_pid" || break
    sleep_pid=""
    i=$((i + 1))
    ppm="$(printf '%s/screen-%03d.ppm' "$DIAG_DIR" "$i")"
    printf 'screendump %s\n' "$ppm" | socat - "UNIX-CONNECT:$MON_SOCK" >/dev/null 2>&1 || continue
    sleep 2
    if [[ -s "$SERIAL_LOG" ]]; then
      cur_size=$(stat -c%s "$SERIAL_LOG" 2>/dev/null || echo 0)
      if (( cur_size == last_serial_size )); then
        serial_same=$((serial_same + 1))
      else
        serial_same=0
      fi
      last_serial_size=$cur_size
      if (( serial_same >= 5 )); then
        echo "Provisioning serial log unchanged for 10 minutes; stopping QEMU." >&2
        touch "$WORK_DIR/install-stalled"
        stop_bake_qemu
        return
      fi
      continue
    fi
    [[ -f "$ppm" ]] || continue
    sum=$(sha256sum "$ppm" 2>/dev/null | cut -d' ' -f1 || true)
    if [[ -n "$sum" && "$sum" == "$last" ]]; then same=$((same + 1)); else same=0; fi
    last="$sum"
    if (( same >= 3 )); then
      echo "Installer screen unchanged across 4 screenshots (6-8 minutes); stopping QEMU." >&2
      touch "$WORK_DIR/install-stalled"
      stop_bake_qemu
      return
    fi
  done
}

install_windows() {
  : > "$SERIAL_LOG"
  rm -f "$MON_SOCK" "$WORK_DIR/install-stalled"
  tail -f "$SERIAL_LOG" &
  TAIL_PID=$!
  watch_install &
  WATCH_PID=$!
  local rc=0
  # Per-attempt cap (default 1200s / 20m for Server Core; 2100s / 35m for win11-26h2)
  # so 2 attempts + ISO download + compaction stay inside the vm-image job timeout.
  timeout "$INSTALL_TIMEOUT" qemu-system-x86_64 \
    -enable-kvm \
    -machine q35,accel=kvm \
    "${QEMU_IDENTITY_ARGS[@]}" \
    -cpu "$QEMU_CPU" \
    -smp 4 \
    -m 6G \
    -display none \
    -vga std \
    -monitor "unix:$MON_SOCK,server,nowait" \
    -serial "file:$SERIAL_LOG" \
    -device ahci,id=ahci \
    -drive "file=$WORK_DIR/install.qcow2,format=qcow2,if=none,id=hd0,cache=unsafe,discard=unmap" \
    -device "ide-hd,drive=hd0,bus=ahci.0,rotation_rate=1${QEMU_DISK_SERIAL_OPT}" \
    -drive "file=$WORK_DIR/windows.iso,media=cdrom,if=none,id=cd0" \
    -device ide-cd,drive=cd0,bus=ahci.1 \
    -drive "file=$WORK_DIR/seed.iso,media=cdrom,if=none,id=cd1" \
    -device ide-cd,drive=cd1,bus=ahci.2 \
    -netdev user,id=net0 \
    -device "e1000e,netdev=net0${QEMU_NIC_MAC_OPT}" \
    -boot order=dc || rc=$?
  kill "$TAIL_PID" "$WATCH_PID" 2>/dev/null || true
  wait "$TAIL_PID" "$WATCH_PID" 2>/dev/null || true
  TAIL_PID=""
  WATCH_PID=""
  return "$rc"
}

for attempt in 1 2; do
  log "Installing and provisioning Windows ($OS_ID) under QEMU/KVM (attempt $attempt)"
  # Keep disk creation outside the ||-guarded function so set -e aborts immediately if it fails.
  rm -f "$WORK_DIR/install.qcow2"
  qemu-img create -q -f qcow2 "$WORK_DIR/install.qcow2" "$DISK_SIZE"
  t0=$(date +%s)
  qemu_rc=0
  install_windows || qemu_rc=$?
  echo "QEMU exited with code $qemu_rc after $(( $(date +%s) - t0 ))s (install.qcow2: $(du -h "$WORK_DIR/install.qcow2" 2>/dev/null | cut -f1 || echo missing))"
  if [[ $qemu_rc -eq 0 ]] && grep -q PROVISIONING_SUCCEEDED "$SERIAL_LOG"; then
    break
  fi
  if [[ $attempt -eq 1 ]] && { [[ -f "$WORK_DIR/install-stalled" ]] || [[ $qemu_rc -eq 124 ]]; }; then
    echo "WARNING: installer stalled or timed out; retrying with a fresh disk." >&2
    rm -rf "$WORK_DIR/diag-attempt1"
    mv "$DIAG_DIR" "$WORK_DIR/diag-attempt1"
    mkdir -p "$DIAG_DIR"
    continue
  fi
  echo "ERROR: install/provisioning failed (QEMU exit code $qemu_rc, no PROVISIONING_SUCCEEDED marker)." >&2
  exit 1
done

log "Compacting image"
rm -rf "$WORK_DIR/seed"
rm -f "$WORK_DIR/windows.iso" "$WORK_DIR/seed.iso" "$WORK_DIR/OpenSSH-Win64.zip"
ls -lh "$WORK_DIR/install.qcow2"
log_disk_usage "before compaction"
# Drops the TRIMmed free space and the pagefile cleared at shutdown. No extra compression here:
# actions/cache compresses with zstdmt (ZSTD_CLEVEL in build-and-test.yml) and decompresses on restore.
rm -f "$OUT_DIR/base.qcow2.tmp"
qemu-img convert -O qcow2 "$WORK_DIR/install.qcow2" "$OUT_DIR/base.qcow2.tmp"
mv -f "$OUT_DIR/base.qcow2.tmp" "$OUT_DIR/base.qcow2"
mv -f "$WORK_DIR/id_ed25519" "$OUT_DIR/id_ed25519"
mv -f "$WORK_DIR/vm_uuid" "$OUT_DIR/vm_uuid"
BAKE_OK=true
rm -f "$WORK_DIR/install.qcow2"
ls -lh "$OUT_DIR/base.qcow2"
echo "base.qcow2 bytes: $(stat -c%s "$OUT_DIR/base.qcow2")"
log_disk_usage "after compaction"
