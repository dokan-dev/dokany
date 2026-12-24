# Shared per-image QEMU hardware identity helper for bake_image.sh,
# run_vm_tests.sh, and run_vm_bench.sh. Hashed by image_cache_key.sh (unlike
# runtime-only common.sh) because Windows binds activation and device identity
# to the baked SMBIOS UUID, serial numbers, disk serial, and NIC MAC.
# shellcheck shell=bash
# shellcheck disable=SC2034 # QEMU_* outputs are consumed by sourcing scripts.

# Derives deterministic QEMU identity flags from a single lowercase RFC 4122
# UUID (stored as <image_dir>/vm_uuid). Avoids QEMU's default all-zero UUID,
# blank SMBIOS serials, QM00001 disk serial, and 52:54:00:12:34:56 MAC, which
# collide with third-party Windows Autopilot registrations on default Q35 VMs.
set_vm_identity_from_uuid() {
  local uuid="$1"
  local uuid_re='^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$'
  if [[ ! "$uuid" =~ $uuid_re ]] || [[ "$uuid" == "00000000-0000-0000-0000-000000000000" ]]; then
    echo "ERROR: invalid or zero VM UUID (expected lowercase non-zero RFC 4122 UUID)." >&2
    return 2
  fi
  local hex="${uuid//-/}"
  local hex_upper="${hex^^}"
  # ATA IDENTIFY serial numbers are capped at 20 ASCII chars (3 + 16 = 19);
  # skip the fixed UUIDv4 version/variant nibbles at offsets 12 and 16.
  local disk_serial="DKD${hex_upper:0:12}${hex_upper:20:4}"
  local mac="52:54:00:${hex:26:2}:${hex:28:2}:${hex:30:2}"
  QEMU_IDENTITY_ARGS=(
    -uuid "$uuid"
    -smbios "type=1,manufacturer=DokanCI,product=DokanCI-Q35,version=1.0,serial=DK-${hex_upper},sku=DokanCI-VM,family=DokanCI"
    -smbios "type=2,manufacturer=DokanCI,product=DokanCI-Board,version=1.0,serial=DKB-${hex_upper}"
    -smbios "type=3,manufacturer=DokanCI,version=1.0,serial=DKC-${hex_upper}"
  )
  QEMU_DISK_SERIAL_OPT=",serial=${disk_serial}"
  QEMU_NIC_MAC_OPT=",mac=${mac}"
}

# Loads <image_dir>/vm_uuid when present (leaving identity flags empty for
# older cached images baked before vm_uuid existed). Fails with exit 2 if the
# file exists (or is a symlink) and does not hold a single valid non-zero UUID.
load_vm_identity() {
  local image_dir="$1"
  local uuid_file="${image_dir}/vm_uuid"
  QEMU_IDENTITY_ARGS=()
  QEMU_DISK_SERIAL_OPT=""
  QEMU_NIC_MAC_OPT=""
  if [[ ! -e "$uuid_file" && ! -L "$uuid_file" ]]; then
    return 0
  fi
  if [[ ! -f "$uuid_file" || -L "$uuid_file" ]]; then
    echo "ERROR: ${uuid_file} must be a regular non-symlink file." >&2
    return 2
  fi
  local uuid="" extra=""
  {
    IFS= read -r uuid || true
    if IFS= read -r extra || [[ -n "$extra" ]]; then
      echo "ERROR: ${uuid_file} must contain a single UUID line." >&2
      return 2
    fi
  } < "$uuid_file" || return 2
  uuid="${uuid%$'\r'}"
  set_vm_identity_from_uuid "$uuid" || return 2
}
