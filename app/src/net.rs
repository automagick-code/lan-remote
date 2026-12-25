//! One UDP socket per PC, shared by the search packets and the encrypted connection.
//!
//! Both PCs send search packets to each other from the same port they listen on. A firewall that
//! blocks incoming connections still lets answers in, and each side's search packets make the other
//! side's traffic count as an answer. So neither PC needs to accept unrequested connections.
//!
//! Packets from outside the local network are dropped before anything looks at them.

use std::{
    fmt,
    future::Future,
    io::{self, IoSliceMut},
    net::{IpAddr, Ipv4Addr, SocketAddr, SocketAddrV4},
    pin::Pin,
    sync::{Arc, Mutex, RwLock},
    task::{Context, Poll, ready},
    time::{Duration, Instant},
};

use quinn::{
    AsyncUdpSocket, UdpPoller,
    udp::{RecvMeta, Transmit},
};
use serde::{Deserialize, Serialize};
use tokio::{net::UdpSocket, sync::mpsc};

pub const PORT: u16 = 47811;
/// The first byte can't start a QUIC packet, because QUIC always sets the 0x40 bit.
const MAGIC: &[u8] = b"\x01LANREMOTE1";

#[derive(Debug, Clone, Serialize, Deserialize)]
pub enum Search {
    /// "Is there a PC I can control here?" `sent` comes back unchanged, to time the round trip.
    Probe { sent: u64 },
    /// "This PC can be controlled."
    Here { id: [u8; 32], name: String, pairing: bool, echo: Option<u64> },
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Iface {
    pub ip: Ipv4Addr,
    pub mask: u32,
}

impl Iface {
    fn contains(&self, ip: Ipv4Addr) -> bool {
        u32::from(ip) & self.mask == u32::from(self.ip) & self.mask
    }
    fn broadcast(&self) -> Ipv4Addr {
        Ipv4Addr::from(u32::from(self.ip) | !self.mask)
    }
    /// Every other address nearby. A cable between two PCs has 65,000 possible addresses, so there
    /// only the broadcast is used.
    fn neighbours(&self) -> Vec<Ipv4Addr> {
        if self.ip.is_link_local() {
            return Vec::new();
        }
        let mask = self.mask | 0xffff_ff00;
        let base = u32::from(self.ip) & mask;
        (1..!mask).map(|n| Ipv4Addr::from(base | n)).filter(|ip| *ip != self.ip).collect()
    }
}

pub fn interfaces() -> Vec<Iface> {
    let mut v: Vec<Iface> = if_addrs::get_if_addrs()
        .unwrap_or_default()
        .into_iter()
        .filter_map(|i| match i.addr {
            if_addrs::IfAddr::V4(a) if !a.ip.is_loopback() => {
                Some(Iface { ip: a.ip, mask: u32::from(a.netmask) })
            }
            _ => None,
        })
        // A mask of /31 or longer has no neighbours, and a very wide one isn't a home network
        .filter(|i| i.mask.leading_ones() >= 8 && i.mask.leading_ones() <= 30)
        .collect();
    v.sort_by_key(|i| u32::from(i.ip));
    v
}

pub struct Net {
    io: UdpSocket,
    ifaces: RwLock<Vec<Iface>>,
    found: mpsc::Sender<(SocketAddr, Search)>,
    started: Instant,
    pub local_port: u16,
}

impl fmt::Debug for Net {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("Net")
    }
}

impl Net {
    /// Must be called inside a tokio runtime.
    pub fn open(port: u16) -> io::Result<(Arc<Self>, mpsc::Receiver<(SocketAddr, Search)>)> {
        let s = socket2::Socket::new(socket2::Domain::IPV4, socket2::Type::DGRAM, None)?;
        s.set_nonblocking(true)?;
        s.set_broadcast(true)?;
        let _ = s.set_recv_buffer_size(4 << 20);
        let _ = s.set_send_buffer_size(4 << 20);
        s.bind(&SocketAddr::from((Ipv4Addr::UNSPECIFIED, port)).into())?;
        let io = UdpSocket::from_std(s.into())?;
        let (found, rx) = mpsc::channel(256);
        let local_port = io.local_addr()?.port();
        let net = Net { io, ifaces: RwLock::new(interfaces()), found, started: Instant::now(), local_port };
        Ok((Arc::new(net), rx))
    }

    pub fn refresh(&self) {
        *self.ifaces.write().unwrap() = interfaces();
    }

    pub fn ifaces(&self) -> Vec<Iface> {
        self.ifaces.read().unwrap().clone()
    }

    pub fn is_local(&self, ip: IpAddr) -> bool {
        let IpAddr::V4(ip) = ip else { return false };
        ip.is_loopback() || self.ifaces.read().unwrap().iter().any(|i| i.contains(ip))
    }

    pub fn now(&self) -> u64 {
        self.started.elapsed().as_micros() as u64
    }

    pub fn say(&self, to: SocketAddr, what: &Search) {
        if !self.is_local(to.ip()) {
            return;
        }
        let mut b = MAGIC.to_vec();
        if let Ok(body) = postcard::to_stdvec(what) {
            b.extend_from_slice(&body);
            let _ = self.io.try_send_to(&b, to);
        }
    }

    pub fn shout(&self, what: &Search) {
        for i in self.ifaces() {
            self.say(SocketAddrV4::new(i.broadcast(), PORT).into(), what);
        }
    }

    /// Say it to every address nearby, for networks that drop broadcasts and to open the way back
    /// through this PC's own firewall.
    pub async fn say_to_all(&self, what: &Search) {
        for i in self.ifaces() {
            for (n, ip) in i.neighbours().into_iter().enumerate() {
                self.say(SocketAddrV4::new(ip, PORT).into(), what);
                if n % 16 == 15 {
                    tokio::time::sleep(Duration::from_millis(2)).await;
                }
            }
        }
    }
}

type Writable = Pin<Box<dyn Future<Output = io::Result<()>> + Send + Sync>>;

struct Poller {
    net: Arc<Net>,
    wait: Mutex<Option<Writable>>,
}

impl fmt::Debug for Poller {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("Poller")
    }
}

impl UdpPoller for Poller {
    fn poll_writable(self: Pin<&mut Self>, cx: &mut Context) -> Poll<io::Result<()>> {
        let mut wait = self.wait.lock().unwrap();
        let fut = wait.get_or_insert_with(|| {
            let net = self.net.clone();
            Box::pin(async move { net.io.writable().await })
        });
        let r = ready!(fut.as_mut().poll(cx));
        *wait = None;
        Poll::Ready(r)
    }
}

impl AsyncUdpSocket for Net {
    fn create_io_poller(self: Arc<Self>) -> Pin<Box<dyn UdpPoller>> {
        Box::pin(Poller { net: self, wait: Mutex::new(None) })
    }

    fn try_send(&self, t: &Transmit) -> io::Result<()> {
        match self.io.try_send_to(t.contents, t.destination) {
            Err(e) if e.kind() == io::ErrorKind::WouldBlock => Err(e),
            // An address that is unreachable right now shows up as a timeout, like any lost packet
            _ => Ok(()),
        }
    }

    fn poll_recv(
        &self,
        cx: &mut Context,
        bufs: &mut [IoSliceMut<'_>],
        meta: &mut [RecvMeta],
    ) -> Poll<io::Result<usize>> {
        // Bounded, so that a flood of junk can't starve everything else on this thread
        for _ in 0..64 {
            let mut buf = tokio::io::ReadBuf::new(&mut bufs[0]);
            // Windows reports "nobody listens there" for an earlier search packet as a receive
            // error, and a packet that doesn't fit as another. Neither says anything about the socket.
            let Ok(from) = ready!(self.io.poll_recv_from(cx, &mut buf)) else { continue };
            if !self.is_local(from.ip()) {
                continue;
            }
            let got = buf.filled();
            if let Some(body) = got.strip_prefix(MAGIC) {
                if let Ok(s) = postcard::from_bytes(body) {
                    let _ = self.found.try_send((from, s));
                }
                continue;
            }
            let len = got.len();
            if len == 0 {
                continue;
            }
            let mut m = RecvMeta::default();
            m.addr = from;
            m.len = len;
            m.stride = len;
            meta[0] = m;
            return Poll::Ready(Ok(1));
        }
        cx.waker().wake_by_ref();
        Poll::Pending
    }

    fn local_addr(&self) -> io::Result<SocketAddr> {
        self.io.local_addr()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn neighbours_stay_inside_the_network() {
        let i = Iface { ip: "192.168.3.114".parse().unwrap(), mask: 0xffff_ff00 };
        let n = i.neighbours();
        assert_eq!(n.len(), 253);
        assert!(n.iter().all(|a| i.contains(*a) && *a != i.ip && *a != i.broadcast()));
        // A wide network is searched only around this PC
        assert_eq!(Iface { ip: "10.0.0.5".parse().unwrap(), mask: 0xff00_0000 }.neighbours().len(), 253);
        assert_eq!(Iface { ip: "192.168.3.1".parse().unwrap(), mask: 0xffff_fffc }.neighbours().len(), 1);
        let cable = Iface { ip: "169.254.69.235".parse().unwrap(), mask: 0xffff_0000 };
        assert!(cable.neighbours().is_empty());
        assert_eq!(cable.broadcast(), Ipv4Addr::new(169, 254, 255, 255));
    }

    #[tokio::test]
    async fn outside_addresses_are_not_local() {
        let (net, _rx) = Net::open(0).unwrap();
        assert!(!net.is_local("8.8.8.8".parse().unwrap()));
        assert!(!net.is_local("::1".parse().unwrap()));
        assert!(net.is_local("127.0.0.1".parse().unwrap()));
    }
}
