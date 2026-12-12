//! `isp-cap`: bring-up tool for the iPhone X (T8015 H10 ISP) V4L2 cameras.
//!
//! ```text
//! isp-cap list                                   every /dev/video* of t8010-isp: name, formats, sizes
//! isp-cap capture DEV OUT [WxH] [FRAMES]         stream FRAMES (default 30) NV12 frames, keep the last
//! isp-cap png IN W H STRIDE OUT.png              NV12 (Y plane, then CbCr at STRIDE*H) to RGB PNG (host)
//! isp-cap abi                                    uapi sizes and ioctl numbers, for the host check
//! ```
//!
//! Static, no dependencies: raw V4L2 ioctls (`<linux/videodev2.h>`, checked by
//! `tests/abi-probe.c`), MMAP buffers as the driver offers (`VB2_MMAP`), a 5 s
//! timeout per frame, and STREAMOFF + REQBUFS(0) on every exit path. One camera
//! streams at a time on this ISP.

use std::ffi::c_void;
use std::fs::{self, File, OpenOptions};
use std::io::Write;
use std::os::fd::AsRawFd;
use std::os::raw::{c_int, c_long};
use std::process::ExitCode;
use std::time::Instant;

extern "C" {
    fn ioctl(fd: c_int, req: c_long, ...) -> c_int;
    fn mmap(
        addr: *mut c_void,
        len: usize,
        prot: c_int,
        flags: c_int,
        fd: c_int,
        off: i64,
    ) -> *mut c_void;
    fn munmap(addr: *mut c_void, len: usize) -> c_int;
    fn poll(fds: *mut PollFd, n: u64, timeout: c_int) -> c_int;
}

#[repr(C)]
struct PollFd {
    fd: c_int,
    events: i16,
    revents: i16,
}

const POLLIN: i16 = 1;
const PROT_READ: c_int = 1;
const MAP_SHARED: c_int = 1;
const MAP_FAILED: *mut c_void = !0usize as *mut c_void;

const fn ioc(dir: u64, nr: u64, size: usize) -> c_long {
    ((dir << 30) | ((size as u64) << 16) | ((b'V' as u64) << 8) | nr) as c_long
}
const IOC_W: u64 = 1;
const IOC_R: u64 = 2;
const IOC_RW: u64 = 3;

const BUF_TYPE_VIDEO_CAPTURE: u32 = 1;
const MEMORY_MMAP: u32 = 1;
const FIELD_NONE: u32 = 1;
const FRMSIZE_TYPE_DISCRETE: u32 = 1;
const fn fourcc(s: &[u8; 4]) -> u32 {
    s[0] as u32 | (s[1] as u32) << 8 | (s[2] as u32) << 16 | (s[3] as u32) << 24
}
const PIX_FMT_NV12: u32 = fourcc(b"NV12");

#[repr(C)]
#[derive(Default)]
pub struct Capability {
    driver: [u8; 16],
    card: [u8; 32],
    bus_info: [u8; 32],
    version: u32,
    capabilities: u32,
    device_caps: u32,
    reserved: [u32; 3],
}

#[repr(C)]
#[derive(Default)]
pub struct FmtDesc {
    index: u32,
    kind: u32,
    flags: u32,
    description: [u8; 32],
    pixelformat: u32,
    mbus_code: u32,
    reserved: [u32; 3],
}

#[repr(C)]
#[derive(Default, Clone, Copy)]
pub struct PixFormat {
    width: u32,
    height: u32,
    pixelformat: u32,
    field: u32,
    bytesperline: u32,
    sizeimage: u32,
    colorspace: u32,
    private: u32,
    flags: u32,
    ycbcr_enc: u32,
    quantization: u32,
    xfer_func: u32,
}

/// `struct v4l2_format`: its union holds pointers (v4l2_window), so it is
/// 8-aligned and 200 bytes. Only the `pix` member is used here.
#[repr(C)]
pub struct Format {
    kind: u32,
    pix: FormatUnion,
}

#[repr(C, align(8))]
pub struct FormatUnion {
    pix: PixFormat,
    raw: [u8; 200 - std::mem::size_of::<PixFormat>()],
}

impl Default for Format {
    fn default() -> Self {
        Format {
            kind: BUF_TYPE_VIDEO_CAPTURE,
            pix: FormatUnion {
                pix: PixFormat::default(),
                raw: [0; 200 - std::mem::size_of::<PixFormat>()],
            },
        }
    }
}

#[repr(C)]
#[derive(Default)]
pub struct FrmSizeEnum {
    index: u32,
    pixel_format: u32,
    kind: u32,
    // discrete: width, height; stepwise: min_w, max_w, step_w, min_h, max_h, step_h
    size: [u32; 6],
    reserved: [u32; 2],
}

#[repr(C)]
#[derive(Default)]
pub struct RequestBuffers {
    count: u32,
    kind: u32,
    memory: u32,
    capabilities: u32,
    flags: u8,
    reserved: [u8; 3],
}

#[repr(C)]
#[derive(Default)]
pub struct Timeval {
    sec: i64,
    usec: i64,
}

#[repr(C)]
#[derive(Default)]
pub struct Timecode {
    kind: u32,
    flags: u32,
    frames: u8,
    seconds: u8,
    minutes: u8,
    hours: u8,
    userbits: [u8; 4],
}

#[repr(C)]
#[derive(Default)]
pub struct Buffer {
    index: u32,
    kind: u32,
    bytesused: u32,
    flags: u32,
    field: u32,
    timestamp: Timeval,
    timecode: Timecode,
    sequence: u32,
    memory: u32,
    offset: u64, // union m: offset / userptr / planes / fd
    length: u32,
    reserved2: u32,
    request_fd: i32,
}

const QUERYCAP: c_long = ioc(IOC_R, 0, std::mem::size_of::<Capability>());
const ENUM_FMT: c_long = ioc(IOC_RW, 2, std::mem::size_of::<FmtDesc>());
const G_FMT: c_long = ioc(IOC_RW, 4, std::mem::size_of::<Format>());
const S_FMT: c_long = ioc(IOC_RW, 5, std::mem::size_of::<Format>());
const REQBUFS: c_long = ioc(IOC_RW, 8, std::mem::size_of::<RequestBuffers>());
const QUERYBUF: c_long = ioc(IOC_RW, 9, std::mem::size_of::<Buffer>());
const QBUF: c_long = ioc(IOC_RW, 15, std::mem::size_of::<Buffer>());
const DQBUF: c_long = ioc(IOC_RW, 17, std::mem::size_of::<Buffer>());
const STREAMON: c_long = ioc(IOC_W, 18, std::mem::size_of::<c_int>());
const STREAMOFF: c_long = ioc(IOC_W, 19, std::mem::size_of::<c_int>());
const ENUM_FRAMESIZES: c_long = ioc(IOC_RW, 74, std::mem::size_of::<FrmSizeEnum>());

fn xioctl<T>(fd: &File, req: c_long, arg: &mut T) -> std::io::Result<()> {
    // SAFETY: `arg` is the #[repr(C)] struct whose size is encoded in `req`.
    if unsafe { ioctl(fd.as_raw_fd(), req, arg as *mut T) } < 0 {
        return Err(std::io::Error::last_os_error());
    }
    Ok(())
}

fn cstr(b: &[u8]) -> String {
    String::from_utf8_lossy(&b[..b.iter().position(|&c| c == 0).unwrap_or(b.len())]).into()
}

fn fourcc_str(f: u32) -> String {
    f.to_le_bytes().iter().map(|&c| c as char).collect()
}

/// `/dev/video*` nodes whose driver is `t8010-isp`, with their card names.
fn isp_nodes() -> Vec<(String, File, String)> {
    let mut nodes: Vec<_> = fs::read_dir("/dev")
        .into_iter()
        .flatten()
        .flatten()
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .filter(|n| n.starts_with("video"))
        .collect();
    nodes.sort_by_key(|n| n[5..].parse::<u32>().unwrap_or(u32::MAX));
    nodes
        .into_iter()
        .filter_map(|n| {
            let path = format!("/dev/{n}");
            let f = OpenOptions::new().read(true).write(true).open(&path).ok()?;
            let mut cap = Capability::default();
            xioctl(&f, QUERYCAP, &mut cap).ok()?;
            (cstr(&cap.driver) == "t8010-isp").then(|| (path, f, cstr(&cap.card)))
        })
        .collect()
}

fn sizes(f: &File, pixfmt: u32) -> Vec<(u32, u32)> {
    let mut out = Vec::new();
    for index in 0.. {
        let mut fs = FrmSizeEnum {
            index,
            pixel_format: pixfmt,
            ..Default::default()
        };
        if xioctl(f, ENUM_FRAMESIZES, &mut fs).is_err() {
            break;
        }
        if fs.kind == FRMSIZE_TYPE_DISCRETE {
            out.push((fs.size[0], fs.size[1]));
        } else {
            out.push((fs.size[1], fs.size[4])); // stepwise: report the maximum
            break;
        }
    }
    out
}

fn list() -> Result<(), String> {
    let nodes = isp_nodes();
    if nodes.is_empty() {
        return Err(
            "no t8010-isp video nodes (is t8010_isp loaded and its firmware found?)".into(),
        );
    }
    for (path, f, card) in nodes {
        println!("{path}: {card}");
        for index in 0.. {
            let mut d = FmtDesc {
                index,
                kind: BUF_TYPE_VIDEO_CAPTURE,
                ..Default::default()
            };
            if xioctl(&f, ENUM_FMT, &mut d).is_err() {
                break;
            }
            let s: Vec<String> = sizes(&f, d.pixelformat)
                .iter()
                .map(|(w, h)| format!("{w}x{h}"))
                .collect();
            println!(
                "  {} ({}): {}",
                fourcc_str(d.pixelformat),
                cstr(&d.description),
                s.join(" ")
            );
        }
    }
    Ok(())
}

struct Mapped {
    ptr: *mut c_void,
    len: usize,
}

impl Drop for Mapped {
    fn drop(&mut self) {
        // SAFETY: mapped by `mmap` below with this length.
        unsafe { munmap(self.ptr, self.len) };
    }
}

/// Streams on construction's caller; always stops streaming and frees buffers.
struct Stream<'a>(&'a File);

impl Drop for Stream<'_> {
    fn drop(&mut self) {
        let mut kind = BUF_TYPE_VIDEO_CAPTURE as c_int;
        let _ = xioctl(self.0, STREAMOFF, &mut kind);
        let mut rb = RequestBuffers {
            count: 0,
            kind: BUF_TYPE_VIDEO_CAPTURE,
            memory: MEMORY_MMAP,
            ..Default::default()
        };
        let _ = xioctl(self.0, REQBUFS, &mut rb);
    }
}

fn capture(dev: &str, out: &str, size: Option<(u32, u32)>, frames: u32) -> Result<(), String> {
    let f = OpenOptions::new()
        .read(true)
        .write(true)
        .open(dev)
        .map_err(|e| format!("{dev}: {e}"))?;
    let (w, h) = match size {
        Some(s) => s,
        None => *sizes(&f, PIX_FMT_NV12)
            .first()
            .ok_or("no NV12 frame sizes")?,
    };
    let mut fmt = Format::default();
    fmt.pix.pix.width = w;
    fmt.pix.pix.height = h;
    fmt.pix.pix.pixelformat = PIX_FMT_NV12;
    fmt.pix.pix.field = FIELD_NONE;
    xioctl(&f, S_FMT, &mut fmt).map_err(|e| format!("S_FMT {w}x{h} NV12: {e}"))?;
    xioctl(&f, G_FMT, &mut fmt).map_err(|e| format!("G_FMT: {e}"))?;
    let pix = fmt.pix.pix;
    println!(
        "format: {}x{} {} stride {} size {}",
        pix.width,
        pix.height,
        fourcc_str(pix.pixelformat),
        pix.bytesperline,
        pix.sizeimage
    );

    let mut rb = RequestBuffers {
        count: 4,
        kind: BUF_TYPE_VIDEO_CAPTURE,
        memory: MEMORY_MMAP,
        ..Default::default()
    };
    xioctl(&f, REQBUFS, &mut rb).map_err(|e| format!("REQBUFS: {e}"))?;
    let stream = Stream(&f);
    let mut maps = Vec::new();
    for index in 0..rb.count {
        let mut b = Buffer {
            index,
            kind: BUF_TYPE_VIDEO_CAPTURE,
            memory: MEMORY_MMAP,
            ..Default::default()
        };
        xioctl(&f, QUERYBUF, &mut b).map_err(|e| format!("QUERYBUF {index}: {e}"))?;
        // SAFETY: offset and length come from QUERYBUF for this fd.
        let ptr = unsafe {
            mmap(
                std::ptr::null_mut(),
                b.length as usize,
                PROT_READ,
                MAP_SHARED,
                f.as_raw_fd(),
                b.offset as i64,
            )
        };
        if ptr == MAP_FAILED {
            return Err(format!("mmap {index}: {}", std::io::Error::last_os_error()));
        }
        maps.push(Mapped {
            ptr,
            len: b.length as usize,
        });
        xioctl(&f, QBUF, &mut b).map_err(|e| format!("QBUF {index}: {e}"))?;
    }
    let mut kind = BUF_TYPE_VIDEO_CAPTURE as c_int;
    xioctl(&f, STREAMON, &mut kind).map_err(|e| format!("STREAMON: {e}"))?;
    let start = Instant::now();
    let mut last = Vec::new();
    for n in 0..frames {
        let mut p = PollFd {
            fd: f.as_raw_fd(),
            events: POLLIN,
            revents: 0,
        };
        // SAFETY: one valid pollfd.
        match unsafe { poll(&mut p, 1, 5000) } {
            0 => return Err(format!("frame {n}: no frame within 5 s")),
            r if r < 0 => return Err(format!("poll: {}", std::io::Error::last_os_error())),
            _ => {}
        }
        let mut b = Buffer {
            kind: BUF_TYPE_VIDEO_CAPTURE,
            memory: MEMORY_MMAP,
            ..Default::default()
        };
        xioctl(&f, DQBUF, &mut b).map_err(|e| format!("DQBUF {n}: {e}"))?;
        if n + 1 == frames {
            let m = &maps[b.index as usize];
            let used = (b.bytesused as usize).min(m.len);
            // SAFETY: the buffer is dequeued (owned by us) and mapped for `m.len`.
            last = unsafe { std::slice::from_raw_parts(m.ptr as *const u8, used) }.to_vec();
        }
        xioctl(&f, QBUF, &mut b).map_err(|e| format!("QBUF {n}: {e}"))?;
    }
    let secs = start.elapsed().as_secs_f64();
    drop(stream);
    drop(maps);
    File::create(out)
        .and_then(|mut o| o.write_all(&last))
        .map_err(|e| format!("{out}: {e}"))?;
    println!(
        "captured {frames} frames in {secs:.2} s ({:.1} fps); last frame {} bytes -> {out}",
        frames as f64 / secs,
        last.len()
    );
    println!(
        "host: isp-cap png {out} {} {} {} frame.png",
        pix.width, pix.height, pix.bytesperline
    );
    Ok(())
}

// ---- host side: NV12 -> PNG (stored deflate, no dependencies) ----

fn crc32(data: &[u8]) -> u32 {
    let mut c = !0u32;
    for &b in data {
        c ^= b as u32;
        for _ in 0..8 {
            c = if c & 1 != 0 {
                0xedb8_8320 ^ (c >> 1)
            } else {
                c >> 1
            };
        }
    }
    !c
}

fn chunk(out: &mut Vec<u8>, kind: &[u8; 4], data: &[u8]) {
    out.extend_from_slice(&(data.len() as u32).to_be_bytes());
    let start = out.len();
    out.extend_from_slice(kind);
    out.extend_from_slice(data);
    let crc = crc32(&out[start..]);
    out.extend_from_slice(&crc.to_be_bytes());
}

pub fn nv12_to_png(nv12: &[u8], w: usize, h: usize, stride: usize) -> Result<Vec<u8>, String> {
    if nv12.len() < stride * h * 3 / 2 || stride < w {
        return Err(format!(
            "{} bytes is too small for {w}x{h} stride {stride}",
            nv12.len()
        ));
    }
    let (y, uv) = nv12.split_at(stride * h);
    let mut raw = Vec::with_capacity(h * (1 + 3 * w));
    for r in 0..h {
        raw.push(0); // filter: none
        for c in 0..w {
            let yy = y[r * stride + c] as f32 - 16.0;
            let i = (r / 2) * stride + (c & !1);
            let (u, v) = (uv[i] as f32 - 128.0, uv[i + 1] as f32 - 128.0);
            let px = |x: f32| x.round().clamp(0.0, 255.0) as u8;
            raw.push(px(1.164 * yy + 1.596 * v));
            raw.push(px(1.164 * yy - 0.392 * u - 0.813 * v));
            raw.push(px(1.164 * yy + 2.017 * u));
        }
    }
    // zlib stream of stored (uncompressed) deflate blocks.
    let mut z = vec![0x78, 0x01];
    let blocks: Vec<&[u8]> = raw.chunks(65535).collect();
    for (i, b) in blocks.iter().enumerate() {
        z.push((i + 1 == blocks.len()) as u8);
        z.extend_from_slice(&(b.len() as u16).to_le_bytes());
        z.extend_from_slice(&(!(b.len() as u16)).to_le_bytes());
        z.extend_from_slice(b);
    }
    let (mut a, mut b) = (1u32, 0u32);
    for &x in &raw {
        a = (a + x as u32) % 65521;
        b = (b + a) % 65521;
    }
    z.extend_from_slice(&((b << 16) | a).to_be_bytes());
    let mut png = b"\x89PNG\r\n\x1a\n".to_vec();
    let mut ihdr = Vec::new();
    ihdr.extend_from_slice(&(w as u32).to_be_bytes());
    ihdr.extend_from_slice(&(h as u32).to_be_bytes());
    ihdr.extend_from_slice(&[8, 2, 0, 0, 0]); // 8-bit RGB
    chunk(&mut png, b"IHDR", &ihdr);
    chunk(&mut png, b"IDAT", &z);
    chunk(&mut png, b"IEND", &[]);
    Ok(png)
}

fn abi() {
    println!("v4l2_capability {}", std::mem::size_of::<Capability>());
    println!("v4l2_fmtdesc {}", std::mem::size_of::<FmtDesc>());
    println!("v4l2_format {}", std::mem::size_of::<Format>());
    println!("v4l2_frmsizeenum {}", std::mem::size_of::<FrmSizeEnum>());
    println!(
        "v4l2_requestbuffers {}",
        std::mem::size_of::<RequestBuffers>()
    );
    println!("v4l2_buffer {}", std::mem::size_of::<Buffer>());
    for (name, v) in [
        ("VIDIOC_QUERYCAP", QUERYCAP),
        ("VIDIOC_ENUM_FMT", ENUM_FMT),
        ("VIDIOC_G_FMT", G_FMT),
        ("VIDIOC_S_FMT", S_FMT),
        ("VIDIOC_REQBUFS", REQBUFS),
        ("VIDIOC_QUERYBUF", QUERYBUF),
        ("VIDIOC_QBUF", QBUF),
        ("VIDIOC_DQBUF", DQBUF),
        ("VIDIOC_STREAMON", STREAMON),
        ("VIDIOC_STREAMOFF", STREAMOFF),
        ("VIDIOC_ENUM_FRAMESIZES", ENUM_FRAMESIZES),
    ] {
        println!("{name} {:#x}", v as u64 & 0xffff_ffff);
    }
}

fn parse_size(s: &str) -> Option<(u32, u32)> {
    let (w, h) = s.split_once('x')?;
    Some((w.parse().ok()?, h.parse().ok()?))
}

fn run(args: &[String]) -> Result<(), String> {
    let usage =
        "usage: isp-cap list | capture DEV OUT [WxH] [FRAMES] | png IN W H STRIDE OUT | abi";
    match args.first().map(String::as_str) {
        Some("list") => list(),
        Some("capture") if args.len() >= 3 => {
            let size = args
                .get(3)
                .map(|s| parse_size(s).ok_or("size must be WxH"))
                .transpose()?;
            let frames = args
                .get(4)
                .map_or(Ok(30), |s| s.parse().map_err(|_| "bad FRAMES"))?;
            if !(1..=600).contains(&frames) {
                return Err("FRAMES must be 1..=600".into());
            }
            capture(&args[1], &args[2], size, frames)
        }
        Some("png") if args.len() == 6 => {
            let n = |i: usize| {
                args[i]
                    .parse::<usize>()
                    .map_err(|_| format!("bad number {}", args[i]))
            };
            let data = fs::read(&args[1]).map_err(|e| format!("{}: {e}", args[1]))?;
            let png = nv12_to_png(&data, n(2)?, n(3)?, n(4)?)?;
            fs::write(&args[5], png).map_err(|e| format!("{}: {e}", args[5]))
        }
        Some("abi") => {
            abi();
            Ok(())
        }
        _ => Err(usage.into()),
    }
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match run(&args) {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("isp-cap: {e}");
            ExitCode::FAILURE
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn grey_nv12_is_a_valid_png_of_grey_pixels() {
        let (w, h, stride) = (4, 2, 64);
        let mut nv12 = vec![0u8; stride * h * 3 / 2];
        nv12[..stride * h].fill(126); // Y = 126 -> RGB ~128
        nv12[stride * h..].fill(128); // neutral chroma
        let png = nv12_to_png(&nv12, w, h, stride).unwrap();
        assert_eq!(&png[..8], b"\x89PNG\r\n\x1a\n");
        // First stored block: header byte, LEN, NLEN, then filter byte + pixels.
        let idat = png.windows(4).position(|x| x == b"IDAT").unwrap() + 4;
        let pixels = &png[idat + 2 + 5..idat + 2 + 5 + 1 + 3 * w];
        assert_eq!(pixels[0], 0);
        assert!(pixels[1..].iter().all(|&p| p == 128), "{pixels:?}");
    }

    #[test]
    fn rejects_short_frames() {
        assert!(nv12_to_png(&[0; 10], 4, 2, 64).is_err());
    }

    #[test]
    fn crc_matches_the_png_reference() {
        assert_eq!(crc32(b"IEND"), 0xae42_6082);
    }
}
