// The reference side of toe's differential test: Alacritty's `vte` parser
// fed the same records, cut at the same chunk boundaries, printing the same
// token language as toe_trace.cpp (one line per record):
//
//   P<hex>            a printed code point
//   X<hex>            an executed control
//   C<m>|<params>|<inter hex>|<final hex>   a CSI (m: marker or '-'; params a:b;c)
//   C!                a CSI vte dispatched with its ignore flag
//   E<inter hex>|<final hex>, E!            an ESC dispatch
//   O<bel>:<hex>      an OSC (params joined with ';')
//   D<inter+final hex>:<hex>                a DCS (hook .. unhook)
//
// stdin: records of [u32 len][bytes][u32 seed], little-endian.

use std::io::{Read, Write};
use vte::{Params, Parser, Perform};

struct T {
    out: String,
    dcs: Option<(String, Vec<u8>)>,
    // the byte being fed and the one after it: a string that ends on ESC
    // ended with ST only if '\\' follows (vte reports any exit the same way)
    cur: u8,
    next: Option<u8>,
}

impl T {
    fn st(&self) -> bool {
        self.cur == 0x1b && self.next == Some(b'\\')
    }
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{:02x}", x)).collect()
}

impl Perform for T {
    fn print(&mut self, c: char) {
        self.out += &format!("P{:x} ", c as u32);
    }
    fn execute(&mut self, b: u8) {
        self.out += &format!("X{:x} ", b);
    }
    fn csi_dispatch(&mut self, params: &Params, inter: &[u8], ignore: bool, c: char) {
        if ignore {
            self.out += "C! ";
            return;
        }
        let (marker, inter) = match inter.first() {
            Some(&m) if (0x3c..=0x3f).contains(&m) => (m as char, &inter[1..]),
            _ => ('-', inter),
        };
        let ps: Vec<String> = params
            .iter()
            .map(|g| g.iter().map(|v| v.to_string()).collect::<Vec<_>>().join(":"))
            .collect();
        self.out += &format!("C{}|{}|{}|{:02x} ", marker, ps.join(";"), hex(inter), c as u32);
    }
    fn esc_dispatch(&mut self, inter: &[u8], ignore: bool, b: u8) {
        if ignore {
            self.out += "E! ";
            return;
        }
        self.out += &format!("E{}|{:02x} ", hex(inter), b);
    }
    fn osc_dispatch(&mut self, params: &[&[u8]], bel: bool) {
        // only a terminated OSC counts (BEL or ST); one cut off by CAN, SUB
        // or another sequence is abandoned (toe never dispatches it)
        if bel || self.st() {
            self.out += &format!("O{}:{} ", bel as u8, hex(&params.join(&b';')));
        }
    }
    fn hook(&mut self, _p: &Params, inter: &[u8], ignore: bool, c: char) {
        let mut k: Vec<u8> = inter.iter().copied().filter(|b| !(0x3c..=0x3f).contains(b)).collect();
        k.push(c as u8);
        self.dcs = Some((if ignore { "!".into() } else { hex(&k) }, Vec::new()));
    }
    fn put(&mut self, b: u8) {
        if let Some((_, d)) = &mut self.dcs {
            d.push(b);
        }
    }
    fn unhook(&mut self) {
        if let Some((k, d)) = self.dcs.take() {
            if self.st() {
                self.out += &format!("D{}:{} ", k, hex(&d));
            }
        }
    }
}

fn main() {
    let mut all = Vec::new();
    std::io::stdin().read_to_end(&mut all).unwrap();
    let mut at = 0;
    let stdout = std::io::stdout();
    let mut o = stdout.lock();
    let u32at = |a: &[u8], i: usize| u32::from_le_bytes([a[i], a[i + 1], a[i + 2], a[i + 3]]);
    while at + 4 <= all.len() {
        let n = u32at(&all, at) as usize;
        let rec = &all[at + 4..at + 4 + n];
        let mut seed = u32at(&all, at + 4 + n);
        at += 8 + n;
        let _ = &mut seed;
        let mut p: Parser = Parser::new();
        let mut t = T { out: String::new(), dcs: None, cur: 0, next: None };
        // a byte at a time: vte 0.15 drops text after a character split
        // across two reads (advance_partial_utf8 consumes every valid byte
        // it copied but prints only the first character), and the bytes
        // around a string's end must be known. toe is fed in random chunks.
        for i in 0..rec.len() {
            t.cur = rec[i];
            t.next = rec.get(i + 1).copied();
            p.advance(&mut t, &rec[i..i + 1]);
        }
        writeln!(o, "{}", t.out.trim_end()).unwrap();
    }
}
