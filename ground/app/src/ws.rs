// Receiver lines go out to whatever browser tabs are open. Nothing upstream comes
// back this way: commands are ordinary POSTs, so a dead tab can only cost us a write.
use crate::json::esc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::mpsc::{channel, Receiver, Sender};
use std::sync::{Arc, Mutex};
use tiny_http::ReadWrite;
use tungstenite::{Message, WebSocket};

pub type Socket = WebSocket<Box<dyn ReadWrite + Send>>;

// A tab this many messages behind is dropped: about half a minute of a hundred boards. A
// write blocks for as long as the tab is not reading (a laptop asleep on the tailnet, a
// frozen background tab), so each socket is written by its own thread and the callers,
// who hold the model's lock, only queue.
const BEHIND: usize = 10_000;

// Each socket keeps the seq it is up to: a page counts them to see what it missed, and a
// tab that joined late starts from 0 with its own snapshot
struct Client {
    out: Sender<String>,
    queued: Arc<AtomicUsize>,
    seq: u64,
}

#[derive(Clone)]
pub struct Broadcast {
    clients: Arc<Mutex<Vec<Client>>>,
}

// type is what the 1.3 page reads and kind what the 1.4 page reads, so one frame does
// for both until the old page is gone
pub fn line_frame(rx: &str, t_ms: u128, text: &str) -> String {
    format!(
        "{{\"type\":\"line\",\"kind\":\"line\",\"rx\":\"{}\",\"t\":{},\"text\":\"{}\"}}",
        esc(rx),
        t_ms,
        esc(text)
    )
}

// {"seq":n, ...the rest of msg}. msg is an object, so it starts with {
fn with_seq(msg: &str, seq: u64) -> String {
    let rest = &msg[1..];
    if rest.starts_with('}') {
        format!("{{\"seq\":{}}}", seq)
    } else {
        format!("{{\"seq\":{},{}", seq, rest)
    }
}

pub fn ports_frame() -> String {
    String::from("{\"type\":\"ports\"}")
}

// False once the tab is gone or too far behind, and then it is let go
fn queue(c: &Client, text: String) -> bool {
    c.queued.fetch_add(1, Ordering::SeqCst) < BEHIND && c.out.send(text).is_ok()
}

// Ends on the first failed write, which the next queue() hears as a closed channel
fn write_out(mut ws: Socket, rx: Receiver<String>, queued: Arc<AtomicUsize>) {
    for text in rx {
        let ok = ws.send(Message::Text(text.into())).is_ok();
        queued.fetch_sub(1, Ordering::SeqCst);
        if !ok {
            return;
        }
    }
    let _ = ws.close(None);
    let _ = ws.flush();
}

impl Broadcast {
    pub fn new() -> Self {
        Broadcast { clients: Arc::new(Mutex::new(Vec::new())) }
    }

    // The snapshot goes to this socket alone, numbered from 0, before it hears anything
    // else. The caller holds whatever lock keeps the model still while it does.
    pub fn add_with(&self, socket: Socket, first: &[String]) {
        let (out, rx) = channel();
        let queued = Arc::new(AtomicUsize::new(0));
        std::thread::spawn({
            let queued = queued.clone();
            move || write_out(socket, rx, queued)
        });
        let mut c = Client { out, queued, seq: 0 };
        for m in first {
            if !queue(&c, with_seq(m, c.seq)) {
                return;
            }
            c.seq += 1;
        }
        if let Ok(mut clients) = self.clients.lock() {
            clients.push(c);
        }
    }

    pub fn count(&self) -> usize {
        self.clients.lock().map(|c| c.len()).unwrap_or(0)
    }

    // A tab that has gone away is dropped; the others must not notice. No seq: ports and
    // flash frames are not part of the model and the page does not count them.
    pub fn send(&self, msg: &str) {
        if let Ok(mut c) = self.clients.lock() {
            c.retain(|c| queue(c, msg.to_string()));
        }
    }

    // A model message, numbered per socket
    pub fn send_seq(&self, msg: &str) {
        if let Ok(mut c) = self.clients.lock() {
            c.retain_mut(|c| {
                let ok = queue(c, with_seq(msg, c.seq));
                c.seq += 1;
                ok
            });
        }
    }

    // A replay that is closed lets its tabs go, each closed once what it was sent is written
    pub fn close_all(&self) {
        if let Ok(mut c) = self.clients.lock() {
            c.clear();
        }
    }

    // Until every tab has been written all it was sent, for tests that read the wire
    #[cfg(test)]
    pub fn settle(&self) {
        let queued: Vec<Arc<AtomicUsize>> = self.clients.lock().unwrap().iter().map(|c| c.queued.clone()).collect();
        while queued.iter().any(|q| q.load(Ordering::SeqCst) > 0) {
            std::thread::sleep(std::time::Duration::from_millis(1));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{self, Read, Write};
    use tungstenite::protocol::Role;

    // A tab that never reads again: the write never returns
    struct Stuck;

    impl Read for Stuck {
        fn read(&mut self, _: &mut [u8]) -> io::Result<usize> {
            Err(io::ErrorKind::WouldBlock.into())
        }
    }

    impl Write for Stuck {
        fn write(&mut self, _: &[u8]) -> io::Result<usize> {
            loop {
                std::thread::park();
            }
        }
        fn flush(&mut self) -> io::Result<()> {
            Ok(())
        }
    }

    #[derive(Clone)]
    struct Kept(Arc<Mutex<Vec<u8>>>);

    impl Read for Kept {
        fn read(&mut self, _: &mut [u8]) -> io::Result<usize> {
            Err(io::ErrorKind::WouldBlock.into())
        }
    }

    impl Write for Kept {
        fn write(&mut self, b: &[u8]) -> io::Result<usize> {
            self.0.lock().unwrap().extend_from_slice(b);
            Ok(b.len())
        }
        fn flush(&mut self) -> io::Result<()> {
            Ok(())
        }
    }

    fn socket(rw: impl ReadWrite + Send + 'static) -> Socket {
        let rw: Box<dyn ReadWrite + Send> = Box::new(rw);
        WebSocket::from_raw_socket(rw, Role::Server, None)
    }

    #[test]
    fn a_tab_that_stops_reading_holds_nobody_up_and_is_let_go() {
        let b = Broadcast::new();
        let kept = Kept(Arc::new(Mutex::new(Vec::new())));
        b.add_with(socket(Stuck), &[String::from("{\"kind\":\"settings\"}")]);
        b.add_with(socket(kept.clone()), &[String::from("{\"kind\":\"settings\"}")]);
        let started = std::time::Instant::now();
        for i in 0..BEHIND + 1 {
            b.send_seq(&format!("{{\"kind\":\"line\",\"n\":{}}}", i));
        }
        assert!(started.elapsed() < std::time::Duration::from_secs(10), "{:?}", started.elapsed());
        assert_eq!(b.count(), 1);
        b.settle();
        let bytes = std::mem::take(&mut *kept.0.lock().unwrap());
        let mut ws = WebSocket::from_raw_socket(io::Cursor::new(bytes), Role::Client, None);
        let mut last = None;
        while let Ok(Message::Text(t)) = ws.read() {
            last = Some(t.to_string());
        }
        assert_eq!(last.unwrap(), format!("{{\"seq\":{},\"kind\":\"line\",\"n\":{}}}", BEHIND + 1, BEHIND));
    }

    #[test]
    fn a_line_frame_is_json_that_survives_quotes_and_tabs() {
        assert_eq!(
            line_frame("rx1", 1790000000000, "PKT,55,00FF,-50.0,13.75,-12"),
            "{\"type\":\"line\",\"kind\":\"line\",\"rx\":\"rx1\",\"t\":1790000000000,\"text\":\"PKT,55,00FF,-50.0,13.75,-12\"}"
        );
        let f = line_frame("rx2", 1, "he said \"hi\"\tthen\\left");
        assert!(f.contains("\\\"hi\\\"\\tthen\\\\left"), "{}", f);
    }

    #[test]
    fn a_dead_client_is_dropped_and_the_others_still_get_lines() {
        let b = Broadcast::new();
        assert_eq!(b.count(), 0);
        b.send("{\"type\":\"ports\"}");   // no clients: must not panic
        b.send_seq("{\"kind\":\"unit\"}");
    }

    #[test]
    fn seq_goes_first_in_the_object() {
        assert_eq!(with_seq("{\"kind\":\"unit\",\"csid\":9}", 4), "{\"seq\":4,\"kind\":\"unit\",\"csid\":9}");
        assert_eq!(with_seq("{}", 0), "{\"seq\":0}");
    }
}
