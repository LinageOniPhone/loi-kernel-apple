//! Flatten `modules_install` output into the layout Android's first-stage init
//! loads from: every module in `/lib/modules/`, `modules.dep` with absolute
//! `/lib/modules/<name>.ko` paths, and `modules.load` listing all of them
//! except the bring-up drivers in [`HELD_BACK`].
//!
//! All modules go in the ramdisk so drivers that need firmware (brcmfmac, touch)
//! probe while the ramdisk's `/lib/firmware` is still the root; no vendor
//! modprobe step is needed after the switch to /system.

use std::collections::BTreeSet;
use std::fs;
use std::path::Path;

use anyhow::{Context, Result, ensure};

const MOUNT: &str = "/lib/modules";
/// Name-only files libmodprobe reads that need no path rewriting.
const PASSTHROUGH: [&str; 2] = ["modules.alias", "modules.softdep"];
/// Default out-of-tree Apple A11 GPU module (`powervr-t8015.ko`) and Orchard's
/// in-tree module (`powervr.ko`), kept alongside it in `/lib/modules/` for A/B testing.
const A11_GPU_OOT_MODULE: &str = "powervr-t8015.ko";
const A11_GPU_INTREE_MODULE: &str = "powervr.ko";
/// Bring-up drivers shipped in `/lib/modules/` but left out of `modules.load`:
/// nothing probes them at boot until they are verified on hardware. Load by
/// hand (`modprobe -d /lib/modules <name>` or `insmod`).
const HELD_BACK: [&str; 1] = [
    // H10 ISP camera + torch (patches 0022/0023): first T8015 boards to run it.
    "t8010_isp.ko",
];

fn base(path: &str) -> &str {
    path.rsplit('/').next().unwrap_or(path)
}

/// `install` is `<INSTALL_MOD_PATH>/lib/modules/<release>`; writes into `out`.
pub fn flatten(install: &Path, out: &Path) -> Result<usize> {
    let dep_path = install.join("modules.dep");
    let dep = fs::read_to_string(&dep_path)
        .with_context(|| format!("failed to read {}", dep_path.display()))?;
    fs::create_dir_all(out)?;

    let mut seen = BTreeSet::new();
    let mut flat_dep = String::new();
    for line in dep.lines().filter(|l| !l.trim().is_empty()) {
        let (module, deps) = line.split_once(':').context("malformed modules.dep line")?;
        let name = base(module);
        ensure!(seen.insert(name.to_owned()), "two modules are named {name}");
        fs::copy(install.join(module), out.join(name))
            .with_context(|| format!("failed to copy {module}"))?;
        flat_dep.push_str(&format!("{MOUNT}/{name}:"));
        for d in deps.split_whitespace() {
            flat_dep.push_str(&format!(" {MOUNT}/{}", base(d)));
        }
        flat_dep.push('\n');
    }
    fs::write(out.join("modules.dep"), flat_dep)?;

    // modules.order is the kernel's link order; libmodprobe loads each entry's
    // dependencies first, so listing every module is enough.
    // When powervr-t8015.ko is present, omit in-tree powervr.ko from modules.load
    // (keeping /lib/modules/powervr.ko and its modules.dep entry for A/B testing)
    // and append powervr-t8015.ko so first-stage init loads it cleanly.
    let has_oot_gpu = seen.contains(A11_GPU_OOT_MODULE);
    let order = fs::read_to_string(install.join("modules.order"))?;
    let mut load_list: Vec<String> = order
        .lines()
        .map(|l| {
            let name = base(l.trim());
            // Build-tree modules.order lists objects (.o); installed copies list .ko.
            name.strip_suffix(".o")
                .map_or_else(|| name.to_owned(), |stem| format!("{stem}.ko"))
        })
        .filter(|name| seen.contains(name))
        .filter(|name| !(has_oot_gpu && name == A11_GPU_INTREE_MODULE))
        .filter(|name| !HELD_BACK.contains(&name.as_str()))
        .collect();
    if has_oot_gpu && !load_list.iter().any(|name| name == A11_GPU_OOT_MODULE) {
        load_list.push(A11_GPU_OOT_MODULE.to_owned());
    }
    let load: String = load_list.into_iter().map(|name| name + "\n").collect();
    fs::write(out.join("modules.load"), load)?;

    for name in PASSTHROUGH {
        let src = install.join(name);
        if src.is_file() {
            fs::copy(src, out.join(name))?;
        }
    }
    Ok(seen.len())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn flattens_paths_and_lists_every_module() {
        let tmp = std::env::temp_dir().join(format!("loi-ramdisk-{}", std::process::id()));
        let _ = fs::remove_dir_all(&tmp);
        let install = tmp.join("lib/modules/7.3.0");
        let out = tmp.join("flat");
        fs::create_dir_all(install.join("kernel/drivers/nvme")).unwrap();
        fs::create_dir_all(install.join("kernel/drivers/soc")).unwrap();
        fs::write(install.join("kernel/drivers/nvme/nvme-apple.ko"), b"a").unwrap();
        fs::write(install.join("kernel/drivers/soc/apple-sart.ko"), b"b").unwrap();
        fs::write(
            install.join("modules.dep"),
            "kernel/drivers/nvme/nvme-apple.ko: kernel/drivers/soc/apple-sart.ko\nkernel/drivers/soc/apple-sart.ko:\n",
        )
        .unwrap();
        fs::write(
            install.join("modules.order"),
            "kernel/drivers/soc/apple-sart.o\nkernel/drivers/nvme/nvme-apple.o\n",
        )
        .unwrap();
        fs::write(install.join("modules.alias"), "alias of:apple nvme_apple\n").unwrap();

        assert_eq!(flatten(&install, &out).unwrap(), 2);
        assert_eq!(
            fs::read_to_string(out.join("modules.dep")).unwrap(),
            "/lib/modules/nvme-apple.ko: /lib/modules/apple-sart.ko\n/lib/modules/apple-sart.ko:\n"
        );
        assert_eq!(
            fs::read_to_string(out.join("modules.load")).unwrap(),
            "apple-sart.ko\nnvme-apple.ko\n"
        );
        assert!(out.join("nvme-apple.ko").is_file() && out.join("modules.alias").is_file());
        fs::remove_dir_all(tmp).unwrap();
    }

    #[test]
    fn ships_held_back_modules_without_loading_them() {
        let tmp = std::env::temp_dir().join(format!("loi-ramdisk-held-{}", std::process::id()));
        let _ = fs::remove_dir_all(&tmp);
        let install = tmp.join("lib/modules/7.3.0");
        let out = tmp.join("flat");
        fs::create_dir_all(install.join("kernel/media")).unwrap();
        fs::write(install.join("kernel/media/videodev.ko"), b"v").unwrap();
        fs::write(install.join("kernel/media/t8010_isp.ko"), b"i").unwrap();
        fs::write(
            install.join("modules.dep"),
            "kernel/media/videodev.ko:
kernel/media/t8010_isp.ko: kernel/media/videodev.ko
",
        )
        .unwrap();
        fs::write(
            install.join("modules.order"),
            "kernel/media/videodev.o
kernel/media/t8010_isp.o
",
        )
        .unwrap();

        assert_eq!(flatten(&install, &out).unwrap(), 2);
        assert!(out.join("t8010_isp.ko").is_file());
        assert!(
            fs::read_to_string(out.join("modules.dep"))
                .unwrap()
                .contains("/lib/modules/t8010_isp.ko: /lib/modules/videodev.ko\n")
        );
        assert_eq!(
            fs::read_to_string(out.join("modules.load")).unwrap(),
            "videodev.ko\n"
        );
        fs::remove_dir_all(tmp).unwrap();
    }

    #[test]
    fn prefers_powervr_t8015_in_modules_load_while_keeping_powervr_for_ab() {
        let tmp = std::env::temp_dir().join(format!("loi-ramdisk-gpu-{}", std::process::id()));
        let _ = fs::remove_dir_all(&tmp);
        let install = tmp.join("lib/modules/7.3.0");
        let out = tmp.join("flat");
        fs::create_dir_all(install.join("kernel/drivers/gpu/drm/imagination")).unwrap();
        fs::create_dir_all(install.join("kernel/drivers/gpu/drm")).unwrap();
        fs::create_dir_all(install.join("updates")).unwrap();
        fs::write(install.join("kernel/drivers/gpu/drm/drm_exec.ko"), b"e").unwrap();
        fs::write(
            install.join("kernel/drivers/gpu/drm/imagination/powervr.ko"),
            b"p",
        )
        .unwrap();
        fs::write(install.join("updates/powervr-t8015.ko"), b"x").unwrap();
        fs::write(
            install.join("modules.dep"),
            "kernel/drivers/gpu/drm/drm_exec.ko:\n\
             kernel/drivers/gpu/drm/imagination/powervr.ko: kernel/drivers/gpu/drm/drm_exec.ko\n\
             updates/powervr-t8015.ko: kernel/drivers/gpu/drm/drm_exec.ko\n",
        )
        .unwrap();
        fs::write(
            install.join("modules.order"),
            "kernel/drivers/gpu/drm/drm_exec.o\n\
             kernel/drivers/gpu/drm/imagination/powervr.o\n",
        )
        .unwrap();

        assert_eq!(flatten(&install, &out).unwrap(), 3);
        assert!(out.join("powervr.ko").is_file());
        assert!(out.join("powervr-t8015.ko").is_file());
        let dep = fs::read_to_string(out.join("modules.dep")).unwrap();
        assert!(dep.contains("/lib/modules/powervr.ko: /lib/modules/drm_exec.ko\n"));
        assert!(dep.contains("/lib/modules/powervr-t8015.ko: /lib/modules/drm_exec.ko\n"));
        assert_eq!(
            fs::read_to_string(out.join("modules.load")).unwrap(),
            "drm_exec.ko\npowervr-t8015.ko\n"
        );
        fs::remove_dir_all(tmp).unwrap();
    }
}
