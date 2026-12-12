//! Apply `patches/*.patch` to the kernel source, in name order, exactly once.
//!
//! The source tree records what it holds in `.git/loi-patches`: one
//! `<name> <git blob id>` line per applied patch, in order. Each build checks
//! that record is a prefix of the current series, then applies the patches
//! after it. A tree without a record must be clean (the pinned commit as
//! fetched). A patch edited after it was applied, or local changes with no
//! record, stop the build: the tree no longer matches the series and has to
//! be fetched again.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use anyhow::{Context, Result, bail, ensure};

const RECORD: &str = ".git/loi-patches";

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Patch {
    pub name: String,
    pub id: String,
    pub path: PathBuf,
}

fn git(source: &Path) -> Command {
    let mut cmd = Command::new("git");
    cmd.arg("-C").arg(source);
    cmd
}

fn output(cmd: &mut Command) -> Result<String> {
    let out = cmd.output().with_context(|| format!("failed to run {cmd:?}"))?;
    ensure!(
        out.status.success(),
        "{cmd:?} failed: {}",
        String::from_utf8_lossy(&out.stderr).trim()
    );
    Ok(String::from_utf8_lossy(&out.stdout).into_owned())
}

/// The series in `dir`, sorted by file name, with git blob ids.
pub fn series(dir: &Path) -> Result<Vec<Patch>> {
    let mut paths: Vec<PathBuf> = fs::read_dir(dir)
        .with_context(|| format!("reading {}", dir.display()))?
        .map(|e| e.map(|e| e.path()))
        .collect::<std::io::Result<_>>()?;
    paths.retain(|p| p.extension().is_some_and(|e| e == "patch"));
    paths.sort();
    paths
        .into_iter()
        .map(|path| {
            let id = output(Command::new("git").arg("hash-object").arg(&path))?
                .trim()
                .to_owned();
            let name = path.file_name().unwrap().to_string_lossy().into_owned();
            Ok(Patch { name, id, path })
        })
        .collect()
}

/// `(name, id)` lines from the record; empty when there is none.
fn read_record(source: &Path) -> Result<Option<Vec<(String, String)>>> {
    let path = source.join(RECORD);
    if !path.is_file() {
        return Ok(None);
    }
    fs::read_to_string(&path)?
        .lines()
        .filter(|l| !l.trim().is_empty())
        .map(|l| {
            let (name, id) = l.split_once(' ').context("malformed .git/loi-patches line")?;
            Ok((name.to_owned(), id.trim().to_owned()))
        })
        .collect::<Result<_>>()
        .map(Some)
}

/// How many leading patches of `series` the record covers, or why it does not
/// describe them.
pub fn applied_prefix(record: &[(String, String)], series: &[Patch]) -> Result<usize> {
    for (i, (name, id)) in record.iter().enumerate() {
        match series.get(i) {
            Some(p) if &p.name == name && &p.id == id => {}
            Some(p) if &p.name == name => bail!(
                "{name} changed since it was applied to the kernel source; fetch the source again"
            ),
            Some(p) => bail!(
                "the kernel source holds {name} where the series now has {}; fetch the source again",
                p.name
            ),
            None => bail!("the kernel source holds {name}, which is no longer in the series"),
        }
    }
    Ok(record.len())
}

/// Brings `source` up to date with the series in `dir`. Returns how many
/// patches were applied now.
pub fn sync(source: &Path, dir: &Path) -> Result<usize> {
    let series = series(dir)?;
    let done = match read_record(source)? {
        Some(record) => applied_prefix(&record, &series)?,
        None => {
            let status = output(git(source).args(["status", "--porcelain"]))?;
            ensure!(
                status.trim().is_empty(),
                "{} has local changes but no {RECORD}; it may hold some of the series. \
                 Fetch the source again, or record what it holds",
                source.display()
            );
            0
        }
    };
    let mut record = fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(source.join(RECORD))?;
    for p in &series[done..] {
        output(git(source).arg("apply").arg("--whitespace=nowarn").arg(&p.path))
            .with_context(|| format!("applying {}", p.name))?;
        use std::io::Write;
        writeln!(record, "{} {}", p.name, p.id)?;
        println!("applied {}", p.name);
    }
    Ok(series.len() - done)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn patch(name: &str, id: &str) -> Patch {
        Patch { name: name.into(), id: id.into(), path: PathBuf::from(name) }
    }

    fn rec(lines: &[(&str, &str)]) -> Vec<(String, String)> {
        lines.iter().map(|(n, i)| (n.to_string(), i.to_string())).collect()
    }

    #[test]
    fn a_matching_record_is_a_prefix() {
        let s = [patch("0001-a.patch", "1"), patch("0002-b.patch", "2")];
        assert_eq!(applied_prefix(&rec(&[("0001-a.patch", "1")]), &s).unwrap(), 1);
        assert_eq!(applied_prefix(&[], &s).unwrap(), 0);
    }

    #[test]
    fn an_edited_or_reordered_patch_is_refused() {
        let s = [patch("0001-a.patch", "1"), patch("0002-b.patch", "2")];
        let edited = applied_prefix(&rec(&[("0001-a.patch", "9")]), &s).unwrap_err();
        assert!(edited.to_string().contains("changed since it was applied"));
        let other = applied_prefix(&rec(&[("0002-b.patch", "2")]), &s).unwrap_err();
        assert!(other.to_string().contains("where the series now has 0001-a.patch"));
        let gone = applied_prefix(&rec(&[("0001-a.patch", "1"), ("0002-b.patch", "2"), ("0003-c.patch", "3")]), &s)
            .unwrap_err();
        assert!(gone.to_string().contains("no longer in the series"));
    }

    #[test]
    fn sync_applies_once_and_records() {
        let tmp = std::env::temp_dir().join(format!("loi-patches-{}", std::process::id()));
        let _ = fs::remove_dir_all(&tmp);
        let (src, dir) = (tmp.join("src"), tmp.join("patches"));
        fs::create_dir_all(&src).unwrap();
        fs::create_dir_all(&dir).unwrap();
        let g = |args: &[&str]| assert!(git(&src).args(args).status().unwrap().success());
        g(&["init", "-q"]);
        fs::write(src.join("f"), "a\n").unwrap();
        g(&["add", "f"]);
        g(&["-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "base"]);
        fs::write(
            dir.join("0001-x.patch"),
            "--- a/f\n+++ b/f\n@@ -1 +1,2 @@\n a\n+b\n",
        )
        .unwrap();

        assert_eq!(sync(&src, &dir).unwrap(), 1);
        assert_eq!(fs::read_to_string(src.join("f")).unwrap(), "a\nb\n");
        assert_eq!(sync(&src, &dir).unwrap(), 0, "second run applies nothing");

        fs::write(dir.join("0001-x.patch"), "--- a/f\n+++ b/f\n@@ -1 +1,2 @@\n a\n+c\n").unwrap();
        assert!(sync(&src, &dir).unwrap_err().to_string().contains("changed since"));
        fs::remove_dir_all(tmp).unwrap();
    }

    #[test]
    fn a_dirty_tree_without_a_record_is_refused() {
        let tmp = std::env::temp_dir().join(format!("loi-patches-dirty-{}", std::process::id()));
        let _ = fs::remove_dir_all(&tmp);
        let (src, dir) = (tmp.join("src"), tmp.join("patches"));
        fs::create_dir_all(&src).unwrap();
        fs::create_dir_all(&dir).unwrap();
        assert!(git(&src).args(["init", "-q"]).status().unwrap().success());
        fs::write(src.join("stray"), "x").unwrap();
        assert!(sync(&src, &dir).unwrap_err().to_string().contains("local changes"));
        fs::remove_dir_all(tmp).unwrap();
    }
}
