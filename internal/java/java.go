// Package java prints a Teyru program as the Java source it stands for.
//
// It is the other half of the JDK differential: the compiler's Java semantics
// are checked against javac's answers by compiling one spelling of a program
// with each, so something has to turn the Teyru spelling into Java's. That is
// this package, and what it is worth is exactly what it can translate: a
// Teyru-only feature -- a native property, the Lombok or Spring or Gson shaped
// layers, the parts of the standard library Java has no class of its own for --
// is refused by name, with the reason, rather than translated into something
// that only looks like the same program.
//
// The printer works on the syntax tree the parser produces, before the checker
// has run: what it prints is what the source says, which is what makes the
// comparison with javac a comparison of two implementations of one program
// instead of a comparison of two lowerings of it.
package java

import (
	"fmt"
	"sort"
	"strings"

	"github.com/teyru-lang/Teyru/internal/ast"
	"github.com/teyru-lang/Teyru/internal/source"
	"github.com/teyru-lang/Teyru/internal/util"
)

// DiagCode is the diagnostic every refusal is reported with.
const DiagCode = "TY-INT-0102"

// A Refusal is one Teyru feature the printer cannot express as Java, and why.
// The pair is the point: "cannot translate" without a reason is not a report,
// it is a shrug.
type Refusal struct {
	Pos     source.Pos
	Feature string
	Reason  string
}

// Message is the one-line diagnostic text.
func (r Refusal) Message() string {
	return fmt.Sprintf("cannot emit Java for %s: %s", r.Feature, r.Reason)
}

func (r Refusal) String() string { return r.Pos.String() + ": " + r.Message() }

// A Result is the Java text of a program, together with the names the JDK needs
// to run it and everything that stood in the way.
type Result struct {
	// Text is the Java source. It is only meaningful when Refusals is empty:
	// a program with a refused construct has no Java spelling.
	Text string
	// Entry is the class that holds `main`, which is the class to run.
	Entry string
	// File is the name the source file must have. javac insists a public type
	// lives in a file named after it, so this is the public type's name when
	// there is exactly one.
	File string
	// Refusals lists what could not be translated, in source order.
	Refusals []Refusal
}

// OK reports whether the whole program could be translated.
func (r *Result) OK() bool { return len(r.Refusals) == 0 }

// Translate renders the program's files as one Java compilation unit.
//
// The files are the program's own; the standard library is not among them (it
// is translated by name, through the table below), so the caller passes exactly
// what the program consists of.
func Translate(files []*ast.File) *Result {
	p := &printer{
		out:     &strings.Builder{},
		imports: map[string]bool{},
		decl:    map[string]bool{},
	}
	p.entry, p.fileName = entryOf(files)
	for _, f := range files {
		for _, d := range f.Types {
			p.decl[d.Name] = true
		}
	}
	body := p.capture(func() {
		for _, f := range files {
			p.file(f)
			p.types(f)
		}
	})
	return &Result{
		Text:     strings.TrimRight(p.finish(body), "\n") + "\n",
		Entry:    p.entry,
		File:     p.fileName,
		Refusals: p.refusals,
	}
}

// ---------------------------------------------------------------- the table
//
// Which standard-library class stands for which java.* class is not decided
// here: internal/util/javaname.go holds that mapping, because the code
// generator needs the same one (decision D8: Class.getName reports the JDK's
// name). Everything the mapping lists is translated; everything the standard
// library has that Java does not is in refuseStdlib below and is refused by
// name.
//
// refuseStdlib maps a standard-library class name with no java.* equivalent to
// the reason, which is also the classification the report groups by.
var refuseStdlib = map[string]string{}

func init() {
	// The standard library that Java has no class for, by layer: the reason
	// names the layer, because that is the decision a reader has to make.
	web := "the web framework is Teyru's: java.* has no HttpServer, Router or Application"
	json := "the JSON layer is Teyru's: java.* has no JsonElement, and this is not Gson's API"
	gsonshape := "the Gson-shaped layer is Teyru's, not com.google.gson"
	netshape := "the socket layer is Teyru's: java.net has a different API"
	tlsshape := "the TLS layer is Teyru's: javax.net.ssl has a different API"
	container := "the dependency-injection container is Teyru's: there is no java.* Spring"
	logging := "the logging layer is Teyru's: java.util.logging has a different API"
	reflect := "the reflection layer is Teyru's: java.lang.reflect has a different API"
	streams := "the stream helpers are Teyru's: java.util.stream has a different API"
	utilx := "the class is Teyru's; java.* has a class of the same name but not the same API"
	validation := "the validation layer is Teyru's: java.* has no validation API"
	for _, n := range []string{
		"HttpServer", "Http", "HttpClient", "HttpClientRequest", "HttpClientResponse",
		"HttpParser", "HttpRequest", "HttpResponse", "HttpSession", "HttpStatus",
		"HttpUrl", "Router", "Route", "RouteHandler", "RouteParams", "RouteResponse",
		"RouteScanner", "Application", "ApplicationContext", "StaticFiles", "WebUtil",
		"WebConvert", "WebAdvice", "Handler", "HandlerInterceptor", "MockServer",
		"MultipartFile", "MultipartForm", "ServerTask", "SpringApplication",
		"WebSocketApi", "WebSocketConnection", "WebSocketFrame", "WebSocketScanner",
		"WebSocketSession", "WebSocketSessionText", "WebSocketUpgrade",
		"WebSocketHandler", "Sessions",
	} {
		refuseStdlib[n] = web
	}
	for _, n := range []string{
		"JsonElement", "JsonObject", "JsonArray", "JsonPrimitive", "JsonNull",
		"JsonParser", "JsonReader", "JsonWriter", "JsonMember", "JsonMembers",
		"JsonNumbers", "JsonLazyNumber", "JsonParseException", "JsonSyntaxException",
		"JsonAdapterList", "JsonBinding", "JsonConvert", "JsonFields", "FieldNamingPolicy",
		"JsonReader2", "JsonWriter2", "JsonDeserializer", "JsonSerializer",
		"JsonSerializationContext", "JsonDeserializationContext", "BindingContext",
	} {
		refuseStdlib[n] = json
	}
	for _, n := range []string{"Gson", "GsonBuilder", "AdapterReader", "AdapterWriter", "ReflectReader", "ReflectWriter"} {
		refuseStdlib[n] = gsonshape
	}
	for _, n := range []string{
		"Net", "Socket", "ServerSocket", "SocketInputStream", "SocketOutputStream",
		"SocketException", "SocketTimeoutException", "UnknownHostException",
		"ClientResponseParser",
	} {
		refuseStdlib[n] = netshape
	}
	for _, n := range []string{
		"Tls", "TlsSocket", "TlsServer", "TlsException", "TlsCertificateException",
		"TlsConfigException", "TlsHandshakeException", "TlsHostnameException",
	} {
		refuseStdlib[n] = tlsshape
	}
	for _, n := range []string{
		"BeanDefinition", "BeanRegistry", "BeanScanner", "BeanFactory", "BeanInjector",
		"ReflectFactory", "ReflectInjector", "Singleton", "Component",
	} {
		refuseStdlib[n] = container
	}
	refuseStdlib["Logger"] = logging
	refuseStdlib["Log"] = logging
	/* The three whose signatures differ from the JDK's rather than whose class
	   does: Mac.init takes Key rather than a byte[], and Semaphore.tryAcquire
	   and ReentrantLock.tryLock take milliseconds rather than a TimeUnit --
	   this library has no TimeUnit, as its own concurrency page says. A
	   program naming one of them is refused by name instead of being printed
	   into a program javac rejects for a reason the reader has to reconstruct. */
	timeUnits := "the class is java.util.concurrent's, but this library has no TimeUnit: the timed forms take milliseconds"
	for _, n := range []string{"Semaphore", "ReentrantLock"} {
		refuseStdlib[n] = timeUnits
	}
	refuseStdlib["Mac"] = "javax.crypto.Mac takes a Key here where this library's takes the bytes: there is no Key interface"
	/* RSA's two key classes are the one part of this library's crypto layer
	   that cannot be printed: Java's KeyFactory.generatePublic answers the
	   PublicKey interface and the program casts to RSAPublicKey, while this
	   library's answers the concrete class directly (there is no separate
	   interface to cast from). A printed program would not compile, so the
	   printer says which classes they are instead of producing Java that javac
	   rejects -- and t323_cipher's expectation is still the JDK's own output,
	   from the hand-written reference beside it, the way tests/java-compat
	   works. */
	rsaShape := "this library's RSA key classes are concrete where java.security's are interfaces reached through a cast"
	for _, n := range []string{"RsaPublicKey", "RsaPrivateKey", "KeyFactory"} {
		refuseStdlib[n] = rsaShape
	}
	for _, n := range []string{"Reflect", "Annotation", "Array"} {
		if _, isJava := util.JavaClassOf(n); !isJava {
			refuseStdlib[n] = reflect
		}
	}
	for _, n := range []string{
		"Streams", "StreamImpl", "StreamState", "StreamBox", "StreamBuilder",
		"Iterate", "CollectionSupport", "SetSupport", "ArrayOps", "Cont",
	} {
		refuseStdlib[n] = streams
	}
	for _, n := range []string{
		"Validation", "ValidationException", "TypeMismatchException",
	} {
		refuseStdlib[n] = validation
	}
	/* The data-format readers and writers, the connection pool and ORM, and
	   the HTTP/3 handler interface are Teyru's own APIs: they have the shapes
	   of the libraries they stand in for (RFC 4180, XML 1.0, a JDBC subset)
	   but no java.* class to print. A program naming one is refused by name
	   rather than printed into Java javac cannot find symbols in. */
	datafmt := "the data-format layer is Teyru's: java.* has no CSV, TOML, YAML or XML reader of this shape"
	for _, n := range []string{
		"CsvReader", "CsvWriter", "XmlDocument", "TomlDocument", "YamlDocument",
	} {
		refuseStdlib[n] = datafmt
	}
	dbshape := "the database layer is Teyru's JDBC subset over SQLite: java.sql has different drivers and no ORM"
	for _, n := range []string{"SimplePool", "Migrator", "Table"} {
		refuseStdlib[n] = dbshape
	}
	refuseStdlib["Http3RequestHandler"] = web
	refuseStdlib["Profiler"] = "the CPU sampling profiler is Teyru's diagnostic: java.* has no Profiler class"
	for _, n := range []string{
		"ZipFields", "ZipEntryStream", "Gzip", "ModifiedUtf8", "PosixTz",
		"TzifBlock", "TzifData",
		"TzMath", "TimeMath", "DateFields", "CharSet", "NumberDigits",
		"RegexSyntax", "PatternParser", "LineScanner", "Fs", "PropertiesFile",
		"Properties", "Sha1", "DecimalBig", "HttpSession",
	} {
		if _, isJava := util.JavaClassOf(n); !isJava {
			refuseStdlib[n] = utilx
		}
	}
	for _, n := range []string{
		"HashMapEntrySet", "HashMapIterator", "LinkedHashMapIterator",
		"TreeEntryIterator", "TreeEntrySet", "TreeKeySet", "TreeMapEntry",
		"TreeMapView", "SimpleEntry", "SnapshotEntry", "HashEntry",
		"MapKeyIterator", "MapKeySet", "MapValueIterator", "MapValueListIterator",
		"MapValues", "ArrayListIterator", "LinkedListIterator",
		"LinkedListDescendingIterator", "ArrayDequeIterator",
		"ArrayDequeDescendingIterator", "ListSubList", "ListSubListIterator",
		"SingletonList", "SingletonListIterator", "NCopiesList", "NCopiesIterator",
		"EmptyIterator", "ArrayAsList", "ArrayAsListIterator", "UnmodifiableList",
		"UnmodifiableMap", "UnmodifiableSet", "UnmodifiableCollection",
		"NaturalOrderComparator", "ReverseComparator", "SetEnumeration",
		"SpliteratorIterator", "SpliteratorSink", "IteratorSpliterator",
		"StreamFilterIterator", "StreamMapIterator", "StreamFlatMapIterator",
		"StreamDistinctIterator", "StreamSortedIterator", "StreamPeekIterator",
		"StreamLimitIterator", "StreamSkipIterator", "StreamTakeWhileIterator",
		"StreamDropWhileIterator", "StreamIterateIterator",
		"StreamIterateWhileIterator", "StreamGenerateIterator",
		"StreamConcatIterator", "CollectorChars", "CollectorImpl",
		"MessageElement", "LinkedNode", "MatchState",
	} {
		if _, isJava := util.JavaClassOf(n); !isJava {
			refuseStdlib[n] = utilx
		}
	}
	for _, n := range []string{
		"AverageAccumulator", "DoubleAverageAccumulator", "DoubleAccumulator",
		"IntAccumulator", "LongAccumulator", "IntSummaryStatistics",
		"LongSummaryStatistics", "DoubleSummaryStatistics",
	} {
		refuseStdlib[n] = utilx
	}
	refuseStdlib["IO"] = utilx
}

// annotationReasons classifies the annotations that are Teyru-only. An
// annotation not listed here is printed as written: Java's own (@Override,
// @Deprecated, @SafeVarargs, ...) and the program's own go through unchanged.
var annotationReasons = map[string]string{}

func init() {
	lombok := "Lombok's generated members are a Teyru compatibility layer; write them out as Java"
	for _, n := range []string{
		"Data", "Getter", "Setter", "Builder", "SuperBuilder", "ToString",
		"EqualsAndHashCode", "Value", "NonNull", "AllArgsConstructor",
		"NoArgsConstructor", "RequiredArgsConstructor", "Singular", "Tolerate",
		"SneakyThrows", "Synchronized", "Log", "Slf4j", "CommonsLog", "Log4j",
		"Log4j2", "XSlf4j", "Flogger", "JBossLog", "CustomLog", "UtilityClass",
		"FieldNameConstants", "ExtensionMethod", "Delegate", "Accessors",
		"Cleanup", "StandardException", "Helper", "Since", "Until", "With",
		"PackagePrivate", "NonFinal", "Locked", "Var", "Jacksonized",
		"FieldDefaults", "Include", "Exclude", "OnMethod_", "OnParam_",
	} {
		annotationReasons[n] = lombok
	}
	spring := "the Spring-shaped framework is Teyru's, not a java.* API"
	for _, n := range []string{
		"RestController", "Controller", "Service", "Component", "Repository",
		"Configuration", "Bean", "Autowired", "RequestMapping", "GetMapping",
		"PostMapping", "PutMapping", "DeleteMapping", "PatchMapping", "RequestBody",
		"RequestParam", "RequestHeader", "PathVariable", "Qualifier", "Primary",
		"Profile", "Scope", "PostConstruct", "PreDestroy", "SpringBootApplication",
		"ConfigurationProperties", "ControllerAdvice", "ExceptionHandler",
		"ResponseBody", "CrossOrigin", "WebSocketMapping",
	} {
		annotationReasons[n] = spring
	}
	gson := "the Gson-shaped JSON layer is Teyru's, not com.google.gson's annotations"
	for _, n := range []string{"SerializedName", "Expose", "JsonAdapter"} {
		annotationReasons[n] = gson
	}
	for _, n := range []string{"NotNull", "Min", "Max", "Size", "Pattern", "Email", "Positive"} {
		if _, ok := annotationReasons[n]; !ok {
			annotationReasons[n] = "the validation layer is Teyru's: java.* has no validation API"
		}
	}
	for _, n := range []string{"Table", "Id", "Column"} {
		annotationReasons[n] = "the ORM annotations are Teyru's: java.* has no mapping annotations"
	}
}

// importReasons classifies the imports that bring in a layer Java has no
// equivalent of, so that a program importing one is refused with the layer's
// name rather than with a missing class much later.
var importReasons = map[string]string{}

func init() {
	lombok := "Lombok's generated members are a Teyru compatibility layer; write them out as Java"
	importReasons["lombok"] = lombok
	gson := "the Gson-shaped JSON layer is Teyru's, not com.google.gson"
	importReasons["com.google.gson"] = gson
	importReasons["module"] = "a module import (JEP 511) needs Java 25; the reference JDK here is 21"
}

// pathReason classifies an import path by its first segment.
func pathReason(path string) (string, bool) {
	if r, ok := importReasons[path]; ok {
		return r, true
	}
	if i := strings.IndexByte(path, '.'); i > 0 {
		r, ok := importReasons[path[:i]]
		return r, ok
	}
	return "", false
}

// names returns the keys of a string map, sorted, for a stable report.
func names(m map[string]string) []string {
	out := make([]string, 0, len(m))
	for k := range m {
		out = append(out, k)
	}
	sort.Strings(out)
	return out
}
