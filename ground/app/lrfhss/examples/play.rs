// Decodes a u8 IQ recording as fast as it goes:
//   cargo run --release --example play FILE RATE CARRIER_HZ [lorawan]
// CARRIER_HZ is the ChipSats' carrier from the tuned frequency. "lorawan" takes LoRaWAN's sync word, for
// the captures at https://zenodo.org/records/14990444
use std::io::Read;

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let lorawan = args.get(3).is_some_and(|a| a == "lorawan");
    let mut rx = lrfhss::Receiver::new(lrfhss::Config {
        rate: args[1].parse().unwrap(),
        carrier_hz: args[2].parse().unwrap(),
        sync: if lorawan { [0x2C, 0x0F, 0x79, 0x95] } else { lrfhss::SYNC },
    })
    .unwrap();
    let rate: f64 = args[1].parse().unwrap();
    let mut file = std::fs::File::open(&args[0]).unwrap();
    let mut chunk = vec![0; 1 << 18];
    loop {
        let n = file.read(&mut chunk).unwrap();
        // a last packet may end with the file, and the receiver looks a little past it
        let end = [127; 1 << 21];
        for p in rx.push(if n == 0 { &end } else { &chunk[..n] }) {
            println!(
                "{:9.3} {} cr={} hop={} left={} snr={:.1} off={:.1} lost={} {}",
                p.at as f64 / rate,
                if p.crc_ok { "ok " } else { "BAD" },
                p.header.coding.name(),
                p.header.hop_id,
                p.header.left,
                p.snr_db,
                p.off_hz,
                p.lost,
                p.payload.iter().map(|b| format!("{:02X}", b)).collect::<String>()
            );
        }
        if n == 0 {
            break;
        }
    }
}
