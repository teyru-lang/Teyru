package teyru_test

import (
	"bufio"
	"bytes"
	"context"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/teyru-lang/Teyru/internal/driver"
	"github.com/teyru-lang/Teyru/internal/java"
)

// This file is the compiler repository's half of the end-to-end suite: it
// drives the same data as teyru-lang/tests, whose run.sh is the other half.
// Everything the two need to agree about -- which cases are known to fail,
// which platforms a case cannot run on, which differences from the JDK are
// allowed -- is read from the same files, in the same way, by both.

// ---------------------------------------------------------------- the policy

// A knownFailure is one line of tests/known-failures.txt: a case that fails
// today, the work item that will fix it, and why it fails.
type knownFailure struct {
	Work   string
	Reason string
}

// readKnownFailures reads tests/known-failures.txt.
//
// The rule the file exists for is in check below: a case listed here must fail,
// and a case that passes while it is listed fails the run, so an entry cannot
// survive the bug it describes. An entry without a reason is not accepted: a
// failure nobody has explained is a failure nobody can act on.
func readKnownFailures(t *testing.T) map[string]knownFailure {
	t.Helper()
	path := "tests/known-failures.txt"
	f, err := os.Open(path)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		t.Fatal(err)
	}
	defer f.Close()
	out := map[string]knownFailure{}
	sc := bufio.NewScanner(f)
	for line := 1; sc.Scan(); line++ {
		text := sc.Text()
		if i := strings.IndexByte(text, '#'); i >= 0 {
			text = text[:i]
		}
		fields := strings.Fields(text)
		if len(fields) == 0 {
			continue
		}
		if len(fields) < 3 {
			t.Fatalf("%s:%d: an entry needs a case, a work item and a reason: %q", path, line, sc.Text())
		}
		out[fields[0]] = knownFailure{Work: fields[1], Reason: strings.Join(fields[2:], " ")}
	}
	if err := sc.Err(); err != nil {
		t.Fatal(err)
	}
	return out
}

// check runs one case and applies the known-failure policy to it: a case that
// fails is either a failure of the run or a known one, and a case that is
// listed as known and passes is a failure of the run, because the entry is now
// a lie.
func check(t *testing.T, known map[string]knownFailure, name string, run func() error) {
	t.Helper()
	err := run()
	entry, listed := known[name]
	switch {
	case listed && err == nil:
		t.Errorf("tests/known-failures.txt lists %s as a known failure, but it passed: delete the entry (%s: %s)",
			name, entry.Work, entry.Reason)
	case listed:
		t.Logf("known failure %s (%s): %s\n%s", name, entry.Work, entry.Reason, err)
	case err != nil:
		t.Error(err)
	}
}

// target is the platform this run builds for: TEYRU_TARGET when it is set, and
// this machine's platform otherwise. It is the same variable teyru-lang/tests'
// run.sh reads (see tests/README.md), down to the spelling, because a cross run
// that means one thing here and another there is worse than no cross run at all.
//
// A cross run is only meaningful where the built programs can actually run
// (qemu for linux/arm64, wine for windows/amd64): the suite runs what it built,
// and a platform that cannot run a program the compiler built for it has to skip
// that case -- which is what skips below is for.
func target() (goos, goarch string) {
	if t := os.Getenv("TEYRU_TARGET"); t != "" {
		if i := strings.IndexByte(t, '/'); i > 0 {
			return t[:i], t[i+1:]
		}
		return t, runtime.GOARCH
	}
	return runtime.GOOS, runtime.GOARCH
}

// skips reports whether tests/<dir>/<name>.skip says the case cannot run on the
// platform this run is for, and the reason written beside the tokens.
//
// A token is a goos (`windows`), a goos/goarch pair (`darwin/arm64`), or one of
// those prefixed with `!`, which names the one platform the case *can* run on.
// Everything after `#` is the reason. teyru-lang/tests' run.sh reads the same
// file the same way.
func skips(t *testing.T, dir, name string) (bool, string) {
	t.Helper()
	data, err := os.ReadFile(filepath.Join(dir, name+".skip"))
	if err != nil {
		return false, ""
	}
	var tokens, reasons []string
	for _, line := range strings.Split(string(data), "\n") {
		if i := strings.IndexByte(line, '#'); i >= 0 {
			if r := strings.TrimSpace(line[i+1:]); r != "" {
				reasons = append(reasons, r)
			}
			line = line[:i]
		}
		tokens = append(tokens, strings.Fields(line)...)
	}
	osname, arch := target()
	here := osname + "/" + arch
	// `ci` names the environment rather than a platform: a case that fails on
	// GitHub's runner and nowhere else says so here, and the run prints the
	// reason instead of hiding it. The token matches when GITHUB_ACTIONS is set,
	// which is the one thing the runner always exports.
	inCI := os.Getenv("GITHUB_ACTIONS") != ""
	for _, token := range tokens {
		neg := strings.HasPrefix(token, "!")
		token = strings.TrimPrefix(token, "!")
		match := token == osname || token == here
		if token == "ci" {
			match = inCI
		}
		if match != neg {
			return true, strings.Join(reasons, "; ")
		}
	}
	return false, ""
}

// programArgs reads the whitespace-separated arguments beside a case.
func programArgs(dir, name string) []string {
	raw, err := os.ReadFile(filepath.Join(dir, name+".args"))
	if err != nil {
		return nil
	}
	return strings.Fields(string(raw))
}

// programExit reads the status a program is expected to end with.
func programExit(dir, name string) (int, error) {
	raw, err := os.ReadFile(filepath.Join(dir, name+".exit"))
	if err != nil {
		return 0, nil
	}
	var code int
	if _, err := fmt.Sscanf(strings.TrimSpace(string(raw)), "%d", &code); err != nil {
		return 0, fmt.Errorf("%s.exit is not a number: %v", name, err)
	}
	return code, nil
}

// programTimeout is how long one program may run before the harness calls it a
// failure. Without it a program that never exits takes the whole suite down
// with it, and the timeout says nothing about which case hung; the variable is
// there because a deliberately slow case (a long benchmark run by hand) can
// raise it.
func programTimeout() time.Duration {
	if v := os.Getenv("TEYRU_TEST_TIMEOUT"); v != "" {
		if d, err := time.ParseDuration(v); err == nil && d > 0 {
			return d
		}
		if n, err := time.ParseDuration(v + "s"); err == nil && n > 0 {
			return n
		}
	}
	return 120 * time.Second
}

// runProgram runs a built executable and reports its stdout, stderr and status.
func runProgram(exe string, args []string) (string, string, int, error) {
	timeout := programTimeout()
	ctx, cancel := context.WithTimeout(context.Background(), timeout)
	defer cancel()
	cmd := exec.CommandContext(ctx, exe, args...)
	// the two streams are compared separately: merging them would make the
	// result depend on when the buffered stdout happens to flush
	var outBuf, errBuf strings.Builder
	cmd.Stdout, cmd.Stderr = &outBuf, &errBuf
	err := cmd.Run()
	if ctx.Err() == context.DeadlineExceeded {
		return outBuf.String(), errBuf.String(), 0, fmt.Errorf("%s did not exit within %s (TEYRU_TEST_TIMEOUT)", filepath.Base(exe), timeout)
	}
	code := 0
	if err != nil {
		ee, ok := err.(*exec.ExitError)
		if !ok {
			return outBuf.String(), errBuf.String(), 0, fmt.Errorf("could not run %s: %v", exe, err)
		}
		code = ee.ExitCode()
	}
	return outBuf.String(), errBuf.String(), code, nil
}

// haveCC skips a test that needs a C compiler on a machine that has none.
func haveCC(t *testing.T) {
	t.Helper()
	if _, err := exec.LookPath("clang"); err != nil {
		if _, err2 := exec.LookPath("gcc"); err2 != nil {
			t.Skip("no C compiler available")
		}
	}
}

// TestPrograms compiles and runs every program in tests/programs and compares
// its output with the matching .expected file.
//
// A program that is supposed to fail says so with a `name.exit` file holding
// the status it must exit with: without one, a non-zero status is a test
// failure, so no uncaught exception, assert or System.exit could be tested.
// The output comparison is over stdout and stderr together, so a program whose
// message goes to stderr is checked the same way as one whose output does.
func TestPrograms(t *testing.T) {
	haveCC(t)
	known := readKnownFailures(t)
	dir := "tests/programs"
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	requireSuite(t, dir, entries)
	for _, e := range entries {
		if !strings.HasSuffix(e.Name(), ".teyru") {
			continue
		}
		name := strings.TrimSuffix(e.Name(), ".teyru")
		if skip, why := skips(t, dir, name); skip {
			t.Run(name, func(t *testing.T) { t.Skipf("not this platform: %s", why) })
			continue
		}
		t.Run(name, func(t *testing.T) {
			work := t.TempDir()
			check(t, known, name, func() error { return runProgramCase(work, dir, name, e.Name()) })
		})
	}
}

// runProgramCase is one case of TestPrograms, as an error rather than a
// failure: the known-failure policy has to see the outcome before the test
// does.
func runProgramCase(work, dir, name, file string) error {
	want, err := os.ReadFile(filepath.Join(dir, name+".expected"))
	if err != nil {
		return fmt.Errorf("missing expectation file: %v", err)
	}
	res, err := driver.Compile([]string{filepath.Join(dir, file)},
		driver.Options{Out: filepath.Join(work, name), Opt: "-O1", Target: os.Getenv("TEYRU_TARGET")})
	if err != nil {
		return fmt.Errorf("compile failed: %v\n%s", err, res.Diags)
	}
	wantExit, err := programExit(dir, name)
	if err != nil {
		return err
	}
	got, errOut, code, err := runProgram(res.Exe, programArgs(dir, name))
	if err != nil {
		return err
	}
	if code != wantExit {
		return fmt.Errorf("exit status %d, want %d\nstderr:\n%s", code, wantExit, errOut)
	}
	if got != string(want) {
		return fmt.Errorf("output mismatch\n--- want ---\n%s\n--- got ---\n%s", want, got)
	}
	if errWant, err := os.ReadFile(filepath.Join(dir, name+".experr")); err == nil {
		if errOut != string(errWant) {
			return fmt.Errorf("stderr mismatch\n--- want ---\n%s\n--- got ---\n%s", errWant, errOut)
		}
	} else if errOut != "" {
		return fmt.Errorf("unexpected stderr:\n%s", errOut)
	}
	return nil
}

// TestPackages compiles every directory under tests/packages and compares the
// program's output with the directory's `expected` file.
//
// These are the multi-file, multi-package cases: each directory is a whole
// package tree, compiled by naming the directory (which the driver walks) and
// run as one program. A single-file case belongs in tests/programs instead.
func TestPackages(t *testing.T) {
	haveCC(t)
	known := readKnownFailures(t)
	root := "tests/packages"
	entries, err := os.ReadDir(root)
	if err != nil {
		t.Fatal(err)
	}
	for _, e := range entries {
		if !e.IsDir() {
			continue
		}
		name := e.Name()
		dir := filepath.Join(root, name)
		if skip, why := skips(t, root, name); skip {
			t.Run(name, func(t *testing.T) { t.Skipf("not this platform: %s", why) })
			continue
		}
		// A directory with an `error` file is a rejection case: it must not
		// compile, and the named diagnostic must appear. The cross-package
		// rejections need a real package tree, which a single-file case in
		// TestDiagnostics cannot write.
		if code, err := os.ReadFile(filepath.Join(dir, "error")); err == nil {
			t.Run(name, func(t *testing.T) {
				work := t.TempDir()
				check(t, known, name, func() error {
					res, err := driver.Compile([]string{dir}, driver.Options{Out: filepath.Join(work, name), Opt: "-O0", Target: os.Getenv("TEYRU_TARGET")})
					if err == nil {
						return fmt.Errorf("expected a compile failure")
					}
					if res == nil || res.Diags == nil || !strings.Contains(res.Diags.String(), strings.TrimSpace(string(code))) {
						return fmt.Errorf("expected %s in:\n%v\n%v", strings.TrimSpace(string(code)), res.Diags, err)
					}
					return nil
				})
			})
			continue
		}
		if _, err := os.ReadFile(filepath.Join(dir, "expected")); err != nil {
			t.Fatalf("%s: missing expectation file: %v", name, err)
		}
		t.Run(name, func(t *testing.T) {
			work := t.TempDir()
			check(t, known, name, func() error { return runPackageCase(work, dir, name) })
		})
	}
}

func runPackageCase(work, dir, name string) error {
	want, err := os.ReadFile(filepath.Join(dir, "expected"))
	if err != nil {
		return fmt.Errorf("missing expectation file: %v", err)
	}
	res, err := driver.Compile([]string{dir}, driver.Options{Out: filepath.Join(work, name), Opt: "-O1", Target: os.Getenv("TEYRU_TARGET")})
	if err != nil {
		return fmt.Errorf("compile failed: %v\n%s", err, res.Diags)
	}
	got, errOut, _, err := runProgram(res.Exe, nil)
	if err != nil {
		return err
	}
	if got != string(want) {
		return fmt.Errorf("output mismatch\n--- want ---\n%s\n--- got ---\n%s\nstderr:\n%s", want, got, errOut)
	}
	return nil
}

// TestDiagnostics compiles the programs under tests/diagnostics, each of which
// must be *rejected*, and checks that the diagnostic named in the file beside it
// appears.
//
// The cases are data in the tests repository, with every other case, rather than
// Go string literals here. A suite that keeps one of its parts inside the
// compiler's source is not a suite the compiler is tested against -- it is the
// compiler testing itself, and the harness that runs the other cases from the
// tests repository cannot run these at all.
func TestDiagnostics(t *testing.T) {
	known := readKnownFailures(t)
	dir := "tests/diagnostics"
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	requireSuite(t, dir, entries)
	for _, e := range entries {
		if !strings.HasSuffix(e.Name(), ".teyru") {
			continue
		}
		name := strings.TrimSuffix(e.Name(), ".teyru")
		if skip, why := skips(t, dir, name); skip {
			t.Run(name, func(t *testing.T) { t.Skipf("not this platform: %s", why) })
			continue
		}
		want, err := os.ReadFile(filepath.Join(dir, name+".code"))
		if err != nil {
			t.Fatalf("%s: missing %s.code, the diagnostic the program must be rejected with: %v", name, name, err)
		}
		code := strings.TrimSpace(string(want))
		t.Run(name, func(t *testing.T) {
			work := t.TempDir()
			check(t, known, name, func() error {
				res, err := driver.Compile([]string{filepath.Join(dir, e.Name())},
					driver.Options{Out: filepath.Join(work, "out"), Opt: "-O0", Target: os.Getenv("TEYRU_TARGET")})
				if err == nil {
					return fmt.Errorf("expected failure")
				}
				if res == nil || res.Diags == nil {
					return fmt.Errorf("expected diagnostics, got %v", err)
				}
				if !strings.Contains(res.Diags.String(), code) {
					return fmt.Errorf("expected code %s in:\n%s", code, res.Diags)
				}
				return nil
			})
		})
	}
}

// TestJavaCompat compiles and runs every program in tests/java-compat and
// compares its output with the JDK's.
//
// The cases are unmodified Java: `NAME.java` beside `NAME.expected`, which is
// what OpenJDK 21 printed when it ran the same file. This is the subset the
// documentation's "Java source compiles unchanged" names, and every case is
// Java that javac accepts -- a case that only this compiler accepts does not
// belong here, and neither does one whose difference is a known divergence.
// tests/known-failures.txt and the `.skip` files apply to these cases exactly
// as they do to tests/programs.
func TestJavaCompat(t *testing.T) {
	haveCC(t)
	known := readKnownFailures(t)
	dir := "tests/java-compat"
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	requireSuite(t, dir, entries)
	for _, e := range entries {
		if !strings.HasSuffix(e.Name(), ".java") {
			continue
		}
		name := strings.TrimSuffix(e.Name(), ".java")
		if skip, why := skips(t, dir, name); skip {
			t.Run(name, func(t *testing.T) { t.Skipf("not this platform: %s", why) })
			continue
		}
		t.Run(name, func(t *testing.T) {
			work := t.TempDir()
			check(t, known, name, func() error { return runJavaCompatCase(work, dir, name, e.Name()) })
		})
	}
}

// runJavaCompatCase is one case of TestJavaCompat, as an error rather than a
// failure, so that the known-failure policy sees the outcome first.
func runJavaCompatCase(work, dir, name, file string) error {
	want, err := os.ReadFile(filepath.Join(dir, name+".expected"))
	if err != nil {
		return fmt.Errorf("missing expectation file: %v", err)
	}
	res, err := driver.Compile([]string{filepath.Join(dir, file)},
		driver.Options{Out: filepath.Join(work, name), Opt: "-O1", Target: os.Getenv("TEYRU_TARGET")})
	if err != nil {
		return fmt.Errorf("compile failed: %v\n%s", err, res.Diags)
	}
	got, errOut, code, err := runProgram(res.Exe, programArgs(dir, name))
	if err != nil {
		return err
	}
	if code != 0 {
		return fmt.Errorf("exit status %d, and the JDK's run of it ended 0\nstderr:\n%s", code, errOut)
	}
	if got != string(want) {
		return fmt.Errorf("output mismatch with the JDK's\n--- want ---\n%s\n--- got ---\n%s", want, got)
	}
	return nil
}

// TestJavaSourceExtension checks that a `.java` file is a source of this
// compiler in both ways a build can be given one: named directly, and found by
// walking a directory (which is how `teyru build ./...` reads a package).
//
// The program is written in Java rather than in Teyru to the letter, semicolons
// included, because that is the input the extension exists for: `.java` and
// `.teyru` are two spellings of one language (decision D6), and a change that
// makes the compiler read the extension but not the statement terminator, or
// the other way round, is caught here.
func TestJavaSourceExtension(t *testing.T) {
	haveCC(t)
	dir := t.TempDir()
	const src = `class Hello {
  public static void main(String[] args) {
    System.out.println("hi from java");
  }
}
`
	if err := os.WriteFile(filepath.Join(dir, "Hello.java"), []byte(src), 0o644); err != nil {
		t.Fatal(err)
	}
	for _, tc := range []struct {
		name string
		path string
	}{
		{"named", filepath.Join(dir, "Hello.java")},
		{"walked", dir},
	} {
		t.Run(tc.name, func(t *testing.T) {
			out := filepath.Join(t.TempDir(), "hello")
			res, err := driver.Compile([]string{tc.path}, driver.Options{Out: out, Opt: "-O0"})
			if err != nil {
				t.Fatalf("compile failed: %v\n%s", err, res.Diags)
			}
			got, errOut, code, err := runProgram(res.Exe, nil)
			if err != nil {
				t.Fatal(err)
			}
			if code != 0 {
				t.Fatalf("exit status %d\nstderr:\n%s", code, errOut)
			}
			if want := "hi from java\n"; got != want {
				t.Errorf("got %q, want %q", got, want)
			}
		})
	}
}

// TestStackTraceLineNumbers checks that a -g build's stack traces name the
// .teyru file and line a frame was written at, and that a build without -g
// keeps the old unknown answers. The DWARF reader behind it is Linux/ELF
// only (tyrt.c), so the test skips elsewhere rather than asserting the
// degradation of a platform that has no .debug_line to read.
func TestStackTraceLineNumbers(t *testing.T) {
	haveCC(t)
	if runtime.GOOS != "linux" || !strings.HasSuffix(runtime.GOARCH, "64") ||
		os.Getenv("TEYRU_TARGET") != "" {
		t.Skip("the DWARF line reader runs on a same-host 64-bit Linux build only")
	}
	dir := t.TempDir()
	// Three methods deep, so the trace has a throwing frame and a calling
	// frame whose own line -- the call site -- can be checked as well. At
	// -O0 nothing is inlined, so each method keeps a frame of its own.
	const src = `class LineTraceTest {
  static void innermost(int n) {
    if (n == 9) {
      throw new IllegalStateException("boom")
    }
    System.out.println("unreachable")
  }
  static void middle(int n) {
    innermost(n + 1)
  }
  static void outer(int n) {
    middle(n + 1)
  }
  public static void main(String[] args) {
    try {
      outer(7)
    } catch (IllegalStateException e) {
      StackTraceElement[] tr = e.getStackTrace()
      System.out.println("method=" + tr[0].getMethodName())
      System.out.println("file=" + tr[0].getFileName())
      System.out.println("line=" + tr[0].getLineNumber())
      System.out.println("native=" + tr[0].isNativeMethod())
      System.out.println("secondmethod=" + tr[1].getMethodName())
      System.out.println("secondline=" + tr[1].getLineNumber())
      System.out.println("elem=" + tr[0].toString())
    }
  }
}
`
	srcPath := filepath.Join(dir, "LineTrace.teyru")
	if err := os.WriteFile(srcPath, []byte(src), 0o644); err != nil {
		t.Fatal(err)
	}
	lineOf := func(needle string) int {
		for i, l := range strings.Split(src, "\n") {
			if strings.Contains(l, needle) {
				return i + 1
			}
		}
		return -1
	}
	throwLine := lineOf("throw new IllegalStateException")
	callLine := lineOf("innermost(n + 1)")
	if throwLine == -1 || callLine == -1 {
		t.Fatalf("fixture lines not found: throw=%d call=%d", throwLine, callLine)
	}
	run := func(debug bool) map[string]string {
		out := filepath.Join(t.TempDir(), "linetrace")
		res, err := driver.Compile([]string{srcPath}, driver.Options{Out: out, Opt: "-O0", Debug: debug})
		if err != nil {
			t.Fatalf("compile (debug=%v) failed: %v\n%s", debug, err, res.Diags)
		}
		got, errOut, code, err := runProgram(res.Exe, nil)
		if err != nil {
			t.Fatal(err)
		}
		if code != 0 {
			t.Fatalf("exit status %d (debug=%v)\nstderr:\n%s", code, debug, errOut)
		}
		fields := map[string]string{}
		for _, l := range strings.Split(strings.TrimSpace(got), "\n") {
			k, v, ok := strings.Cut(l, "=")
			if ok {
				fields[k] = v
			}
		}
		return fields
	}

	fields := run(true)
	if fields["method"] != "innermost" || fields["secondmethod"] != "middle" {
		t.Errorf("debug build frames: method=%q secondmethod=%q, want innermost/middle",
			fields["method"], fields["secondmethod"])
	}
	if !strings.HasSuffix(fields["file"], "LineTrace.teyru") {
		t.Errorf("debug build file=%q, want a name ending in LineTrace.teyru", fields["file"])
	}
	// The frame's address is the return address after the throw call; which
	// DWARF row that lands on is the C compiler's choice (CI's gcc lands two
	// lines past the throw, clang on it), so the band is the statement and
	// the two rows after it -- still tight enough to catch a wrong file or a
	// frame from the wrong function.
	if gotLine, err := strconv.Atoi(fields["line"]); err != nil || gotLine < throwLine || gotLine > throwLine+2 {
		t.Errorf("debug build line=%q, want the throw line %d..%d", fields["line"], throwLine, throwLine+2)
	}
	if want := strconv.Itoa(callLine); fields["secondline"] != want {
		t.Errorf("debug build secondline=%q, want the call line %s", fields["secondline"], want)
	}
	if fields["native"] != "false" {
		t.Errorf("debug build native=%q, want false when a line is known", fields["native"])
	}
	if !strings.Contains(fields["elem"], "LineTrace.teyru:"+fields["line"]) {
		t.Errorf("debug build elem=%q, want it to name the line it reported (%s)", fields["elem"], fields["line"])
	}

	fields = run(false)
	if fields["line"] != "-2" || fields["file"] != "null" || fields["native"] != "true" {
		t.Errorf("non-debug build: line=%q file=%q native=%q, want -2/null/true",
			fields["line"], fields["file"], fields["native"])
	}
}

// TestNoJava checks that the produced binary has no JVM dependency.
func TestNoJava(t *testing.T) {
	dir := t.TempDir()
	src := filepath.Join(dir, "Hello.teyru")
	if err := os.WriteFile(src, []byte("class Hello {\n  public static void main(String[] args) {\n    System.out.println(\"hi\")\n  }\n}\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	out := filepath.Join(dir, "hello")
	res, err := driver.Compile([]string{src}, driver.Options{Out: out, Opt: "-O2"})
	if err != nil {
		t.Skipf("no C compiler available: %v", err)
	}
	data := res.CSource
	lower := strings.ToLower(data)
	for _, bad := range []string{"jni", "jvm", "javac", "class file"} {
		if strings.Contains(lower, bad) {
			t.Errorf("generated C mentions %q", bad)
		}
	}
	// A class file is a path, and a path is what the product contract is about:
	// the emitted C must not open a .class file, because nothing in this compiler
	// reads or writes one. So the test looks for the extension the way a path
	// spells it -- inside a quoted string, at the end of a name -- and not for the
	// six characters anywhere in the text. The broader test is a false positive
	// on `Annotation.classValue(String)`, which the helpful NullPointerException
	// names in its message, and "the emitted source mentions a method whose name
	// contains the word class" is not the product contract (AGENTS.md §0).
	// TestClassFileRefShape is the check's own test: a pattern that stopped
	// matching a real reference would make this quietly vacuous.
	if classFileRef.MatchString(data) {
		t.Error("generated C references class files")
	}
}

// classFileRef matches a .class file as a path spells one: inside a quoted
// string, at the end of a path element. Requiring the quotes is what keeps it
// off a Java class literal, which the emitter renders bare (`int.class` becomes
// `(tyobj*)&cls_int`), and requiring the name character before the extension is
// what keeps it off an identifier that merely ends in "class".
var classFileRef = regexp.MustCompile(`["'][^"']*[A-Za-z0-9_$-]\.class["']`)

// TestClassFileRefShape is TestNoJava's pattern's own test. The pattern is
// narrow on purpose -- the broad one tripped over a method name -- and a narrow
// pattern that stopped matching anything would leave TestNoJava quietly
// vacuous, which is the failure mode a regex test cannot report about itself.
// So the shapes that must match and the shapes that must not are written down
// here, and each one says why it is on its side of the line.
func TestClassFileRefShape(t *testing.T) {
	must := []string{
		`fopen("Foo.class", "rb");`,
		`const char *p = "lib/Foo.class";`,
		`x = load("/a/b/Foo.class");`,
		`"Mypkg$1.class"`,
		`"a.class"`,
	}
	for _, s := range must {
		if !classFileRef.MatchString(s) {
			t.Errorf("a class file reference was not matched: %q", s)
		}
	}
	mustNot := []string{
		// the shape that broke the broad pattern: a method named classValue
		`ty_npe_msg("invoke \"teyru.Annotation.classValue(String)\"", "\"<local6>\"");`,
		`M_Annotation_classValue_0(teyru_Annotation*, tystr*);`,
		// a Java class literal, which is a class, not a file
		`int.class;`,
		`cls_teyru_String.class;`,
		`"myclass.name"`,
		`"a.classValue"`,
	}
	for _, s := range mustNot {
		if classFileRef.MatchString(s) {
			t.Errorf("matched something that is not a class file: %q", s)
		}
	}
}

// TestNative compiles a program whose native methods are implemented in C, and
// checks that the generated header declares exactly what the C side defines.
func TestNative(t *testing.T) {
	haveCC(t)
	want, err := os.ReadFile("tests/native/expected.txt")
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	out := filepath.Join(dir, "native")
	header := filepath.Join(dir, "native.h")
	res, err := driver.Compile([]string{"tests/native/program.teyru"}, driver.Options{Target: os.Getenv("TEYRU_TARGET"),
		Out:          out,
		Opt:          "-O1",
		Native:       []string{"tests/native/impl.c"},
		NativeHeader: header,
		ExtraCC:      []string{"-I", dir},
	})
	if err != nil {
		t.Fatalf("compile failed: %v\n%s", err, res.Diags)
	}
	got, err := exec.Command(res.Exe).CombinedOutput()
	if err != nil {
		t.Fatalf("run failed: %v\n%s", err, got)
	}
	if string(got) != string(want) {
		t.Errorf("output mismatch\n--- want ---\n%s\n--- got ---\n%s", want, got)
	}
	// every declaration in the header must be defined by the C the test links
	decl, err := os.ReadFile(header)
	if err != nil {
		t.Fatal(err)
	}
	impl, err := os.ReadFile("tests/native/impl.c")
	if err != nil {
		t.Fatal(err)
	}
	for _, line := range strings.Split(string(decl), "\n") {
		i := strings.Index(line, "tyn_")
		if i < 0 {
			continue
		}
		name := line[i:]
		if j := strings.IndexByte(name, '('); j >= 0 {
			name = name[:j]
		}
		if !strings.Contains(string(impl), name+"(") {
			t.Errorf("the header declares %s but the C implementation does not define it", name)
		}
	}
}

// requireSuite refuses to pass on an empty tests/ directory.
//
// The suite is the teyru-lang/tests repository, mounted here as a submodule: a
// clone that skipped `--recurse-submodules` has the directory and nothing in
// it, and every test below would pass having run nothing at all.
func requireSuite(t *testing.T, dir string, entries []os.DirEntry) {
	t.Helper()
	for _, e := range entries {
		if strings.HasSuffix(e.Name(), ".teyru") || strings.HasSuffix(e.Name(), ".java") {
			return
		}
	}
	t.Fatalf("%s has no programs: the suite is the teyru-lang/tests submodule, run `git submodule update --init`", dir)
}

// ------------------------------------------------------------- JDK diff

// An allowedDiff is one line of tests/jdk-diff-allow.txt: a program the JDK
// differential is not allowed to complain about, why, and which work item owns
// the difference. `kind` says which of the two things the differential found:
// `java` when javac rejects the Java the program prints, `out` when both
// compiled and their answers differ.
type allowedDiff struct {
	Kind   string
	Work   string
	Reason string
}

func readAllowedDiffs(t *testing.T) map[string]allowedDiff {
	t.Helper()
	path := "tests/jdk-diff-allow.txt"
	f, err := os.Open(path)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		t.Fatal(err)
	}
	defer f.Close()
	out := map[string]allowedDiff{}
	sc := bufio.NewScanner(f)
	for line := 1; sc.Scan(); line++ {
		text := sc.Text()
		if i := strings.IndexByte(text, '#'); i >= 0 {
			text = text[:i]
		}
		fields := strings.Fields(text)
		if len(fields) == 0 {
			continue
		}
		if len(fields) < 4 {
			t.Fatalf("%s:%d: an entry needs a case, a kind (java or out), a work item and a reason: %q", path, line, sc.Text())
		}
		if fields[1] != "java" && fields[1] != "out" {
			t.Fatalf("%s:%d: kind is java or out, not %q (a difference with no stated kind is a difference nobody looked at)", path, line, fields[1])
		}
		out[fields[0]] = allowedDiff{Kind: fields[1], Work: fields[2], Reason: strings.Join(fields[3:], " ")}
	}
	if err := sc.Err(); err != nil {
		t.Fatal(err)
	}
	return out
}

func TestNativeLoopRootsAndInvocation(t *testing.T) {
	const src = `import java.lang.reflect.*
class Parent {
  public int transform(int x) { return x + 1; }
  public static int negate(int x) { return -x; }
  public int fail(int x) { throw new RuntimeException("failed"); }
}
class Child extends Parent {
  public int transform(int x) { return x + 2; }
}
class Main {
  static int size = 8
  static Object[] ring = new Object[size]
  static int effects
  static Object value() { effects++; return new Object(); }
  static String make(int i) { return "item" + i; }
  static long fill(int n) {
    int mask = size - 1
    long sum = 0
    for (int i = 0 : i < n : i++) {
      String text = make(i)
      if (i % 127 == 0) { System.gc(); }
      if (i % 3 == 0) { continue; }
      ring[i & mask] = text
      sum += ((String)ring[i & mask]).length()
    }
    return sum
  }
  static long run(Parent p, Method a, Method b, int count) throws Exception {
    Object[] args = new Object[1]
    long total = 0
    for (int i = 0 : i < count : i++) {
      args[0] = i
      total += (Integer)a.invoke(p, args)
      total += (Integer)b.invoke(null, args)
    }
    return total
  }
  public static void main(String[] args) throws Exception {
    System.out.println(fill(8195))
    Method a = Parent.class.getDeclaredMethod("transform", int.class)
    Method b = Parent.class.getMethod("negate", int.class)
    System.out.println(run(new Parent(), a, b, 4101))
    System.out.println(run(new Child(), a, b, 4097))
    try { a.invoke(new Object(), 7); } catch (IllegalArgumentException e) { System.out.println("receiver"); }
    try { a.invoke(new Parent(), 7, 9); } catch (IllegalArgumentException e) { System.out.println("arity"); }
    try { Parent.class.getMethod("fail", int.class).invoke(new Parent(), 0); }
    catch (InvocationTargetException e) { System.out.println(e.getCause().getMessage()); }
    Object[] narrow = new String[1]
    try { narrow[0] = value(); } catch (ArrayStoreException e) { System.out.println(effects); }
    Object[] empty = new Object[0]
    try { empty[0] = value(); } catch (ArrayIndexOutOfBoundsException e) { System.out.println(effects); }
  }
}`
	checkOptimizedProgram(t, src, "-O2")
}

func TestNativeReductions(t *testing.T) {
	const src = `interface Value { long read(); }
class Item implements Value {
  long n
  Item(long v) { n = v; }
  public long read() { return n * n; }
}
class Pure {
  static long series(long x) {
    if (x < 3) { return x; }
    return series(x - 1) - series(x - 3)
  }
  static int distance(int x) {
    if (x < 2) { return x; }
    return distance(x - 1) + distance(x - 2)
  }
}
class Main {
  static int calls
  static long counted(long x) {
    if (x < 2) { return ++calls; }
    return counted(x - 1) + counted(x - 2)
  }
  static long sum(int rounds, int[] values, Value[] objects) {
    long total = Long.MAX_VALUE
    for (int r = 0 : r < rounds : r++) {
      for (int j = 0 : j < 2 : j++) { total += values[j] % 7; }
    }
    for (int r = 0 : r < rounds : r++) {
      for (int j = 0 : j < 2 : j++) { total += objects[j].read(); }
    }
    for (int r = 0 : r < rounds : r++) {
      for (int j = 0 : j < 2 : j++) { total += values[j] + r; }
    }
    for (int r = 0 : r < rounds : r++) {
      for (int j = 0 : j < 2 : j++) { total += total + j; }
    }
    return total
  }
  static long widen(long x) { return x; }
  static long widths(int start, int end) {
    int i = start
    long total = 0
    for ( : i < end : i++) {
      if (i == -7) { continue; }
      String text = "x" + i + ":" + i
      total += text.length() + widen(i)
    }
    return total + i
  }
  static int[] fresh() { return new int[65536]; }
  static void arrays() {
    int[] a = fresh()
    for (int i = 0 : i < a.length : i++) { a[i] = -1; }
    a = null
    System.gc()
    int[] b = fresh()
    long sum = 0
    for (int i = 0 : i < b.length : i++) { sum += b[i]; }
    System.out.println(sum)
    Object[] objects = new String[1]
    System.out.println(objects[0] = "x")
    objects[0] = new Object()
  }
  public static void main(String[] args) {
    int[] values = {5, -8}
    Value[] objects = {new Item(2), new Item(9)}
    System.out.println(sum(-2, null, null))
    System.out.println(sum(0, null, null))
    System.out.println(sum(5, values, objects))
    System.out.println(Pure.series(19))
    System.out.println(Pure.distance(22))
    System.out.println(counted(10))
    System.out.println(calls)
    System.out.println(widths(-12000, 11000))
    System.out.println(widths(Integer.MIN_VALUE, -2147479000))
    System.out.println(widths(2147479000, Integer.MAX_VALUE))
    try { sum(1, new int[1], objects); } catch (ArrayIndexOutOfBoundsException ex) { System.out.println("bounds"); }
    try { arrays(); } catch (ArrayStoreException ex) { System.out.println("store"); }
  }
}`
	checkOptimizedProgram(t, src, "-O2")
}

func TestLoopAndStringOptimizations(t *testing.T) {
	const src = `class Main {
  static void measure(String prefix, long n, char c, boolean b) {
    String only = prefix + c + n + b + "\uD83D\uDE00"
    String kept = prefix + n
    System.out.println(only.length() + only.length())
    System.out.println(kept + ":" + kept.length())
    System.out.println(("x" + n).length())
    StringBuilder sb = new StringBuilder(0)
    sb.append(n).append(b).append(17).insert(1, n).insert(0, b).insert(2, -9)
    System.out.println(sb.toString() + ":" + sb.capacity())
    StringBuffer buf = new StringBuffer(0)
    buf.append(n).append(b).append(17).insert(1, n).insert(0, b).insert(2, -9)
    System.out.println(buf.toString() + ":" + buf.capacity())
  }
  static void search() {
    String pair = "\uD83D\uDE00"
    String text = "a".repeat(63) + pair + "中," + "b".repeat(60) + pair + "終,"
    for (int i = 62 : i < text.length() : i++) {
      System.out.println((int)text.charAt(i))
      System.out.println(text.indexOf(",", i))
      System.out.println(text.lastIndexOf(",", i))
      System.out.println(text.indexOf(44, i))
      System.out.println(text.lastIndexOf(44, i))
      System.out.println(text.indexOf(128512, i))
      System.out.println(text.indexOf("終,", i))
      System.out.println(text.indexOf("bbb中", i))
      System.out.println(text.lastIndexOf(pair, i))
      System.out.println(text.indexOf("\uDE00", i))
      System.out.println(text.lastIndexOf(128512, i))
      System.out.println(text.lastIndexOf(0xDE00, i))
    }
    System.out.println(text.substring(64, 129).length())
    for (int i = text.length() - 1 : i >= 0 : i--) {
      System.out.println((int)text.charAt(i))
    }
    System.out.println(text.indexOf("", -1))
    System.out.println("x".repeat(33).indexOf(120, 32))
    String joined = "\uDE00\uD83D".repeat(7)
    System.out.println(joined.length())
    System.out.println((int)joined.charAt(3))
    System.out.println(joined.lastIndexOf(128512))
    System.out.println("abc".repeat(0) + "abc".repeat(7))
    System.out.println("\uD83D\uDE00".replace("x", "y").lastIndexOf(128512))
    long sum = 0
    for (int i = 0 : i < 256 : i++) {
      String row = (i % 2 == 0 ? "中" : "ab").repeat(80) + ",終"
      int pos = row.indexOf(",")
      if (i % 32 == 0) { System.gc(); }
      sum += row.charAt(pos + 1)
      sum += row.lastIndexOf(",", pos)
    }
    System.out.println(sum)
  }
  static long count(int start, int end) {
    long sum = 0
    for (int i = start : i < end : i++) {
      if (i % 3 == 0) { continue; }
      sum += i
    }
    return sum
  }
  public static void main(String[] args) {
    search()
    measure(null, Long.MIN_VALUE, 'x', false)
    measure("中", Long.MAX_VALUE, 'y', true)
    long p = 1
    for (int k = 0 : k < 19 : k++) {
      measure("a", p - 1, 'a', true)
      measure("b", -p, 'b', false)
      if (k < 18) { p *= 10; }
    }
    System.out.println(count(-4096, 4097))
    System.out.println(count(0, 4096))
    System.out.println(count(1, 1))
    System.out.println(count(2147479550, Integer.MAX_VALUE))
    int limit = 9000
    int[] a = new int[8]
    for (int i = 0 : i < limit : i++) {
      if (i == 2) { limit = 5; }
      a[i] = i
    }
    for (int i = 0 : i < limit : i++) {
      if (i == 3) { break; }
      System.out.println(a[i])
    }
    a = new int[1]
    try {
      System.out.println(a[1])
    } catch (ArrayIndexOutOfBoundsException ex) {
      System.out.println("bounds")
    }
  }
}`
	checkOptimizedProgram(t, src, "-O1")
}

func checkOptimizedProgram(t *testing.T, src, opt string) {
	t.Helper()
	home := os.Getenv("TEYRU_JDK")
	if home == "" {
		t.Skip("set TEYRU_JDK for the JDK differential")
	}
	haveCC(t)
	dir := t.TempDir()
	const file = "Main.teyru"
	path := filepath.Join(dir, file)
	if err := os.WriteFile(path, []byte(src), 0o644); err != nil {
		t.Fatal(err)
	}
	res, err := driver.EmitJava([]string{path}, driver.Options{})
	if err != nil {
		t.Fatalf("cannot translate optimization cases: %v (%v)", err, res)
	}
	if res.Java == nil || len(res.Java.Refusals) != 0 {
		t.Fatalf("cannot translate optimization cases: %v", res.Diags)
	}
	if err := diffJDK(t, jdkTool(t, home, "javac"), jdkTool(t, home, "java"), dir, "Main", file, res.Java, opt); err != nil {
		t.Fatal(err)
	}
}

// TestJDKDiff compiles every translatable program in tests/programs with the
// JDK and runs it, and compares its stdout and exit status with the same
// program compiled by this compiler.
//
// It runs only when TEYRU_JDK names a JDK home -- `TEYRU_JDK=/opt/jdk21/jdk-21.0.11+10
// go test -run TestJDKDiff` -- because it needs javac, java and a C compiler,
// and because the JDK is the reference implementation only where the project
// has decided it is: the semantics of java.lang and java.util, not the parts of
// the standard library Teyru has of its own.
//
// A program the printer cannot translate is not a failure; it is a program the
// differential says nothing about, and the reason is logged. A program the
// printer does translate must agree with the JDK, unless the disagreement is in
// tests/jdk-diff-allow.txt (a decided difference) or the program is in
// tests/known-failures.txt (a difference a work item is going to remove).
func TestJDKDiff(t *testing.T) {
	home := os.Getenv("TEYRU_JDK")
	if home == "" {
		t.Skip("TEYRU_JDK is not set: the JDK differential needs a JDK 21 home, e.g. TEYRU_JDK=/opt/jdk21/jdk-21.0.11+10")
	}
	javac := jdkTool(t, home, "javac")
	java := jdkTool(t, home, "java")
	haveCC(t)
	known := readKnownFailures(t)
	allowed := readAllowedDiffs(t)
	dir := "tests/programs"
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	requireSuite(t, dir, entries)
	var translated, refused, agreed int
	reasons := map[string]int{}
	for _, e := range entries {
		if !strings.HasSuffix(e.Name(), ".teyru") {
			continue
		}
		name := strings.TrimSuffix(e.Name(), ".teyru")
		if skip, why := skips(t, dir, name); skip {
			t.Run(name, func(t *testing.T) { t.Skipf("not this platform: %s", why) })
			continue
		}
		t.Run(name, func(t *testing.T) {
			out, err := driver.EmitJava([]string{filepath.Join(dir, e.Name())}, driver.Options{})
			if err != nil || out.Java == nil || len(out.Java.Refusals) > 0 {
				// The printer refuses, by name: nothing to compare, and the
				// refusal is what the report counts.
				why := "no Java spelling"
				if out != nil && out.Java != nil && len(out.Java.Refusals) > 0 {
					why = out.Java.Refusals[0].Feature
				}
				reasons[why]++
				refused++
				t.Skipf("not translated: %s", why)
			}
			translated++
			entry, listed := allowed[name]
			err = diffJDK(t, javac, java, dir, name, e.Name(), out.Java, "-O1")
			if err == nil {
				agreed++
				if listed {
					t.Errorf("tests/jdk-diff-allow.txt allows a difference in %s (%s: %s), but there is none: delete the entry",
						name, entry.Work, entry.Reason)
				}
				return
			}
			if kf, ok := known[name]; ok {
				t.Logf("known failure %s (%s): %s\n%s", name, kf.Work, kf.Reason, err)
				return
			}
			if listed {
				if !strings.HasPrefix(err.Error(), entry.Kind) {
					t.Errorf("%s is allowed as kind %s, but the difference is %s:\n%s", name, entry.Kind, strings.SplitN(err.Error(), ":", 2)[0], err)
					return
				}
				t.Logf("allowed difference %s (%s: %s)\n%s", name, entry.Work, entry.Reason, err)
				return
			}
			t.Error(err)
		})
	}
	t.Logf("JDK differential: %d translated, %d agreed, %d not translated", translated, agreed, refused)
	for _, why := range sortedCounts(reasons) {
		t.Logf("  not translated: %4d  %s", reasons[why], why)
	}
}

// diffJDK compiles and runs one program with the JDK and with this compiler,
// and reports the first difference between them. The returned error is prefixed
// with the kind of difference -- `java` or `out` -- so that the allow file's
// entry can be checked against what actually happened.
func diffJDK(t *testing.T, javac, javabin, dir, name, file string, printed *java.Result, opt string) error {
	t.Helper()
	work := t.TempDir()
	src := filepath.Join(work, printed.File+".java")
	if err := os.WriteFile(src, []byte(printed.Text), 0o644); err != nil {
		t.Fatal(err)
	}
	classes := filepath.Join(work, "classes")
	if err := os.MkdirAll(classes, 0o755); err != nil {
		t.Fatal(err)
	}
	var javacErr bytes.Buffer
	cmd := exec.Command(javac, "-nowarn", "-d", classes, src)
	cmd.Stderr, cmd.Stdout = &javacErr, &javacErr
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("java: javac rejected the printed Java for %s:\n%s", name, firstLines(javacErr.String(), 4))
	}
	// The assertion status is Java's own switch and Teyru's assert is always
	// on, so the reference run is the one with assertions enabled.
	args := append([]string{"-ea", "-Dstdout.encoding=UTF-8", "-Duser.language=en", "-Duser.country=US",
		"-cp", classes, printed.Entry}, programArgs(dir, name)...)
	gotJava, errJava, codeJava, err := runProgram(javabin, args)
	if err != nil {
		t.Fatal(err)
	}
	res, err := driver.Compile([]string{filepath.Join(dir, file)},
		driver.Options{Out: filepath.Join(work, "teyru"), Opt: opt})
	if err != nil {
		return fmt.Errorf("out: this compiler refused a program it printed Java for: %v\n%s", err, res.Diags)
	}
	gotTeyru, _, codeTeyru, err := runProgram(res.Exe, programArgs(dir, name))
	if err != nil {
		t.Fatal(err)
	}
	if codeJava != codeTeyru {
		return fmt.Errorf("out: exit status\n--- java ---\n%d\n--- teyru ---\n%d\njava stderr:\n%s",
			codeJava, codeTeyru, firstLines(errJava, 3))
	}
	if gotJava != gotTeyru {
		return fmt.Errorf("out: stdout\n--- java ---\n%s\n--- teyru ---\n%s", firstLines(gotJava, 8), firstLines(gotTeyru, 8))
	}
	return nil
}

// jdkTool finds a tool in a JDK home, accepting either the home itself or its
// bin directory.
func jdkTool(t *testing.T, home, name string) string {
	t.Helper()
	for _, cand := range []string{filepath.Join(home, "bin", name), filepath.Join(home, name)} {
		if st, err := os.Stat(cand); err == nil && !st.IsDir() {
			return cand
		}
	}
	if p, err := exec.LookPath(name); err == nil {
		return p
	}
	t.Fatalf("TEYRU_JDK=%s has no %s", home, name)
	return ""
}

func firstLines(s string, n int) string {
	lines := strings.Split(strings.TrimRight(s, "\n"), "\n")
	if len(lines) > n {
		lines = append(lines[:n], "…")
	}
	return strings.Join(lines, "\n")
}

func sortedCounts(m map[string]int) []string {
	out := make([]string, 0, len(m))
	for k := range m {
		out = append(out, k)
	}
	for i := 1; i < len(out); i++ {
		for j := i; j > 0 && out[j] < out[j-1]; j-- {
			out[j], out[j-1] = out[j-1], out[j]
		}
	}
	return out
}
