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
        let staging = format!("INSTALL_MOD_PATH={}", artifacts.join("modules").display());
        make(&["modules_install", "INSTALL_MOD_STRIP=1", &staging])?;
        let release = fs::read_to_string(artifacts.join("kernel.release"))?;
        let installed = artifacts.join("modules/lib/modules").join(release.trim());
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
