# Teyru

**繁體中文** · [简体中文](README.zh-CN.md) · [English](README.en.md) · [日本語](README.ja.md)

**以 Java 的形狀寫，編成原生執行檔。**

沒有 JVM、沒有 bytecode、沒有 JAR、沒有 JDK，標準程式庫用 Teyru 自己寫。編譯器用 Go
寫，只用標準函式庫。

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

## 兩個後端

| | |
|---|---|
| `teyru build`（預設） | 產生 C，交給 clang 或 gcc。整個標準程式庫都在這條路上驗證 |
| `teyru build --backend=llvm` | **自己產生 LLVM IR**，程式不經過 C；clang 只負責組譯與連結。目前涵蓋語言的一大部分，其餘用 `TY-INT-` 診斷**明確拒絕**，不會退回 C 後端；它只編 linux/amd64，其他目標以 `TY-INT-0101` 拒絕 |

## 平台

「編得出來」與「跑得起來」是兩個問題，證據也不一樣，所以分兩欄：

| 目標 | 建置 | 執行 |
|---|---|---|
| linux/amd64 | ✅ | ✅ 原生，整套測試都在這裡跑（`go test ./...`、`TEYRU=<編譯器> sh tests/run.sh`） |
| windows/amd64 | ✅ 以 `x86_64-w64-mingw32-gcc` 交叉編譯；**碰得到 TLS 的程式除外**（mingw-w64 沒有 OpenSSL），那些是具名拒絕 | ✅ 在 Wine 下跑，2026-10-20 量 `tests/programs` 的 **318 支**：**302 支輸出（stdout、stderr、結束碼）逐位元組相同**、**11 支碰得到 TLS 而無法連結（具名拒絕）**、**4 支虛擬執行緒因為 Windows 沒有 ucontext 而跳過**、**1 支（`t99_file_shell_meta`）因 NTFS 不能有那種檔名而跳過**——**0 支不符**。整套以 `-O1` 建、以 `TEYRU_RUNNER=wine` 跑 |
| linux/arm64 | ✅ 需一支指向 arm64 sysroot 的編譯器（`CC=aarch64-linux-gnu-gcc` ＋ `QEMU_LD_PREFIX`，做法寫在 `AGENTS.md` §10） | ✅ 在 qemu 下跑：整套 **250 項全過、0 項不符**（222 支程式＋3 個套件＋23 個診斷＋2 個原生），量於 2026-09-17 |
| darwin/amd64、darwin/arm64 | ✅ 以 `--cc <zig cc -target <arch>-macos>`（`resolveTarget` 現在看的是這次真的會用的那支編譯器） | ❌ 這裡沒有 macOS：**沒有任何一行程式在它上面執行過**，只到「編譯並連結」 |

建置那一欄量的是八支代表性程式——sealed switch（`t84_sealed_switch`）、arrow blocks
（`t133_arrow_blocks`）、反射（`t146_reflect`）、執行緒（`t159_threads`）、時區
（`t188_timezone`）、Spring 形狀的那一層（`t102_web`）、TLS（`t163_https_roundtrip`）與
Gson（`t101_gson`）——各以 `teyru build --no-lto --target <os>/<arch>` 編四個可達的目標。
**上表每一列的證據是那一次真正量到的東西**（linux/amd64 整套測試、arm64 在 qemu 下整套、
windows 在 Wine 下 302 支），不是一次跨編譯探針的比例；先前這裡寫過的「40 次裡 12 次成功」
是 arm64 sysroot 與 macOS SDK 都還沒準備好時的舊探針，兩件事都不是同一件事，量到 arm64
之後它就該被刪掉而不是留著當現況。

**四個目標都能編譯，但這台機器只能執行其中三個。** 交叉編譯到 macOS 需要一份 SDK，它不在這台
機器上；macOS 那一格是「編得出來、**沒有任何人跑過**」，不是「編得出來但沒測」。真正被驗證過
的是三個：linux/amd64 原生跑整套測試、linux/arm64 在 qemu 下跑整套（需要另外裝上去的 arm64
sysroot）、windows/amd64 在 Wine 下跑（上面那 302 支）。

執行期把平台相依集中在 `internal/runtime/src/tyrt_plat.h` 後面（POSIX 與 Windows 各一份），
`--target <os>/<arch>` 選擇編譯器、旗標與輸出檔名。TLS 是執行期唯一連結外部函式庫
（OpenSSL）的部分：它自己是一個檔案，只有程式的**可達程式碼**碰得到它時才編譯與連結，而沒有
OpenSSL 的目標（windows、macOS）對它是**指名拒絕**——在寫出任何輸出檔之前，不是連結階段
失敗。「可達」指的是**程式自己的程式碼到得了哪裡**，反射的表格不算：反射那條路徑在產生的 C
裡帶一個標記，可達性分析跑兩次，一次跟著反射的參考（vtable 剪裁要的就是那一次），一次不跟
（TLS 的連結決策讀的是後者）。所以一個只會反射、不碰 TLS 的程式**不連** OpenSSL——
`tests/programs/t241_reflect_tls_unlinked` 與 `link_test.go` 的 `TestTLSReachability`
盯著這一格；反射真的在執行期叫到 TLS 方法時，拿到的是執行期 weak stub 的指名失敗，不是
跳到 NULL。

CI 在每次 push 到 `main` 與每個 PR 上跑 `go build`、`go vet` 與整套 `go test`（`.github/workflows/ci.yml`）。
`CC=gcc` 那條腿與 JDK 差分在 `make ci` 裡，現在只有發佈時（`release.yml`）會自動跑。這份表上的
每一列仍然是在這一台 linux/amd64 機器上跑出來的：CI 守的是「不會悄悄退步」，不是「每個平台都量過」。

## 標準程式庫

* **集合與工具**：`List`／`Set`／`Map`／`Deque` 與其實作、`Arrays`、`Collections`、
  `Comparator`、`Optional`、`UUID`、`StringBuilder`、`Stream`、`java.util.function`。
* **文字與時間**：`String` 的完整介面、`String.format`、`java.util.regex`、
  `LocalDate` 家族與**時區**（`ZoneId`／`ZoneOffset`／`ZoneRules`／`ZonedDateTime`，
  讀主機自己的 IANA tzdata，純 Teyru；沒有 tzdata 的主機是具名拒絕）、
  `Scanner`、`java.io` 的緩衝與二進位資料流（含 Java 的 modified UTF-8）、`HexFormat`。
* **JSON**：`JsonElement` 樹、解析與輸出，以及 Gson 形狀的綁定——`Gson`、`GsonBuilder`
  （`serializeNulls`／`setPrettyPrinting`／`setLenient`／欄位命名策略／排除修飾子）、
  `@Expose`／`@Since`／`@Until`／`@SerializedName`／`@JsonAdapter`、
  `JsonSerializer`／`JsonDeserializer`、串流 `JsonReader`／`JsonWriter`。容器會依**宣告的
  元素型別**綁定物件，包含陣列。
* **Web**：HTTP/1.1 伺服器（keep-alive、chunked、cookie、表單、multipart、gzip，
  以及 `ssl(cert, key)` 的 TLS）、WebSocket（RFC 6455）、HTTP 客戶端（含 `https://`）、
  HTTP/2（多工客戶端與伺服器、h2c 與 TLS ALPN `h2`、窗口靠 `WINDOW_UPDATE` 補回；
  本體整份緩衝在記憶體、`PUSH_PROMISE` 具名拒絕）、HTTP/3（RFC 9114 framing 與 QPACK
  跑在經 dlopen 綁 ngtcp2 的 QUIC 之上；session resumption／0-RTT 與 client migration 已接線，
  但 client cert 不做、未給 trust certificate path 時不驗證 peer）、SSE
  （`EventSource` 客戶端與 `SseServer`；`retry:` 被解析與攜帶，重連是呼叫端的迴圈），
  以及 Spring Boot 形狀的容器——`@RestController`、
  `@RequestMapping` 家族、`@RequestBody`／`@PathVariable`／`@RequestParam`、
  `@ConfigurationProperties`、`@Profile`、`@PreDestroy`、`@ControllerAdvice` ＋
  `@ExceptionHandler`、`HandlerInterceptor`、靜態檔案、CORS、`ResponseEntity`、
  `MockServer`、會話與逾時、驗證註解。
* **並行**：真正的作業系統執行緒（`Thread`、`Runnable`、真正的 `synchronized`、
  `Object.wait`／`notify`、`interrupt`、daemon、`ThreadLocal`），**虛擬執行緒**
  （`Thread.startVirtualThread`／`Thread.ofVirtual()`，ucontext 上的 M:N；Windows
  以具名例外拒絕），以及 `java.util.concurrent` 的形狀——`Executors`、
  `ExecutorService`、`Future`、`Callable`、`CompletableFuture`、`CountDownLatch`、
  `Semaphore`、`CyclicBarrier`、`ReentrantLock`、`ReentrantReadWriteLock`、
  `Exchanger`、`AtomicInteger`／`AtomicLong`、`ConcurrentHashMap`、
  `ForkJoinPool`／`ForkJoinTask`／`RecursiveTask`／`RecursiveAction`（per-worker deque；
  無引數建構子與 common pool 固定是 2 個 worker、daemon）。`parallel()`／
  `parallelStream()` 只有 `forEach`、`count`、`reduce`、`collect`、`toList` 五個終端操作
  會丟到 common pool，`forEachOrdered` 保持順序地 sequential，無界來源的終端操作具名拒絕。
* **密碼學**：`MessageDigest`（MD5、SHA-1／224／256／384／512）、`SecureRandom`（系統
  CSPRNG）、`Mac`（HMAC）、`Cipher`（AES-128／192／256 於 ECB／CBC／CTR／GCM，RSA
  PKCS#1 v1.5）、`Signature`（RSA 簽章與驗證）、`KeyFactory`（X.509／PKCS#8 DER）、
  SHA-3（SHA3-224／256／384／512）、X.509 解析（`CertificateFactory`／`X509Certificate`，
  只認 RSA 憑證；`verify` 只認 SHA256withRSA，`validateChain` 是簡單的鏈檢查——逐鏈驗簽名與
  效期、終端須為 anchor 的位元組複本，不是 PKIX 路徑建構、無 revocation 與 name constraints）、
  `KeyStore`（JKS 與 PKCS12），全部以 Teyru 撰寫、不連結 OpenSSL。
* **I/O**：同步的 `Socket`／`ServerSocket` 與 TLS；`java.nio` 的 heap `ByteBuffer`、非阻塞
  `SocketChannel`／`ServerSocketChannel`／`DatagramChannel` 與 `Selector`、`FileChannel`
（定位讀寫與 `transferTo`；`tryLock` 未取得時回 null、`lock` 具名拒絕）、非同步 channel
  （`AsynchronousSocketChannel`／`AsynchronousFileChannel`，跑在 pool 執行緒上的 blocking 操作）。
* **子行程**：`ProcessBuilder`／`Process`（三個串流、目錄、環境、結束碼、`destroy`）。
* **資料**：`java.sql` 子集（SQLite 專用，`jdbc:sqlite:`；其他 URL 具名拒絕）、
  `SimplePool`／`DataSource` 連線池、`Migrator` migration runner，以及在其上的註解式
  ORM（`@Table`／`@Id`／`@Column`；單一整數 `@Id`、無 relations）。
* **資料格式與地區**：CSV（`CsvReader`／`CsvWriter`，RFC 4180）、TOML 1.0（`TomlDocument`）、
  XML 1.0（`XmlDocument`；`DOCTYPE` 是具名拒絕，因為內部 DTD 可以改寫實體——那是 XXE 的洞）、
  YAML 1.2（`YamlDocument`；錨點、別名與標籤具名拒絕）；`Locale` 與 `DateFormatSymbols`
  帶著每個 locale 真正的數字、貨幣、日期 pattern 與名稱（讀自 OpenJDK 21）、六種標準
  `Charset`（UTF-8／US-ASCII／ISO-8859-1／UTF-16／BE／LE）、`Date`／`Calendar`／
  `GregorianCalendar`、`Collator`、`BreakIterator`（簡化版 UAX #29）、`ResourceBundle`
  （只讀 `.properties`，查工作目錄）。
* **其他**：`CRC32`、`Adler32`、deflate／inflate 與 gzip、`BigInteger`／`BigDecimal`、
  反射（`java.lang.reflect` 的形狀，含註解的中繼資料）、`java.util.logging` 形狀的日誌。

## 工具鏈

工具都在同一支 `teyru` 裡，沒有外掛（下表四項之外，`emit`／`emit-llvm`／`emit-java`、
`get`、`mod init`／`mod tidy` 與 `version` 也在同一支二進位裡）：

| 工具 | 做什麼 |
|---|---|
| `teyru fmt [-w]` | 固定風格格式化；冪等，註解逐字保留，格式化前後輸出相同 |
| `teyru lsp` | stdin/stdout 上的語言伺服器：`TY-*` 診斷與同檔定義跳轉 |
| `teyru test` | `@Test`／`@BeforeEach`／`Assert`，結束碼 0／1／2；每個測試的 stdout 被捕捉、逾時指名卡住的測試、`-run`／`-tag` 選取、`@Disabled`；套件自己的 `main` 不會被呼叫。怎麼寫測試見〈測試規範〉 |
| `teyru build -g` | 產生的 C 帶 `#line`，DWARF 指回 `.teyru`；不加 `-g` 時輸出逐位元組不變 |

CI 在每次 push 與每個 PR 上跑 `go build`、`go vet` 與整套 `go test`；`CC=gcc` 那條腿與
JDK 差分在 `make ci` 裡，只有發佈時（`release.yml`）自動跑。細節見
<https://docs.teyru.dev/docs/tooling>。

## 量測

完整表格在 <https://docs.teyru.dev>，方法是 `RUNS=5 sh scripts/bench.sh`（五次取最佳、**整支
程式的 wall clock、含行程啟動**、`-O2`），兩邊拿到**同一個規模參數**，在同一台機器上與 HotSpot
（OpenJDK 21、預設參數）對照。腳本自己會印出它量在哪棵樹、哪台機器上、以及進入與離開兩組表時的
1／5／15 分鐘負載平均——這台機器是共用的，而一張沒有負載的壁鐘表，沒人分得出它是不是在忙的時候
量的。以下是 **2026-12-11** 在 `nobara-pc`（Ryzen 7 5700X、16 執行緒、clang 22.1.8）上的一次
執行，編譯器取自 `5e140d7`，進入兩組表時 1 分鐘負載 2.06、離開時 3.02。

**短規模**（各程式自己的預設規模；這個數字裡 JVM 的啟動佔掉大半，說明的是啟動與小程式、**不是
吞吐**）：

| 程式 | Teyru | Java | Teyru／Java |
|---|---|---|---|
| `bench_alloc` | 0.1676 s | 0.1834 s | 1.09 倍快 |
| `bench_escape` | 0.2541 s | 0.2477 s | Java 快 3% |
| `bench_fib` | 0.1598 s | 0.1795 s | 1.12 倍快 |
| `bench_invoke` | 0.4030 s | 0.4099 s | 1.02 倍快 |
| `bench_loop` | 0.1775 s | 0.2018 s | 1.14 倍快 |
| `bench_oop` | 0.1606 s | 0.1818 s | 1.13 倍快 |
| `bench_string` | 0.1638 s | 0.2328 s | **1.42 倍快** |
| `bench_string_cjk` | 0.1609 s | 0.2341 s | **1.45 倍快** |

**長規模**（每列至少數百毫秒；JVM 暖機完，答案才是程式的）：

| 長規模 | Teyru | Java | 誰快 | 尖峰 RSS（Teyru） |
|---|---|---|---|---|
| `bench_alloc`（8 億次配置） | 0.6803 s | 0.3627 s | **Java 1.9 倍**（見下） | 2,324 kB |
| `bench_escape` | 0.3443 s | 0.3001 s | **Java 1.15 倍** | 6,552 kB |
| `bench_fib`（fib(44)） | 2.2893 s | 1.9563 s | Java 1.17 倍（這次負載下） | 2,072 kB |
| `bench_invoke`（2 億次反射呼叫） | 2.6086 s | 2.0408 s | **Java 1.28 倍** | 6,540 kB |
| `bench_loop`（100 萬輪） | 1.1978 s | 1.1692 s | 接近打平（Java 1.02 倍） | 2,324 kB |
| `bench_oop`（50 萬輪） | 0.4413 s | 0.5180 s | **Teyru 快 1.17 倍** | 2,212 kB |
| `bench_string`（1600 萬次串接） | 0.4197 s | 0.4331 s | **Teyru 快 1.03 倍** | 6,592 kB |
| `bench_string_cjk`（400 萬次） | 0.2737 s | 0.3067 s | **Teyru 快 1.12 倍** | 6,836 kB |

**長跑上，Teyru 現在在 `bench_oop`、`bench_string`、`bench_string_cjk` 三列贏了 Java，在
`bench_loop`／`bench_escape`／`bench_fib`／`bench_invoke` 四列接近打平（這次負載下 Java 快
2–28%），只在 `bench_alloc` 落後（Java 1.9 倍：它的迴圈是閉式、被標量替換掉的，我們仍在執行已提升的存放）。**
短規模看起來相反，是因為整支程式的時間有很大一部分是 JVM 啟動（同一台機器約 22 ms 對
2.3 ms），那是啟動的差別，不是吞吐的差別。

**這一版的長跑數字比 2026-09-17 那一組差很多，原因是一個刻意換來的正確性。** 那一組（`130565a`）
是 `bench_alloc` 1.398 s、`bench_oop` 1.002 s、`bench_invoke` 4.066 s、`bench_loop` 1.134 s；
今天分別是 0.6803／0.4413／2.6086／1.1978。差別來自精確的 GC 根：每一個會配置的函式都要向收集器登記
自己的框（frame map），而**有框的函式不能被內聯**——它的框位址是那張地圖的一部分，內聯之後
描述的就是別人的框。`bench_alloc` 的內迴圈每一輪都呼叫一次 `new Cell(i)` 與 `Cell.value()`，
那兩個小方法從前被 clang 內聯掉，現在是真正的呼叫。`TEYRU_NO_FRAME_MAPS=1`（量測開關，不是
可以出貨的設定）在同一棵樹上量到 1.39 s，就是沒有地圖的版本。已修掉的部分：原生型別指標與
「指向堆疊物件的指標」不再登記，`bench_loop` 因此從 2.91 s 回到 2.02 s。之後又落了
leaf／factory／caller-rooted 框消去與有界迴圈 safepoint 消去；`bench_loop` 現在打平了，
`bench_oop` 也反了過來。

**`bench_string` 反而變快了**：0.750 s → 0.524 s。串接鏈現在一次算好總長度、配置一個緩衝區
（`ty_str_concatN`），不再每個 `+` 配置一個中間字串；`bench_string_cjk` 從 0.30 s 到 0.178 s，
是同一個改動。新增的一次配置串接（`ty_str_concatV`）讓長規模這一列在這次執行中跑贏 Java
（0.4197 s 對 0.4331 s）。

**`bench_alloc` 那一列與收集器無關。** `TEYRU_GCTRACE=1` 在 8 億次配置下量到**零次收集**：
逃逸分析把 `Cell` 留在堆疊上，所以這一列量到的是呼叫與迴圈，不是配置器，也不是 GC。

**不是程式的三列**：啟動 100 次 0.2296 s 對 2.2038 s（**9.60 倍**）；hello 執行檔 **101,656
位元組**（`-O2`）；尖峰記憶體 2,280 kB 對 43,344 kB（**19.0 倍少**）。記憶體那一列取五次裡
**最大**的一次，不是最小的一次：最小的一次反映的是那一輪沒有把堆積碰進記憶體，不是程式需要的
比較少。

## 安裝與建置

```sh
go install github.com/teyru-lang/Teyru/cmd/teyru@latest     # 或從原始碼：
git clone --recurse-submodules https://github.com/teyru-lang/Teyru
cd Teyru
make build     # 產生 ./teyru
make test      # 單元 + 端到端（需要 clang 或 gcc）
```

`tests/` 是 submodule，而**它現在自己就能跑**：`TEYRU=<編譯器> sh tests/run.sh` 不需要 Go、
不需要編譯器原始碼樹。忘記 `--recurse-submodules` 時 `make test` 會直接說，不會安靜地跑零個
測試。

## 文件

完整文件在 **<https://docs.teyru.dev>**：語言參考、診斷碼、Lombok 相容層、JSON 綁定、
Web 框架、模組系統、原生互通、架構。原始檔在
[`teyru-lang/docs`](https://github.com/teyru-lang/docs)（fumadocs，三個 locale：繁體中文
是預設，另有簡體中文與英文；三個 locale 的頁面內容要一致）。這份 README 本身也有四個語言：
繁體中文（本檔，正本）、[简体中文](README.zh-CN.md)、[English](README.en.md) 與
[日本語](README.ja.md)；改了正本就要把其餘三份同步，數字、路徑與程式碼區塊照抄，只翻散文。

GitHub 上的**程式碼著色與語言統計是兩件事**，`.gitattributes` 分開處理它們。著色：
`*.teyru` 以 `linguist-language=Java` 交給 Java 文法畫（兩者的語法形狀夠近，畫面讀得懂）；
統計：同一批檔案再用 `linguist-detectable=false` 排除，所以 Teyru 的原始碼不會被算成
Java。`*.java.ref`（那是規格——`.expected` 是由 javac 的輸出產生的）與 `*.expected`
（測試資料）也標成不計入。在那之前，「Java」曾經是這個倉庫裡最大的語言，而它幾乎不存在。
要說清楚的是，統計裡**仍然沒有 Teyru 這一項**：Linguist 只統計它認得的語言，要等語言本身
與 `teyru-lang/editors` 那份文法被上游收下（那要由維護者決定，不由 agent 代送）。同樣的
原因，GitHub 的 Markdown 程式碼區塊裡寫 `teyru` 當作語言標記還是**不會著色**——那片著色
走的是 Linguist 的語言表，不吃 `.gitattributes`；被著色的只有檔案本身。

## 這個組織的其他倉庫

| 倉庫 | 內容 |
|---|---|
| [`teyru-lang/tests`](https://github.com/teyru-lang/tests) | 端到端測試資料，本倉庫以 submodule 掛在 `tests/`；`run.sh` 讓它自己就能執行 |
| [`teyru-lang/docs`](https://github.com/teyru-lang/docs) | 文件站（<https://docs.teyru.dev>） |
| [`teyru-lang/editors`](https://github.com/teyru-lang/editors) | VS Code／Zed／JetBrains IDEA 擴充、tree-sitter 文法 |
| [`teyru-lang/website`](https://github.com/teyru-lang/website) | 官網原始檔（<https://teyru.dev>） |

貢獻前請讀 [`AGENTS.md`](AGENTS.md)：程式風格、測試規範、文件規範與送出前檢查清單
都在那裡。`AGENTS.md` §10 是**已知限制**，包括尚未實作與仍在退步的東西——要看誠實的
狀態就看那裡。

授權見 [LICENSE](LICENSE) 與 [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)。
