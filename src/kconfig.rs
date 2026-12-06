//! Kconfig fragment parsing and verification of the resolved `.config`.

use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::path::{Path, PathBuf};

use anyhow::{Context, Result};
use walkdir::WalkDir;

/// `CONFIG_FOO` -> value as written (`y`, `m`, `n`, `"str"`, `0x10`).
pub type ConfigMap = BTreeMap<String, String>;

/// Parses `.config` / fragment text. `# CONFIG_FOO is not set` reads as `n`.
pub fn parse(text: &str) -> ConfigMap {
    text.lines()
        .filter_map(|line| {
            let line = line.trim();
            if let Some(rest) = line.strip_prefix("# ") {
                let key = rest.strip_suffix(" is not set")?;
                return key.starts_with("CONFIG_").then(|| (key.into(), "n".into()));
            }
            let (key, value) = line.split_once('=')?;
            key.starts_with("CONFIG_")
                .then(|| (key.trim().into(), value.trim().into()))
        })
        .collect()
}

/// Merges fragments in order; later fragments override earlier ones.
pub fn merge_fragments(paths: &[PathBuf]) -> Result<ConfigMap> {
    let mut merged = ConfigMap::new();
    for path in paths {
        let text = fs::read_to_string(path)
            .with_context(|| format!("failed to read config fragment {}", path.display()))?;
        merged.extend(parse(&text));
    }
    Ok(merged)
}

/// A requested option whose final value differs from the fragment.
#[derive(Debug, PartialEq, Eq)]
pub struct Mismatch {
    pub key: String,
    pub wanted: String,
    pub got: Option<String>,
    /// False when no Kconfig file in the tree defines the symbol.
    pub exists: bool,
}

impl std::fmt::Display for Mismatch {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let got = self.got.as_deref().unwrap_or("unset");
        write!(f, "{}: wanted {}, got {got}", self.key, self.wanted)?;
        if !self.exists {
            write!(f, " (symbol does not exist in this kernel tree)")?;
        }
        Ok(())
    }
}

/// Compares every requested option against the resolved `.config`.
pub fn verify(
    requested: &ConfigMap,
    resolved: &ConfigMap,
    known: &BTreeSet<String>,
) -> Vec<Mismatch> {
    requested
        .iter()
        .filter_map(|(key, wanted)| {
            let got = resolved.get(key);
            let ok = match (wanted.as_str(), got) {
                ("n", None) => true,
                (_, Some(got)) => got == wanted,
                _ => false,
            };
            (!ok).then(|| Mismatch {
                key: key.clone(),
                wanted: wanted.clone(),
                got: got.cloned(),
                exists: known.contains(key.trim_start_matches("CONFIG_")),
            })
        })
        .collect()
}

/// Every symbol declared by a `config`/`menuconfig` line in the tree's Kconfig files.
pub fn known_symbols(source: &Path) -> BTreeSet<String> {
    WalkDir::new(source)
        .into_iter()
        .filter_entry(|e| e.file_name() != ".git")
        .filter_map(Result::ok)
        .filter(|e| {
            e.file_type().is_file() && e.file_name().to_string_lossy().starts_with("Kconfig")
        })
        .filter_map(|e| fs::read_to_string(e.path()).ok())
        .flat_map(|text| {
            text.lines()
                .filter_map(|line| {
                    let mut words = line.split_whitespace();
                    matches!(words.next(), Some("config" | "menuconfig"))
                        .then(|| words.next().map(str::to_owned))
                        .flatten()
                })
                .collect::<Vec<_>>()
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_set_unset_and_strings() {
        let map = parse(
            "CONFIG_A=y\n# CONFIG_B is not set\nCONFIG_LSM=\"landlock,selinux\"\n# comment\n",
        );
        assert_eq!(map["CONFIG_A"], "y");
        assert_eq!(map["CONFIG_B"], "n");
        assert_eq!(map["CONFIG_LSM"], "\"landlock,selinux\"");
        assert_eq!(map.len(), 3);
    }

    #[test]
    fn reports_dropped_and_unknown_symbols() {
        let requested = parse("CONFIG_A=y\nCONFIG_B=m\nCONFIG_GONE=y\nCONFIG_OFF=n\n");
        let resolved = parse("CONFIG_A=y\nCONFIG_B=y\n");
        let known = ["A", "B", "OFF"].map(String::from).into();
        let bad = verify(&requested, &resolved, &known);
        assert_eq!(bad.len(), 2);
        assert_eq!(bad[0].key, "CONFIG_B");
        assert!(bad[0].exists);
        assert_eq!(bad[1].key, "CONFIG_GONE");
        assert!(!bad[1].exists);
    }

    #[test]
    fn repo_fragments_request_android_essentials() {
        let repo = Path::new(env!("CARGO_MANIFEST_DIR"));
        let upstream: crate::manifest::Upstream =
            crate::manifest::load(&repo.join("upstream.toml")).unwrap();
        let fragments: Vec<PathBuf> = upstream
            .linux
            .fragments
            .iter()
            .map(|f| repo.join(f))
            .collect();
        let merged = merge_fragments(&fragments).unwrap();
        for key in [
            "CONFIG_ANDROID_BINDERFS",
            "CONFIG_EROFS_FS",
            "CONFIG_PSI",
            "CONFIG_SECURITY_SELINUX",
            "CONFIG_ARM64_16K_PAGES",
            "CONFIG_ARCH_APPLE",
            "CONFIG_SUSPEND",
            "CONFIG_PM_SLEEP",
        ] {
            assert_eq!(merged.get(key).map(String::as_str), Some("y"), "{key}");
        }
    }
}
