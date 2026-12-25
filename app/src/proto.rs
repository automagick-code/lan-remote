//! Messages the two PCs exchange, and how they are framed.

use anyhow::{Result, ensure};
use serde::{Deserialize, Serialize, de::DeserializeOwned};

pub const VERSION: u16 = 1;
/// Largest message accepted before the other PC has proved who it is.
pub const MAX_UNTRUSTED: usize = 2 * 1024;
pub const MAX_TRUSTED: usize = 4 * 1024 * 1024;
pub const MAX_CLIPBOARD: usize = 1024 * 1024;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub enum ClientMsg {
    /// `pair` asks to pair with a code, even if the certificate is already known.
    Hello { version: u16, name: String, pair: bool },
    PairStart { spake: Vec<u8> },
    PairConfirm { mac: [u8; 32] },
    Input(Input),
    /// The client finished with this video frame.
    Ack { seq: u32 },
    NeedKeyframe,
    NextMonitor,
    Clipboard(String),
}

#[derive(Debug, Clone, Copy, PartialEq, Serialize, Deserialize)]
pub enum Input {
    /// Position on the shown monitor, 0..=65535 on each axis.
    MouseMove { x: u16, y: u16 },
    /// 0 left, 1 right, 2 middle, 3 back, 4 forward.
    MouseButton { button: u8, down: bool },
    Wheel { dx: i16, dy: i16 },
    /// Hardware scan code, so the keyboard layout of the controlled PC applies.
    Key { scan: u16, extended: bool, down: bool },
    /// Let go of everything, for example because the window lost focus.
    ReleaseAll,
}

/// Reasons for closing a connection, so the other side knows whether to try again.
pub const CLOSE_TAKEN_OVER: u32 = 1;
pub const CLOSE_BYE: u32 = 2;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub enum HostMsg {
    /// The certificate is already paired.
    Welcome { name: String },
    /// Not paired. `open` says whether a code would be accepted now.
    NotPaired { name: String, open: bool },
    PairReply { spake: Vec<u8> },
    Paired { mac: [u8; 32], name: String },
    WrongCode,
    OldVersion,
    Cursor(CursorShape),
    /// Something other than this client moved the pointer. None hides the marker.
    OtherPointer(Option<(u16, u16)>),
    Clipboard(String),
    /// Something the person should know, such as a missing sound device.
    Notice(String),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum CursorShape {
    Arrow, IBeam, Wait, Cross, Hand, SizeAll, SizeNS, SizeWE, SizeNESW, SizeNWSE, No, AppStarting, Hidden,
}

pub struct VideoFrame {
    pub seq: u32,
    pub key: bool,
    pub width: u16,
    pub height: u16,
    pub data: Vec<u8>,
}

pub async fn write_msg<T: Serialize>(s: &mut quinn::SendStream, m: &T) -> Result<()> {
    let body = postcard::to_stdvec(m)?;
    let mut buf = Vec::with_capacity(body.len() + 4);
    buf.extend_from_slice(&(body.len() as u32).to_le_bytes());
    buf.extend_from_slice(&body);
    s.write_all(&buf).await?;
    Ok(())
}

/// Not cancel safe: always give it a task of its own or await it to the end.
pub async fn read_msg<T: DeserializeOwned>(r: &mut quinn::RecvStream, max: usize) -> Result<T> {
    let mut len = [0u8; 4];
    r.read_exact(&mut len).await?;
    let len = u32::from_le_bytes(len) as usize;
    ensure!(len <= max, "message too large");
    let mut buf = vec![0u8; len];
    r.read_exact(&mut buf).await?;
    Ok(postcard::from_bytes(&buf)?)
}

pub async fn write_frame(s: &mut quinn::SendStream, f: &VideoFrame) -> Result<()> {
    let mut h = [0u8; 13];
    h[0..4].copy_from_slice(&(f.data.len() as u32).to_le_bytes());
    h[4..8].copy_from_slice(&f.seq.to_le_bytes());
    h[8] = f.key as u8;
    h[9..11].copy_from_slice(&f.width.to_le_bytes());
    h[11..13].copy_from_slice(&f.height.to_le_bytes());
    s.write_all(&h).await?;
    s.write_all(&f.data).await?;
    Ok(())
}

pub async fn read_frame(r: &mut quinn::RecvStream) -> Result<VideoFrame> {
    let mut h = [0u8; 13];
    r.read_exact(&mut h).await?;
    let len = u32::from_le_bytes(h[0..4].try_into()?) as usize;
    ensure!(len <= 32 * 1024 * 1024, "video frame too large");
    let mut data = vec![0u8; len];
    r.read_exact(&mut data).await?;
    Ok(VideoFrame {
        seq: u32::from_le_bytes(h[4..8].try_into()?),
        key: h[8] != 0,
        width: u16::from_le_bytes([h[9], h[10]]),
        height: u16::from_le_bytes([h[11], h[12]]),
        data,
    })
}
