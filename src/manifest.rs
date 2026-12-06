//! `upstream.toml` (pinned sources) and `boards/t8015.toml` (board targets).

use std::fs;
use std::path::Path;

use anyhow::{Context, Result};
use serde::Deserialize;
use serde::de::DeserializeOwned;

#[derive(Debug, Deserialize)]
pub struct Upstream {
    pub linux: LinuxSource,
}

#[derive(Debug, Deserialize)]
pub struct LinuxSource {
    pub url: String,
    pub commit: String,
    pub defconfig: String,
    /// Fragments merged onto `defconfig`, in order, relative to the repo root.
    pub fragments: Vec<String>,
}

#[derive(Debug, Deserialize)]
pub struct PlatformManifest {
    pub platform: PlatformInfo,
    pub boards: Vec<BoardEntry>,
}

#[derive(Debug, Deserialize)]
pub struct PlatformInfo {
    pub name: String,
    pub arch: String,
    pub page_size_kib: u32,
    /// Device-tree directory under `arch/<arch>/boot/dts/`.
    pub dts_dir: String,
}

#[derive(Debug, Deserialize)]
pub struct BoardEntry {
    pub id: String,
    pub product: String,
    pub dtb: String,
    pub modem: String,
}

impl PlatformManifest {
    /// Kbuild targets for every board DTB, e.g. `apple/t8015-d22.dtb`.
    pub fn dtb_targets(&self) -> Vec<String> {
        self.boards
            .iter()
            .map(|b| format!("{}/{}", self.platform.dts_dir, b.dtb))
            .collect()
    }
}

pub fn load<T: DeserializeOwned>(path: &Path) -> Result<T> {
    let text =
        fs::read_to_string(path).with_context(|| format!("failed to read {}", path.display()))?;
    toml::from_str(&text).with_context(|| format!("failed to parse {}", path.display()))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn repo(path: &str) -> std::path::PathBuf {
        Path::new(env!("CARGO_MANIFEST_DIR")).join(path)
    }

    #[test]
    fn repo_manifests_parse() {
        let upstream: Upstream = load(&repo("upstream.toml")).unwrap();
        assert_eq!(upstream.linux.commit.len(), 40);
        for fragment in &upstream.linux.fragments {
            assert!(repo(fragment).is_file(), "missing fragment {fragment}");
        }

        let boards: PlatformManifest = load(&repo("boards/t8015.toml")).unwrap();
        assert_eq!(
            boards.dtb_targets(),
            ["apple/t8015-d22.dtb", "apple/t8015-d221.dtb"]
        );
    }
}
