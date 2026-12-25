//! Who each PC is, which PCs it trusts, and how a short code makes two PCs trust each other.
//!
//! Every PC has its own certificate. Pairing runs SPAKE2 with the code inside the encrypted
//! connection and ties the result to both certificates, so a PC in the middle learns nothing it
//! could use to guess the code offline and can't pass the check on to the other side.

use std::{
    fs, io,
    path::{Path, PathBuf},
    sync::Arc,
    time::{Duration, Instant},
};

use anyhow::{Context, Result, anyhow};
use hmac::{Hmac, Mac};
use quinn::crypto::rustls::{QuicClientConfig, QuicServerConfig};
use rustls::{
    DigitallySignedStruct, DistinguishedName, SignatureScheme,
    client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier},
    crypto::{CryptoProvider, ring, verify_tls13_signature},
    pki_types::{CertificateDer, PrivateKeyDer, ServerName, UnixTime},
    server::danger::{ClientCertVerified, ClientCertVerifier},
};
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use spake2::{Ed25519Group, Identity as SpakeId, Password, Spake2};

pub type Id = [u8; 32];
const ALPN: &[u8] = b"lanremote/1";

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct Peer {
    pub id: Id,
    pub name: String,
    /// Where it was last seen, tried first next time.
    pub last: Option<std::net::SocketAddr>,
}

#[derive(Serialize, Deserialize)]
struct Saved {
    cert: Vec<u8>,
    key: Vec<u8>,
    peers: Vec<Peer>,
}

/// This PC's certificate and the PCs it trusts. The folder must be readable only by whoever may
/// control the other PC.
pub struct Keys {
    file: PathBuf,
    saved: Saved,
}

impl Keys {
    pub fn load(dir: &Path) -> Result<Self> {
        let file = dir.join("keys.json");
        match fs::read(&file) {
            Ok(b) => {
                let saved = serde_json::from_slice(&b).with_context(|| format!("{} is damaged", file.display()))?;
                Ok(Keys { file, saved })
            }
            Err(e) if e.kind() == io::ErrorKind::NotFound => {
                fs::create_dir_all(dir)?;
                let c = rcgen::generate_simple_self_signed(vec!["lanremote".into()])?;
                let saved = Saved { cert: c.cert.der().to_vec(), key: c.key_pair.serialize_der(), peers: vec![] };
                let k = Keys { file, saved };
                k.save()?;
                Ok(k)
            }
            Err(e) => Err(e).with_context(|| format!("can't read {}", file.display())),
        }
    }

    fn save(&self) -> Result<()> {
        // Written next to it and then swapped in, so a power cut can't leave half a file
        let tmp = self.file.with_extension("tmp");
        fs::write(&tmp, serde_json::to_vec(&self.saved)?)?;
        fs::rename(&tmp, &self.file)?;
        Ok(())
    }

    pub fn id(&self) -> Id {
        id_of(&self.saved.cert)
    }
    pub fn peers(&self) -> &[Peer] {
        &self.saved.peers
    }
    pub fn peer(&self, id: &Id) -> Option<&Peer> {
        self.saved.peers.iter().find(|p| p.id == *id)
    }
    pub fn trust(&mut self, p: Peer) -> Result<()> {
        self.saved.peers.retain(|q| q.id != p.id);
        self.saved.peers.insert(0, p);
        self.save()
    }
    pub fn seen(&mut self, id: &Id, at: std::net::SocketAddr) {
        if let Some(p) = self.saved.peers.iter_mut().find(|p| p.id == *id) {
            if p.last != Some(at) {
                p.last = Some(at);
                let _ = self.save();
            }
        }
    }
    pub fn forget_all(&mut self) -> Result<()> {
        self.saved.peers.clear();
        self.save()
    }

    fn cert_and_key(&self) -> (Vec<CertificateDer<'static>>, PrivateKeyDer<'static>) {
        let cert = CertificateDer::from(self.saved.cert.clone());
        let key = PrivateKeyDer::Pkcs8(self.saved.key.clone().into());
        (vec![cert], key)
    }

    pub fn server_config(&self) -> Result<quinn::ServerConfig> {
        let (cert, key) = self.cert_and_key();
        let p = Arc::new(ring::default_provider());
        let mut c = rustls::ServerConfig::builder_with_provider(p.clone())
            .with_protocol_versions(&[&rustls::version::TLS13])?
            .with_client_cert_verifier(Arc::new(AnyCert(p)))
            .with_single_cert(cert, key)?;
        c.alpn_protocols = vec![ALPN.to_vec()];
        let mut s = quinn::ServerConfig::with_crypto(Arc::new(QuicServerConfig::try_from(c)?));
        s.transport_config(transport());
        s.max_incoming(16);
        Ok(s)
    }

    pub fn client_config(&self) -> Result<quinn::ClientConfig> {
        let (cert, key) = self.cert_and_key();
        let p = Arc::new(ring::default_provider());
        let mut c = rustls::ClientConfig::builder_with_provider(p.clone())
            .with_protocol_versions(&[&rustls::version::TLS13])?
            .dangerous()
            .with_custom_certificate_verifier(Arc::new(AnyCert(p)))
            .with_client_auth_cert(cert, key)?;
        c.alpn_protocols = vec![ALPN.to_vec()];
        let mut q = quinn::ClientConfig::new(Arc::new(QuicClientConfig::try_from(c)?));
        q.transport_config(transport());
        Ok(q)
    }
}

pub fn endpoint_config() -> quinn::EndpointConfig {
    let mut c = quinn::EndpointConfig::default();
    // Keeps QUIC packets distinguishable from our search packets
    c.grease_quic_bit(false);
    c
}

fn transport() -> Arc<quinn::TransportConfig> {
    let mut t = quinn::TransportConfig::default();
    t.max_idle_timeout(Some(Duration::from_secs(6).try_into().unwrap()));
    t.keep_alive_interval(Some(Duration::from_secs(1)));
    t.initial_rtt(Duration::from_millis(20));
    // Our socket can't mark packets "don't fragment", which path size discovery relies on
    t.mtu_discovery_config(None);
    t.stream_receive_window((16u32 << 20).into());
    t.receive_window((32u32 << 20).into());
    t.send_window(32 << 20);
    t.datagram_send_buffer_size(64 << 10);
    t.max_concurrent_bidi_streams(1u8.into());
    t.max_concurrent_uni_streams(1u8.into());
    Arc::new(t)
}

pub fn id_of(cert: &[u8]) -> Id {
    Sha256::digest(cert).into()
}

pub fn peer_id(c: &quinn::Connection) -> Result<Id> {
    let certs = c
        .peer_identity()
        .and_then(|i| i.downcast::<Vec<CertificateDer<'static>>>().ok())
        .ok_or_else(|| anyhow!("no certificate"))?;
    Ok(id_of(certs.first().ok_or_else(|| anyhow!("no certificate"))?))
}

/// Accepts any certificate but still checks that the other side holds its key. Whether the
/// certificate is a trusted one is decided right after, by comparing `peer_id`.
#[derive(Debug)]
struct AnyCert(Arc<CryptoProvider>);

impl ServerCertVerifier for AnyCert {
    fn verify_server_cert(
        &self, _: &CertificateDer<'_>, _: &[CertificateDer<'_>], _: &ServerName<'_>, _: &[u8], _: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        Ok(ServerCertVerified::assertion())
    }
    fn verify_tls12_signature(
        &self, _: &[u8], _: &CertificateDer<'_>, _: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Err(rustls::Error::General("TLS 1.3 only".into()))
    }
    fn verify_tls13_signature(
        &self, m: &[u8], c: &CertificateDer<'_>, d: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        verify_tls13_signature(m, c, d, &self.0.signature_verification_algorithms)
    }
    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.0.signature_verification_algorithms.supported_schemes()
    }
}

impl ClientCertVerifier for AnyCert {
    fn root_hint_subjects(&self) -> &[DistinguishedName] {
        &[]
    }
    fn verify_client_cert(
        &self, _: &CertificateDer<'_>, _: &[CertificateDer<'_>], _: UnixTime,
    ) -> Result<ClientCertVerified, rustls::Error> {
        Ok(ClientCertVerified::assertion())
    }
    fn verify_tls12_signature(
        &self, _: &[u8], _: &CertificateDer<'_>, _: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Err(rustls::Error::General("TLS 1.3 only".into()))
    }
    fn verify_tls13_signature(
        &self, m: &[u8], c: &CertificateDer<'_>, d: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        verify_tls13_signature(m, c, d, &self.0.signature_verification_algorithms)
    }
    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.0.signature_verification_algorithms.supported_schemes()
    }
}

/// The code shown on the controlled PC. It stays valid until it is used, but guessing is slowed to
/// five tries every ten minutes, each batch against a new code.
pub struct Pairing {
    pub code: String,
    wrong: u32,
    locked: Option<Instant>,
}

const TRIES: u32 = 5;
const LOCK: Duration = Duration::from_secs(600);

impl Pairing {
    pub fn new() -> Self {
        Pairing { code: new_code(), wrong: 0, locked: None }
    }
    pub fn is_open(&self) -> bool {
        self.locked.is_none_or(|t| t.elapsed() >= LOCK)
    }
    /// Call before each try, so that tries running at the same time all count.
    pub fn begin_try(&mut self) -> Option<String> {
        if !self.is_open() {
            return None;
        }
        self.locked = None;
        let code = self.code.clone();
        self.wrong += 1;
        if self.wrong >= TRIES {
            *self = Pairing { code: new_code(), wrong: 0, locked: Some(Instant::now()) };
        }
        Some(code)
    }
}

fn new_code() -> String {
    loop {
        let mut b = [0u8; 4];
        getrandom::fill(&mut b).expect("the system has no random numbers");
        let n = u32::from_le_bytes(b);
        // Reject the uneven tail so that every code is equally likely
        if n < 4_294_000_000 {
            return format!("{:06}", n % 1_000_000);
        }
    }
}

/// Keeps only the digits, so "123 456" and "123-456" work.
pub fn clean_code(s: &str) -> Option<String> {
    let d: String = s.chars().filter(char::is_ascii_digit).collect();
    (d.len() == 6).then_some(d)
}

pub struct Exchange {
    spake: Spake2<Ed25519Group>,
    context: Vec<u8>,
}

impl Exchange {
    /// `client` and `host` are the certificate ids each side sees on this very connection.
    pub fn start(conn: &quinn::Connection, code: &str, client: Id, host: Id, is_host: bool) -> Result<(Self, Vec<u8>)> {
        let mut context = vec![0u8; 32];
        conn.export_keying_material(&mut context, b"lanremote pairing", b"")
            .map_err(|_| anyhow!("no keying material"))?;
        context.extend_from_slice(&client);
        context.extend_from_slice(&host);
        Ok(Self::with_context(code, client, host, is_host, context))
    }

    fn with_context(code: &str, client: Id, host: Id, is_host: bool, context: Vec<u8>) -> (Self, Vec<u8>) {
        let (pw, a, b) = (Password::new(code), SpakeId::new(&client), SpakeId::new(&host));
        let (spake, msg) = if is_host {
            Spake2::<Ed25519Group>::start_b(&pw, &a, &b)
        } else {
            Spake2::<Ed25519Group>::start_a(&pw, &a, &b)
        };
        (Exchange { spake, context }, msg)
    }

    pub fn finish(self, theirs: &[u8]) -> Result<Proof> {
        let key = self.spake.finish(theirs).map_err(|_| anyhow!("bad pairing message"))?;
        Ok(Proof { key, context: self.context })
    }
}

pub struct Proof {
    key: Vec<u8>,
    context: Vec<u8>,
}

impl Proof {
    fn mac(&self, label: &[u8]) -> Hmac<Sha256> {
        let mut m = <Hmac<Sha256> as Mac>::new_from_slice(&self.key).expect("any key length works");
        m.update(label);
        m.update(&self.context);
        m
    }
    pub fn client(&self) -> [u8; 32] {
        self.mac(b"client").finalize().into_bytes().into()
    }
    pub fn host(&self) -> [u8; 32] {
        self.mac(b"host").finalize().into_bytes().into()
    }
    pub fn check_client(&self, mac: &[u8; 32]) -> bool {
        self.mac(b"client").verify_slice(mac).is_ok()
    }
    pub fn check_host(&self, mac: &[u8; 32]) -> bool {
        self.mac(b"host").verify_slice(mac).is_ok()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn run(code_c: &str, code_h: &str, ctx_c: &[u8], ctx_h: &[u8]) -> (bool, bool) {
        let (a, ma) = Exchange::with_context(code_c, [1; 32], [2; 32], false, ctx_c.to_vec());
        let (b, mb) = Exchange::with_context(code_h, [1; 32], [2; 32], true, ctx_h.to_vec());
        let (pa, pb) = (a.finish(&mb).unwrap(), b.finish(&ma).unwrap());
        (pb.check_client(&pa.client()), pa.check_host(&pb.host()))
    }

    #[test]
    fn only_the_right_code_on_the_same_connection_pairs() {
        assert_eq!(run("123456", "123456", b"x", b"x"), (true, true));
        assert_eq!(run("123456", "123457", b"x", b"x"), (false, false));
        // Same code, but someone sits in between with two connections
        assert_eq!(run("123456", "123456", b"x", b"y"), (false, false));
    }

    #[test]
    fn guessing_locks_and_changes_the_code() {
        let mut p = Pairing::new();
        let first = p.code.clone();
        for _ in 0..TRIES {
            assert_eq!(p.begin_try().as_deref(), Some(first.as_str()));
        }
        assert!(!p.is_open());
        assert_eq!(p.begin_try(), None);
    }

    #[test]
    fn codes_are_forgiving_about_spacing() {
        assert_eq!(clean_code(" 123 456 ").as_deref(), Some("123456"));
        assert_eq!(clean_code("12345"), None);
    }

    #[test]
    fn keys_survive_a_restart() {
        let d = std::env::temp_dir().join(format!("lanremote-test-{}", std::process::id()));
        let mut k = Keys::load(&d).unwrap();
        k.trust(Peer { id: [7; 32], name: "a".into(), last: None }).unwrap();
        let k2 = Keys::load(&d).unwrap();
        assert_eq!(k.id(), k2.id());
        assert!(k2.peer(&[7; 32]).is_some() && k2.peer(&[8; 32]).is_none());
        fs::remove_dir_all(&d).unwrap();
    }
}
