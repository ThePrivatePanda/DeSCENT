// What the operator asked for on the command line, and what they asked for once and
// meant permanently. A double-click cannot pass a flag, so the settings file beside
// the binary is the only way to make a choice stick for that.
use std::path::{Path, PathBuf};

pub const HELP: &str = "\
DeSCENT ChipSat: flashes and reads ChipSats and T-Beam receivers, and serves the dashboard.

  descent-ground [options]
  descent-ground check [--json] <pull folder, dump.txt, ground log, or a folder of those>
  descent-ground check-receiver <file, or - for stdin>
  descent-ground sdr [--gain <dB>|auto] [--record <file>] [--tools <folder>]
  descent-ground sdr --cu8 <recording> [--rate <samples/s>] [--tuned <Hz>] [--tools <folder>]

  check             read a pull or a log and print what happened, worst first, then exit.
                    Opens no port and starts no server, so it runs beside a live app
  check-receiver    read what an SDR receiver program printed and say which lines break
                    docs/sdr-receiver.md, then what it heard. Exits 1 if any line does
  sdr               run the built-in SDR on its own and print its receiver lines
  --port <n>        listen on this port only, and stop if it is taken
  --host <addr>     listen on this address instead of every interface (0.0.0.0).
                    Anything that can reach the app can flash a board, so on a shared
                    network use 127.0.0.1 to keep it to this machine
  --no-browser      do not open a browser; just print the address
  --browser         open one, overriding the settings file
  --stop            ask a running copy to exit, and say what happened
  -h, --help        this

Without --port it tries 8765 and walks up to 8774. While it runs, its address is in
descent-ground.url beside the program, one line, so a script can find it without
guessing. A kill leaves that file behind, so ask /api/health before trusting it.

It always prints its address and its log file. Closing the browser tab does not stop
it; Ctrl-C does.

To stop it opening a browser every time, or to fix the port, put these in
descent-ground.conf beside the program:

  browser = no
  port = 8900

An SDR receiver is a program the app starts and reads, through the shell, one line per
receiver. It is started again if it stops:

  receiver = ssh station sdr_rx

One SDR is the app's own. The page turns it on and off and sets its gain, and keeps both in
descent-ground-sdr.txt. A release carries one, for an RTL-SDR: rtl_sdr and file_lora,
unpacked into the sdr folder beside the program the first time it is turned on. An sdr =
line runs another program instead, started with --gain when the page picks one:

  sdr = python3 /opt/sdr_rx/sdr_rx.py
";

// Running a build that is older than the dashboard next to it is the trap that cost an
// evening: the app served a UI that no longer existed in the tree and nothing said so.
// Only applies to a binary sitting in the build directory of a checkout; a downloaded
// release has no source beside it and says nothing.
pub fn stale_against_source(exe_dir: &Path) -> Option<String> {
    let built: u64 = env!("DG_BUILT").parse().ok()?;
    let web = ["../../../web", "../../../../web"]
        .iter()
        .map(|rel| exe_dir.join(rel))
        .find(|p| p.join("index.html").is_file())?;
    let newest = newest_mtime(&web)?;
    if newest <= built {
        return None;
    }
    Some(format!(
        "this build is older than {} — run: cargo build --release",
        web.canonicalize().unwrap_or(web.clone()).display()
    ))
}

fn newest_mtime(dir: &Path) -> Option<u64> {
    let mut newest = 0u64;
    let mut stack = vec![dir.to_path_buf()];
    while let Some(d) = stack.pop() {
        for e in std::fs::read_dir(&d).ok()?.flatten() {
            let p = e.path();
            if p.is_dir() {
                stack.push(p);
            } else if let Ok(t) = e.metadata().and_then(|m| m.modified()) {
                if let Ok(secs) = t.duration_since(std::time::UNIX_EPOCH) {
                    newest = newest.max(secs.as_secs());
                }
            }
        }
    }
    Some(newest)
}

// When this binary was built, as the build stamped it, in epoch seconds. 0 if the stamp
// does not read.
pub fn built() -> u64 {
    env!("DG_BUILT").parse().unwrap_or(0)
}

// 2026-10-05T16:40:00Z, for the line printed at startup.
pub fn built_words() -> String {
    humantime::format_rfc3339_seconds(std::time::UNIX_EPOCH + std::time::Duration::from_secs(built())).to_string()
}

pub struct Opts {
    pub open_browser: bool,
    pub help: bool,
    pub port: Option<u16>,
    pub host: Option<String>,
    pub stop: bool,
    pub receivers: Vec<String>,   // command lines, from the file only
    pub sdr: Option<String>,      // the sdr = command line, from the file only
}

// The flag wins over the file, so a one-off run can always go the other way. A port
// that is asked for and unusable is an error either way: a script that said 8900 and
// silently got 8765 has no way to notice.
pub fn parse(args: &[String], conf: Option<&str>) -> Result<Opts, String> {
    let mut open_browser = match conf.and_then(browser_in_conf) {
        Some(v) => v,
        None => true,
    };
    let mut port = match conf {
        Some(text) => port_in_conf(text)?,
        None => None,
    };
    let receivers = match conf {
        Some(text) => commands_in_conf(text, "receiver")?,
        None => Vec::new(),
    };
    let sdr = match conf.map(|text| commands_in_conf(text, "sdr")).transpose()?.as_deref() {
        None | Some([]) => None,
        Some([one]) => Some(one.clone()),
        Some(_) => return Err(String::from("descent-ground.conf: there can be one sdr = line; put any other SDR on a receiver = line")),
    };
    let mut help = false;
    let mut stop = false;
    let mut host: Option<String> = None;
    let mut rest = args.iter();
    while let Some(a) = rest.next() {
        match a.as_str() {
            "--no-browser" => open_browser = false,
            "--browser" => open_browser = true,
            "--stop" => stop = true,
            "--port" => {
                let v = rest.next().ok_or_else(|| String::from("--port wants a port number after it"))?;
                port = Some(a_port(v)?);
            }
            "--host" => {
                let v = rest.next().ok_or_else(|| String::from("--host wants an address after it"))?;
                host = Some(a_host(v)?);
            }
            "-h" | "--help" => help = true,
            // --port=8900 is what a script tends to write, and dropping it silently
            // would put us on a port nobody asked for.
            _ => {
                if let Some(v) = a.strip_prefix("--port=") {
                    port = Some(a_port(v)?);
                } else if let Some(v) = a.strip_prefix("--host=") {
                    host = Some(a_host(v)?);
                }
            }
        }
    }
    Ok(Opts { open_browser, help, port, stop, host, receivers, sdr })
}

// An address rather than a name, because a name that resolves to somewhere unexpected is
// a worse failure than one that is refused. Empty is refused too: --host with nothing
// after it would otherwise bind every interface.
fn a_host(text: &str) -> Result<String, String> {
    let text = text.trim();
    if text.is_empty() {
        return Err(String::from("--host wants an address, for example 0.0.0.0"));
    }
    if text.parse::<std::net::IpAddr>().is_err() {
        return Err(format!("{:?} is not an address. Use 0.0.0.0 for every interface, or the one you want", text));
    }
    Ok(text.to_string())
}

// The address a browser on this machine is sent to for a bind on `bound`. Every
// interface (0.0.0.0 or ::) is not an address a browser can open, so that is loopback;
// anything else is itself, an IPv6 one in the brackets a URL wants.
pub fn url_host(bound: &str) -> String {
    use std::net::IpAddr;
    match bound.parse::<IpAddr>() {
        Ok(ip) if ip.is_unspecified() && ip.is_ipv6() => String::from("[::1]"),
        Ok(ip) if ip.is_unspecified() => String::from("127.0.0.1"),
        Ok(IpAddr::V6(ip)) => format!("[{}]", ip),
        _ => bound.to_string(),
    }
}

// Port 0 would get us any free port, which is the one thing a caller asking for a
// port does not want.
fn a_port(text: &str) -> Result<u16, String> {
    let text = text.trim();
    match text.parse::<u16>() {
        Ok(p) if p > 0 => Ok(p),
        _ => Err(format!("{:?} is not a port number between 1 and 65535", text)),
    }
}

fn browser_in_conf(text: &str) -> Option<bool> {
    for line in text.lines() {
        let line = line.split('#').next().unwrap_or("").trim();
        let Some((k, v)) = line.split_once('=') else { continue };
        if k.trim() != "browser" {
            continue;
        }
        return match v.trim().to_ascii_lowercase().as_str() {
            "no" | "off" | "false" | "0" => Some(false),
            "yes" | "on" | "true" | "1" => Some(true),
            _ => None,
        };
    }
    None
}

// Ok(None) is a file that says nothing about the port. A line that does and gets it
// wrong stops the run instead.
fn port_in_conf(text: &str) -> Result<Option<u16>, String> {
    for line in text.lines() {
        let line = line.split('#').next().unwrap_or("").trim();
        let Some((k, v)) = line.split_once('=') else { continue };
        if k.trim() != "port" {
            continue;
        }
        return match a_port(v) {
            Ok(p) => Ok(Some(p)),
            Err(e) => Err(format!("descent-ground.conf: {}", e)),
        };
    }
    Ok(None)
}

// Every receiver = (or sdr =) line, the rest of the line as it was written: a command line can
// hold a #, so only a whole line is a comment here.
fn commands_in_conf(text: &str, key: &str) -> Result<Vec<String>, String> {
    let mut out = Vec::new();
    for line in text.lines() {
        let line = line.trim();
        if line.starts_with('#') {
            continue;
        }
        let Some((k, v)) = line.split_once('=') else { continue };
        if k.trim() != key {
            continue;
        }
        if v.trim().is_empty() {
            return Err(format!("descent-ground.conf: {} = wants the command line that starts the receiver program", key));
        }
        out.push(v.trim().to_string());
    }
    Ok(out)
}

// Where logs and pulled flight logs go. Beside the program, unless the program is sitting
// in a build folder: `cargo clean` empties target/, and a log pulled off a chip that has
// since been erased is the only copy there is. Then they go to DeSCENT in the home folder.
// The settings, the url file, the board names and the map tiles stay beside the program
// either way.
pub fn data_dir(program: &Path, home: Option<&Path>) -> PathBuf {
    let built = program.components().any(|c| c.as_os_str() == "target");
    match home {
        Some(home) if built => home.join("DeSCENT"),
        _ => program.to_path_buf(),
    }
}

pub fn read_conf(dir: &Path) -> Option<String> {
    std::fs::read_to_string(dir.join("descent-ground.conf")).ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn args(v: &[&str]) -> Vec<String> {
        v.iter().map(|s| s.to_string()).collect()
    }

    fn ok(v: &[&str], conf: Option<&str>) -> Opts {
        parse(&args(v), conf).unwrap()
    }

    fn refused(v: &[&str], conf: Option<&str>) -> String {
        parse(&args(v), conf).err().expect("should not have been accepted")
    }

    #[test]
    fn a_browser_opens_unless_told_otherwise() {
        assert!(ok(&[], None).open_browser);
        assert!(!ok(&["--no-browser"], None).open_browser);
        assert!(ok(&["-h"], None).help);
    }

    #[test]
    fn the_settings_file_makes_the_choice_stick() {
        assert!(!ok(&[], Some("browser = no\n")).open_browser);
        assert!(!ok(&[], Some("# comment\nbrowser=off")).open_browser);
        assert!(ok(&[], Some("browser = yes")).open_browser);
        // Nothing to do with us, or nonsense: the default stands.
        assert!(ok(&[], Some("colour = blue")).open_browser);
        assert!(ok(&[], Some("browser = maybe")).open_browser);
    }

    #[test]
    fn a_flag_beats_the_file_either_way() {
        assert!(ok(&["--browser"], Some("browser = no")).open_browser);
        assert!(!ok(&["--no-browser"], Some("browser = yes")).open_browser);
        assert_eq!(ok(&["--port", "8790"], Some("port = 8900")).port, Some(8790));
    }

    #[test]
    fn the_port_comes_from_the_file_or_the_flag() {
        assert_eq!(ok(&[], None).port, None);
        assert_eq!(ok(&[], Some("browser = no")).port, None);
        assert_eq!(ok(&[], Some("port = 8900")).port, Some(8900));
        assert_eq!(ok(&[], Some("port=8900 # the one we install with")).port, Some(8900));
        assert_eq!(ok(&["--port", "8790"], None).port, Some(8790));
        assert_eq!(ok(&["--port=8790"], None).port, Some(8790));
        assert!(ok(&["--stop"], None).stop);
        assert!(!ok(&[], None).stop);
    }

    #[test]
    fn a_port_that_cannot_work_is_said_out_loud() {
        for conf in ["port = eight", "port = 0", "port = 70000", "port =", "port = 8765x"] {
            let e = refused(&[], Some(conf));
            assert!(e.starts_with("descent-ground.conf: "), "{}", e);
            assert!(e.contains("port number"), "{}", e);
        }
        assert!(refused(&["--port", "eight"], None).contains("port number"));
        assert!(refused(&["--port", "0"], None).contains("port number"));
        assert!(refused(&["--port=70000"], None).contains("port number"));
        assert!(refused(&["--port"], None).contains("wants a port number"));
        // A bad file is still an error when the flag would have overridden it: the file
        // is wrong whichever way this run goes.
        assert!(!refused(&["--port", "8790"], Some("port = nope")).is_empty());
    }

    #[test]
    fn each_receiver_line_is_a_command_kept_as_written() {
        assert!(ok(&[], None).receivers.is_empty());
        let conf = "port = 8900\nreceiver = python3 replay_receiver.py examples.txt\n# receiver = not this one\n\
receiver=ssh station 'sdr_rx --gain 40 # high'\n";
        assert_eq!(ok(&[], Some(conf)).receivers, ["python3 replay_receiver.py examples.txt", "ssh station 'sdr_rx --gain 40 # high'"]);
        assert!(refused(&[], Some("receiver =  \n")).contains("wants the command line"));
    }

    #[test]
    fn the_sdr_line_is_one_command_kept_apart_from_the_receiver_lines() {
        assert_eq!(ok(&[], None).sdr, None);
        let conf = "receiver = replay_receiver.py a.txt\nsdr = python3 sdr_rx.py --decoder /opt/file_lora # not a comment\n# sdr = old one\n";
        let o = ok(&[], Some(conf));
        assert_eq!(o.sdr.as_deref(), Some("python3 sdr_rx.py --decoder /opt/file_lora # not a comment"));
        assert_eq!(o.receivers, ["replay_receiver.py a.txt"]);
        assert!(refused(&[], Some("sdr = a\nsdr = b\n")).contains("one sdr = line"));
        assert!(refused(&[], Some("sdr =\n")).contains("sdr = wants the command line"));
    }

    #[test]
    fn the_host_is_an_address_or_nothing() {
        assert_eq!(ok(&[], None).host, None);
        assert_eq!(ok(&["--host", "0.0.0.0"], None).host.as_deref(), Some("0.0.0.0"));
        assert_eq!(ok(&["--host=10.0.0.5"], None).host.as_deref(), Some("10.0.0.5"));
        assert_eq!(ok(&["--host", "::"], None).host.as_deref(), Some("::"));
        assert!(refused(&["--host", "rack"], None).contains("not an address"));
        assert!(refused(&["--host", ""], None).contains("wants an address"));
        assert!(refused(&["--host"], None).contains("wants an address"));
    }

    #[test]
    fn the_browser_goes_to_loopback_when_every_interface_is_bound() {
        assert_eq!(url_host("127.0.0.1"), "127.0.0.1");
        assert_eq!(url_host("0.0.0.0"), "127.0.0.1");
        assert_eq!(url_host("::"), "[::1]");
        assert_eq!(url_host("192.168.4.20"), "192.168.4.20");
        assert_eq!(url_host("fe80::1"), "[fe80::1]");
    }

    #[test]
    fn a_release_beside_the_user_keeps_its_own_folder() {
        let home = Path::new("/home/op");
        for beside in ["/home/op/Desktop/descent-ground", "/media/usb", "/home/op/targets/dg", "/opt/target-practice"] {
            assert_eq!(data_dir(Path::new(beside), Some(home)), Path::new(beside));
        }
    }

    #[test]
    fn a_path_with_a_target_component_moves_to_descent_under_home() {
        let home = Path::new("/home/op");
        for built in [
            "/src/descent-ground/app/target/release",
            "/src/descent-ground/app/target/debug/deps",
            "/src/descent-ground/app/target/x86_64-unknown-linux-musl/release",
            "/src/target",
        ] {
            assert_eq!(data_dir(Path::new(built), Some(home)), Path::new("/home/op/DeSCENT"));
        }
    }

    #[test]
    fn no_home_falls_back_to_the_program_folder() {
        let built = Path::new("/src/descent-ground/app/target/release");
        assert_eq!(data_dir(built, None), built);
    }
}
