# Teyru

[繁體中文](README.md) · [简体中文](README.zh-CN.md) · [English](README.en.md) · **日本語**

**Java の形で書いて、ネイティブ実行ファイルにコンパイルする。**

JVM なし、バイトコードなし、JAR なし、JDK なし。標準ライブラリは Teyru 自身で書いている。コンパイラは Go
で書き、標準ライブラリだけを使う。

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

## 2 つのバックエンド

| | |
|---|---|
| `teyru build`（デフォルト） | C を生成し、clang または gcc に渡す。標準ライブラリ全体がこの経路で検証されている |
| `teyru build --backend=llvm` | **自分で LLVM IR を生成する**。プログラムは C を通らない。clang はアセンブルとリンクだけを担当する。現在は言語の大部分をカバーし、残りは `TY-INT-` 診断で**明示的に拒否**され、C バックエンドへはフォールバックしない。コンパイルできるのは linux/amd64 だけで、それ以外のターゲットは `TY-INT-0101` で拒否する |

## プラットフォーム

「ビルドできる」と「実行できる」は別の問題で、証拠も違う。だから 2 列に分けている：

| ターゲット | ビルド | 実行 |
|---|---|---|
| linux/amd64 | ✅ | ✅ ネイティブ。テスト一式はここで走る（`go test ./...`、`TEYRU=<コンパイラ> sh tests/run.sh`） |
| windows/amd64 | ✅ `x86_64-w64-mingw32-gcc` によるクロスコンパイル。**ただし TLS に到達するプログラムは除く**（mingw-w64 に OpenSSL がない）。それらは名前付きの拒否である | ✅ Wine 上で実行。2026-10-20 に `tests/programs` の **318 本**を計測：**302 本が出力（stdout、stderr、終了コード）バイト単位で同一**、**11 本は TLS に到達するためリンクできず（名前付きの拒否）**、**4 本は Windows に ucontext がなく仮想スレッドを使えないためスキップ**、**1 本（`t99_file_shell_meta`）は NTFS がそのファイル名を許さないためスキップ**——**不一致 0 本**。`-O1` でビルドし、`TEYRU_RUNNER=wine` で実行した |
| linux/arm64 | ✅ arm64 sysroot を指すコンパイラが必要（`CC=aarch64-linux-gnu-gcc` ＋ `QEMU_LD_PREFIX`、手順は `AGENTS.md` §10 に記載） | ✅ qemu 上で実行：一式 **250 項目すべて合格、不一致 0 項目**（222 本のプログラム＋3 パッケージ＋23 診断＋2 ネイティブ）、2026-09-17 に計測 |
| darwin/amd64、darwin/arm64 | ✅ `--cc <zig cc -target <arch>-macos>` を使用（`resolveTarget` が見ているのは、今回実際に使うあのコンパイラ） | ❌ ここに macOS はない：**一行もプログラムがその上で実行されたことはない**。到達点は「コンパイルしてリンクする」まで |

ビルドの列で計測したのは 8 本の代表的なプログラム——sealed switch（`t84_sealed_switch`）、arrow blocks
（`t133_arrow_blocks`）、リフレクション（`t146_reflect`）、スレッド（`t159_threads`）、タイムゾーン
（`t188_timezone`）、Spring 形のレイヤー（`t102_web`）、TLS（`t163_https_roundtrip`）、Gson（`t101_gson`）——
をそれぞれ `teyru build --no-lto --target <os>/<arch>` で 4 つの到達可能なターゲット向けにコンパイルした。
**上の表の各行の証拠は、そのとき実際に計測したもの**（linux/amd64 はテスト一式、arm64 は qemu 下で一式、
windows は Wine 下で 302 本）であり、クロスコンパイルのプローブ 1 回分の比率ではない。以前ここに
書かれていた「40 回のうち 12 回成功」は arm64 sysroot と macOS SDK のどちらもまだ準備できていなかった頃の
古いプローブで、両者は同じことではない。arm64 を計測した後は、それを現状として残すのではなく削除すべきだった。

**4 つのターゲットすべてでコンパイルできるが、このマシンで実行できるのはそのうち 3 つだけである。** macOS への
クロスコンパイルには SDK が必要で、それはこのマシンにはない。macOS の欄は「ビルドはできるが、**誰も実行した
ことがない**」であって、「ビルドはできるがテストしていない」ではない。実際に検証されたのは 3 つ：linux/amd64
はネイティブでテスト一式、linux/arm64 は qemu 下で一式（別途インストールした arm64 sysroot が必要）、
windows/amd64 は Wine 下（上述の 302 本）。

実行時はプラットフォーム依存を `internal/runtime/src/tyrt_plat.h` の背後に集約している（POSIX と Windows で
1 つずつ）。`--target <os>/<arch>` がコンパイラ、フラグ、出力ファイル名を選ぶ。TLS は実行時に外部ライブラリ
（OpenSSL）をリンクする唯一の部分である：それ自体が 1 つのファイルで、プログラムの**到達可能なコード**が
そこに到達する場合にだけコンパイル・リンクされ、OpenSSL を持たないターゲット（windows、macOS）では**名前を
挙げて拒否**する——出力ファイルを書き出す前であり、リンク段階での失敗ではない。「到達可能」とは**プログラム
自身のコードがどこまで届くか**を指し、リフレクションの表は含まない：リフレクションの経路は生成された C の
中にマーカーを持ち、到達可能性解析は 2 回走る。1 回はリフレクションの参照を追い（vtable の剪定が求めるのは
その回）、もう 1 回は追わない（TLS のリンク判断が読むのは後者）。だからリフレクションだけを使い TLS に
触れないプログラムは OpenSSL を**リンクしない**——`tests/programs/t241_reflect_tls_unlinked` と
`link_test.go` の `TestTLSReachability` がこの欄を見張っている。リフレクションが実行時に実際に TLS の
メソッドを呼んだとき、得られるのは実行時の weak stub による名前付きの失敗であって、NULL へのジャンプではない。

CI は `main` への push と PR のたびに `go build`、`go vet`、`go test` 一式を実行します
（`.github/workflows/ci.yml`）。`CC=gcc` の脚と JDK 差分は `make ci` にあり、いまはリリース時
（`release.yml`）にだけ自動で走ります。この表の各行は今もこの 1 台の linux/amd64 マシンで
出したもので、CI が守るのは「静かに退步しないこと」であって、
「すべてのプラットフォームを測ったこと」ではありません。

## 標準ライブラリ

* **コレクションとユーティリティ**：`List`／`Set`／`Map`／`Deque` とその実装、`Arrays`、`Collections`、
  `Comparator`、`Optional`、`UUID`、`StringBuilder`、`Stream`、`java.util.function`。
* **文字列と時間**：`String` の完全なインターフェース、`String.format`、`java.util.regex`、
  `LocalDate` ファミリと**タイムゾーン**（`ZoneId`／`ZoneOffset`／`ZoneRules`／`ZonedDateTime`、
  ホスト自身の IANA tzdata を読む。純粋な Teyru。tzdata のないホストでは名前を挙げて拒否）、
  `Scanner`、`java.io` のバッファ付き・バイナリデータストリーム（Java の modified UTF-8 を含む）、`HexFormat`。
* **JSON**：`JsonElement` ツリー、パースと出力、そして Gson 形のバインディング——`Gson`、`GsonBuilder`
  （`serializeNulls`／`setPrettyPrinting`／`setLenient`／フィールド命名戦略／修飾子の除外）、
  `@Expose`／`@Since`／`@Until`／`@SerializedName`／`@JsonAdapter`、
  `JsonSerializer`／`JsonDeserializer`、ストリーミング `JsonReader`／`JsonWriter`。コンテナは**宣言された
  要素型**に従ってオブジェクトをバインドする。配列も含む。
* **Web**：HTTP/1.1 サーバー（keep-alive、chunked、cookie、フォーム、multipart、gzip、
  および `ssl(cert, key)` の TLS）、WebSocket（RFC 6455）、HTTP クライアント（`https://` を含む）、
  HTTP/2（多重化クライアントとサーバー、h2c と TLS ALPN `h2`、`WINDOW_UPDATE` でウィンドウを補充；
  ボディは丸ごとメモリにバッファされ、`PUSH_PROMISE` は名前付きで拒否）、HTTP/3（RFC 9114 のフレーミングと
  QPACK を、dlopen で ngtcp2 に結んだ QUIC の上で；session resumption／0-RTT と client migration は配線済みだが、
  client cert は行われず、trust certificate path を渡さない限り相手を検証しない）、SSE
  （`EventSource` クライアントと `SseServer`。`retry:` は解析されて運ばれ、再接続は呼び出し側のループ）、
  そして Spring Boot 形のコンテナ——`@RestController`、
  `@RequestMapping` ファミリ、`@RequestBody`／`@PathVariable`／`@RequestParam`、
  `@ConfigurationProperties`、`@Profile`、`@PreDestroy`、`@ControllerAdvice` ＋
  `@ExceptionHandler`、`HandlerInterceptor`、静的ファイル、CORS、`ResponseEntity`、
  `MockServer`、セッションとタイムアウト、バリデーションアノテーション。
* **並行処理**：本物の OS スレッド（`Thread`、`Runnable`、本物の `synchronized`、
  `Object.wait`／`notify`、`interrupt`、daemon、`ThreadLocal`）、**仮想スレッド**
  （`Thread.startVirtualThread`／`Thread.ofVirtual()`、ucontext 上の M:N。Windows では
  名前付きの例外で拒否）、そして `java.util.concurrent` の形——`Executors`、
  `ExecutorService`、`Future`、`Callable`、`CompletableFuture`、`CountDownLatch`、
  `Semaphore`、`CyclicBarrier`、`ReentrantLock`、`ReentrantReadWriteLock`、`Exchanger`、
  `AtomicInteger`／`AtomicLong`、`ConcurrentHashMap`、`ForkJoinPool`／`ForkJoinTask`／
  `RecursiveTask`／`RecursiveAction`（per-worker deque。引数なしコンストラクタと common pool は
  固定で 2 個の daemon ワーカー）。`parallel()`／`parallelStream()` の終端操作のうち common pool に
  ディスパッチするのは `forEach`、`count`、`reduce`、`collect`、`toList` の 5 つだけで、
  `forEachOrdered` は出現順を保って sequential のままであり、無制限のソースに対する終端操作は名前付きで拒否される。
* **暗号**：`MessageDigest`（MD5、SHA-1／224／256／384／512）、`SecureRandom`（OS の
  CSPRNG）、`Mac`（HMAC）、`Cipher`（ECB／CBC／CTR／GCM の AES-128／192／256、RSA
  PKCS#1 v1.5）、`Signature`（RSA 署名と検証）、`KeyFactory`（X.509／PKCS#8 DER）、SHA-3
  （SHA3-224／256／384／512）、X.509 の解析（`CertificateFactory`／`X509Certificate`。RSA 証明書のみ；
  `verify` は SHA256withRSA のみを受け付け、`validateChain` は単純なチェーン檢查である——各リンクの
  署名と有効期間を検証し、終端は anchor のバイトコピーであること。PKIX のパス構築ではなく、
  revocation も name constraints もない）、`KeyStore`（JKS と PKCS12）。すべて Teyru で
  書き、OpenSSL にはリンクしない。
* **I/O**：同期の `Socket`／`ServerSocket` と TLS、`java.nio` の heap `ByteBuffer`、非ブロッキングの
  `SocketChannel`／`ServerSocketChannel`／`DatagramChannel` と `Selector`、`FileChannel`
（位置指定の読み書きと `transferTo`。`tryLock` は取得できなければ null を返し、`lock` は名前付きで拒否）、
  そして非同期チャネル（`AsynchronousSocketChannel`／`AsynchronousFileChannel`。pool スレッド上の
  ブロッキング操作）。
* **子プロセス**：`ProcessBuilder`／`Process`（三つのストリーム、作業ディレクトリ、環境、
  終了コード、`destroy`）。
* **データ**：`java.sql` のサブセット（SQLite 専用、`jdbc:sqlite:`。他の URL は名前付きで拒否）、
  `SimplePool`／`DataSource` 接続プール、`Migrator` マイグレーションランナー、さらにその上の
  アノテーション駆動の ORM（`@Table`／`@Id`／`@Column`。単一の整数 `@Id`、relations なし）。
* **データ形式とロケール**：CSV（`CsvReader`／`CsvWriter`、RFC 4180）、TOML 1.0（`TomlDocument`）、
  XML 1.0（`XmlDocument`。`DOCTYPE` は名前付きの拒否——内部 DTD は実体を再定義でき、
  それが XXE の穴だから）、YAML 1.2（`YamlDocument`。アンカー・エイリアス・タグは名前付きの拒否）、
  そして `Locale` と `DateFormatSymbols` が各ロケールの実際の数値・通貨・日付パターンと名前を
  持ちます（OpenJDK 21 から読み出し）。6 つの標準 `Charset`（UTF-8／US-ASCII／ISO-8859-1／
  UTF-16／BE／LE）、`Date`／`Calendar`／`GregorianCalendar`、`Collator`、`BreakIterator`
  （簡略版 UAX #29）、`ResourceBundle`（`.properties` のみ、作業ディレクトリを検索）。
* **その他**：`CRC32`、`Adler32`、deflate／inflate と gzip、`BigInteger`／`BigDecimal`、
  リフレクション（`java.lang.reflect` の形、アノテーションのメタデータを含む）、
  `java.util.logging` 形のログ。

## ツール

ツールはプラグインではなく、同じ `teyru` の中にあります（下の 4 項目のほかに `emit`／
`emit-llvm`／`emit-java`、`get`、`mod init`／`mod tidy`、`version` も同じバイナリにあります）。

| ツール | すること |
|---|---|
| `teyru fmt [-w]` | 固定スタイルで整形。冪等で、コメントは 1 バイトも変えず、整形の前後で出力は同じ |
| `teyru lsp` | stdin/stdout 上の言語サーバー：`TY-*` 診断と同一ファイル内の定義ジャンプ |
| `teyru test` | `@Test`／`@BeforeEach`／`Assert`、終了コード 0／1／2。各テストの stdout は捕捉され、タイムアウトは固まったテストを名指しし、`-run`／`-tag` で選択、`@Disabled` でスキップ。パッケージ自身の `main` は呼ばれない。テストの書き方は「テスト規範」へ |
| `teyru build -g` | 生成される C に `#line` が入り、DWARF が `.teyru` を指す。`-g` なしの出力はバイト単位で不変 |

CI は push と PR のたびに `go build`、`go vet`、`go test` 一式を実行します。`CC=gcc` の脚と
JDK 差分は `make ci` にあり、自動で走るのはリリース時（`release.yml`）だけです。詳細は
<https://docs.teyru.dev/en/docs/tooling>。

## 計測

完全な表は <https://docs.teyru.dev> にあります。方法は `RUNS=5 sh scripts/bench.sh`（5 回の
最良、**プロセス起動を含むプログラム全体の wall clock**、`-O2`）で、両側に**同じ規模の引数**を
渡し、同じマシンで HotSpot（OpenJDK 21、既定のフラグ）と比べます。スクリプトはどの木をどのマシンで
測ったか、2 つの表に入るときと出るときの負荷平均を自分で出力します。以下は **2026-12-11**、
`nobara-pc`（Ryzen 7 5700X、16 スレッド、clang 22.1.8）、コンパイラは `5e140d7` の 1 回の実行で、
表に入るときの 1 分負荷は 2.06、出るときは 3.02 でした。

**短い規模**（各プログラムの既定の規模。この数字の大半は JVM の起動なので、起動と小さな
プログラムについての話であり、**スループットではありません**）：

| プログラム | Teyru | Java | Teyru／Java |
|---|---|---|---|
| `bench_alloc` | 0.1676 s | 0.1834 s | 1.09 倍速い |
| `bench_escape` | 0.2541 s | 0.2477 s | Java が 3% 速い |
| `bench_fib` | 0.1598 s | 0.1795 s | 1.12 倍速い |
| `bench_invoke` | 0.4030 s | 0.4099 s | 1.02 倍速い |
| `bench_loop` | 0.1775 s | 0.2018 s | 1.14 倍速い |
| `bench_oop` | 0.1606 s | 0.1818 s | 1.13 倍速い |
| `bench_string` | 0.1638 s | 0.2328 s | **1.42 倍速い** |
| `bench_string_cjk` | 0.1609 s | 0.2341 s | **1.45 倍速い** |

**長い規模**（各行とも数百ミリ秒以上。JVM が温まった後の、プログラムそのものの答え）：

| 長い規模 | Teyru | Java | どちらが速い | ピーク RSS（Teyru） |
|---|---|---|---|---|
| `bench_alloc`（8 億回の割り当て） | 0.6803 s | 0.3627 s | **Java が 1.9 倍**（下記） | 2,324 kB |
| `bench_escape` | 0.3443 s | 0.3001 s | **Java が 1.15 倍** | 6,552 kB |
| `bench_fib`（fib(44)） | 2.2893 s | 1.9563 s | Java が 1.17 倍（この負荷下） | 2,072 kB |
| `bench_invoke`（2 億回のリフレクション呼び出し） | 2.6086 s | 2.0408 s | **Java が 1.28 倍** | 6,540 kB |
| `bench_loop`（100 万ラウンド） | 1.1978 s | 1.1692 s | ほぼ引き分け（Java が 1.02 倍） | 2,324 kB |
| `bench_oop`（50 万ラウンド） | 0.4413 s | 0.5180 s | **Teyru が 1.17 倍速い** | 2,212 kB |
| `bench_string`（1600 万回の連結） | 0.4197 s | 0.4331 s | **Teyru が 1.03 倍速い** | 6,592 kB |
| `bench_string_cjk`（400 万回） | 0.2737 s | 0.3067 s | **Teyru が 1.12 倍速い** | 6,836 kB |

**長い規模では、Teyru は今 `bench_oop`・`bench_string`・`bench_string_cjk` で Java に勝ち、
`bench_loop`／`bench_escape`／`bench_fib`／`bench_invoke` ではほぼ互角で（この負荷下では
Java が 2–28% 前）、`bench_alloc` だけが遅れています（Java が 1.9 倍。Java のループは閉形式で
スカラー置換されており、こちらは引き上げられたストアをまだ実行しています）。** 短い規模が
逆に見えるのは、その数字の大半が JVM の起動（このマシンで約 22 ms 対 2.3 ms）だからで、
起動の差であってスループットの差ではありません。

**この版の長い規模の数字は 2026-09-17 の組よりずっと悪く、その理由は意図して選んだ正しさ
です。** その組（`130565a`）は `bench_alloc` 1.398 s、`bench_oop` 1.002 s、`bench_invoke`
4.066 s、`bench_loop` 1.134 s でしたが、今日は 0.6803／0.4413／2.6086／1.1978 です。差は正確な GC の
根から来ています。割り当てを行える関数は自分のフレームをコレクタに登録し（frame map）、
**フレームを持つ関数はインライン化できません**——フレームのアドレスが地図の一部で、インライン
化された写しは他人のフレームを指してしまうからです。`bench_alloc` の内側のループは毎回
`new Cell(i)` と `Cell.value()` を呼びます。その 2 つの小さなメソッドは以前 clang が
インライン化していましたが、今は本物の呼び出しです。`TEYRU_NO_FRAME_MAPS=1`（計測用の
スイッチで、出荷できる設定ではありません）は同じ木で 1.39 s を測ります。これが地図のない版
です。直した部分：C のプリミティブへのポインタと、フレームに置かれたオブジェクトへのポインタは
登録しなくなり、`bench_loop` は 2.91 s から 2.02 s に戻りました。その後、leaf／factory／
caller-rooted のフレーム消去と有界ループの safepoint 消去が入りました。今は `bench_loop` が
互角になり、`bench_oop` は逆転しています。

**`bench_string` はむしろ速くなりました**：0.750 s → 0.524 s。連結の連鎖は今、全体の長さを
一度計算して 1 つのバッファを埋めます（`ty_str_concatN`）。`+` ごとに中間文字列を作りません。
`bench_string_cjk` は 0.30 s から 0.178 s へ、同じ変更によるものです。1 回の割り当てで連結する
（`ty_str_concatV`）ことで、長い規模のこの行は今回の実行で Java を追い越しています
（0.4197 s 対 0.4331 s）。

**`bench_alloc` の行はコレクタとは関係ありません。** `TEYRU_GCTRACE=1` は 8 億回の割り当てで
**収集 0 回**を報告します。エスケープ解析が `Cell` をスタックに置くので、この行が測っているのは
呼び出しとループであり、アロケータでも GC でもありません。

**プログラムではない 3 行**：起動 100 回で 0.2296 s 対 2.2038 s（**9.60 倍**）、hello の
実行ファイルは **101,656 バイト**（`-O2`）、ピーク RSS は 2,280 kB 対 43,344 kB（**19.0 倍少ない**）。
メモリの行は 5 回のうち**最大**を取ります。最小はその回がヒープに触れなかったことを映している
だけで、プログラムが少なくて済むわけではありません。

## インストールとビルド

```sh
go install github.com/teyru-lang/Teyru/cmd/teyru@latest     # またはソースから：
git clone --recurse-submodules https://github.com/teyru-lang/Teyru
cd Teyru
make build     # 產生 ./teyru
make test      # 單元 + 端到端（需要 clang 或 gcc）
```

`tests/` は submodule だが、**今はそれ自体で実行できる**：`TEYRU=<コンパイラ> sh tests/run.sh` は Go も
コンパイラのソースツリーも必要としない。`--recurse-submodules` を忘れた場合、`make test` ははっきりそう言うのであって、
テストをゼロ件、黙って流すことはない。

## ドキュメント

完全なドキュメントは **<https://docs.teyru.dev>** にある：言語リファレンス、診断コード、Lombok 互換レイヤー、
JSON バインディング、Web フレームワーク、モジュールシステム、ネイティブ相互運用、アーキテクチャ。ソースは
[`teyru-lang/docs`](https://github.com/teyru-lang/docs)（fumadocs、3 つのロケール：繁體中文
がデフォルトで、ほかに簡体字中国語と英語。3 つのロケールのページ内容は一致していなければならない）。この
README 自体にも 4 つの言語がある：繁體中文（本ファイル、正本）、[简体中文](README.zh-CN.md)、
[English](README.en.md)、[日本語](README.ja.md)。正本を変えたら残りの 3 つも同期させること。数字、パス、
コードブロックはそのまま写し、翻訳するのは散文だけである。

GitHub 上の**コードの着色と言語統計は別物**で、`.gitattributes` はその二つを分けて扱う。着色：
`*.teyru` は `linguist-language=Java` で Java の文法に渡して描く（両者の構文は十分近く、読める）；
統計：同じファイル群を `linguist-detectable=false` で除外するので、Teyru のソースが Java として
数えられることはない。`*.java.ref`（これは仕様である——`.expected` は javac の出力から生成される）と
`*.expected`（テストデータ）も集計対象外とした。それ以前は「Java」がこのリポジトリで最大の言語だったが、
それはほとんど存在していなかった。はっきり言っておくと、統計に**Teyru の項目はまだ現れない**：
Linguist は自分が知っている言語しか集計しないので、言語自体と `teyru-lang/editors` の文法が上流に
取り込まれて初めて現れる（それはメンテナの判断であり、agent が代わりに送るものではない）。同じ理由で、
GitHub の Markdown のコードブロックに `teyru` という言語タグを書いても**着色されない**——そちらの
着色は Linguist の言語表を読み、`.gitattributes` は見ない。着色されるのはファイル自体だけである。

## この組織のほかのリポジトリ

| リポジトリ | 内容 |
|---|---|
| [`teyru-lang/tests`](https://github.com/teyru-lang/tests) | エンドツーエンドのテストデータ。本リポジトリでは submodule として `tests/` に置いている；`run.sh` により単体で実行できる |
| [`teyru-lang/docs`](https://github.com/teyru-lang/docs) | ドキュメントサイト（<https://docs.teyru.dev>） |
| [`teyru-lang/editors`](https://github.com/teyru-lang/editors) | VS Code／Zed／JetBrains IDEA 拡張、tree-sitter 文法 |
| [`teyru-lang/website`](https://github.com/teyru-lang/website) | 公式サイトのソース（<https://teyru.dev>） |

コントリビュートの前に [`AGENTS.md`](AGENTS.md) を読むこと：コードスタイル、テスト規範、ドキュメント規範、
送信前チェックリストはすべてそこにある。`AGENTS.md` §10 は**既知の制限**で、まだ実装していないものと、まだ
退行しているものを含む——正直な状態を知りたいならそこを見ること。

ライセンスは [LICENSE](LICENSE) と [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) を参照。
