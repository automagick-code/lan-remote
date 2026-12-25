//! The PC someone sits at: finds the other PC, connects, and reconnects by itself.

use std::{
    collections::HashMap,
    net::SocketAddr,
    path::PathBuf,
    sync::{Arc, Mutex},
    time::{Duration, Instant},
};

use anyhow::{Result, anyhow, bail};
use bytes::Bytes;
use tokio::sync::mpsc;

use crate::{
    net::{Net, Search},
    proto::*,
    trust::{self, Exchange, Id, Keys, Peer},
};

#[derive(Debug, Clone, PartialEq)]
pub struct Found {
    pub id: Id,
    pub name: String,
    pub pairing: bool,
}

#[derive(Debug, Clone, PartialEq)]
pub enum State {
    /// Looking for a PC. `paired` is the name of the one we want, if any.
    Searching { paired: Option<String>, long: bool },
    /// Not paired yet, and these PCs answered.
    NeedCode { hosts: Vec<Found> },
    Connecting,
    WrongCode,
    /// The other PC isn't accepting codes right now.
    Closed,
    OldVersion,
    Connected { name: String, addr: SocketAddr },
    TakenOver,
}

pub enum Event {
    State(State),
    Video(VideoFrame),
    Audio(Bytes),
    Msg(HostMsg),
}

pub enum Cmd {
    Code { host: Id, code: String },
    Send(ClientMsg),
    /// Connect again after another PC took over.
    Resume,
    Forget,
}

/// Lets the microphone thread send straight to whichever connection is up.
#[derive(Clone, Default)]
pub struct Mic(Arc<Mutex<Option<quinn::Connection>>>);

impl Mic {
    pub fn send(&self, packet: Bytes) {
        if let Some(c) = &*self.0.lock().unwrap() {
            let _ = c.send_datagram(packet);
        }
    }
    pub fn is_up(&self) -> bool {
        self.0.lock().unwrap().is_some()
    }
}

struct Seen {
    name: String,
    pairing: bool,
    at: HashMap<SocketAddr, (Instant, Option<u64>)>,
}

impl Seen {
    /// The address that answers quickest, which prefers a cable over Wi-Fi.
    fn best(&self) -> Option<SocketAddr> {
        self.at.iter().min_by_key(|(_, (_, rtt))| rtt.unwrap_or(u64::MAX)).map(|(a, _)| *a)
    }
}

pub async fn run(
    dir: PathBuf, name: String, port: u16, mic: Mic, mut cmds: mpsc::UnboundedReceiver<Cmd>,
    emit: impl Fn(Event) + Send + Sync + Clone + 'static,
) -> Result<()> {
    let mut keys = Keys::load(&dir)?;
    // The usual port gets us through a firewall on the other side. If something else has it, any will do.
    let (net, mut found) = Net::open(port).or_else(|_| Net::open(0))?;
    let endpoint = quinn::Endpoint::new_with_abstract_socket(
        trust::endpoint_config(), None, net.clone(), Arc::new(quinn::TokioRuntime),
    )?;
    endpoint.set_default_client_config(keys.client_config()?);

    let mut seen: HashMap<Id, Seen> = HashMap::new();
    let mut since = Instant::now();
    let mut code: Option<(Id, String)> = None;
    let mut paused = false;
    // Stays on screen while searching goes on underneath
    let mut problem: Option<State> = None;
    let mut last = None;
    let mut tick = tokio::time::interval(Duration::from_millis(250));
    tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Delay);
    let mut n = 0u32;
    loop {
        tokio::select! {
            _ = tick.tick() => {
                if n % 8 == 0 {
                    net.refresh();
                    let probe = Search::Probe { sent: net.now() };
                    net.shout(&probe);
                    let known = keys.peers().iter().filter_map(|p| p.last);
                    for a in known.chain(seen.values().flat_map(|s| s.at.keys().copied())) {
                        net.say(a, &probe);
                    }
                }
                if n % 16 == 0 {
                    let net = net.clone();
                    tokio::spawn(async move { net.say_to_all(&Search::Probe { sent: net.now() }).await });
                }
                n += 1;
            }
            Some((from, s)) = found.recv() => {
                if let Search::Here { id, name, pairing, echo } = s {
                    let name = name.chars().filter(|c| !c.is_control()).take(40).collect();
                    // Bounded, in case something on the network makes up endless PCs
                    if seen.len() >= 64 && !seen.contains_key(&id) {
                        continue;
                    }
                    let e = seen.entry(id).or_insert_with(|| Seen { name: String::new(), pairing, at: HashMap::new() });
                    e.name = name;
                    e.pairing = pairing;
                    let rtt = echo.map(|t| net.now().saturating_sub(t));
                    let old = e.at.get(&from).and_then(|x| x.1);
                    let rtt = match (old, rtt) { (Some(a), Some(b)) => Some(a.min(b)), (a, b) => a.or(b) };
                    e.at.insert(from, (Instant::now(), rtt));
                }
            }
            c = cmds.recv() => match c {
                None => return Ok(()),
                Some(Cmd::Code { host, code: c }) => { code = Some((host, c)); problem = None; }
                Some(Cmd::Resume) => { paused = false; problem = None; since = Instant::now(); }
                Some(Cmd::Forget) => { keys.forget_all()?; problem = None; paused = false; }
                Some(Cmd::Send(_)) => {}
            },
        }
        for s in seen.values_mut() {
            s.at.retain(|_, (t, _)| t.elapsed() < Duration::from_secs(10));
        }
        seen.retain(|_, s| !s.at.is_empty());

        let target = if paused {
            None
        } else if let Some((id, _)) = &code {
            seen.get(id).and_then(Seen::best).map(|a| (*id, a))
        } else {
            // Wait a moment after the first answer, in case a faster way answers too
            keys.peers().iter().find_map(|p| Some((p.id, seen.get(&p.id)?.best()?)))
                .filter(|_| since.elapsed() > Duration::from_millis(600))
        };
        if let Some((id, addr)) = target {
            set(&emit, &mut last, State::Connecting);
            let c = code.take().map(|c| c.1);
            let r = connect(&endpoint, &mut keys, id, addr, &name, c, &mic, &mut cmds, &emit, &mut last).await;
            *mic.0.lock().unwrap() = None;
            match r {
                Ok(End::Dropped) => problem = None,
                Ok(End::TakenOver) => { paused = true; problem = Some(State::TakenOver) }
                Ok(End::Refused(s)) => {
                    // Paired from our side but not from theirs, so ask for a code again
                    if s != State::OldVersion && keys.peer(&id).is_some() {
                        keys.forget_all()?;
                    }
                    problem = Some(s);
                }
                Ok(End::Quit) => {
                    endpoint.wait_idle().await;
                    return Ok(());
                }
                Err(e) => {
                    eprintln!("connection failed: {e:#}");
                    // This address answered the search but not the connection, so give others a turn
                    if let Some(s) = seen.get_mut(&id) {
                        s.at.remove(&addr);
                    }
                }
            }
            since = Instant::now();
            n = 0;
            if problem == Some(State::OldVersion) {
                tokio::time::sleep(Duration::from_secs(5)).await;
            }
        }

        let paired = keys.peers().first().map(|p| p.name.clone());
        let state = if let Some(p) = &problem {
            p.clone()
        } else if paired.is_none() && !seen.is_empty() {
            let mut hosts: Vec<Found> =
                seen.iter().map(|(id, s)| Found { id: *id, name: s.name.clone(), pairing: s.pairing }).collect();
            hosts.sort_by(|a, b| b.pairing.cmp(&a.pairing).then(a.name.cmp(&b.name)));
            State::NeedCode { hosts }
        } else {
            State::Searching { paired, long: since.elapsed() > Duration::from_secs(15) }
        };
        set(&emit, &mut last, state);
    }
}

fn set(emit: &impl Fn(Event), last: &mut Option<State>, s: State) {
    if last.as_ref() != Some(&s) {
        *last = Some(s.clone());
        emit(Event::State(s));
    }
}

enum End {
    Dropped,
    TakenOver,
    Refused(State),
    Quit,
}

#[allow(clippy::too_many_arguments)]
async fn connect(
    endpoint: &quinn::Endpoint, keys: &mut Keys, id: Id, addr: SocketAddr, name: &str, code: Option<String>,
    mic: &Mic, cmds: &mut mpsc::UnboundedReceiver<Cmd>, emit: &(impl Fn(Event) + Send + Sync + Clone + 'static),
    last: &mut Option<State>,
) -> Result<End> {
    let greet = async {
        let conn = endpoint.connect(addr, "lanremote")?.await?;
        // The search answer could have come from anyone, but only the real PC holds this certificate
        if trust::peer_id(&conn)? != id {
            bail!("a different PC answered");
        }
        let (mut tx, mut rx) = conn.open_bi().await?;
        write_msg(&mut tx, &ClientMsg::Hello { version: VERSION, name: name.into(), pair: code.is_some() }).await?;
        let Some(code) = code else {
            return Ok(match read_msg(&mut rx, MAX_UNTRUSTED).await? {
                HostMsg::Welcome { name } => Ok((conn, tx, rx, name)),
                HostMsg::NotPaired { open: true, .. } => Err(State::WrongCode),
                HostMsg::NotPaired { .. } => Err(State::Closed),
                HostMsg::OldVersion => Err(State::OldVersion),
                _ => bail!("unexpected answer"),
            });
        };
        let (ex, msg) = Exchange::start(&conn, &code, keys.id(), id, false)?;
        write_msg(&mut tx, &ClientMsg::PairStart { spake: msg }).await?;
        let proof = match read_msg(&mut rx, MAX_UNTRUSTED).await? {
            HostMsg::PairReply { spake } => ex.finish(&spake)?,
            HostMsg::NotPaired { .. } => return Ok(Err(State::Closed)),
            HostMsg::OldVersion => return Ok(Err(State::OldVersion)),
            _ => bail!("unexpected answer"),
        };
        write_msg(&mut tx, &ClientMsg::PairConfirm { mac: proof.client() }).await?;
        match read_msg(&mut rx, MAX_UNTRUSTED).await? {
            HostMsg::Paired { mac, name } if proof.check_host(&mac) => Ok(Ok((conn, tx, rx, name))),
            HostMsg::WrongCode => Ok(Err(State::WrongCode)),
            _ => Err(anyhow!("the other PC could not prove that it knows the code")),
        }
    };
    let (conn, mut tx, mut rx, host_name) = match tokio::time::timeout(Duration::from_secs(10), greet).await?? {
        Ok(x) => x,
        Err(s) => return Ok(End::Refused(s)),
    };
    let host_name: String = host_name.chars().filter(|c| !c.is_control()).take(40).collect();
    if keys.peer(&id).is_none() {
        keys.trust(Peer { id, name: host_name.clone(), last: Some(addr) })?;
    }
    keys.seen(&id, addr);
    *mic.0.lock().unwrap() = Some(conn.clone());
    set(emit, last, State::Connected { name: host_name, addr });

    let e = emit.clone();
    tokio::spawn(async move {
        while let Ok(m) = read_msg::<HostMsg>(&mut rx, MAX_TRUSTED).await {
            e(Event::Msg(m));
        }
    });
    let (e, c) = (emit.clone(), conn.clone());
    tokio::spawn(async move {
        let Ok(mut s) = c.accept_uni().await else { return };
        while let Ok(f) = read_frame(&mut s).await {
            e(Event::Video(f));
        }
    });
    let (e, c) = (emit.clone(), conn.clone());
    tokio::spawn(async move {
        while let Ok(d) = c.read_datagram().await {
            e(Event::Audio(d));
        }
    });

    let mut waiting: Option<Cmd> = None;
    loop {
        tokio::select! {
            why = conn.closed() => {
                let taken = matches!(&why, quinn::ConnectionError::ApplicationClosed(a)
                    if a.error_code == CLOSE_TAKEN_OVER.into());
                return Ok(if taken { End::TakenOver } else { End::Dropped });
            }
            c = async { match waiting.take() { Some(c) => Some(c), None => cmds.recv().await } } => match c {
                Some(Cmd::Send(m)) => {
                    // Only the newest of several waiting mouse positions matters
                    let is_move = |m: &ClientMsg| matches!(m, ClientMsg::Input(Input::MouseMove { .. }));
                    if is_move(&m) && let Ok(next) = cmds.try_recv() {
                        let skip = matches!(&next, Cmd::Send(n) if is_move(n));
                        if !skip && write_msg(&mut tx, &m).await.is_err() {
                            return Ok(End::Dropped);
                        }
                        waiting = Some(next);
                    } else if write_msg(&mut tx, &m).await.is_err() {
                        return Ok(End::Dropped);
                    }
                }
                Some(Cmd::Forget) => {
                    conn.close(CLOSE_BYE.into(), b"");
                    keys.forget_all()?;
                    return Ok(End::Dropped);
                }
                Some(_) => {}
                None => {
                    conn.close(CLOSE_BYE.into(), b"");
                    return Ok(End::Quit);
                }
            },
        }
    }
}
