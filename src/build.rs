//! Fetch the pinned kernel, resolve the Android config, and build Image.gz,
//! board DTBs and modules out of tree.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use anyhow::{Context, Result, bail, ensure};

use crate::kconfig;
use crate::manifest::{PlatformManifest, Upstream};
use crate::ramdisk;

pub struct BuildOptions {
    pub repo: PathBuf,
    pub source: PathBuf,
    pub out: PathBuf,
    pub jobs: usize,
    pub modules: bool,
    /// Stop after resolving and verifying `.config`.
    pub config_only: bool,
}

pub fn build(upstream: &Upstream, boards: &PlatformManifest, opts: &BuildOptions) -> Result<()> {
    let linux = &upstream.linux;
    ensure_source(&opts.source, &linux.url, &linux.commit)?;
    fs::create_dir_all(&opts.out)?;
    // make -C and merge_config.sh change directory, so work with absolute paths.
    let source = fs::canonicalize(&opts.source)?;
    let out = fs::canonicalize(&opts.out)?;
    let repo = fs::canonicalize(&opts.repo)?;
    crate::patches::sync(&source, &repo.join("patches"))?;
    let obj = out.join("obj");
    let make = |targets: &[&str]| make(&source, &obj, &boards.platform.arch, opts.jobs, targets);

    // 1. defconfig + fragments -> .config, then verify nothing was dropped.
    let fragments: Vec<PathBuf> = linux.fragments.iter().map(|f| repo.join(f)).collect();
    make(&[&linux.defconfig])?;
    let mut merge = Command::new(source.join("scripts/kconfig/merge_config.sh"));
    merge
        .current_dir(&source)
        .env("ARCH", &boards.platform.arch)
        .env("LLVM", "1")
        .args(["-m", "-O"])
        .arg(&obj)
        .arg(obj.join(".config"))
        .args(&fragments);
    run(&mut merge)?;
    make(&["olddefconfig"])?;

    let requested = kconfig::merge_fragments(&fragments)?;
    let resolved = kconfig::parse(&fs::read_to_string(obj.join(".config"))?);
    let mismatches = kconfig::verify(&requested, &resolved, &kconfig::known_symbols(&source));
    if !mismatches.is_empty() {
        let list: Vec<String> = mismatches.iter().map(|m| format!("  {m}")).collect();
        bail!(
            "{} requested option(s) did not survive olddefconfig:\n{}",
            mismatches.len(),
            list.join("\n")
        );
    }
    println!(
        "verified {} requested options in {}",
        requested.len(),
        obj.join(".config").display()
    );

    let artifacts = out.join("artifacts");
    fs::create_dir_all(&artifacts)?;
    fs::copy(obj.join(".config"), artifacts.join("config"))?;
    if opts.config_only {
        return Ok(());
    }

    // 2. Kernel image, board DTBs and (optionally) modules.
    let dtbs = boards.dtb_targets();
    let mut targets: Vec<&str> = vec!["Image.gz"];
    targets.extend(dtbs.iter().map(String::as_str));
    if opts.modules {
        targets.push("modules");
    }
    make(&targets)?;

    let arch_boot = obj.join("arch").join(&boards.platform.arch).join("boot");
    fs::copy(arch_boot.join("Image.gz"), artifacts.join("Image.gz"))?;
    for (board, target) in boards.boards.iter().zip(&dtbs) {
        fs::copy(
            arch_boot.join("dts").join(target),
            artifacts.join(&board.dtb),
        )?;
    }
    fs::copy(
        obj.join("include/config/kernel.release"),
        artifacts.join("kernel.release"),
    )?;
    if opts.modules {
        let mod_staging = artifacts.join("modules");
        if mod_staging.exists() {
            fs::remove_dir_all(&mod_staging)?;
        }
        let staging = format!("INSTALL_MOD_PATH={}", mod_staging.display());
        make(&["modules_install", "INSTALL_MOD_STRIP=1", &staging])?;

        let oot_gpu_src = repo.join("powervr-t8015");
        if oot_gpu_src.join("Makefile").is_file() {
            build_powervr_t8015(
                &oot_gpu_src,
                &source,
                &obj,
                &out,
                &boards.platform.arch,
                opts.jobs,
                &staging,
            )?;
        }

        let release = fs::read_to_string(artifacts.join("kernel.release"))?;
        let installed = mod_staging.join("lib/modules").join(release.trim());
        let flat = artifacts.join("ramdisk-modules");
        if flat.exists() {
            fs::remove_dir_all(&flat)?;
        }
        let count = ramdisk::flatten(&installed, &flat)?;
        println!("{count} modules flattened for the first-stage ramdisk");
    }
    println!("artifacts in {}", artifacts.display());
    Ok(())
}

/// Builds the out-of-tree `powervr-t8015.ko` (x-droid Apple A11 GPU driver) in a
/// clean staging directory under `out/powervr-t8015`, strips debug symbols with
/// `llvm-strip --strip-debug`, and installs it into `INSTALL_MOD_PATH` so `depmod`
/// registers its dependencies and aliases alongside the in-tree modules.
fn build_powervr_t8015(
    src: &Path,
    kernel_src: &Path,
    obj: &Path,
    out: &Path,
    arch: &str,
    jobs: usize,
    staging: &str,
) -> Result<()> {
    let build_dir = out.join("powervr-t8015");
    if build_dir.exists() {
        fs::remove_dir_all(&build_dir)?;
    }
    fs::create_dir_all(&build_dir)?;
    for entry in fs::read_dir(src).with_context(|| format!("failed to read {}", src.display()))? {
        let entry = entry?;
        if entry.file_type()?.is_file() {
            fs::copy(entry.path(), build_dir.join(entry.file_name()))?;
        }
    }

    let make_oot = |extra: &[&str]| -> Result<()> {
        let mut cmd = Command::new("make");
        cmd.arg("-C")
            .arg(&build_dir)
            .arg(format!("KERNEL_SRC={}", kernel_src.display()))
            .arg(format!("O={}", obj.display()))
            .arg(format!("ARCH={arch}"))
            .arg("LLVM=1")
            .arg(format!("-j{jobs}"))
            .args(extra);
        run(&mut cmd)
    };

    make_oot(&["modules"])?;

    let ko = build_dir.join("powervr-t8015.ko");
    ensure!(
        ko.is_file(),
        "out-of-tree build did not produce {}",
        ko.display()
    );
    let mut strip = Command::new("llvm-strip");
    strip.arg("--strip-debug").arg(&ko);
    run(&mut strip)?;

    make_oot(&["INSTALL_MOD_STRIP=1", staging, "modules_install"])?;
    println!("built and installed out-of-tree {}", ko.display());
    Ok(())
}

/// Clones the pinned commit if `source` is absent, then insists HEAD matches it.
fn ensure_source(source: &Path, url: &str, commit: &str) -> Result<()> {
    if !source.join("Makefile").is_file() {
        fs::create_dir_all(source)?;
        let git = |args: &[&str]| run(Command::new("git").arg("-C").arg(source).args(args));
        git(&["init", "-q"])?;
        git(&["fetch", "-q", "--depth", "1", url, commit])?;
        git(&["checkout", "-q", "--detach", "FETCH_HEAD"])?;
    }
    let head = Command::new("git")
        .arg("-C")
        .arg(source)
        .args(["rev-parse", "HEAD"])
        .output()
        .context("failed to run git rev-parse")?;
    let head = String::from_utf8_lossy(&head.stdout);
    ensure!(
        head.trim() == commit,
        "{} is at {}, upstream.toml pins {commit}",
        source.display(),
        head.trim()
    );
    Ok(())
}

fn make(source: &Path, obj: &Path, arch: &str, jobs: usize, targets: &[&str]) -> Result<()> {
    let mut cmd = Command::new("make");
    cmd.arg("-C")
        .arg(source)
        .arg(format!("O={}", obj.display()))
        .arg(format!("ARCH={arch}"))
        .arg("LLVM=1")
        .arg(format!("-j{jobs}"))
        .args(targets);
    run(&mut cmd)
}

fn run(cmd: &mut Command) -> Result<()> {
    let status = cmd
        .status()
        .with_context(|| format!("failed to start {:?}", cmd.get_program()))?;
    ensure!(status.success(), "{cmd:?} failed with {status}");
    Ok(())
}
