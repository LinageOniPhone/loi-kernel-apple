mod build;
mod kconfig;
mod manifest;
mod patches;
mod ramdisk;

use std::path::PathBuf;
use std::thread;

use anyhow::Result;
use clap::{Parser, Subcommand};

use manifest::{PlatformManifest, Upstream};

#[derive(Debug, Parser)]
#[command(
    name = "loi-kbuild",
    about = "Build the Android 17 / Apple A11 (iPhone X) kernel from the pinned Orchard tree"
)]
struct Cli {
    /// loi-kernel-apple checkout holding upstream.toml, boards/ and configs/
    #[arg(long, global = true, default_value = ".")]
    repo: PathBuf,
    #[command(subcommand)]
    command: Command,
}

#[derive(Debug, Subcommand)]
enum Command {
    /// Print supported Apple A11 board targets
    Boards,
    /// Resolve defconfig + fragments, verify every requested option, then build
    /// Image.gz, the board DTBs and modules
    Build {
        /// Kernel source; cloned at the pinned commit if it does not exist
        #[arg(long, default_value = "linux")]
        source: PathBuf,
        /// Object tree (out/obj) and collected artifacts (out/artifacts)
        #[arg(long, default_value = "out")]
        out: PathBuf,
        #[arg(long, short)]
        jobs: Option<usize>,
        /// Skip building and installing modules
        #[arg(long)]
        no_modules: bool,
        /// Stop after the verified .config
        #[arg(long)]
        config_only: bool,
    },
}

fn main() -> Result<()> {
    let cli = Cli::parse();
    let boards: PlatformManifest = manifest::load(&cli.repo.join("boards/t8015.toml"))?;
    match cli.command {
        Command::Boards => {
            let p = &boards.platform;
            println!(
                "Platform: {} ({}, {} KiB pages)",
                p.name, p.arch, p.page_size_kib
            );
            for b in &boards.boards {
                println!(
                    "  - {} ({}) -> DTB: {} | Modem: {}",
                    b.id, b.product, b.dtb, b.modem
                );
            }
        }
        Command::Build {
            source,
            out,
            jobs,
            no_modules,
            config_only,
        } => {
            let upstream: Upstream = manifest::load(&cli.repo.join("upstream.toml"))?;
            let jobs =
                jobs.unwrap_or_else(|| thread::available_parallelism().map_or(1, usize::from));
            build::build(
                &upstream,
                &boards,
                &build::BuildOptions {
                    repo: cli.repo,
                    source,
                    out,
                    jobs,
                    modules: !no_modules,
                    config_only,
                },
            )?;
        }
    }
    Ok(())
}
