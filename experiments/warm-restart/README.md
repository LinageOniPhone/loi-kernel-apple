# d221 RAM restart experiment

This tests a Linux-to-Linux handover only. It cannot select Apple DFU,
flash storage, or restart the six-core Android session. No device result
has been recorded yet.

Orchard's A9 resident monitor cannot run above an A11 EL1 kernel. The
arm64 kexec check rejects multiple possible spin-table CPUs without a
CPU-off operation. Boot both stages with `nr_cpus=1`, not `maxcpus=1`.
Leave out all modules, including NVMe, AOP and graphics. Do not use this
workspace for installation. The second kernel reuses the live device tree.

From loi-workspace run `loi-kernel-apple/experiments/warm-restart/build.sh TOOLS`
where TOOLS is the Orchard published ARM64 static tools directory containing
BusyBox and orchard-warm-restart. This builds a separate out/warm-d221 tree
from the d221 boot artifacts. Check the generated plan with
`loi launch --workspace out/warm-d221 --board d221 --usb-console --no-cpuidle --dry-run`.
The normal Android images and command line are unchanged.

The first init checks board, CPU count, storage and module state. It loads
and unloads a second kernel without jumping. Only a successful load/unload
followed by an explicit `ram-hop jump` at the USB console attempts a restart.
Look for `D221 SECOND RAM KERNEL` on the re-enumerated 05ac:4144 console.
A lost console is inconclusive. The second initramfs omits the restart tool
and nested kernel to prevent loops. An unsuccessful handover may require
a physical reset. Even success would leave multi-core parking, NVMe,
peripheral shutdown and Android startup unverified.
