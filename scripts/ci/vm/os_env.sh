# Shared os/<os>.env loader and path validator for bake_image.sh and image_cache_key.sh.
# Hashed by image_cache_key.sh (unlike runtime-only common.sh) so changes to
# per-OS config loading or defaults invalidate cached VM images.
# shellcheck shell=bash

# Validates that a path from os/<os>.env is a clean relative path to a regular
# non-symlink file inside <base_dir> (no traversal or symlinked parent dirs).
validate_vm_rel_file() {
  local base_dir="$1" rel="$2" label="$3"
  if [[ ! "$rel" =~ ^[a-zA-Z0-9._-]+(/[a-zA-Z0-9._-]+)*$ ]] \
      || [[ "/$rel/" == *"/../"* || "/$rel/" == *"/./"* ]]; then
    echo "ERROR: invalid ${label} '${rel}' (must be a clean path relative to scripts/ci/vm/)." >&2
    return 2
  fi
  local full="${base_dir}/${rel}"
  if [[ ! -f "$full" || -L "$full" ]]; then
    echo "ERROR: ${label} '${rel}' does not exist or is a symlink (${full})." >&2
    return 2
  fi
  local base_real dir_real full_real
  base_real="$(cd "$base_dir" && pwd -P)" || return 2
  dir_real="$(cd "$(dirname "$full")" && pwd -P)" || return 2
  full_real="${dir_real}/$(basename "$full")"
  if [[ "$full_real" != "${base_real}/${rel}" ]]; then
    echo "ERROR: ${label} '${rel}' traverses a symlink or resolves outside ${base_real}." >&2
    return 2
  fi
}

# Loads scripts/ci/vm/os/<os_id>.env after clearing caller env overrides so
# bake_image.sh and image_cache_key.sh resolve identical inputs. Sets OS_ENV,
# DISK_SIZE, INSTALL_TIMEOUT, UNATTEND_FILE, and EXTRA_PROVISION_SCRIPT
# alongside the env file's variables.
load_vm_os_env() {
  local script_dir="$1" os_id="$2" usage_hint="${3:-}"
  OS_ENV="$script_dir/os/${os_id}.env"
  if [[ ! "$os_id" =~ ^[a-z0-9_-]+$ ]] || [[ ! -f "$OS_ENV" ]]; then
    echo "ERROR: unsupported OS '$os_id' (missing $OS_ENV).${usage_hint:+ $usage_hint}" >&2
    return 2
  fi
  unset ISO_URL IMAGE_INDEX DISK_SIZE INSTALL_TIMEOUT UNATTEND_FILE EXTRA_PROVISION_SCRIPT
  # Parse strictly as KEY=VALUE (no shell sourcing) so syntax errors, stray
  # commands, or unknown keys always fail closed with exit 2 even under `||`.
  local line lineno=0 key raw val
  local kv_re='^([A-Z][A-Z0-9_]*)=(.*)$'
  local dq_re='^"([^"\\$`]*)"$'
  local sq_re="^'([^']*)'$"
  local bare_re='^[A-Za-z0-9._:/+-]*$'
  while IFS= read -r line || [[ -n "$line" ]]; do
    lineno=$((lineno + 1))
    line="${line%$'\r'}"
    if [[ "$line" =~ ^[[:space:]]*(#.*)?$ ]]; then
      continue
    fi
    if [[ ! "$line" =~ $kv_re ]]; then
      echo "ERROR: malformed line ${lineno} in ${OS_ENV} (expected KEY=VALUE)." >&2
      return 2
    fi
    key="${BASH_REMATCH[1]}"
    raw="${BASH_REMATCH[2]}"
    case "$key" in
      ISO_URL|IMAGE_INDEX|DISK_SIZE|INSTALL_TIMEOUT|UNATTEND_FILE|EXTRA_PROVISION_SCRIPT|VERIFIER_*)
        ;;
      *)
        echo "ERROR: unsupported key '${key}' at ${OS_ENV}:${lineno}." >&2
        return 2
        ;;
    esac
    if [[ "$raw" =~ $dq_re ]]; then
      val="${BASH_REMATCH[1]}"
    elif [[ "$raw" =~ $sq_re ]]; then
      val="${BASH_REMATCH[1]}"
    elif [[ "$raw" =~ $bare_re ]]; then
      val="$raw"
    else
      echo "ERROR: invalid or unquoted value for '${key}' at ${OS_ENV}:${lineno}." >&2
      return 2
    fi
    printf -v "$key" '%s' "$val"
  done < "$OS_ENV" || return 2
  DISK_SIZE="${DISK_SIZE:-20G}"
  INSTALL_TIMEOUT="${INSTALL_TIMEOUT:-1200}"
  UNATTEND_FILE="${UNATTEND_FILE:-provisioning/autounattend.xml}"
  EXTRA_PROVISION_SCRIPT="${EXTRA_PROVISION_SCRIPT:-}"
  validate_vm_rel_file "$script_dir" "$UNATTEND_FILE" "UNATTEND_FILE" || return 2
  if [[ -n "$EXTRA_PROVISION_SCRIPT" ]]; then
    validate_vm_rel_file "$script_dir" "$EXTRA_PROVISION_SCRIPT" "EXTRA_PROVISION_SCRIPT" || return 2
  fi
}
