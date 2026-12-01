# Shared helpers for scripts/ci/vm/bake_image.sh and scripts/ci/vm/run_vm_tests.sh.
# shellcheck shell=bash

# Omit hv_time: under nested AMD SVM (kvm_amd on Azure Hyper-V EPYC runners), exposing
# hv_time triggers an intermittent early-boot AP #2 LAPIC TPR=0xf0 (HIGH_LEVEL) deadlock
# in KiSystemStartup / KiIpiStallOnPacketTargets.
#
# On AMD kvm_amd hosts, also select a clean named Intel CPU model (Broadwell-noTSX) with
# explicit vendor=GenuineIntel and -vmx: under nested AMD SVM on Azure EPYC runners,
# L2 guest int1 (0xF1 / ICEBP) delivers #DB at RIP+0 instead of RIP+1, trapping Windows
# PatchGuard's mov-ss/TF/int1 self-check in an infinite IF=0 livelock (BugCheck 0x109,
# Arg4=0x115 on NMI). Hiding SVM alone leaves PF_VIRT_FIRMWARE_ENABLED=1 on AuthenticAMD
# (Windows reads MSR_VM_CR=0), and QEMU overrides named models back to AuthenticAMD on
# kvm_amd unless vendor=GenuineIntel is explicit. Broadwell-noTSX + vendor=GenuineIntel +
# -vmx presents a consistent Intel Family 6 Model 61 CPUID with zero QEMU warnings and
# clears PF_VIRT_FIRMWARE_ENABLED so PatchGuard never arms the int1 check.
default_qemu_cpu() {
  if [[ -d "${KVM_AMD_SYSFS:-/sys/module/kvm_amd}" ]]; then
    printf '%s\n' "Broadwell-noTSX,vendor=GenuineIntel,-vmx,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic"
  else
    printf '%s\n' "host,hv_relaxed,hv_spinlocks=0x1fff,hv_vapic"
  fi
}

QEMU_CPU="${QEMU_CPU:-$(default_qemu_cpu)}"

log() { echo "=== [$(date -u +%T)] $* ==="; }

host_cpu_model() {
  # Avoid SIGPIPE under pipefail when lscpu emits multiple Model name lines on hybrid CPUs.
  lscpu | sed -n 's/^Model name:[[:space:]]*//p; T; q'
}
