# m1n1 patches (Apple A11 / iPhone X)

Ported from `martepato/x-droid` (`m1n1-patches/`) for `OrchardLinux/m1n1`.

- `0001-kboot-x-droid-pass-the-rows-hidden-above-the-framebuffer.patch`
  Publishes `x-droid,hidden-rows` on the `simple-framebuffer` device-tree node so
  `apple-h10p` (`0008-drm-apple-h10p-kms-display-driver.patch`) can locate
  iBoot's full scanout surface when adopting a pipe left running by an earlier
  kernel (e.g. after kexec).
- `0003-x-droid-resume-table-for-cores-that-powered-down-x-d.patch`
  With payload variable `x-droid.cpuidle=1`, publishes
  `/chosen/x-droid,cpu-resume-table` (and `-entries`) and resumes secondary
  A11 cores that powered down in deep WFI back into Linux `cpu_resume` (used by
  `0014-cpuidle-apple-a11-core-power-down.patch`). Off by default when
  `x-droid.cpuidle=1` is not passed; note that the `src/payload.c` hunk has
  neighbouring context from x-droid's optional `0002` CPU-parking debug patch.
