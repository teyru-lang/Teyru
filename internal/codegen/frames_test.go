package codegen

import (
	"fmt"
	"regexp"
	"strings"
	"testing"

	"github.com/teyru-lang/Teyru/internal/ast"
	"github.com/teyru-lang/Teyru/internal/parser"
	"github.com/teyru-lang/Teyru/internal/sema"
	"github.com/teyru-lang/Teyru/internal/source"
	"github.com/teyru-lang/Teyru/lib"
)

// This is the check frames.go's header names: every word of a generated frame
// that can hold a reference is named by that frame's map.
//
// A word the map misses is not retention, it is a missing root. The collector
// stops reading the words a map covers -- scan_unmapped walks the complement of
// the mapped extents -- so a reference no map names is an object the collector
// frees while the program still holds it.
//
// Two things make the check worth running on the real thing:
//
//   - the C it reads is the C the emitter writes, for real programs, including
//     the standard library: 4000-odd mapped frames per case. A hand-written
//     snippet would test the snippet.
//   - it finds the words itself, by reading the C the way a reader would
//     (declarations of pointer-typed objects, and the reference fields of the
//     objects the emitter lays out in the frame), rather than by calling
//     frameDeclAt. A check that asked the pass what it thinks it saw could not
//     disagree with the pass.
//
// Four shapes are this check's red cases. Each was a word the pass or the
// emitter left unnamed, each was found by this check failing, and each is fixed
// in the tree this file is committed with:
//
//  1. A qualifier between the stars and the name. Every local of a method that
//     contains a `try` is emitted `T* volatile x` (the longjmp rule: see
//     emit_stmt.go), and a pass that read `volatile` as the name named nothing
//     at all. Measured on a program whose 16 MB array is reachable only through
//     such a local: `System.liveBytes()` read 0 with the maps on and 16 with
//     TEYRU_NO_FRAME_MAPS=1, i.e. the array had been freed while live.
//  2. A declaration inside another declaration's initializer. `T* x = (T*)({ U*
//     y = ...; y; })` declares `y` as well, and a scan that read the first
//     declaration to its own `;` never looked inside it.
//  3. A declaration at the very start of a body. The pass looked for a
//     declaration only just past a `;`, `{`, `(`, `}` or newline, and the first
//     statement of a body has no character before it.
//  4. An object the emitter lays out in the frame (escape.go's stack promotion,
//     emit_stmt.go's stackNew). Its reference fields are words of the frame that
//     no declaration names, because the declaration is the struct. Measured the
//     same way: a promoted object holding a 2M-int array in a field read 0 live
//     bytes with the maps on and 8 with TEYRU_NO_FRAME_MAPS=1.
//
// The perturbations this file was checked against, because a check that has
// never failed is not a check. Each is the one-line change that puts back the
// bug of one shape, each made the test fail, and each was taken out again:
//
//   - shape 1: frameDeclAt's qualifier loop never recognises a qualifier, so
//     `volatile` is read as the name. The `try` case then reports
//     `M_teyru_JsonReader_nextLong_0: v733_text is a pointer-typed object and
//     no registration follows it`, then the same for every other volatile local
//     in the prelude and the program.
//   - shape 2: framePassRange writes the declaration's text instead of scanning
//     its initializer. The `nested` case reports `M_teyru_String_chars_0: _a is
//     a pointer-typed object and no registration follows it`.
//   - shape 3: the position at the start of a body is not a declaration
//     position. The `try` case reports `M_teyru_String_lines_0: v22_out is a
//     pointer-typed object and no registration follows it` and, among others,
//     `M_teyru_Byte_fillCache_0: v57_c is ...`.
//   - shape 4: stackFieldWords returns "". The `stack` case reports
//     `M_teyru_HttpServer_readBody_0: f_buf is a reference field of
//     _stack_v2970_bo, the object the emitter laid out in this frame, and the
//     map does not name it`.
func TestEveryFrameWordIsMapped(t *testing.T) {
	for _, tc := range frameCases() {
		t.Run(tc.name, func(t *testing.T) {
			frameCheckCase(t, tc)
		})
	}
}

// frameCase is one program the check runs over. The prelude is compiled with
// every one of them, so most of the frames the check reads are the standard
// library's; a case is about the shapes its own method adds.
type frameCase struct {
	name string
	src  string
}

func frameCases() []frameCase {
	return []frameCase{{
		name: "try",
		// A local of a method that contains a `try` is volatile, and the object
		// it holds is the shape that mattered most: the one the collector freed
		// while live.
		src: `
class FrameTry {
  static void churn(int n) {
    Object[] keep = new Object[64]
    for (int i = 0 : i < n : i++) {
      keep[i % 64] = new Object()
    }
  }
  public static void main(String[] args) {
    int[] big = new int[2 * 1024 * 1024]
    String s = "s" + args.length
    try {
      System.out.println(s)
    } catch (Throwable t) {
      System.out.println(t)
    }
    churn(100)
    System.gc()
    System.out.println(big[0])
  }
}`,
	}, {
		name: "nested",
		// A declaration inside a declaration's initializer: the temporaries the
		// emitter makes for a `new`, for a call's arguments, and for a value in
		// flight between two calls all live there.
		src: `
class FrameNested {
  static Object pick(Object a, Object b) { return a }
  static Object[] build(int n) { return new Object[n] }
  public static void main(String[] args) {
    Object[] xs = new Object[4]
    xs[0] = pick(new Object(), build(2))
    for (int i = 0 : i < xs.length : i++) {
      xs[i] = new Object()
    }
    System.out.println(xs.length + pick("a", "b").toString())
  }
}`,
	}, {
		name: "closures",
		// Boxed values, a captured local and a string built by concatenation:
		// the words that hold what a closure and a boxing conversion created.
		src: `
class FrameClosures {
  static int twice(int n) { return n * 2 }
  public static void main(String[] args) {
    Integer boxed = 1000
    String tag = "t"
    Runnable r = () -> System.out.println(tag + boxed)
    r.run()
    System.out.println(twice(boxed) + tag.length())
  }
}`,
	}, {
		name: "stack",
		// An object the emitter lays out in the frame: a second reading of its
		// reference field is what makes it escape, so the field is the only
		// reference to the array it holds.
		src: `
class FrameHeld {
  int[] data
  FrameHeld(int n) { data = new int[n] }
  void set(int i, int v) { data[i] = v }
  int at(int i) { return data[i] }
}
class FrameStack {
  static void churn(int n) {
    Object[] keep = new Object[64]
    for (int i = 0 : i < n : i++) {
      keep[i % 64] = new Object()
    }
  }
  public static void main(String[] args) {
    FrameHeld h = new FrameHeld(2 * 1024 * 1024)
    h.set(0, 21)
    churn(100)
    System.gc()
    System.out.println(h.at(0))
  }
}`,
	}, {
		name: "reassign",
		// A local created by `new` and then given a second object of the same
		// class. escape.go does not promote it (a promoted local's pointer word
		// is left out of the map -- see the exemption below), so its declaration
		// is an ordinary registered one. If promotion were allowed here, the
		// second assignment would put a heap object in a word the map does not
		// name, and the check reads the absence of a registration as exactly
		// that: a missing root rather than a cost.
		src: `
class FrameBox {
  long v
  FrameBox(long x) { v = x }
  long get() { return v }
}
class FrameReassign {
  static void churn(int n) {
    Object[] keep = new Object[64]
    for (int i = 0 : i < n : i++) {
      keep[i % 64] = new Object()
    }
  }
  public static void main(String[] args) {
    FrameBox b = new FrameBox(1)
    long s = 0
    for (int i = 0 : i < 100 : i++) {
      if ((i & 1) == 0) {
        b = new FrameBox(i)
      }
      s += b.get()
    }
    churn(100)
    System.gc()
    System.out.println(s)
  }
}`,
	}, {
		name: "arrowreassign",
		// The same reseat through a switch arrow body: the assignment lives in
		// ArrowX, not a statement block, so a walker that only walks Body
		// never sees it and promotion would leave the heap object in an
		// unregistered word (found by review; the C-text mirror catches the
		// emitted assignment regardless of how the walk missed it).
		src: `
class FrameBox {
  long v
  FrameBox(long x) { v = x }
  long get() { return v }
}
class FrameArrowReassign {
  static void churn(int n) {
    Object[] keep = new Object[64]
    for (int i = 0 : i < n : i++) {
      keep[i % 64] = new Object()
    }
  }
  public static void main(String[] args) {
    FrameBox b = new FrameBox(1)
    long s = 0
    for (int i = 0 : i < 100 : i++) {
      switch (i & 1) {
        case 0 -> b = new FrameBox(i)
        default -> {}
      }
      s += b.get()
    }
    churn(100)
    System.gc()
    System.out.println(s)
  }
}`,
	},
	}
}

// frameFunc is one generated function: its text and the name its own frame
// comment gives it.
type frameFunc struct {
	name string
	text string
}

// emitFrameCase compiles one program the way the driver does -- the standard
// library first, then the program -- and returns the generated C.
func emitFrameCase(t *testing.T, src string) string {
	t.Helper()
	diags := &source.Diagnostics{}
	var files []*ast.File
	for _, f := range lib.Files() {
		files = append(files, parser.Parse(source.NewFile("<lib>/"+f.Name, f.Source), diags))
	}
	files = append(files, parser.Parse(source.NewFile("frames_test.teyru", src), diags))
	if diags.HasErrors() {
		t.Fatalf("parse: %v", diags)
	}
	prog := sema.Check(files, diags)
	if diags.HasErrors() {
		t.Fatalf("semantic errors in the test program: %v", diags)
	}
	c, _ := Emit(prog, Debug{})
	return c
}

// frameCounts is what the check proves it looked at.
type frameCounts struct {
	decls     int // pointer-typed declarations examined
	qualified int // ... with a qualifier between the stars and the name
	nested    int // ... inside another declaration's initializer
	atStart   int // ... at the very start of a body
	fields    int // reference fields of stack-promoted objects examined
	copied    int // ... copy temporaries exempt from registration (frames.go)
	stackptr  int // ... pointers to stack-promoted objects exempt from it
}

// frameCheckCase runs the whole check over one program.
func frameCheckCase(t *testing.T, tc frameCase) {
	t.Helper()
	c := emitFrameCase(t, tc.src)
	refs := classRefFields(c)
	funcs := mappedFrames(c)
	if len(funcs) < 100 {
		t.Fatalf("only %d mapped frames in the generated C; the check would prove nothing", len(funcs))
	}
	var counts frameCounts
	for _, f := range funcs {
		frameCheckFunc(t, f, refs, &counts)
	}
	if counts.decls < 100 {
		t.Errorf("only %d pointer-typed declarations were checked", counts.decls)
	}
	// The shapes the check exists for, each of which the emitter must keep
	// producing: a green run over programs that no longer contain them would be
	// a green run over nothing.
	if counts.qualified == 0 {
		t.Error("no declaration carried a qualifier between the stars and the name; the volatile shape is not covered")
	}
	if counts.nested == 0 {
		t.Error("no declaration sat inside another declaration's initializer; that shape is not covered")
	}
	if counts.atStart == 0 {
		t.Error("no body began with a declaration; that shape is not covered")
	}
	if counts.fields == 0 {
		t.Error("no stack-promoted object with a reference field was found; that shape is not covered")
	}
	if counts.copied == 0 {
		t.Error("no copy temporary was exempt from registration; the array-access shape is not covered")
	}
	if counts.stackptr == 0 {
		t.Error("no pointer to a stack-promoted object was exempt from registration; the promotion shape is not covered")
	}
}

// ------------------------------------------------------------- the frames

var (
	// frameDefRe finds a function definition: a line that ends in a `{` and
	// whose text before it is a signature rather than a call or a declaration.
	frameDefRe = regexp.MustCompile(`(?m)^[A-Za-z_][^\n()]*\([^\n;]*\)[ \t]*\{[ \t]*$`)
	// frameEnterRe finds the call that links a frame into the thread's chain; a
	// function with none has no map.
	frameEnterRe = regexp.MustCompile(`ty_frame_enter\(&_tyfr, _tyfs, \d+, \d+\); /\* frame (\w+) \*/`)
	// framePutRe is a registration, anywhere: this is the set of words a frame's
	// map names.
	framePutRe = regexp.MustCompile(`ty_frame_put\(&_tyfr, \d+, \(void\*\)&(\w+)(\.ex)?\);`)
	// frameProloguePutRe is one line of the block of registrations the emitter
	// writes after frame_enter -- the words it put in the map itself: the
	// parameters and the words for values in flight.
	frameProloguePutRe = regexp.MustCompile(`[ \t]*ty_frame_put\(&_tyfr, \d+, \(void\*\)&\w+(\.ex)?\);[ \t]*\n`)
)

// mappedFrames splits the generated C into the functions that carry a map.
func mappedFrames(c string) []frameFunc {
	var out []frameFunc
	for _, loc := range frameDefRe.FindAllStringIndex(c, -1) {
		brace := strings.IndexByte(c[loc[0]:loc[1]], '{')
		if brace < 0 {
			continue
		}
		text := c[loc[0]:cFuncEnd(c, loc[0]+brace)]
		if m := frameEnterRe.FindStringSubmatch(text); m != nil {
			out = append(out, frameFunc{name: m[1], text: text})
		}
	}
	return out
}

// cFuncEnd returns the offset just past the `}` that closes the brace at `i`,
// skipping string and character literals: a brace inside a literal is not a
// brace.
func cFuncEnd(c string, i int) int {
	depth := 0
	for j := i; j < len(c); j++ {
		switch c[j] {
		case '{':
			depth++
		case '}':
			depth--
			if depth == 0 {
				return j + 1
			}
		case '"', '\'':
			q := c[j]
			for j++; j < len(c); j++ {
				if c[j] == '\\' {
					j++
					continue
				}
				if c[j] == q {
					break
				}
			}
		}
	}
	return len(c)
}

// --------------------------------------------------------- the two checks

// frameCheckFunc checks one frame: every declaration of a pointer-typed object
// in its body is followed by a registration of that object, and every reference
// field of an object the emitter laid out in the frame is registered too.
//
// The body starts where the prologue ends. The emitter writes the prologue --
// the frame record, the slot array, the `ty_frame_enter` call and the
// registrations that follow it -- before the body it captured and rewrote, so
// what follows that block is the text the pass scanned.
func frameCheckFunc(t *testing.T, f frameFunc, refs map[string][]string, counts *frameCounts) {
	t.Helper()
	loc := frameEnterRe.FindStringIndex(f.text)
	if loc == nil {
		return
	}
	body := strings.TrimPrefix(f.text[loc[1]:], "\n")
	for {
		m := frameProloguePutRe.FindStringIndex(body)
		if m == nil || m[0] != 0 {
			break
		}
		body = body[m[1]:]
	}
	// The pass names a word once its registration has been seen, in scan
	// order: seed from the prologue registrations only (everything before
	// the body), and let frameCheckDecls add each name as its registration
	// is confirmed. Seeding from the whole function would also accept a
	// copy whose source is registered later, out of scope, or already
	// given back -- shapes the pass itself rejects.
	named := map[string]bool{}
	for _, m := range framePutRe.FindAllStringSubmatch(f.text[:len(f.text)-len(body)], -1) {
		named[m[1]] = true
	}
	frameCheckDecls(t, f, body, named, counts)
	frameCheckStackFields(t, f, body, refs, counts)
}

// frameCheckDecls is the rule frames.go states: after every declaration of a
// pointer-typed C object, the address of that object is written into the
// frame's slot array.
func frameCheckDecls(t *testing.T, f frameFunc, body string, named map[string]bool, counts *frameCounts) {
	t.Helper()
	decls := frameDeclRe.FindAllStringSubmatchIndex(body, -1)
	// Where one declaration sits inside another's initializer, which is where
	// the emitter puts a statement expression's temporaries.
	open := []int{}
	nested := make([]bool, len(decls))
	for i, m := range decls {
		for len(open) > 0 && open[len(open)-1] <= m[0] {
			open = open[:len(open)-1]
		}
		nested[i] = len(open) > 0
		if body[m[10]:m[11]] == "=" {
			if end := cDeclEnd(body, m[1]-1); end > m[0] {
				open = append(open, end)
			}
		}
	}
	for i, m := range decls {
		typ := body[m[2]:m[3]]    // the type
		qual := body[m[6]:m[7]]   // what stood between the stars and the name
		name := body[m[8]:m[9]]   // the declared name
		term := body[m[10]:m[11]] // the `=` or `;` that ends the head
		if strings.Contains(typ, "typeof") {
			// `__typeof__(EXPR) n` declares an object whose type is not written
			// as a pointer type; frameCheckCopies reads what it copies instead.
			continue
		}
		if isPrimitiveCType(typ) {
			/* A pointer to a C primitive is not a reference: it points at a
			   local, at a loop counter, or into the middle of an array whose
			   owner is named somewhere else. Registering one takes the
			   variable's address, which keeps a loop counter out of a
			   register, and hands the collector a word that can only fail its
			   validity test. The emitter's pass skips them (frames.go), so
			   this check must skip them too. */
			continue
		}
		counts.decls++
		if qual != "" {
			counts.qualified++
		}
		if nested[i] {
			counts.nested++
		}
		if m[0] == 0 && !strings.ContainsAny(body[:1], "\n;{(") {
			// The region begins with the declaration, so the pass has no
			// separator to look past: this is the first statement of a body.
			counts.atStart++
		}
		end := m[1]
		if term == "=" {
			if end = cDeclEnd(body, m[1]-1); end < 0 {
				t.Errorf("frame %s: the declaration of %s does not end", f.name, name)
				continue
			}
		}
		if !frameRegAt(body, end, name) {
			// A _tl temporary is a receiver bound for a leaf callee:
			// no collection can run while it holds the receiver (the
			// callee has no collecting call and its arguments here are
			// call-free), so frames.go leaves it unregistered by name.
			if strings.HasPrefix(name, "_tl") && term == "=" {
				continue
			}
			// A pointer to an object the emitter laid out in this frame
			// (`_stack_...`) names no heap object, so its word is left out
			// of the map: the object's reference fields are the frame's
			// words and are registered where it is declared (the `fields`
			// count above), and a stack address is not something the
			// collector's validity test can free. The condition that makes
			// it safe is re-derived here from the text alone: the pointer is
			// never reseated, because escape.go refuses to promote a
			// variable that is (findStackLocals), and a reseated one stays
			// on the heap with an ordinary registered declaration. A kill of
			// the promoted object's own pointer (`v = NULL`) is not a
			// reseat.
			if term == "=" && testStackObjectPointer(body[m[10]+1:end-1]) && !testReseated(body, name, end) {
				counts.stackptr++
				continue
			}
			// A copy temporary of a named word, consumed in its own
			// statement with no intervening call or reseat, needs no
			// registration of its own: the word it was copied from names
			// the object throughout. frameCopyExempt re-derives that
			// condition from this text (the statement-end marker the pass
			// saw is consumed in the output, but a temporary's name is
			// unique to its statement expression, so its last mention in
			// the body is its last use).
			if strings.HasPrefix(name, "_") && term == "=" && frameCopyExempt(body, m[10], end, name, named) {
				counts.copied++
				continue
			}
			t.Errorf("frame %s: %s is a pointer-typed object and no registration follows it:\n\t%s",
				f.name, name, frameSnippet(body, m[0]))
		}
		// A registration the check just confirmed names the word from here
		// on, exactly as the pass's named-so-far set does.
		if frameRegAt(body, end, name) {
			named[name] = true
		}
	}
	// The same rule for a catch frame's exception: `tycatch c;` is a struct,
	// and the reference it holds is the handler's.
	for _, m := range frameCatchRe.FindAllStringSubmatchIndex(body, -1) {
		name := body[m[2]:m[3]]
		if !frameRegAt(body, m[1], name+".ex") {
			t.Errorf("frame %s: the catch frame's %s holds an exception and no registration follows it:\n\t%s",
				f.name, name, frameSnippet(body, m[0]))
		}
	}
	frameCheckCopies(t, f, body, named)
}

// frameCheckCopies checks the declarations whose type the C does not spell: a
// `__typeof__(EXPR) n = (EXPR);` temporary. What makes its word safe is that it
// holds a copy of a value the map already names -- every expression that
// creates an object goes into a frame word first (frameTemp), and a read of a
// named object's field is reachable from that object -- so a copy whose
// expression names a word of this map needs no registration of its own, and one
// whose expression names none is a word nothing names.
func frameCheckCopies(t *testing.T, f frameFunc, body string, named map[string]bool) {
	t.Helper()
	for _, m := range frameTypeofRe.FindAllStringSubmatchIndex(body, -1) {
		expr := body[m[2]:m[3]]
		name := body[m[4]:m[5]]
		term := body[m[6]:m[7]]
		if !frameCastRe.MatchString(expr) {
			continue // not a copy of a reference
		}
		end := m[1]
		if term == "=" {
			if end = cDeclEnd(body, m[1]-1); end < 0 {
				continue
			}
		}
		if frameRegAt(body, end, name) || frameMentions(expr, named) {
			continue
		}
		t.Errorf("frame %s: the copy %s = %s holds a reference and neither it nor anything it names is registered:\n\t%s",
			f.name, name, expr, frameSnippet(body, m[0]))
	}
}

// testEnclosingClose returns the offset of the `}` closing the innermost
// brace block that contains offset at, or -1 if there is none. The backward
// scan does not skip literals (a literal brace before the declaration would
// miscount and merely lose the bound, which rejects, never accepts); the
// forward scan does skip them.
func testEnclosingClose(body string, at int) int {
	if at < 0 {
		return -1
	}
	opener := -1
	depth := 0
	for i := at - 1; i >= 0 && opener == -1; i-- {
		switch body[i] {
		case '}':
			depth++
		case '{':
			if depth == 0 {
				opener = i
			} else {
				depth--
			}
		}
	}
	if opener == -1 {
		return -1
	}
	depth = 0
	for i := opener; i < len(body); i++ {
		switch body[i] {
		case '"', '\'':
			q := body[i]
			for i++; i < len(body) && body[i] != q; i++ {
				if body[i] == '\\' {
					i++
				}
			}
		case '{':
			depth++
		case '}':
			depth--
			if depth == 0 {
				return i
			}
		}
	}
	return -1
}

// frameCopyExempt re-derives, from the generated text alone, the condition
// under which a copy temporary needs no registration: its initializer (after
// eqPos, the `=` of its declaration, to declEnd) is a plain copy of an
// identifier this frame's map names, and between the declaration and the
// temporary's last mention there is no reseat of either word (a plain call
// is allowed: the source word still names the object while it runs).
// Differences from the pass's own reading, all forced by reading the output
// text: ty_frame_put is allowed among the calls (the registrations the pass
// inserted for other temporaries are in this text, and none of them collects
// -- writing a slot address is all they do), ty_frame_leave likewise (it
// unlinks the frame, inserted by frameLeave after the pass ran), and the
// statement-end bound is the close of the temporary's own statement
// expression (testEnclosingClose), because a name can recur in a duplicated
// copy of the same expression in a later statement expression.
func frameCopyExempt(body string, eqPos, declEnd int, name string, named map[string]bool) bool {
	src, ok := testCopySource(body[eqPos+1 : declEnd-1])
	strict := false
	if !ok || !named[src] {
		g, gok := staticCopySource(body[eqPos+1 : declEnd-1])
		if !gok {
			return false
		}
		src, strict = g, true
	}
	re := regexp.MustCompile(`\b` + regexp.QuoteMeta(name) + `\b`)
	locs := re.FindAllStringIndex(body[declEnd:], -1)
	if len(locs) == 0 {
		return true
	}
	end := declEnd + locs[len(locs)-1][1]
	// A temporary's name can recur in a later copy of the same expression
	// (the seq lowering duplicates an operand for its typeof and its value),
	// in a different statement expression of the same statement. Its own
	// uses end where its statement expression closes: bound the region
	// there when a later mention lies past the close.
	if closeIdx := testEnclosingClose(body, strings.LastIndex(body[:eqPos], name)); closeIdx > declEnd && closeIdx < end {
		end = closeIdx
	}
	region := body[declEnd:end]
	if strings.Contains(region, "({") || strings.Contains(region, "(*") || strings.Contains(region, "](") {
		return false
	}
	if regexp.MustCompile(`\bgoto\b`).MatchString(region) {
		return false
	}
	for _, m := range frameCallRe.FindAllStringSubmatch(region, -1) {
		switch m[1] {
		case "ty_npe_msg", "ty_aioobe", "ty_frame_put", "ty_frame_leave", "if", "while", "for", "switch", "sizeof", "return":
		default:
			// A plain call may run the collector, but the source word
			// still names the object while it does (copyTempExempt in
			// frames.go proves it), so the copy needs no word of its own.
			if strict {
				switch m[1] {
				case "ty_npe_msg", "ty_aioobe", "ty_ioobe", "ty_array_store_ref":
				default:
					return false
				}
			}
		}
	}
	for _, w := range []string{src, name} {
		wre := regexp.MustCompile(`\b` + regexp.QuoteMeta(w) + `\b`)
		for _, mm := range wre.FindAllStringIndex(region, -1) {
			p := mm[0]
			for p > 0 && (region[p-1] == ' ' || region[p-1] == '\t') {
				p--
			}
			if p >= 2 && (region[p-2:p] == "++" || region[p-2:p] == "--") {
				return false
			}
			if p > 0 && region[p-1] == '&' && (p == 1 || region[p-2] != '&') {
				return false
			}
			q := mm[1]
			for q < len(region) && (region[q] == ' ' || region[q] == '\t' || region[q] == '\n') {
				q++
			}
			if q >= len(region) {
				continue
			}
			if q+1 < len(region) && (region[q:q+2] == "++" || region[q:q+2] == "--") {
				return false
			}
			c := region[q]
			if c == '=' && (q+1 >= len(region) || region[q+1] != '=') {
				return false
			}
			if strings.IndexByte("+-*/%&|^", c) >= 0 && q+1 < len(region) && region[q+1] == '=' {
				return false
			}
			if q+2 < len(region) && region[q+1] == '=' && (region[q:q+2] == "<<" || region[q:q+2] == ">>") {
				return false
			}
		}
	}
	return true
}

var frameCallRe = regexp.MustCompile(`([A-Za-z_]\w*)[ \t]*\(`)

// testCopySource strips casts and wrapping parentheses from an initializer
// and reports the identifier that remains, if that is all there is.
func testCopySource(init string) (string, bool) {
	t := strings.TrimSpace(init)
	for strings.HasPrefix(t, "(") {
		match := -1
		depth := 0
		for i := range t {
			if t[i] == '(' {
				depth++
			}
			if t[i] == ')' {
				depth--
				if depth == 0 {
					match = i
					break
				}
			}
		}
		if match == -1 {
			return "", false
		}
		rest := strings.TrimSpace(t[match+1:])
		if rest == "" {
			t = strings.TrimSpace(t[1:match])
			continue
		}
		inner := t[1:match]
		if !strings.Contains(inner, "*") {
			return "", false
		}
		bad := false
		for i := range inner {
			c := inner[i]
			if !(c == ' ' || c == '\t' || c == '*' || isIdentByte(c)) {
				bad = true
			}
		}
		if bad {
			return "", false
		}
		t = rest
	}
	if t == "" {
		return "", false
	}
	for i := range t {
		if !isIdentByte(t[i]) {
			return "", false
		}
	}
	if t[0] >= '0' && t[0] <= '9' {
		return "", false
	}
	return t, true
}

// testStackObjectPointer reports whether an initializer is `&_stack_<name>`,
// the address of an object the emitter laid out in this frame. Read
// independently of frames.go's stackObjectPointer on purpose: the check must be
// able to disagree with the pass.
func testStackObjectPointer(init string) bool {
	t := strings.TrimSpace(init)
	if !strings.HasPrefix(t, "&_stack_") {
		return false
	}
	for _, c := range t[1:] {
		if !strings.ContainsRune("_abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789", c) {
			return false
		}
	}
	return true
}

// testReseated reports whether `name` is assigned after position `from` with
// anything but NULL, which is what would make an unregistered pointer word able
// to name a heap object later. `name == NULL` is a comparison, and
// `name = NULL` is the statement-end kill, so neither counts.
func testReseated(body, name string, from int) bool {
	for _, at := range wordOccurrences(body[from:], name) {
		i := from + at + len(name)
		for i < len(body) && (body[i] == ' ' || body[i] == '\t' || body[i] == '\n') {
			i++
		}
		if i >= len(body) || body[i] != '=' {
			continue
		}
		if i+1 < len(body) && body[i+1] == '=' {
			continue
		}
		j := i + 1
		for j < len(body) && (body[j] == ' ' || body[j] == '\t' || body[j] == '\n') {
			j++
		}
		if strings.HasPrefix(body[j:], "NULL") {
			continue
		}
		return true
	}
	return false
}

// frameCheckStackFields checks the words of an object the emitter laid out in
// the frame: the object is a struct, its reference fields are words of the
// frame, and no declaration of a pointer names them. Which fields those are is
// the class's layout, and the generated C states it itself, in the assertions
// under the class record: _Static_assert(offsetof(struct C_X, f_y) == n).
func frameCheckStackFields(t *testing.T, f frameFunc, body string, refs map[string][]string, counts *frameCounts) {
	t.Helper()
	for _, m := range frameStackDeclRe.FindAllStringSubmatch(body, -1) {
		ctype, slot := m[1], m[2]
		for _, field := range refs[ctype] {
			counts.fields++
			if !strings.Contains(body, "(void*)&"+slot+"."+field+");") {
				t.Errorf("frame %s: %s is a reference field of %s, the object the emitter laid out in this frame, and the map does not name it",
					f.name, field, slot)
			}
		}
	}
}

// classRefFields maps a generated struct name to the reference fields the
// emitted C says it has, from the assertions that tie the field layout to the
// offsets the collector walks.
func classRefFields(c string) map[string][]string {
	out := map[string][]string{}
	for _, m := range offsetofRe.FindAllStringSubmatch(c, -1) {
		out[m[1]] = append(out[m[1]], m[2])
	}
	return out
}

// ------------------------------------------------------------- the readers

var (
	// frameDeclRe reads the head of a declaration of a pointer-typed C object:
	// a type (words, or a `__typeof__(...)`), at least one `*`, an optional
	// qualifier run, the name, and the `=` or `;` after it. The head is where
	// the match ends, so the scan goes on inside an initializer -- which is
	// where the declarations of a statement expression are.
	frameDeclRe = regexp.MustCompile(`(?:^|[;{}(\n])[ \t]*` +
		`((?:__typeof__\((?:[^()]|\([^()]*\))*\)|[A-Za-z_]\w*)(?:[ \t]+[A-Za-z_]\w*)*?)` +
		`[ \t]*(\*+)[ \t]*((?:(?:volatile|const|restrict|__restrict|__restrict__)[ \t]+)*)([A-Za-z_]\w*)[ \t]*([=;])`)
	// frameCatchRe reads `tycatch c;`.
	frameCatchRe = regexp.MustCompile(`(?:^|[;{}(\n])[ \t]*tycatch[ \t]+([A-Za-z_]\w*)[ \t]*;`)
	// frameTypeofRe reads a `__typeof__(EXPR) n` declaration.
	frameTypeofRe = regexp.MustCompile(`(?:^|[;{}(\n])[ \t]*__typeof__\(((?:[^()]|\([^()]*\))*)\)[ \t]+([A-Za-z_]\w*)[ \t]*([=;])`)
	// frameCastRe is a cast to a pointer type, which is how the emitter renders
	// a reference-valued operand; a `__typeof__` around an expression without
	// one is a value that is not a reference.
	frameCastRe = regexp.MustCompile(`\([A-Za-z_]\w*[ \t]*\*+\)`)
	// frameStackDeclRe reads a stack-promoted object: the struct, by value.
	frameStackDeclRe = regexp.MustCompile(`(?:^|[;{}(\n])[ \t]*([A-Za-z_]\w*)[ \t]+(_stack_[A-Za-z_]\w*)[ \t]*;`)
	// offsetofRe reads the generated assertions about a class's reference
	// fields: the offset the collector walks, and the name it walks to.
	offsetofRe = regexp.MustCompile(`offsetof\(struct (\w+), (\w+)\)`)
	// framePutHead is the front of a registration.
	framePutHead = "ty_frame_put(&_tyfr, "
)

// frameRegAt reports whether a registration of `name` follows position `i`.
func frameRegAt(s string, i int, name string) bool {
	tail := strings.TrimLeft(s[i:], " \t")
	if !strings.HasPrefix(tail, framePutHead) {
		return false
	}
	rest := tail[len(framePutHead):]
	k := 0
	for k < len(rest) && rest[k] >= '0' && rest[k] <= '9' {
		k++
	}
	if k == 0 {
		return false
	}
	return strings.HasPrefix(rest[k:], ", (void*)&"+name+");")
}

// cDeclEnd returns the offset just past the `;` that ends a declaration whose
// head ends at `i` (the `=`), tracking brackets, braces and literals so that
// the `;` it stops at is the declaration's own.
func cDeclEnd(s string, i int) int {
	depth := 0
	for j := i; j < len(s); j++ {
		switch s[j] {
		case '(', '[', '{':
			depth++
		case ')', ']', '}':
			depth--
		case '"', '\'':
			q := s[j]
			for j++; j < len(s); j++ {
				if s[j] == '\\' {
					j++
					continue
				}
				if s[j] == q {
					break
				}
			}
		case ';':
			if depth == 0 {
				return j + 1
			}
		}
	}
	return -1
}

// frameMentions reports whether an expression names one of `names`.
func frameMentions(expr string, names map[string]bool) bool {
	for _, id := range identRe.FindAllString(expr, -1) {
		if names[id] {
			return true
		}
	}
	return false
}

var identRe = regexp.MustCompile(`[A-Za-z_]\w*`)

// frameSnippet is the first line of a declaration, for a failure message.
func frameSnippet(body string, i int) string {
	s := body[i:]
	if n := strings.IndexByte(s, '\n'); n >= 0 {
		s = s[:n]
	}
	if len(s) > 160 {
		s = s[:160] + "..."
	}
	return fmt.Sprintf("%q", s)
}

// TestEveryWrittenFrameWordIsReleased is the sibling of TestEveryFrameWordIsMapped.
// That one says every word of a frame that can hold a reference is named by the
// map; this one says every word the map names, and that the body put a value in,
// is given back before the frame leaves.
//
// It is the premise the statement-end releases rest on. A value in flight lives
// in one of the frame's own words for exactly as long as the statement that
// needs it (frameTemp), and the end of that statement is where the word goes
// back to NULL. If a write is missed, the word keeps pointing at an object the
// program has dropped and the collector keeps it -- a leak, not corruption, and
// precisely what tests/programs/t245_dropped_reference measures at the end of a
// method. A check that reads the C is the only way to see it for every frame
// rather than for the one program somebody thought to write.
//
// The perturbation it was checked against: making frameTemp not record the word
// it wrote (dropping the frameUsed bookkeeping) leaves the writes unreleased and
// turns this red in every case, with lines like
//
//	frame M_teyru_String_chars_0: _tyft0 is written and its word is never given
//	back (a leak: the collector keeps what the word last pointed at)
//
// while TestEveryFrameWordIsMapped stays green -- which is the point of having
// both: one catches a word nothing names, the other a word nothing clears.
func TestEveryWrittenFrameWordIsReleased(t *testing.T) {
	for _, tc := range frameCases() {
		t.Run(tc.name, func(t *testing.T) {
			c := emitFrameCase(t, tc.src)
			funcs := mappedFrames(c)
			if len(funcs) < 100 {
				t.Fatalf("only %d mapped frames in the generated C; the check would prove nothing", len(funcs))
			}
			written := 0
			for _, f := range funcs {
				loc := frameEnterRe.FindStringIndex(f.text)
				if loc == nil {
					continue
				}
				// Which slot each frame temp was registered in: the prologue names
				// the word, so the release that gives it back can be matched to it.
				slots := map[string]string{}
				for _, m := range frameTempRegRe.FindAllStringSubmatch(f.text, -1) {
					slots[m[2]] = m[1] // the temp's name -> the slot it was given
				}
				body := f.text[loc[1]:]
				for _, m := range frameTempWriteRe.FindAllStringSubmatch(body, -1) {
					name, slot := m[1], slots[m[1]]
					if slot == "" {
						continue
					}
					written++
					if !strings.Contains(body, framePut+"(&"+frameVar+", "+slot+", NULL);") {
						t.Errorf("frame %s: %s is written and its word is never given back (a leak: the collector keeps what the word last pointed at)",
							f.name, name)
						break
					}
				}
			}
			if testing.Verbose() {
				t.Logf("cases checked=%d written frame words=%d", len(funcs), written)
			}
			if written < 50 {
				t.Errorf("only %d written frame words were checked; the check would prove nothing", written)
			}
		})
	}
}

var (
	// frameTempRegRe reads the prologue's registration of a frame temp: the word
	// it names and the slot it was given.
	frameTempRegRe = regexp.MustCompile(`ty_frame_put\(&_tyfr, (\d+), \(void\*\)&(_tyft\d+)\);`)
	// frameTempWriteRe reads a write into a frame temp's word.
	frameTempWriteRe = regexp.MustCompile(`(_tyft\d+) = \(void\*\)\(`)
)

// TestFactoryFrameElision pins the stop-point argument factoryBodyNoCollect
// makes. A one-statement `return new C(args...)` factory may drop its frame map
// although it allocates, because at the allocation no reference word of the
// frame is live yet, and after it the body runs no stop point at all: the
// constructor's whole exact-call graph is proved collect-free first.
//
// The cases below are the boundaries of that proof, and each unsafe one is the
// one-line change that puts a collecting call where the fresh object is named
// only by the unregistered word newExpr declares for it -- the shape that makes
// an unsound elision a use-after-free (when the factory inlines into a mapped
// caller, the word sits inside the caller's skipped extent).
func TestFactoryFrameElision(t *testing.T) {
	src := `
class FacCell {
  private long value
  public FacCell(long v) {
    value = v
  }
  public long value() {
    return value
  }
}
class FacDeep {
  private long value
  FacDeep(long v) {
    chain(v)
  }
  private void chain(long v) {
    value = v
  }
  public long value() {
    return value
  }
}
class FacAlloc {
  Object kept
  FacAlloc() {
    kept = new Object()
  }
}
class FacVirt {
  private long value
  FacVirt(long v) {
    hook(v)
  }
  void hook(long v) {
    value = v
  }
}
class FacClinit {
  static Object shared = new Object()
  private long value
  FacClinit(long v) {
    value = v
  }
  public long value() {
    return value
  }
}
class FacArg {
  private long value
  FacArg(long v) {
    value = v
  }
  public long value() {
    return value
  }
}
class FacMain {
  private static Object other = new Object()
  static FacCell makeSafe(long v) { return new FacCell(v) }
  static FacDeep makeDeep(long v) { return new FacDeep(v) }
  static FacAlloc makeAlloc() { return new FacAlloc() }
  static FacVirt makeVirt(long v) { return new FacVirt(v) }
  static FacClinit makeClinit(long v) { return new FacClinit(v) }
  static long side() { return other.hashCode() }
  static FacArg makeArg(long v) { return new FacArg(side()) }
  public static void main(String[] args) {
    long s = makeSafe(1).value() + makeDeep(2).value()
    s += makeArg(3).value() + makeAlloc().hashCode()
    s += makeVirt(4).hashCode() + makeClinit(5).value()
    System.out.println(s)
  }
}`
	c := emitFrameCase(t, src)
	for _, tc := range []struct {
		name   string
		elided bool
		why    string
	}{
		{"M_FacMain_makeSafe_0", true,
			"the constructor's body is a primitive field store"},
		{"M_FacMain_makeDeep_0", true,
			"the constructor calls a private method with no call of its own"},
		{"M_FacMain_makeAlloc_0", false,
			"the constructor allocates"},
		{"M_FacMain_makeVirt_0", false,
			"the constructor makes a virtual call the graph cannot name"},
		{"M_FacMain_makeClinit_0", false,
			"the class needs a static initialiser, which runs after the allocation"},
		{"M_FacMain_makeArg_0", false,
			"an argument calls, between the allocation and the constructor"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			body := emittedFuncText(t, c, tc.name)
			hasMap := strings.Contains(body, "ty_frame_enter(")
			if hasMap == tc.elided {
				verdict := "kept its map"
				if hasMap {
					verdict = "dropped its map"
				}
				t.Errorf("frame %s %s (%s): want elided=%v\n%s",
					tc.name, verdict, tc.why, tc.elided, body)
				return
			}
			if !tc.elided {
				return
			}
			// The proof above is about the AST; this is about the C. An
			// elided body may contain no call but the stack check, the
			// allocation, and the constructor itself -- anything else is
			// an emitter lowering the walk did not model, and a walk that
			// disagrees with the emitter while agreeing with itself
			// proves nothing.
			// The signature names the function, not a call: scan from the
			// body's opening brace.
			inner := body[strings.IndexByte(body, '{'):]
			for _, m := range factoryCallRe.FindAllStringSubmatch(inner, -1) {
				switch w := m[1]; w {
				case "ty_stack_check", "ty_alloc", "__typeof__", "return", "sizeof":
				default:
					if !strings.Contains(w, "_init__") {
						t.Errorf("elided frame %s contains a call the walk did not model: %s\n%s",
							tc.name, w, body)
					}
				}
			}
		})
	}
}

// emittedFuncText returns the definition of one emitted C function, failing the
// test when the program did not emit it at all -- a factory the pruning dropped
// would make the check above prove nothing.
// factoryCallRe reads the callee of every call in an emitted body.
var factoryCallRe = regexp.MustCompile(`\b([A-Za-z_]\w*)\s*\(`)

func emittedFuncText(t *testing.T, c, name string) string {
	t.Helper()
	re := regexp.MustCompile(`(?s)\n[^\n]*[ *]` + regexp.QuoteMeta(name) + `\([^\n]*\) \{\n.*?\n\}`)
	m := re.FindString(c)
	if m == "" {
		t.Fatalf("%s was not emitted", name)
	}
	return m
}

// TestCallerRootedFrameElision pins callerRootedBody's boundary: a body whose
// only reference words are its parameters may drop its map even though it
// calls something that can collect, because every object its map would keep is
// already named by the caller's map for the whole call, and a frame with no
// record is scanned conservatively.
//
// Each case is a one-line variant of the safe shape, and the shape that must
// keep its map is also the one that would be wrong to elide for a different
// reason: a local of its own would be retained from the conservative scan for
// the frame's whole life, a reseated parameter would let the caller's word and
// this frame's disagree, and two calls in one statement hold a created value
// across the second one.
func TestCallerRootedFrameElision(t *testing.T) {
	src := `
class CallerRootedBoxes {
  private long v
  CallerRootedBoxes(long v) {
    this.v = v
  }
  long roundTrip(Object other) {
    return v + other.hashCode()
  }
}
class CallerRootedSink {
  static Object keep = null
  public static Object forward(Object o, Object[] args) {
    if (args.length != 1) {
      return twoCalls(o)
    }
    return keepOf(o)
  }
  public static Object local(Object o) {
    Object copy = o
    keep = copy
    return copy
  }
  public static Object reseat(Object o) {
    o = new Object()
    return o
  }
  public static Object twoCalls(Object o) {
    return String.valueOf(String.valueOf(o).hashCode())
  }
  public static Object plainForward(Object o) {
    return keepOf(o)
  }
  static Object keepOf(Object o) {
    keep = o
    return o
  }
  public static long primitiveForward(long n) {
    return n + 1
  }
}
class CallerRootedMain {
  public static void main(String[] args) {
    Object o = new Object()
    Object[] a = new Object[1]
    System.out.println(CallerRootedSink.forward(o, a))
    System.out.println(CallerRootedSink.local(o) == CallerRootedSink.keep)
    System.out.println(CallerRootedSink.reseat(o).hashCode())
    System.out.println(CallerRootedSink.twoCalls(o))
    System.out.println(CallerRootedSink.plainForward(o) == o)
    System.out.println(CallerRootedSink.primitiveForward(41))
  }
}`
	c := emitFrameCase(t, src)
	for _, tc := range []struct {
		name   string
		elided bool
		why    string
	}{
		{"M_CallerRootedSink_forward_0", true,
			"parameters, a cold branch and one direct call per statement"},
		{"M_CallerRootedSink_primitiveForward_0", true,
			"a value type parameter forwarded, no reference word at all"},
		{"M_CallerRootedSink_plainForward_0", true,
			"one call, its result returned"},
		{"M_CallerRootedSink_local_0", false,
			"a local of its own is a word the kills would have released"},
		{"M_CallerRootedSink_reseat_0", false,
			"the parameter is reseated"},
		{"M_CallerRootedSink_twoCalls_0", false,
			"a created value is held across a second call in the same statement"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			body := emittedFuncText(t, c, tc.name)
			hasMap := strings.Contains(body, "ty_frame_enter(")
			if hasMap == tc.elided {
				verdict := "kept its map"
				if hasMap {
					verdict = "dropped its map"
				}
				t.Errorf("frame %s %s (%s): want elided=%v\n%s",
					tc.name, verdict, tc.why, tc.elided, body)
			}
		})
	}
}
