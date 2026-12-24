#!/usr/bin/env bash
# Prints the deterministic Actions cache key for one Windows CI VM image.
# Single source of truth shared by vm-image, vm-test, vm-installer-test,
# crash-selftest, and benchmark; hashes only the requested OS's env file,
# unattend file, and optional extra provisioning script so per-OS tweaks do
# not invalidate other OS images.
set -euo pipefail

OS_ID="${1:?usage: image_cache_key.sh <os_id>}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
# shellcheck source=scripts/ci/vm/os_env.sh
source "$SCRIPT_DIR/os_env.sh"

load_vm_os_env "$SCRIPT_DIR" "$OS_ID"

mapfile -t files < <(
  {
    # Intentionally omit scripts/ci/vm/common.sh: it only holds runtime helpers
    # and QEMU_CPU launch flags, which do not change the baked disk image.
    printf '%s\n' \
      "scripts/ci/vm/os/${OS_ID}.env" \
      "scripts/ci/vm/os_env.sh" \
      "scripts/ci/vm/vm_identity.sh" \
      "scripts/ci/vm/bake_image.sh" \
      "scripts/ci/vm/${UNATTEND_FILE}" \
      "scripts/install_wlk_ifstest.ps1" \
      "cert/DokanCA.cer"
    if [[ -n "$EXTRA_PROVISION_SCRIPT" ]]; then
      printf '%s\n' "scripts/ci/vm/${EXTRA_PROVISION_SCRIPT}"
    fi
    # Exclude the default autounattend.xml here; UNATTEND_FILE adds it above
    # only for OSes that use it.
    (cd "$REPO_ROOT" && find scripts/ci/vm/provisioning -type f ! -path scripts/ci/vm/provisioning/autounattend.xml)
  } | LC_ALL=C sort -u
)

digest="$(cd "$REPO_ROOT" && sha256sum "${files[@]}" | sha256sum | cut -d' ' -f1)"
printf 'vm-image-%s-%s\n' "$OS_ID" "$digest"
