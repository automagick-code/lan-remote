//! The controlled PC: finds and pairs clients, then hands each session to a backend.

use std::{
    net::SocketAddr,
    path::PathBuf,
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, AtomicU32, Ordering},
    },
    time::{Duration, Instant},
};

use anyhow::{Result, bail};
use bytes::Bytes;
use serde::{Deserialize, Serialize};
use tokio::sync::mpsc;

use crate::{
    net::{Net, Search},
    proto::*,
    trust::{self, Exchange, Id, Keys, Pairing, Peer},
};

/// Frames the client may be behind before the host stops sending new ones. Keeps the delay short on
/// a slow connection by lowering the frame rate instead.
const MAX_BEHIND: u32 = 3;

#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct Status {
    pub name: String,
    /// Shown while pairing is possible.
    pub code: Option<String>,
    pub locked: bool,
    pub paired: Vec<String>,
    pub connected: Option<String>,
    pub notice: Option<String>,
    pub addresses: Vec<String>,
}

/// What a backend uses to talk to the client.
#[derive(Clone)]
pub struct Link {
    pub ctl: mpsc::UnboundedSender<HostMsg>,
    pub flow: Arc<Flow>,
    video: mpsc::UnboundedSender<VideoFrame>,
    conn: quinn::Connection,
}

pub struct Flow {
    sent: AtomicU32,
    acked: AtomicU32,
    keyframe: AtomicBool,
    /// Smoothed time from sending a frame to the client having shown it.
    delay: Mutex<(Duration, Vec<(u32, Instant)>)>,
}

impl Flow {
    pub fn may_send(&self) -> bool {
        self.sent.load(Ordering::Relaxed).wrapping_sub(self.acked.load(Ordering::Relaxed)) < MAX_BEHIND
    }
    pub fn take_keyframe_request(&self) -> bool {
        self.keyframe.swap(false, Ordering::Relaxed)
    }
    pub fn delay(&self) -> Duration {
        self.delay.lock().unwrap().0
    }
    fn ack(&self, seq: u32) {
        // Ignores numbers that were never sent
        let (sent, acked) = (self.sent.load(Ordering::Relaxed), self.acked.load(Ordering::Relaxed));
        if seq.wrapping_sub(acked) > sent.wrapping_sub(acked) {
            return;
        }
        self.acked.store(seq, Ordering::Relaxed);
        let mut d = self.delay.lock().unwrap();
        if let Some(i) = d.1.iter().position(|(s, _)| *s == seq) {
            let took = d.1[i].1.elapsed();
            d.0 = (d.0 * 7 + took) / 8;
            d.1.drain(..=i);
        }
    }
}

impl Link {
    pub fn send_video(&self, key: bool, width: u16, height: u16, data: Vec<u8>) {
        let seq = self.flow.sent.fetch_add(1, Ordering::Relaxed).wrapping_add(1);
        self.flow.delay.lock().unwrap().1.push((seq, Instant::now()));
        let _ = self.video.send(VideoFrame { seq, key, width, height, data });
    }
    pub fn send_audio(&self, packet: Bytes) {
        let _ = self.conn.send_datagram(packet);
    }
    pub fn is_closed(&self) -> bool {
        self.conn.close_reason().is_some()
    }
}

/// One connected client. Dropping it must let go of every key and stop capturing.
pub trait Session: Send {
    fn input(&mut self, i: Input);
    fn mic(&mut self, packet: Bytes);
    fn next_monitor(&mut self) {}
    fn clipboard(&mut self, _text: String) {}
}

pub trait Backend: Send + Sync + 'static {
    fn start(&self, link: Link) -> Box<dyn Session>;
}

struct Shared {
    keys: Keys,
    pairing: Option<Pairing>,
    connected: Option<(usize, String, quinn::Connection)>,
    next_session: usize,
    notice: Option<String>,
}

pub struct Host {
    net: Arc<Net>,
    dir: PathBuf,
    name: String,
    id: Id,
    shared: Mutex<Shared>,
    backend: Box<dyn Backend>,
}

/// Files the tray icon leaves (as administrator) to ask the running host for something.
pub const ASK_PAIR: &str = "ask-pair";
pub const ASK_FORGET: &str = "ask-forget";

/// Runs until the process ends.
pub async fn run(
    dir: PathBuf, name: String, port: u16, backend: Box<dyn Backend>, on_status: impl Fn(&Status) + Send + 'static,
) -> Result<()> {
    let keys = Keys::load(&dir)?;
    let (net, mut found) = Net::open(port)?;
    let endpoint = quinn::Endpoint::new_with_abstract_socket(
        trust::endpoint_config(), Some(keys.server_config()?), net.clone(), Arc::new(quinn::TokioRuntime),
    )?;
    let pairing = keys.peers().is_empty().then(Pairing::new);
    let host = Arc::new(Host {
        net, dir, name, id: keys.id(), backend,
        shared: Mutex::new(Shared { keys, pairing, connected: None, next_session: 0, notice: None }),
    });

    let h = host.clone();
    tokio::spawn(async move {
        while let Some((from, s)) = found.recv().await {
            if let Search::Probe { sent } = s {
                h.net.say(from, &h.here(Some(sent)));
            }
        }
    });
    let h = host.clone();
    tokio::spawn(async move { h.search().await });
    let h = host.clone();
    tokio::spawn(async move {
        let mut last = None;
        loop {
            h.check_asks();
            let s = h.status();
            if last.as_ref() != Some(&s) {
                on_status(&s);
                last = Some(s);
            }
            tokio::time::sleep(Duration::from_millis(500)).await;
        }
    });

    while let Some(incoming) = endpoint.accept().await {
        let h = host.clone();
        tokio::spawn(async move {
            if let Err(e) = h.serve(incoming).await {
                eprintln!("connection ended: {e:#}");
            }
        });
    }
    Ok(())
}

impl Host {
    fn here(&self, echo: Option<u64>) -> Search {
        let pairing = self.shared.lock().unwrap().pairing.is_some();
        Search::Here { id: self.id, name: self.name.clone(), pairing, echo }
    }

    async fn search(&self) {
        let started = Instant::now();
        let mut n = 0u32;
        loop {
            self.net.refresh();
            let (busy, pairing, known) = {
                let s = self.shared.lock().unwrap();
                let known: Vec<SocketAddr> = s.keys.peers().iter().filter_map(|p| p.last).collect();
                (s.connected.is_some(), s.pairing.is_some(), known)
            };
            if !busy {
                let here = self.here(None);
                self.net.shout(&here);
                for a in known {
                    self.net.say(a, &here);
                }
                // Often while someone is probably setting it up, otherwise just often enough to
                // keep the way back through this PC's firewall open
                let eager = pairing || started.elapsed() < Duration::from_secs(300);
                if n % (if eager { 2 } else { 10 }) == 0 {
                    self.net.say_to_all(&here).await;
                }
            }
            n += 1;
            tokio::time::sleep(Duration::from_secs(3)).await;
        }
    }

    fn check_asks(&self) {
        let asked = |f: &str| std::fs::remove_file(self.dir.join(f)).is_ok();
        if asked(ASK_PAIR) {
            self.shared.lock().unwrap().pairing = Some(Pairing::new());
        }
        if asked(ASK_FORGET) {
            let mut s = self.shared.lock().unwrap();
            let _ = s.keys.forget_all();
            s.pairing = Some(Pairing::new());
            if let Some((_, _, c)) = s.connected.take() {
                c.close(CLOSE_BYE.into(), b"");
            }
        }
    }

    fn status(&self) -> Status {
        let s = self.shared.lock().unwrap();
        Status {
            name: self.name.clone(),
            code: s.pairing.as_ref().filter(|p| p.is_open()).map(|p| p.code.clone()),
            locked: s.pairing.as_ref().is_some_and(|p| !p.is_open()),
            paired: s.keys.peers().iter().map(|p| p.name.clone()).collect(),
            connected: s.connected.as_ref().map(|c| c.1.clone()),
            notice: s.notice.clone(),
            addresses: self.net.ifaces().iter().map(|i| i.ip.to_string()).collect(),
        }
    }

    async fn serve(self: Arc<Self>, incoming: quinn::Incoming) -> Result<()> {
        let conn = incoming.await?;
        let id = trust::peer_id(&conn)?;
        let r = tokio::time::timeout(Duration::from_secs(15), self.greet(&conn, id)).await;
        let Ok(r) = r else {
            conn.close(CLOSE_BYE.into(), b"");
            bail!("the other PC went quiet");
        };
        let Some((name, tx, rx)) = r? else {
            // Let the refusal arrive before the connection goes away
            let _ = tokio::time::timeout(Duration::from_secs(2), conn.closed()).await;
            return Ok(());
        };
        self.session(conn, id, name, tx, rx).await
    }

    /// Returns None after telling a client that it isn't allowed in.
    async fn greet(
        &self, conn: &quinn::Connection, id: Id,
    ) -> Result<Option<(String, quinn::SendStream, quinn::RecvStream)>> {
        let (mut tx, mut rx) = conn.accept_bi().await?;
        let ClientMsg::Hello { version, name, pair } = read_msg(&mut rx, MAX_UNTRUSTED).await? else {
            bail!("no greeting")
        };
        // Shown to the person, so keep it to something that can't pretend to be more than a name
        let name: String = name.chars().filter(|c| !c.is_control()).take(40).collect();
        if version != VERSION {
            write_msg(&mut tx, &HostMsg::OldVersion).await?;
            return Ok(None);
        }
        if !pair {
            let (known, open) = {
                let s = self.shared.lock().unwrap();
                (s.keys.peer(&id).is_some(), s.pairing.as_ref().is_some_and(|p| p.is_open()))
            };
            if !known {
                write_msg(&mut tx, &HostMsg::NotPaired { name: self.name.clone(), open }).await?;
                return Ok(None);
            }
            write_msg(&mut tx, &HostMsg::Welcome { name: self.name.clone() }).await?;
            return Ok(Some((name, tx, rx)));
        }

        let ClientMsg::PairStart { spake } = read_msg(&mut rx, MAX_UNTRUSTED).await? else { bail!("no pairing") };
        let code = self.shared.lock().unwrap().pairing.as_mut().and_then(|p| p.begin_try());
        let Some(code) = code else {
            write_msg(&mut tx, &HostMsg::NotPaired { name: self.name.clone(), open: false }).await?;
            return Ok(None);
        };
        let (ex, msg) = Exchange::start(conn, &code, id, self.id, true)?;
        let proof = ex.finish(&spake)?;
        write_msg(&mut tx, &HostMsg::PairReply { spake: msg }).await?;
        let ClientMsg::PairConfirm { mac } = read_msg(&mut rx, MAX_UNTRUSTED).await? else { bail!("no pairing") };
        if !proof.check_client(&mac) {
            write_msg(&mut tx, &HostMsg::WrongCode).await?;
            return Ok(None);
        }
        {
            let mut s = self.shared.lock().unwrap();
            // A code works once. If someone else used it in the meantime, this try is too late.
            if s.pairing.take().is_none() {
                bail!("the code was already used");
            }
            s.keys.trust(Peer { id, name: name.clone(), last: Some(conn.remote_address()) })?;
        }
        write_msg(&mut tx, &HostMsg::Paired { mac: proof.host(), name: self.name.clone() }).await?;
        Ok(Some((name, tx, rx)))
    }

    async fn session(
        self: Arc<Self>, conn: quinn::Connection, id: Id, name: String, mut tx: quinn::SendStream,
        mut rx: quinn::RecvStream,
    ) -> Result<()> {
        let session = {
            let mut s = self.shared.lock().unwrap();
            s.keys.seen(&id, conn.remote_address());
            s.next_session += 1;
            let n = s.next_session;
            if let Some((_, _, old)) = s.connected.replace((n, name, conn.clone())) {
                old.close(CLOSE_TAKEN_OVER.into(), b"");
            }
            n
        };
        let (ctl, mut ctl_rx) = mpsc::unbounded_channel();
        let (video, mut video_rx) = mpsc::unbounded_channel();
        let flow = Arc::new(Flow {
            sent: 0.into(), acked: 0.into(), keyframe: true.into(), delay: Mutex::new((Duration::ZERO, vec![])),
        });
        let link = Link { ctl, flow: flow.clone(), video, conn: conn.clone() };
        let mut backend = self.backend.start(link);

        let c = conn.clone();
        tokio::spawn(async move {
            while let Some(m) = ctl_rx.recv().await {
                if write_msg(&mut tx, &m).await.is_err() {
                    break;
                }
            }
            c.close(CLOSE_BYE.into(), b"");
        });
        let c = conn.clone();
        tokio::spawn(async move {
            let Ok(mut s) = c.open_uni().await else { return };
            while let Some(f) = video_rx.recv().await {
                if write_frame(&mut s, &f).await.is_err() {
                    break;
                }
            }
        });
        let (msg_tx, mut msgs) = mpsc::channel(256);
        tokio::spawn(async move {
            while let Ok(m) = read_msg::<ClientMsg>(&mut rx, MAX_TRUSTED).await {
                if msg_tx.send(m).await.is_err() {
                    break;
                }
            }
        });

        loop {
            tokio::select! {
                m = msgs.recv() => match m {
                    Some(ClientMsg::Input(i)) => backend.input(i),
                    Some(ClientMsg::Ack { seq }) => flow.ack(seq),
                    Some(ClientMsg::NeedKeyframe) => flow.keyframe.store(true, Ordering::Relaxed),
                    Some(ClientMsg::NextMonitor) => backend.next_monitor(),
                    Some(ClientMsg::Clipboard(t)) if t.len() <= MAX_CLIPBOARD => backend.clipboard(t),
                    Some(_) => {}
                    None => break,
                },
                d = conn.read_datagram() => match d {
                    Ok(d) => backend.mic(d),
                    Err(_) => break,
                },
            }
        }
        conn.close(CLOSE_BYE.into(), b"");
        drop(backend);
        let mut s = self.shared.lock().unwrap();
        if s.connected.as_ref().is_some_and(|c| c.0 == session) {
            s.connected = None;
        }
        Ok(())
    }
}
