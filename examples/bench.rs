// Rust counterparts for the non-reflective workloads in scripts/bench.sh.
struct Cell(i64);

trait Shape {
    fn area(&self) -> i64;
}

struct Rect(i64, i64);
struct Square(i64);

impl Shape for Rect {
    fn area(&self) -> i64 {
        self.0 * self.1
    }
}

impl Shape for Square {
    fn area(&self) -> i64 {
        self.0 * self.0
    }
}

fn fib(n: i64) -> i64 {
    if n < 2 {
        n
    } else {
        fib(n - 1) + fib(n - 2)
    }
}

fn main() {
    let mut args = std::env::args().skip(1);
    let name = args.next().expect("benchmark name");
    let n: i32 = args.next().expect("scale").parse().expect("integer scale");
    let mut total = 0_i64;
    match name.as_str() {
        "bench_alloc" => {
            for i in 0..n {
                let cell = Cell(i.into());
                total += cell.0;
            }
        }
        "bench_escape" => {
            const SIZE: usize = 1024;
            let mut ring: Vec<Option<Box<Cell>>> = (0..SIZE).map(|_| None).collect();
            for i in 0..n {
                let slot = i as usize & (SIZE - 1);
                ring[slot] = Some(Box::new(Cell(i.into())));
                total += ring[slot].as_ref().unwrap().0;
            }
        }
        "bench_fib" => total = fib(n.into()),
        "bench_loop" => {
            let xs: [i32; 1024] = std::array::from_fn(|i| i as i32);
            for _ in 0..n {
                for x in &xs {
                    total += i64::from(x % 7);
                }
            }
        }
        "bench_oop" => {
            let shapes: Vec<Box<dyn Shape>> = (0..1000)
                .map(|i| -> Box<dyn Shape> {
                    if i % 2 == 0 {
                        Box::new(Rect(i, i + 1))
                    } else {
                        Box::new(Square(i))
                    }
                })
                .collect();
            for _ in 0..n {
                for shape in &shapes {
                    total += shape.area();
                }
            }
        }
        "bench_search" => {
            let data = "臺北,東京,".repeat(n as usize);
            let mut units = 0;
            let mut start = 0;
            for (at, _) in data.match_indices(',') {
                units += data[start..at].encode_utf16().count() as i64;
                total += units;
                units += 1;
                start = at + 1;
            }
            let mut end = data.len();
            units = data.encode_utf16().count() as i64;
            for (at, _) in data.rmatch_indices(',') {
                units -= data[at..end].encode_utf16().count() as i64;
                total += units;
                end = at;
            }
        }
        "bench_string" => {
            let base = "teyru";
            for i in 0..n {
                let s = format!("{base}-{i}");
                total += s.len() as i64;
            }
        }
        "bench_string_cjk" => {
            let base = "中文";
            let suffix = "\u{1f600}";
            for i in 0..n {
                let s = format!("{base}-{i}{suffix}");
                total += s.encode_utf16().count() as i64;
            }
            let mut text = String::new();
            for _ in 0..1000 {
                text.push_str(base);
            }
            let walked = text.encode_utf16().filter(|&c| c == '中' as u16).count();
            let sliced = text.encode_utf16().skip(1).take(4).count();
            println!("concat={total} walked={walked} sliced={sliced}");
            return;
        }
        _ => panic!("no Rust counterpart for {name}"),
    }
    println!("{total}");
}
