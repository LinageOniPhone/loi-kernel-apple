//! taptic-diag: one bounded test pulse through the iPhone X (d221) Taptic
//! Engine path, and read-only checks of that path.
//!
//! The path (patches 0018 + 0021, `experiments/audio/t8015-x-audio.dtsi`):
//! the speaker card's FE takes a padded 4×S16 48 kHz stream on SoC TDM slots
//! 11..14 when the DT's cpu TX mask is slots 12+13+14. Channel 3 (slot 14)
//! reaches codec ASP3 RX ch7, which the codec routes raw to ASP1 TX ch2
//! (slot 10), where the AOP SPUApp `arc` amplifier listens. That amplifier
//! plays only while the card's `Haptics Switch` is on and a stream runs.
//!
//! The raw path has no Callan/CLP protection (iOS feeds `arc` from the CLP
//! DSP), so every pulse is bounded: ≤ 100 ms, ≤ -12 dBFS, 50–300 Hz, with
//! raised-cosine ramps, only channel 3 non-zero, a cooldown between pulses,
//! and the switch put back off on every exit path, signals included.
//!
//! No dependencies: raw ALSA ioctls, static aarch64-musl build.

use std::ffi::CString;
use std::fmt::Write as _;
use std::io::Write as _;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

// ---------------------------------------------------------------------------
// Limits and the pulse

pub const RATE: u32 = 48_000;
pub const CHANNELS: usize = 4;
/// The haptic channel in the padded frame (pad, slot 12, slot 13, slot 14)
pub const HAPTIC_CH: usize = 3;
pub const MAX_MS: u32 = 100;
pub const MIN_MS: u32 = 1;
pub const MAX_DBFS: f64 = -12.0;
pub const MIN_DBFS: f64 = -60.0;
pub const MIN_HZ: u32 = 50;
pub const MAX_HZ: u32 = 300;
pub const PRE_MS: u32 = 10;
pub const POST_MS: u32 = 40;
pub const COOLDOWN_MS: u64 = 2_000;
pub const SWITCH: &str = "Haptics Switch";
pub const COMPONENT: &str = "cfg-haptic-pcm:4";

#[derive(Clone, Debug, PartialEq)]
pub struct Pulse {
    pub hz: u32,
    pub ms: u32,
    pub dbfs: f64,
    pub ramp_ms: u32,
}

impl Default for Pulse {
    fn default() -> Self {
        Pulse { hz: 170, ms: 20, dbfs: -20.0, ramp_ms: 3 }
    }
}

impl Pulse {
    pub fn validate(&self) -> Result<(), String> {
        if !(MIN_HZ..=MAX_HZ).contains(&self.hz) {
            return Err(format!("--hz {} outside {MIN_HZ}..={MAX_HZ}", self.hz));
        }
        if !(MIN_MS..=MAX_MS).contains(&self.ms) {
            return Err(format!("--ms {} outside {MIN_MS}..={MAX_MS}", self.ms));
        }
        if !self.dbfs.is_finite() || self.dbfs > MAX_DBFS || self.dbfs < MIN_DBFS {
            return Err(format!("--dbfs {} outside {MIN_DBFS}..={MAX_DBFS}", self.dbfs));
        }
        if self.ramp_ms < 1 || 2 * self.ramp_ms > self.ms {
            return Err(format!("--ramp-ms {} must be 1..={}", self.ramp_ms, self.ms / 2));
        }
        Ok(())
    }

    pub fn peak(&self) -> i16 {
        (32767.0 * 10f64.powf(self.dbfs / 20.0)).floor() as i16
    }

    /// Interleaved 4-channel S16 frames: pre-roll silence, the windowed
    /// sine on channel 3 only, post-roll silence.
    pub fn frames(&self) -> Vec<i16> {
        let ms = |m: u32| (RATE as usize * m as usize) / 1000;
        let (pre, n, post, ramp) = (ms(PRE_MS), ms(self.ms), ms(POST_MS), ms(self.ramp_ms));
        let peak = self.peak() as f64;
        let mut out = vec![0i16; (pre + n + post) * CHANNELS];
        for i in 0..n {
            let t = i as f64 / RATE as f64;
            let w = if i < ramp {
                0.5 - 0.5 * (std::f64::consts::PI * i as f64 / ramp as f64).cos()
            } else if i >= n - ramp {
                let k = (n - 1 - i) as f64;
                0.5 - 0.5 * (std::f64::consts::PI * k / ramp as f64).cos()
            } else {
                1.0
            };
            let s = peak * w * (2.0 * std::f64::consts::PI * self.hz as f64 * t).sin();
            out[(pre + i) * CHANNELS + HAPTIC_CH] = s.round().clamp(-peak, peak) as i16;
        }
        out
    }
}

pub fn wav(samples: &[i16]) -> Vec<u8> {
    let data = (samples.len() * 2) as u32;
    let mut v = Vec::with_capacity(44 + data as usize);
    v.extend_from_slice(b"RIFF");
    v.extend_from_slice(&(36 + data).to_le_bytes());
    v.extend_from_slice(b"WAVEfmt ");
    v.extend_from_slice(&16u32.to_le_bytes());
    v.extend_from_slice(&1u16.to_le_bytes());
    v.extend_from_slice(&(CHANNELS as u16).to_le_bytes());
    v.extend_from_slice(&RATE.to_le_bytes());
    v.extend_from_slice(&(RATE * CHANNELS as u32 * 2).to_le_bytes());
    v.extend_from_slice(&(CHANNELS as u16 * 2).to_le_bytes());
    v.extend_from_slice(&16u16.to_le_bytes());
    v.extend_from_slice(b"data");
    v.extend_from_slice(&data.to_le_bytes());
    for s in samples {
        v.extend_from_slice(&s.to_le_bytes());
    }
    v
}

// ---------------------------------------------------------------------------
// ALSA uapi (include/uapi/sound/asound.h), LP64: same on x86_64 and arm64

#[allow(non_camel_case_types)]
type c_int = i32;

extern "C" {
    fn ioctl(fd: c_int, req: u64, ...) -> c_int;
    fn open(path: *const std::ffi::c_char, flags: c_int, ...) -> c_int;
    fn close(fd: c_int) -> c_int;
    fn fcntl(fd: c_int, cmd: c_int, ...) -> c_int;
    fn signal(sig: c_int, handler: extern "C" fn(c_int)) -> usize;
}

const O_RDWR: c_int = 2;
const O_RDONLY: c_int = 0;
const O_NONBLOCK: c_int = 0o4000;
const O_CLOEXEC: c_int = 0o2000000;
const F_GETFL: c_int = 3;
const F_SETFL: c_int = 4;

pub const fn ioc(dir: u64, ty: u8, nr: u8, size: usize) -> u64 {
    (dir << 30) | ((size as u64) << 16) | ((ty as u64) << 8) | nr as u64
}
const IOC_NONE: u64 = 0;
const IOC_W: u64 = 1;
const IOC_R: u64 = 2;
const IOC_RW: u64 = 3;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Mask {
    pub bits: [u32; 8],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Interval {
    pub min: u32,
    pub max: u32,
    /// openmin:1 openmax:1 integer:1 empty:1, LSB first
    pub flags: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct HwParams {
    pub flags: u32,
    pub masks: [Mask; 3],
    pub mres: [Mask; 5],
    pub intervals: [Interval; 12],
    pub ires: [Interval; 9],
    pub rmask: u32,
    pub cmask: u32,
    pub info: u32,
    pub msbits: u32,
    pub rate_num: u32,
    pub rate_den: u32,
    pub fifo_size: u64,
    pub sync: [u8; 16],
    pub reserved: [u8; 48],
}

#[repr(C)]
pub struct Xferi {
    pub result: i64,
    pub buf: *const i16,
    pub frames: u64,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct CardInfo {
    pub card: i32,
    pub pad: i32,
    pub id: [u8; 16],
    pub driver: [u8; 16],
    pub name: [u8; 32],
    pub longname: [u8; 80],
    pub reserved_: [u8; 16],
    pub mixername: [u8; 80],
    pub components: [u8; 128],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ElemId {
    pub numid: u32,
    pub iface: i32,
    pub device: u32,
    pub subdevice: u32,
    pub name: [u8; 44],
    pub index: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ElemValue {
    pub id: ElemId,
    pub indirect: u32,
    pub value: [i64; 128],
    pub tstamp: [i64; 2],
    pub reserved: [u8; 112],
}

pub const PCM_HW_REFINE: u64 = ioc(IOC_RW, b'A', 0x10, std::mem::size_of::<HwParams>());
pub const PCM_HW_PARAMS: u64 = ioc(IOC_RW, b'A', 0x11, std::mem::size_of::<HwParams>());
pub const PCM_PREPARE: u64 = ioc(IOC_NONE, b'A', 0x40, 0);
pub const PCM_DROP: u64 = ioc(IOC_NONE, b'A', 0x43, 0);
pub const PCM_DRAIN: u64 = ioc(IOC_NONE, b'A', 0x44, 0);
pub const PCM_WRITEI: u64 = ioc(IOC_W, b'A', 0x50, std::mem::size_of::<Xferi>());
pub const CTL_CARD_INFO: u64 = ioc(IOC_R, b'U', 0x01, std::mem::size_of::<CardInfo>());
pub const CTL_ELEM_READ: u64 = ioc(IOC_RW, b'U', 0x12, std::mem::size_of::<ElemValue>());
pub const CTL_ELEM_WRITE: u64 = ioc(IOC_RW, b'U', 0x13, std::mem::size_of::<ElemValue>());

const PARAM_ACCESS: usize = 0;
const PARAM_FORMAT: usize = 1;
const PARAM_SUBFORMAT: usize = 2;
const PARAM_FIRST_INTERVAL: usize = 8;
const PARAM_SAMPLE_BITS: usize = 8;
const PARAM_FRAME_BITS: usize = 9;
const PARAM_CHANNELS: usize = 10;
const PARAM_RATE: usize = 11;
const PARAM_PERIOD_SIZE: usize = 13;
const PARAM_PERIODS: usize = 15;
const PARAM_BUFFER_SIZE: usize = 17;
const ACCESS_RW_INTERLEAVED: u32 = 3;
const FORMAT_S16_LE: u32 = 2;
const SUBFORMAT_STD: u32 = 0;
const IFACE_MIXER: i32 = 2;

impl HwParams {
    pub fn any() -> Self {
        HwParams {
            flags: 0,
            masks: [Mask { bits: [!0; 8] }; 3],
            mres: [Mask::default(); 5],
            intervals: [Interval { min: 0, max: u32::MAX, flags: 0 }; 12],
            ires: [Interval::default(); 9],
            rmask: !0,
            cmask: 0,
            info: !0,
            msbits: 0,
            rate_num: 0,
            rate_den: 0,
            fifo_size: 0,
            sync: [0; 16],
            reserved: [0; 48],
        }
    }
    pub fn set_mask(&mut self, p: usize, v: u32) {
        let m = &mut self.masks[p];
        m.bits = [0; 8];
        m.bits[(v / 32) as usize] = 1 << (v % 32);
    }
    pub fn iv(&mut self, p: usize) -> &mut Interval {
        &mut self.intervals[p - PARAM_FIRST_INTERVAL]
    }
    pub fn set_int(&mut self, p: usize, v: u32) {
        *self.iv(p) = Interval { min: v, max: v, flags: 1 << 2 };
    }
    pub fn range(&self, p: usize) -> (u32, u32) {
        let i = self.intervals[p - PARAM_FIRST_INTERVAL];
        (i.min, i.max)
    }
    /// 4 channels (or `ch`), S16_LE, 48 kHz, interleaved read/write
    pub fn stream(ch: u32) -> Self {
        let mut p = Self::any();
        p.set_mask(PARAM_ACCESS, ACCESS_RW_INTERLEAVED);
        p.set_mask(PARAM_FORMAT, FORMAT_S16_LE);
        p.set_mask(PARAM_SUBFORMAT, SUBFORMAT_STD);
        p.set_int(PARAM_SAMPLE_BITS, 16);
        p.set_int(PARAM_FRAME_BITS, 16 * ch);
        p.set_int(PARAM_CHANNELS, ch);
        p.set_int(PARAM_RATE, RATE);
        p
    }
}

fn errno() -> i32 {
    std::io::Error::last_os_error().raw_os_error().unwrap_or(0)
}

fn os_err(what: &str) -> String {
    format!("{what}: {}", std::io::Error::last_os_error())
}

fn cstr(b: &[u8]) -> String {
    let n = b.iter().position(|&c| c == 0).unwrap_or(b.len());
    String::from_utf8_lossy(&b[..n]).into_owned()
}

struct Fd(c_int);
impl Drop for Fd {
    fn drop(&mut self) {
        unsafe { close(self.0) };
    }
}

fn open_path(path: &str, flags: c_int) -> Result<Fd, String> {
    let c = CString::new(path).unwrap();
    let fd = unsafe { open(c.as_ptr(), flags | O_CLOEXEC) };
    if fd < 0 {
        Err(os_err(&format!("open {path}")))
    } else {
        Ok(Fd(fd))
    }
}

// ---------------------------------------------------------------------------
// Card and control

pub struct Card {
    pub index: u32,
    pub id: String,
    pub name: String,
    pub components: String,
}

fn card_info(index: u32) -> Option<Card> {
    let fd = open_path(&format!("/dev/snd/controlC{index}"), O_RDONLY).ok()?;
    let mut ci: CardInfo = unsafe { std::mem::zeroed() };
    if unsafe { ioctl(fd.0, CTL_CARD_INFO, &mut ci as *mut CardInfo) } < 0 {
        return None;
    }
    Some(Card {
        index,
        id: cstr(&ci.id),
        name: cstr(&ci.longname),
        components: cstr(&ci.components),
    })
}

pub fn has_component(components: &str) -> bool {
    components.split_whitespace().any(|c| c == COMPONENT)
}

fn find_card(want: Option<u32>) -> Result<Card, String> {
    if let Some(i) = want {
        return card_info(i).ok_or_else(|| format!("no sound card {i}"));
    }
    let cards: Vec<Card> = (0..8).filter_map(card_info).collect();
    if let Some(i) = cards.iter().position(|c| has_component(&c.components)) {
        return Ok(cards.into_iter().nth(i).unwrap());
    }
    let mut s = format!("no card advertises '{COMPONENT}' (3-slot TX mask or 0018 missing)");
    for c in &cards {
        let _ = write!(s, "\n  card {}: {} [{}] components '{}'", c.index, c.id, c.name, c.components);
    }
    Err(s)
}

fn elem(name: &str) -> ElemValue {
    let mut v: ElemValue = unsafe { std::mem::zeroed() };
    v.id.iface = IFACE_MIXER;
    let b = name.as_bytes();
    v.id.name[..b.len()].copy_from_slice(b);
    v
}

fn switch_get(card: u32) -> Result<bool, String> {
    let fd = open_path(&format!("/dev/snd/controlC{card}"), O_RDONLY)?;
    let mut v = elem(SWITCH);
    if unsafe { ioctl(fd.0, CTL_ELEM_READ, &mut v as *mut ElemValue) } < 0 {
        return Err(os_err(&format!("read '{SWITCH}' (0021 not loaded?)")));
    }
    Ok(v.value[0] != 0)
}

fn switch_set(card: u32, on: bool) -> Result<(), String> {
    let fd = open_path(&format!("/dev/snd/controlC{card}"), O_RDWR)?;
    let mut v = elem(SWITCH);
    v.value[0] = on as i64;
    if unsafe { ioctl(fd.0, CTL_ELEM_WRITE, &mut v as *mut ElemValue) } < 0 {
        return Err(os_err(&format!("write '{SWITCH}' = {}", on as u8)));
    }
    Ok(())
}

// ---------------------------------------------------------------------------
// PCM

fn pcm_open(card: u32, dev: u32) -> Result<Fd, String> {
    let path = format!("/dev/snd/pcmC{card}D{dev}p");
    // Non-blocking open: a PCM the audio HAL holds fails at once (EBUSY)
    // instead of waiting; never take it from the HAL.
    open_path(&path, O_RDWR | O_NONBLOCK).map_err(|e| {
        if errno() == 16 {
            format!("{path} is busy (the audio HAL holds it); stop playback and retry")
        } else {
            e
        }
    })
}

fn refine(fd: &Fd, ch: u32) -> Result<HwParams, String> {
    let mut p = HwParams::stream(ch);
    if unsafe { ioctl(fd.0, PCM_HW_REFINE, &mut p as *mut HwParams) } < 0 {
        return Err(os_err(&format!("{ch}ch S16_LE {RATE} Hz refine")));
    }
    Ok(p)
}

static STOP: AtomicBool = AtomicBool::new(false);
extern "C" fn on_signal(_: c_int) {
    STOP.store(true, Ordering::SeqCst);
}

fn play(fd: &Fd, samples: &[i16]) -> Result<String, String> {
    let mut p = refine(fd, CHANNELS as u32)?;
    // Moderate periods (~20 ms, 4 of them) when the hardware allows.
    let (pmin, pmax) = p.range(PARAM_PERIOD_SIZE);
    let (nmin, nmax) = p.range(PARAM_PERIODS);
    let mut q = p;
    q.set_int(PARAM_PERIOD_SIZE, 960u32.clamp(pmin, pmax));
    q.set_int(PARAM_PERIODS, 4u32.clamp(nmin.max(2), nmax.max(2)));
    if unsafe { ioctl(fd.0, PCM_HW_REFINE, &mut q as *mut HwParams) } == 0 {
        p = q;
    }
    if unsafe { ioctl(fd.0, PCM_HW_PARAMS, &mut p as *mut HwParams) } < 0 {
        return Err(os_err("hw_params"));
    }
    let info = format!(
        "period {} frames, buffer {} frames",
        p.range(PARAM_PERIOD_SIZE).0,
        p.range(PARAM_BUFFER_SIZE).0
    );
    // Blocking writes from here on
    let fl = unsafe { fcntl(fd.0, F_GETFL) };
    unsafe { fcntl(fd.0, F_SETFL, fl & !O_NONBLOCK) };
    if unsafe { ioctl(fd.0, PCM_PREPARE) } < 0 {
        return Err(os_err("prepare"));
    }
    let total = samples.len() / CHANNELS;
    let mut done = 0usize;
    while done < total {
        if STOP.load(Ordering::SeqCst) {
            unsafe { ioctl(fd.0, PCM_DROP) };
            return Err("interrupted; stream dropped".into());
        }
        let chunk = (total - done).min(480);
        let mut x = Xferi {
            result: 0,
            buf: samples[done * CHANNELS..].as_ptr(),
            frames: chunk as u64,
        };
        if unsafe { ioctl(fd.0, PCM_WRITEI, &mut x as *mut Xferi) } < 0 {
            let e = os_err("write");
            unsafe { ioctl(fd.0, PCM_DROP) };
            return Err(e);
        }
        done += x.result.max(0) as usize;
    }
    if unsafe { ioctl(fd.0, PCM_DRAIN) } < 0 {
        let e = os_err("drain");
        unsafe { ioctl(fd.0, PCM_DROP) };
        return Err(e);
    }
    Ok(info)
}

// ---------------------------------------------------------------------------
// Commands

#[derive(Debug, PartialEq)]
pub enum Cmd {
    Plan,
    Wav(String),
    Check,
    Pulse,
    Reset,
    Abi,
}

#[derive(Debug, PartialEq)]
pub struct Opts {
    pub cmd: Cmd,
    pub pulse: Pulse,
    pub card: Option<u32>,
    pub device: u32,
    pub arm: bool,
    pub state: String,
}

pub const USAGE: &str = "\
usage: taptic-diag <command> [options]

  plan            print the pulse and its bounds (no device access)
  wav PATH        write the 4-ch pulse as a WAV file (no device access)
  check           read-only: card advertises cfg-haptic-pcm:4, 'Haptics Switch'
                  exists and is off, the PCM accepts 4ch and 2ch S16 48 kHz
                  (opens the PCM briefly; plays nothing)
  pulse --arm     check, switch on, play ONE bounded pulse, switch off
  reset           write 'Haptics Switch' = 0 (no samples)
  abi             print uapi struct sizes and ioctl numbers (host test)

options:
  --hz N          50..=300        (170)
  --ms N          1..=100         (20)
  --dbfs X        -60..=-12       (-20)
  --ramp-ms N     1..=ms/2        (3)
  --card N        default: the card advertising cfg-haptic-pcm:4
  --device N      PCM device      (0)
  --state PATH    cooldown stamp  (/data/local/tmp/taptic-diag.last)
";

pub fn parse(args: &[String]) -> Result<Opts, String> {
    let mut it = args.iter();
    let cmd = match it.next().map(String::as_str) {
        Some("plan") => Cmd::Plan,
        Some("wav") => Cmd::Wav(it.next().ok_or("wav needs a PATH")?.clone()),
        Some("check") => Cmd::Check,
        Some("pulse") => Cmd::Pulse,
        Some("reset") => Cmd::Reset,
        Some("abi") => Cmd::Abi,
        Some(c) => return Err(format!("unknown command '{c}'")),
        None => return Err("no command".into()),
    };
    let mut o = Opts {
        cmd,
        pulse: Pulse::default(),
        card: None,
        device: 0,
        arm: false,
        state: "/data/local/tmp/taptic-diag.last".into(),
    };
    while let Some(a) = it.next() {
        let mut val = || it.next().cloned().ok_or(format!("{a} needs a value"));
        let num = |s: String| s.parse::<u32>().map_err(|_| format!("{a}: bad number '{s}'"));
        match a.as_str() {
            "--hz" => o.pulse.hz = num(val()?)?,
            "--ms" => o.pulse.ms = num(val()?)?,
            "--ramp-ms" => o.pulse.ramp_ms = num(val()?)?,
            "--dbfs" => {
                let s = val()?;
                o.pulse.dbfs = s.parse().map_err(|_| format!("--dbfs: bad number '{s}'"))?
            }
            "--card" => o.card = Some(num(val()?)?),
            "--device" => o.device = num(val()?)?,
            "--state" => o.state = val()?,
            "--arm" => o.arm = true,
            _ => return Err(format!("unknown option '{a}'")),
        }
    }
    o.pulse.validate()?;
    if o.arm && o.cmd != Cmd::Pulse {
        return Err("--arm only applies to pulse".into());
    }
    Ok(o)
}

fn plan(p: &Pulse) -> String {
    let f = p.frames();
    let peak = f.iter().map(|s| s.unsigned_abs()).max().unwrap_or(0);
    format!(
        "pulse: {} Hz, {} ms ({} ms ramps), {:.1} dBFS (peak {}), channel {} of {} only\n\
         stream: {} frames S16_LE {} Hz = {} ms pre-roll + pulse + {} ms post-roll\n\
         bounds: <= {MAX_MS} ms, <= {MAX_DBFS} dBFS, {MIN_HZ}..={MAX_HZ} Hz, cooldown {COOLDOWN_MS} ms",
        p.hz, p.ms, p.ramp_ms, p.dbfs, peak, HAPTIC_CH, CHANNELS,
        f.len() / CHANNELS, RATE, PRE_MS, POST_MS
    )
}

fn check(o: &Opts) -> Result<Card, String> {
    let card = find_card(o.card)?;
    println!("card {}: {} [{}]", card.index, card.id, card.name);
    println!("components: {}", card.components);
    if !has_component(&card.components) {
        return Err(format!("card {} lacks '{COMPONENT}'", card.index));
    }
    let on = switch_get(card.index)?;
    println!("{SWITCH}: {}", if on { "on" } else { "off" });
    if on {
        return Err(format!("'{SWITCH}' is on before the test; run `taptic-diag reset`"));
    }
    let fd = pcm_open(card.index, o.device)?;
    for ch in [2u32, 4] {
        let p = refine(&fd, ch)?;
        let (a, b) = p.range(PARAM_CHANNELS);
        let (pa, pb) = p.range(PARAM_PERIOD_SIZE);
        println!("pcmC{}D{}p {ch}ch: ok (channels {a}..{b}, period {pa}..{pb} frames)", card.index, o.device);
    }
    Ok(card)
}

fn now_ms() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_millis() as u64).unwrap_or(0)
}

fn cooldown(state: &str) -> Result<(), String> {
    if let Ok(s) = std::fs::read_to_string(state) {
        if let Ok(last) = s.trim().parse::<u64>() {
            let since = now_ms().saturating_sub(last);
            if since < COOLDOWN_MS {
                return Err(format!("cooldown: last pulse {since} ms ago (< {COOLDOWN_MS} ms)"));
            }
        }
    }
    Ok(())
}

fn pulse(o: &Opts) -> Result<(), String> {
    if !o.arm {
        return Err("pulse drives the Taptic Engine; add --arm to confirm".into());
    }
    cooldown(&o.state)?;
    let samples = o.pulse.frames();
    println!("{}", plan(&o.pulse));
    let card = check(o)?;
    for s in [2, 15, 1] {
        unsafe { signal(s, on_signal) };
    }
    let fd = pcm_open(card.index, o.device)?;
    // Stamp before playing, so a crash still counts toward the cooldown.
    if std::fs::write(&o.state, now_ms().to_string()).is_err() {
        eprintln!("warning: cannot write cooldown stamp {}", o.state);
    }
    switch_set(card.index, true)?;
    let played = if STOP.load(Ordering::SeqCst) {
        Err("interrupted before playback".into())
    } else {
        play(&fd, &samples)
    };
    drop(fd);
    // Always back off, then confirm.
    let off = switch_set(card.index, false).and_then(|_| switch_get(card.index));
    match (&played, &off) {
        (_, Ok(false)) => println!("{SWITCH}: off (restored)"),
        (_, Ok(true)) => return Err(format!("'{SWITCH}' still on after reset!")),
        (_, Err(e)) => return Err(format!("restoring '{SWITCH}': {e}")),
    }
    let info = played?;
    println!("played: {info}");
    println!("next: dmesg | grep -i -E 'spuapp|arc|cs42l75' for the arc PLAY/OFF state lines");
    Ok(())
}

pub fn abi() -> String {
    use std::mem::size_of;
    let mut s = String::new();
    for (k, v) in [
        ("sizeof_hw_params", size_of::<HwParams>() as u64),
        ("sizeof_xferi", size_of::<Xferi>() as u64),
        ("sizeof_ctl_card_info", size_of::<CardInfo>() as u64),
        ("sizeof_ctl_elem_id", size_of::<ElemId>() as u64),
        ("sizeof_ctl_elem_value", size_of::<ElemValue>() as u64),
        ("offset_card_components", std::mem::offset_of!(CardInfo, components) as u64),
        ("offset_hw_params_rmask", std::mem::offset_of!(HwParams, rmask) as u64),
        ("offset_hw_params_fifo_size", std::mem::offset_of!(HwParams, fifo_size) as u64),
        ("offset_elem_value_value", std::mem::offset_of!(ElemValue, value) as u64),
        ("PCM_HW_REFINE", PCM_HW_REFINE),
        ("PCM_HW_PARAMS", PCM_HW_PARAMS),
        ("PCM_PREPARE", PCM_PREPARE),
        ("PCM_DROP", PCM_DROP),
        ("PCM_DRAIN", PCM_DRAIN),
        ("PCM_WRITEI", PCM_WRITEI),
        ("CTL_CARD_INFO", CTL_CARD_INFO),
        ("CTL_ELEM_READ", CTL_ELEM_READ),
        ("CTL_ELEM_WRITE", CTL_ELEM_WRITE),
    ] {
        let _ = writeln!(s, "{k} {v:#x}");
    }
    s
}

fn run(o: Opts) -> Result<(), String> {
    match &o.cmd {
        Cmd::Plan => println!("{}", plan(&o.pulse)),
        Cmd::Wav(path) => {
            std::fs::write(path, wav(&o.pulse.frames())).map_err(|e| format!("{path}: {e}"))?;
            println!("{}\nwrote {path}", plan(&o.pulse));
        }
        Cmd::Abi => print!("{}", abi()),
        Cmd::Check => {
            check(&o)?;
            println!("check: PASS");
        }
        Cmd::Reset => {
            let card = find_card(o.card)?;
            switch_set(card.index, false)?;
            println!("{SWITCH}: {}", if switch_get(card.index)? { "on (!)" } else { "off" });
        }
        Cmd::Pulse => pulse(&o)?,
    }
    Ok(())
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let code = match parse(&args) {
        Err(e) => {
            eprintln!("taptic-diag: {e}\n\n{USAGE}");
            2
        }
        Ok(o) => match run(o) {
            Ok(()) => 0,
            Err(e) => {
                eprintln!("taptic-diag: FAIL: {e}");
                1
            }
        },
    };
    let _ = std::io::stdout().flush();
    std::process::exit(code);
}

// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;

    fn args(s: &str) -> Vec<String> {
        s.split_whitespace().map(String::from).collect()
    }

    #[test]
    fn uapi_layout() {
        assert_eq!(std::mem::size_of::<HwParams>(), 608);
        assert_eq!(std::mem::size_of::<Xferi>(), 24);
        assert_eq!(std::mem::size_of::<CardInfo>(), 376);
        assert_eq!(std::mem::size_of::<ElemId>(), 64);
        assert_eq!(std::mem::size_of::<ElemValue>(), 1224);
        assert_eq!(PCM_HW_PARAMS, 0xc2604111);
        assert_eq!(PCM_WRITEI, 0x40184150);
        assert_eq!(CTL_ELEM_WRITE, 0xc4c85513);
    }

    #[test]
    fn default_pulse_is_bounded() {
        let p = Pulse::default();
        p.validate().unwrap();
        let f = p.frames();
        assert_eq!(f.len() % CHANNELS, 0);
        assert_eq!(f.len() / CHANNELS, 48 * (PRE_MS + 20 + POST_MS) as usize);
        let peak = p.peak();
        assert!(peak <= (32767.0 * 10f64.powf(MAX_DBFS / 20.0)) as i16);
        assert_eq!(peak, 3276); // -20 dBFS
        for (i, s) in f.iter().enumerate() {
            if i % CHANNELS != HAPTIC_CH {
                assert_eq!(*s, 0, "non-haptic channel sample {i}");
            }
            assert!(s.unsigned_abs() <= peak as u16);
        }
        // pre/post roll silent, ramps start and end near zero
        let hap: Vec<i16> = f.iter().skip(HAPTIC_CH).step_by(CHANNELS).copied().collect();
        let pre = 48 * PRE_MS as usize;
        assert!(hap[..pre].iter().all(|&s| s == 0));
        assert!(hap[pre + 48 * 20..].iter().all(|&s| s == 0));
        assert!(hap[pre].abs() < 50 && hap[pre + 48 * 20 - 1].abs() < 50);
        assert!(hap.iter().map(|s| s.unsigned_abs()).max().unwrap() > peak as u16 * 9 / 10);
    }

    #[test]
    fn worst_case_still_bounded() {
        let p = Pulse { hz: MAX_HZ, ms: MAX_MS, dbfs: MAX_DBFS, ramp_ms: 1 };
        p.validate().unwrap();
        let cap = (32767.0 * 10f64.powf(MAX_DBFS / 20.0)) as u16;
        assert!(p.frames().iter().all(|s| s.unsigned_abs() <= cap));
        assert_eq!(p.frames().len() / CHANNELS, 48 * (PRE_MS + MAX_MS + POST_MS) as usize);
    }

    #[test]
    fn limits_reject() {
        for a in [
            "plan --ms 101",
            "plan --ms 0",
            "plan --dbfs -11.9",
            "plan --dbfs 0",
            "plan --dbfs nan",
            "plan --dbfs -61",
            "plan --hz 49",
            "plan --hz 301",
            "plan --ms 10 --ramp-ms 6",
            "plan --ramp-ms 0",
            "check --arm",
            "plan --bogus",
            "wav",
            "explode",
        ] {
            assert!(parse(&args(a)).is_err(), "{a} accepted");
        }
    }

    #[test]
    fn parse_ok() {
        let o = parse(&args("pulse --arm --hz 150 --ms 30 --dbfs -24 --card 0")).unwrap();
        assert_eq!(o.cmd, Cmd::Pulse);
        assert!(o.arm);
        assert_eq!(o.card, Some(0));
        assert_eq!(o.pulse, Pulse { hz: 150, ms: 30, dbfs: -24.0, ramp_ms: 3 });
    }

    #[test]
    fn pulse_requires_arm() {
        let o = parse(&args("pulse")).unwrap();
        assert!(pulse(&o).unwrap_err().contains("--arm"));
    }

    #[test]
    fn cooldown_enforced() {
        let dir = std::env::temp_dir().join(format!("taptic-diag-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let st = dir.join("last");
        let st = st.to_str().unwrap();
        cooldown(st).unwrap();
        std::fs::write(st, now_ms().to_string()).unwrap();
        assert!(cooldown(st).is_err());
        std::fs::write(st, (now_ms() - COOLDOWN_MS - 1).to_string()).unwrap();
        cooldown(st).unwrap();
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn component_match() {
        assert!(has_component("HDA:1 cfg-haptic-pcm:4"));
        assert!(!has_component("cfg-haptic-pcm:40"));
        assert!(!has_component(""));
    }

    #[test]
    fn wav_header() {
        let w = wav(&Pulse::default().frames());
        assert_eq!(&w[..4], b"RIFF");
        assert_eq!(u16::from_le_bytes([w[22], w[23]]), 4);
        assert_eq!(u32::from_le_bytes([w[24], w[25], w[26], w[27]]), 48_000);
        assert_eq!(w.len(), 44 + Pulse::default().frames().len() * 2);
    }

    #[test]
    fn hw_params_stream() {
        let p = HwParams::stream(4);
        assert_eq!(p.masks[PARAM_FORMAT].bits[0], 1 << FORMAT_S16_LE);
        assert_eq!(p.masks[PARAM_ACCESS].bits[0], 1 << ACCESS_RW_INTERLEAVED);
        assert_eq!(p.range(PARAM_CHANNELS), (4, 4));
        assert_eq!(p.range(PARAM_RATE), (48_000, 48_000));
        assert_eq!(p.range(PARAM_FRAME_BITS), (64, 64));
    }
}
