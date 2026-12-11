# Teyru

[繁體中文](README.md) · [简体中文](README.zh-CN.md) · **English** · [日本語](README.ja.md)

**Write in the shape of Java, compile to a native executable.**

No JVM, no bytecode, no JAR, no JDK, and the standard library is written in Teyru itself. The
compiler is written in Go and uses only the standard library.

```teyru
class Main {
  public static void main(String[] args) {
    System.out.println("hello, Teyru")
  }
}
```

```sh
go install github.com/teyru-lang/Teyru/cmd/teyru@latest
teyru run hello.teyru
```

## Two back ends

| | |
|---|---|
| `teyru build` (default) | Emits C and hands it to clang or gcc. The entire standard library is validated on this path |
| `teyru build --backend=llvm` | **Generates LLVM IR itself**; the program never passes through C, and clang only assembles and links. It currently covers a large part of the language, and the rest is **explicitly rejected** with `TY-INT-` diagnostics rather than falling back to the C back end. It compiles linux/amd64 only; other targets are rejected with `TY-INT-0101` |

## Platforms

"It compiles" and "it runs" are two different questions with two different kinds of evidence, so
they get two columns:

| Target | Build | Run |
|---|---|---|
| linux/amd64 | ✅ | ✅ native; the whole test suite runs here (`go test ./...`, `TEYRU=<compiler> sh tests/run.sh`) |
| windows/amd64 | ✅ cross-compiled with `x86_64-w64-mingw32-gcc`; **except programs that touch TLS**, which are named rejections (mingw-w64 has no OpenSSL) | ✅ runs under Wine; measured 2026-10-20 over the **318** programs in `tests/programs`: **302 produce byte-for-byte identical output (stdout, stderr, exit code)**, **11 touch TLS and cannot be linked (refused by name)**, **4 skip because Windows has no ucontext for virtual threads**, **1 (`t99_file_shell_meta`) is skipped because NTFS cannot hold that file name** — **0 mismatches**. Built at `-O1` and run with `TEYRU_RUNNER=wine` |
| linux/arm64 | ✅ needs a compiler pointed at an arm64 sysroot (`CC=aarch64-linux-gnu-gcc` plus `QEMU_LD_PREFIX`; the recipe is in `AGENTS.md` §10) | ✅ runs under qemu: the whole suite **passes 250 of 250 items, 0 mismatches** (222 programs + 3 packages + 23 diagnostics + 2 native), measured 2026-09-17 |
| darwin/amd64, darwin/arm64 | ✅ with `--cc <zig cc -target <arch>-macos>` (`resolveTarget` now looks at the compiler that will actually be used this time) | ❌ there is no macOS here: **not a single line of any program has ever run on it**, it goes only as far as "compiles and links" |

The build column was measured on eight representative programs — sealed switch (`t84_sealed_switch`),
arrow blocks (`t133_arrow_blocks`), reflection (`t146_reflect`), threads (`t159_threads`), time zones
(`t188_timezone`), the Spring-shaped layer (`t102_web`), TLS (`t163_https_roundtrip`) and Gson
(`t101_gson`) — each built for four reachable targets with `teyru build --no-lto --target <os>/<arch>`.
**The evidence for each row of the table above is what was actually measured in that run** (the full
test suite on linux/amd64, the full suite under qemu on arm64, the 302 programs under Wine on
windows), not a ratio from a cross-compilation probe; the "12 successes out of 40" written here
earlier was an old probe from before the arm64 sysroot and the macOS SDK were ready, and the two are
not the same thing — once arm64 was measured it should have been deleted rather than kept as the
current state.

**All four targets compile, but this machine can run only three of them.** Cross-compiling to macOS
needs an SDK, and it is not on this machine; the macOS cell means "it compiles, **nobody has ever run
it**", not "it compiles but is untested". What has actually been verified is three: linux/amd64 runs
the whole test suite natively, linux/arm64 runs the whole suite under qemu (with an arm64 sysroot
installed on top), and windows/amd64 runs under Wine (the 302 programs above).

At runtime, platform dependencies are collected behind `internal/runtime/src/tyrt_plat.h` (one copy
for POSIX, one for Windows), and `--target <os>/<arch>` picks the compiler, the flags and the output
file name. TLS is the only part of the runtime that links an external library (OpenSSL): it lives in
its own file, it is compiled and linked only when the program's **reachable code** can touch it, and
targets without OpenSSL (windows, macOS) make it a **named rejection** — before any output file is
written, not a link-stage failure. "Reachable" means **where the program's own code can get to**;
reflection tables do not count: the reflection path carries a marker in the generated C, and
reachability is analysed twice, once following reflection references (that is the pass vtable
trimming needs) and once without (the TLS link decision reads the latter). So a program that only
reflects and never touches TLS does **not** link OpenSSL — `tests/programs/t241_reflect_tls_unlinked`
and `TestTLSReachability` in `link_test.go` guard this cell; when reflection really does call a TLS
method at runtime, what it gets is a named failure from the runtime weak stub, not a jump to NULL.

CI runs `go build`, `go vet` and the whole `go test` suite on every push to `main` and every pull
request (`.github/workflows/ci.yml`). The `CC=gcc` leg and the JDK differential live in `make ci`,
which now runs automatically only at release time (`release.yml`). Every row in this table is still
produced on this one linux/amd64 machine: CI guards against silent regressions, it does not measure
every platform.

## Standard library

* **Collections and utilities**: `List`/`Set`/`Map`/`Deque` and their implementations, `Arrays`,
  `Collections`, `Comparator`, `Optional`, `UUID`, `StringBuilder`, `Stream`, `java.util.function`.
* **Text and time**: the full `String` interface, `String.format`, `java.util.regex`, the
  `LocalDate` family and **time zones** (`ZoneId`/`ZoneOffset`/`ZoneRules`/`ZonedDateTime`, reading
  the host's own IANA tzdata, pure Teyru; a host without tzdata is a named rejection), `Scanner`,
  `java.io` buffered and binary streams (including Java's modified UTF-8), `HexFormat`.
* **JSON**: `JsonElement` trees, parsing and output, plus Gson-shaped binding — `Gson`, `GsonBuilder`
  (`serializeNulls`/`setPrettyPrinting`/`setLenient`/field naming policies/exclusion modifiers),
  `@Expose`/`@Since`/`@Until`/`@SerializedName`/`@JsonAdapter`,
  `JsonSerializer`/`JsonDeserializer`, streaming `JsonReader`/`JsonWriter`. Containers bind objects
  by **declared element type**, arrays included.
* **Web**: HTTP/1.1 server (keep-alive, chunked, cookies, forms, multipart, gzip, and TLS through
  `ssl(cert, key)`), WebSocket (RFC 6455), HTTP client (including `https://`), HTTP/2
  (a multiplexed client and server, h2c and TLS ALPN `h2`, windows replenished by
  `WINDOW_UPDATE`; bodies are buffered whole in memory, `PUSH_PROMISE` is refused by name),
  HTTP/3 (RFC 9114 framing and QPACK over QUIC bound via dlopen to ngtcp2; session
  resumption/0-RTT and client migration are wired, but client certificates are not done and
  the peer is not verified unless a trust certificate path is given), SSE (`EventSource`
  client and `SseServer`; `retry:` is parsed and carried, reconnecting is the caller's loop),
  and a Spring Boot-shaped container — `@RestController`, the `@RequestMapping` family,
  `@RequestBody`/`@PathVariable`/`@RequestParam`, `@ConfigurationProperties`, `@Profile`,
  `@PreDestroy`, `@ControllerAdvice` + `@ExceptionHandler`, `HandlerInterceptor`, static files,
  CORS, `ResponseEntity`, `MockServer`, sessions and timeouts, validation annotations.
* **Concurrency**: real OS threads (`Thread`, `Runnable`, real `synchronized`,
  `Object.wait`/`notify`, `interrupt`, daemons, `ThreadLocal`), **virtual threads**
  (`Thread.startVirtualThread` / `Thread.ofVirtual()`, M:N on ucontext; refused by name on
  Windows), and the shape of `java.util.concurrent` — `Executors`,
  `ExecutorService`, `Future`, `Callable`, `CompletableFuture`, `CountDownLatch`,
  `Semaphore`, `CyclicBarrier`, `ReentrantLock`, `ReentrantReadWriteLock`, `Exchanger`,
  `AtomicInteger`/`AtomicLong`, `ConcurrentHashMap`, `ForkJoinPool`/`ForkJoinTask`/
  `RecursiveTask`/`RecursiveAction` (per-worker deques; the no-argument constructor and the
  common pool are fixed at 2 daemon workers). Only `forEach`, `count`, `reduce`, `collect`
  and `toList` of `parallel()`/`parallelStream()`'s terminal operations dispatch to the
  common pool; `forEachOrdered` stays sequential in encounter order, and an unbounded
  source's terminal operation is refused by name.
* **Cryptography**: `MessageDigest` (MD5, SHA-1/224/256/384/512), `SecureRandom` (the system
  CSPRNG), `Mac` (HMAC), `Cipher` (AES-128/192/256 in ECB/CBC/CTR/GCM, RSA PKCS#1 v1.5),
  `Signature` (RSA signing and verification), `KeyFactory` (X.509/PKCS#8 DER), SHA-3
  (SHA3-224/256/384/512), X.509 parsing (`CertificateFactory`/`X509Certificate`, RSA
  certificates only; `verify` accepts SHA256withRSA only, and `validateChain` is a simple
  chain check -- each link signed and in validity, the terminal a byte copy of an anchor --
  not PKIX path building, with no revocation or name constraints), `KeyStore` (JKS and
  PKCS12) -- all written in Teyru, with no OpenSSL linked.
* **I/O**: the synchronous `Socket`/`ServerSocket` and TLS; `java.nio`'s heap `ByteBuffer`, the
  non-blocking `SocketChannel`/`ServerSocketChannel`/`DatagramChannel` and `Selector`,
  `FileChannel` (positioned read/write and `transferTo`; `tryLock` answers null when not
  acquired, `lock` is refused by name), and the asynchronous channels
  (`AsynchronousSocketChannel`/`AsynchronousFileChannel`, blocking operations on pool threads).
* **Processes**: `ProcessBuilder`/`Process` (three streams, directory, environment, exit status,
  `destroy`).
* **Data**: the `java.sql` subset (SQLite only, `jdbc:sqlite:`; any other URL is refused by
  name), the `SimplePool`/`DataSource` connection pool, the `Migrator` migration runner, and
  the annotation-driven ORM on top of them (`@Table`/`@Id`/`@Column`; one integer `@Id`, no
  relations).
* **Data formats and locales**: CSV (`CsvReader`/`CsvWriter`, RFC 4180), TOML 1.0
  (`TomlDocument`), XML 1.0 (`XmlDocument`; `DOCTYPE` is a named refusal, because an
  internal DTD can redefine entities -- that is the XXE hole), YAML 1.2 (`YamlDocument`;
  anchors, aliases and tags are refused by name), and `Locale` with `DateFormatSymbols`
  carrying each locale's real number, currency and date patterns and names (read out of
  OpenJDK 21), the six standard charsets (`Charset`: UTF-8/US-ASCII/ISO-8859-1/UTF-16/BE/LE),
  `Date`/`Calendar`/`GregorianCalendar`, `Collator`, `BreakIterator` (simplified UAX #29),
  and `ResourceBundle` (`.properties` only, searched in the working directory).
* **Other**: `CRC32`, `Adler32`, deflate/inflate and gzip, `BigInteger`/`BigDecimal`, reflection
  (the shape of `java.lang.reflect`, including annotation metadata), `java.util.logging`-shaped
  logging.

## Tooling

The tools live inside the same `teyru`, not in plugins (besides the four below, `emit`/
`emit-llvm`/`emit-java`, `get`, `mod init`/`mod tidy` and `version` are in the same binary):

| Tool | What it does |
|---|---|
| `teyru fmt [-w]` | Formats in the canonical style; idempotent, comments preserved byte for byte, same program output before and after |
| `teyru lsp` | A language server on stdin/stdout: `TY-*` diagnostics and same-file go-to-definition |
| `teyru test` | `@Test` / `@BeforeEach` / `Assert`; exit code 0/1/2; each test's stdout is captured, a timeout names the hung test, `-run`/`-tag` select, `@Disabled` skips; the package's own `main` is not called. Writing tests: the testing standard |
| `teyru build -g` | The generated C carries `#line` and DWARF points back at the `.teyru`; without `-g` the output is byte-identical |

CI runs `go build`, `go vet` and the whole `go test` suite on every push and pull request; the
`CC=gcc` leg and the JDK differential live in `make ci`, which runs automatically only at release
time (`release.yml`). Details in <https://docs.teyru.dev/en/docs/tooling>.

## Measurements

The full table is at <https://docs.teyru.dev>; the method is `RUNS=5 sh scripts/bench.sh` (best of
five, **whole-program wall clock including process startup**, `-O2`), both sides get **the same
scale parameter**, and the comparison is against HotSpot (OpenJDK 21, default flags) on the same
machine. The script prints which tree it measured, on which machine, and the load averages on
entering and leaving each table. This is one run from **2026-12-11** on `nobara-pc` (Ryzen 7 5700X,
16 threads, clang 22.1.8) with the compiler at `5e140d7`: 1-minute load 2.06 entering, 3.02 leaving.

**Short scale** (each program's own default; the JVM's startup is most of this number, so it is a
statement about startup and small programs, **not throughput**):

| Program | Teyru | Java | Teyru/Java |
|---|---|---|---|
| `bench_alloc` | 0.1676 s | 0.1834 s | 1.09x faster |
| `bench_escape` | 0.2541 s | 0.2477 s | Java 3% faster |
| `bench_fib` | 0.1598 s | 0.1795 s | 1.12x faster |
| `bench_invoke` | 0.4030 s | 0.4099 s | 1.02x faster |
| `bench_loop` | 0.1775 s | 0.2018 s | 1.14x faster |
| `bench_oop` | 0.1606 s | 0.1818 s | 1.13x faster |
| `bench_string` | 0.1638 s | 0.2328 s | **1.42x faster** |
| `bench_string_cjk` | 0.1609 s | 0.2341 s | **1.45x faster** |

**Long scale** (every row at least a few hundred milliseconds; the JVM is warm, so the answer is
about the program):

| Long scale | Teyru | Java | Who wins | Peak RSS (Teyru) |
|---|---|---|---|---|
| `bench_alloc` (800M allocations) | 0.6803 s | 0.3627 s | **Java 1.9x** (below) | 2,324 kB |
| `bench_escape` | 0.3443 s | 0.3001 s | **Java 1.15x** | 6,552 kB |
| `bench_fib` (fib(44)) | 2.2893 s | 1.9563 s | Java 1.17x on this loaded run | 2,072 kB |
| `bench_invoke` (200M reflective calls) | 2.6086 s | 2.0408 s | **Java 1.28x** | 6,540 kB |
| `bench_loop` (1M rounds) | 1.1978 s | 1.1692 s | near tie, Java 1.02x | 2,324 kB |
| `bench_oop` (500k rounds) | 0.4413 s | 0.5180 s | **Teyru 1.17x faster** | 2,212 kB |
| `bench_string` (16M concatenations) | 0.4197 s | 0.4331 s | **Teyru 1.03x faster** | 6,592 kB |
| `bench_string_cjk` (4M) | 0.2737 s | 0.3067 s | **Teyru 1.12x faster** | 6,836 kB |

**On the long scale Teyru now wins `bench_oop`, `bench_string` and `bench_string_cjk`, is near
parity on `bench_loop`/`bench_escape`/`bench_fib`/`bench_invoke` (Java ahead by 2–28% on this
loaded run), and still trails on `bench_alloc` (Java 1.9x: its loop is closed-form scalar-replaced,
ours still executes the promoted stores).** The short scale says the opposite because most of that
number is JVM startup (about 22 ms against 2.3 ms on this machine) — a difference in startup, not
in throughput.

**This version's long-run numbers are much worse than the 2026-09-17 set, and the reason is a
correctness trade that was made on purpose.** That set (`130565a`) was `bench_alloc` 1.398 s,
`bench_oop` 1.002 s, `bench_invoke` 4.066 s, `bench_loop` 1.134 s; today they are 0.6803, 0.4413, 2.6086
and 1.1978. The difference is precise GC roots: every function that can allocate registers its frame
with the collector (a frame map), and **a function with a frame cannot be inlined** — its frame
address is part of the map, and an inlined copy would describe somebody else's frame.
`bench_alloc`'s inner loop calls `new Cell(i)` and `Cell.value()` every iteration; those two small
methods used to be inlined by clang and are now real calls. `TEYRU_NO_FRAME_MAPS=1` (a measurement
switch, not a shippable setting) measures 1.39 s on the same tree, which is the version without the
map. What has been fixed: pointers to C primitives and pointers to objects laid out in the frame are
no longer registered, which took `bench_loop` from 2.91 s back to 2.02 s. Since then, leaf/factory/
caller-rooted frame elision and bounded-loop safepoint elision have landed; `bench_loop` is now at
parity and `bench_oop` has reversed.

**`bench_string` got faster instead**: 0.750 s to 0.524 s. A concatenation chain now computes the
total length once and fills one buffer (`ty_str_concatN`) instead of allocating an intermediate
string per `+`; `bench_string_cjk` went from 0.30 s to 0.178 s on the same change. The one-allocation
concatenation (`ty_str_concatV`) now puts the long row ahead of Java on this run (0.4197 s against
0.4331 s).

**The `bench_alloc` row has nothing to do with the collector.** `TEYRU_GCTRACE=1` reports **zero
collections** at 800M allocations: escape analysis keeps `Cell` on the stack, so that row measures
calls and the loop, not the allocator and not the GC.

**The three rows that are not programs**: startup over 100 runs 0.2296 s against 2.2038 s
(**9.60x**); the hello executable **101,656 bytes** (`-O2`); peak RSS 2,280 kB against 43,344 kB
(**19.0x less**). The memory row takes the **largest** of five runs, not the smallest: the smallest
reflects a run that never touched the heap rather than a program that needs less.

## Install and build

```sh
go install github.com/teyru-lang/Teyru/cmd/teyru@latest     # or from source:
git clone --recurse-submodules https://github.com/teyru-lang/Teyru
cd Teyru
make build     # 產生 ./teyru
make test      # 單元 + 端到端（需要 clang 或 gcc）
```

`tests/` is a submodule, and **it runs on its own now**: `TEYRU=<compiler> sh tests/run.sh` needs
neither Go nor the compiler source tree. If you forget `--recurse-submodules`, `make test` says so
outright instead of quietly running zero tests.

## Documentation

The full documentation is at **<https://docs.teyru.dev>**: language reference, diagnostic codes,
Lombok compatibility layer, JSON binding, web framework, module system, native interop,
architecture. The sources are in
[`teyru-lang/docs`](https://github.com/teyru-lang/docs) (fumadocs, three locales: Traditional Chinese
is the default, plus Simplified Chinese and English; page content must be consistent across the three
locales). This README itself also comes in four languages: Traditional Chinese (the canonical file),
[简体中文](README.zh-CN.md), [English](README.en.md) and [日本語](README.ja.md); when the canonical
changes, the other three must be brought in sync, copying numbers, paths and code blocks verbatim and
translating only the prose.

**Syntax colouring and language statistics are two different things on GitHub**, and
`.gitattributes` handles them separately. Colouring: `*.teyru` is handed to the Java grammar with
`linguist-language=Java` (the syntax is close enough to read); statistics: the same files are then
excluded with `linguist-detectable=false`, so Teyru sources are not counted as Java. `*.java.ref`
(that is the spec — `.expected` is generated from javac's output) and `*.expected` (test data) are
marked as not counted too. Before that, "Java" was once the largest language in this repository, and
it barely exists. To be clear, Teyru **still does not appear in the statistics**: Linguist only
counts languages it recognises, so that waits on the language itself and the grammar in
`teyru-lang/editors` being accepted upstream (the maintainer's decision, not something an agent
sends). For the same reason, a `teyru` language tag on a fenced code block in GitHub Markdown
**still gets no colouring** — that highlighting reads Linguist's language table, not
`.gitattributes`; only files themselves get coloured.

## Other repositories in this organisation

| Repository | Contents |
|---|---|
| [`teyru-lang/tests`](https://github.com/teyru-lang/tests) | End-to-end test data, mounted in this repository as the `tests/` submodule; `run.sh` lets it run on its own |
| [`teyru-lang/docs`](https://github.com/teyru-lang/docs) | Documentation site (<https://docs.teyru.dev>) |
| [`teyru-lang/editors`](https://github.com/teyru-lang/editors) | VS Code/Zed/JetBrains IDEA extensions, tree-sitter grammar |
| [`teyru-lang/website`](https://github.com/teyru-lang/website) | Website sources (<https://teyru.dev>) |

Read [`AGENTS.md`](AGENTS.md) before contributing: code style, testing rules, documentation rules and
the pre-submit checklist are all there. `AGENTS.md` §10 is the **known limitations** section,
including what is not implemented yet and what is still regressing — that is where to look for an
honest status.

Licensing is in [LICENSE](LICENSE) and [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
