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
  `0014-cpuidle-apple-a11-core-power-down.patch`). Rebased cleanly onto
  `OrchardLinux/m1n1` `f792f78ce9ca` (without x-droid's optional `0002`
  CPU-parking debug patch).
- `0004-xdroid-cpuidle-enable-from-bootargs.patch`
  Also checks `/chosen/bootargs` for a whitespace-delimited `x-droid.cpuidle=1`
  or `x-droid.cpuidle=0` token (last token wins), so `orchard run --m1n1 ...
  --bootargs ...` and BLS `options` lines can toggle CPU deep idle without a
  separate m1n1 payload variable. Stays off when absent.
