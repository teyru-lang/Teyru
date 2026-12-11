package codegen

import (
	"fmt"
	"hash/fnv"
	"os"
	"strings"

	"github.com/teyru-lang/Teyru/internal/ast"
)

// This file is the C back end's half of the collector's frame maps, and it is
// the half that has to be right: a map that names every word of a frame that
// holds a reference lets the collector stop scanning that frame's words one at a
// time, and a map that misses one turns the collector into a use-after-free that
// shows up as a wrong answer days later.
//
// A map is what the generated function tells the runtime about its own frame,
// and there are three parts to it:
//
//   - the words. `framePass` reads the emitted body and, after every declaration
//     of a pointer-typed C object, writes the address of that object into the
//     frame's slot array. Every reference a generated function keeps in a
//     variable, a parameter or a statement expression's temporary is a
//     pointer-typed object, and a declaration of one is a declaration the pass
//     sees: the pass works on the text because that is where those declarations
//     are -- the emitter writes them in a hundred places, and a rule that had to
//     be applied at each of them would be a rule with a hundred chances to be
//     forgotten. One word in a frame is not a declaration of a pointer: the
//     reference fields of an object the emitter lays out in the frame itself
//     (escape.go's stack promotion), whose declaration is a struct. No text
//     scan can know a struct's fields, so the emitter names them where it lays
//     the object out and the pass gives them slots there (frameFieldsMark).
//     `TestEveryFrameWordIsMapped` in frames_test.go is the check that the rule
//     did not get one, over the C of real programs.
//
//     The rule is a rule and not a heuristic because of what a miss costs. A
//     word a map does not name, in a frame that has a map, is not retention:
//     `scan_unmapped` in tyrt.c skips the extent of every frame a map covers,
//     so the word is read by nobody and the object it held is freed while the
//     program still points at it. Four shapes were exactly that before they
//     were fixed, and frames_test.go's header lists them: a qualifier between
//     the stars and the name (`T* volatile x`, i.e. every local of a method
//     with a `try`), a declaration inside another declaration's initializer, a
//     declaration at the very start of a body, and a stack-promoted object's
//     fields.
//   - the extent. The runtime's `ty_frame_enter` records the frame's C-stack
//     extent; the collector reads everything outside it conservatively. That is
//     what makes a frame the map describes precise and leaves the runtime's own
//     frames exactly as they were.
//
//   - the kill. A word that names a reference keeps the object alive for as long
//     as the word holds it, and a local that is dead but still assigned holds
//     its object to the end of the function (measured: a `try` makes every local
//     of the method volatile, the C compiler then may not drop the store, and a
//     dead 8 MB array stayed live for the whole of main -- 8194 kB of live set
//     where 2 kB was owed). `killSites` finds where a reference's last use is
//     and the emitter writes a null store after it.
//
// What is *not* in the map, and why: the C compiler's own words. A generated
// function's frame is laid out by clang or gcc, and the words it uses for the
// values it keeps across a call, for the registers it saves, and for the
// outgoing arguments of the call it is making are not ours to name. The map
// names what we can name; a frame with no map at all is scanned conservatively
// by the collector the old way, and for a frame with one the register half of
// the map (`saved[]`, read by ty_frame_enter_ out of the ABI's callee-saved
// registers) and the extent's deliberately low floor are what cover the values
// the compiler keeps where we cannot see them. The reasoning is in tyrt.h's
// tyframe section, which is also where the direction is stated: a word we can
// name and did not is the bug, and any *other* word left unnamed is a decision.

// frameRegDecl is the line every frame's prologue is built from. `_tyfs` is the
// slot array -- the addresses of the frame's reference words -- and `_tyfs_n` is
// how many have been recorded so far; the array is sized by framePass's count.
const (
	frameVar   = "_tyfr"
	frameSlots = "_tyfs"
	// framePut is how a registration is written: through the runtime, which
	// knows how many words the frame's array holds and refuses an index past
	// the end by name rather than writing into the C compiler's words.
	framePut = "ty_frame_put"
	// frameStmtEnd is written into a body after every statement, where the
	// pass gives a statement's temporaries their words back. It is a comment
	// and the pass takes it out again.
	frameStmtEnd = "/*ty-s*/"
	// frameFieldsMark stands where a stack-promoted object is declared and
	// carries the address expressions of the reference fields that object
	// holds, up to `*/`; the pass gives each one a slot and takes the comment
	// out. A struct the emitter lays out in the frame (see stackNew) keeps its
	// reference words in the frame like any other object, and the pass cannot
	// find them by reading a declaration -- the declaration is the struct, not
	// a pointer -- so the emitter, which knows the class, names them here.
	// The loop is over the object's scope: the words are named where the object
	// is, because a prologue entry could not name a variable the prologue
	// cannot see.
	frameFieldsMark = "/*ty-f:"
)

// frameFieldsMarkFor renders the marker that has a stack-promoted object's
// reference words recorded: the address expressions of its reference fields
// (`_stack_v7_c.f_data`), which is what the pass gives slots to.
func frameFieldsMarkFor(fields []string) string {
	if len(fields) == 0 {
		return ""
	}
	return frameFieldsMark + " " + strings.Join(fields, " ") + " */"
}

// frameDeclAt reads a declaration of a pointer-typed C object that starts at or
// after `i` (which is the start of the body or just past a `;`, `{`, `(`, `}` or
// newline) and returns the declared name, where the initializer starts (`eq`,
// -1 when the declaration has none), where the declaration ends, and what it
// was.
//
// The shapes it must recognise are the ones the emitter writes: `T* x = ...`,
// `T* x;`, multi-word types (`unsigned char* p`), a qualifier between the stars
// and the name (`T* volatile x`, which is every local of a method that contains
// a `try`), and `tycatch c;` -- the last one because the exception a catch frame
// holds is a reference the handler needs and the frame's own words are the only
// place it lives.
//
// `eq` is what lets the caller look inside the initializer: a statement
// expression there declares objects of its own, and they are words of this
// frame too -- see framePassRange.
func frameDeclAt(body string, i int) (name string, isCatch bool, eq, end int, ok bool) {
	j := i
	for j < len(body) && (body[j] == ' ' || body[j] == '\t') {
		j++
	}
	/* `tycatch NAME;` first, and on its own: it is a struct rather than a
	   pointer, and the exception it holds is a reference the handler reads. */
	if strings.HasPrefix(body[j:], "tycatch") && j+7 < len(body) &&
		(body[j+7] == ' ' || body[j+7] == '\t') {
		k := j + 7
		for k < len(body) && (body[k] == ' ' || body[k] == '\t') {
			k++
		}
		ns := k
		for k < len(body) && isIdentByte(body[k]) {
			k++
		}
		if k == ns || k >= len(body) || body[k] != ';' {
			return "", false, 0, 0, false
		}
		return body[ns:k], true, -1, k + 1, true
	}
	// a run of type words: identifiers separated by whitespace
	typeStart := j
	typeEnd := j
	words := 0
	for {
		k := j
		for k < len(body) && (isIdentByte(body[k])) {
			k++
		}
		if k == j {
			break
		}
		words++
		typeEnd = k
		if k < len(body) && (body[k] == ' ' || body[k] == '\t') {
			j = k
			for j < len(body) && (body[j] == ' ' || body[j] == '\t') {
				j++
			}
			continue
		}
		j = k
		break
	}
	if words == 0 {
		return "", false, 0, 0, false
	}
	/* A pointer to a C primitive is not a reference: it points at a local, at
	   a loop counter, or into the middle of an array whose owner is named
	   somewhere else. Registering it costs the program twice -- the variable's
	   address is taken, so the C compiler can no longer keep a loop counter in
	   a register, and the collector is handed a word that can only ever fail
	   its validity test. `void*` is not in the list: it is how the emitter
	   carries a reference across an expression. */
	if isPrimitiveCType(body[typeStart:typeEnd]) {
		return "", false, 0, 0, false
	}
	// then a pointer: one or more `*` (with optional space), then an optional
	// run of qualifiers, then the name, then `=` or `;`.
	stars := 0
	for j < len(body) && (body[j] == '*' || body[j] == ' ' || body[j] == '\t') {
		if body[j] == '*' {
			stars++
		}
		j++
	}
	if stars == 0 {
		return "", false, 0, 0, false
	}
	/* A qualifier sits between the stars and the name: the emitter writes
	   `T* volatile x` for every local of a method that contains a `try`, and a
	   scan that read `volatile` as the name would leave the object that word
	   holds unnamed -- which is a missing root, not retention, because the map
	   is what makes the collector stop reading the frame word by word. */
	for {
		k := j
		for k < len(body) && (body[k] == ' ' || body[k] == '\t') {
			k++
		}
		qs := k
		for k < len(body) && isIdentByte(body[k]) {
			k++
		}
		if !isQualifier(body[qs:k]) {
			// Not a qualifier: this is the name, and the spaces the loop
			// skipped are not part of it.
			j = qs
			break
		}
		j = k
	}
	ns := j
	for j < len(body) && isIdentByte(body[j]) {
		j++
	}
	if j == ns {
		return "", false, 0, 0, false
	}
	name = body[ns:j]
	k := j
	for k < len(body) && (body[k] == ' ' || body[k] == '\t') {
		k++
	}
	if k >= len(body) || (body[k] != '=' && body[k] != ';') {
		return "", false, 0, 0, false
	}
	if body[k] == ';' {
		return name, false, -1, k + 1, true
	}
	/* With an initializer the declaration runs to the semicolon that ends it,
	   and that is not the next one: an initializer is allowed to be a statement
	   expression, and a statement expression is braces full of semicolons. The
	   scan tracks brackets, braces and string literals so that the `;` it stops
	   at is the declaration's own, and the registration is written after it --
	   writing it before the `=` would leave `T* x <reg> = ...`, which is what
	   the first version of this did. */
	end = declEnd(body, k)
	if end < 0 {
		return "", false, 0, 0, false
	}
	return name, false, k, end, true
}

// isPrimitiveCType reports whether a declaration's type words name a C
// primitive. The last word is the base type, so `unsigned char` and
// `long long` answer by it.
func isPrimitiveCType(t string) bool {
	fields := strings.Fields(t)
	if len(fields) == 0 {
		return false
	}
	switch fields[len(fields)-1] {
	case "int8_t", "int16_t", "int32_t", "int64_t",
		"uint8_t", "uint16_t", "uint32_t", "uint64_t",
		"short", "int", "long", "float", "double",
		"size_t", "intptr_t", "uintptr_t", "ptrdiff_t":
		return true
	}
	/* `char *` is deliberately not in the list: it is how a program holds the
	   bytes of a string, and the string is a heap object the word may be the
	   only name for. A pointer to an int or a double never points at one. */
	return false
}

// isQualifier reports whether a word between a declaration's stars and its name
// is a C qualifier rather than the name.
func isQualifier(w string) bool {
	switch w {
	case "volatile", "const", "restrict", "__restrict", "__restrict__":
		return true
	}
	return false
}

// declEnd returns the offset just past the `;` that ends a declaration whose
// initializer starts at `i`.
func declEnd(body string, i int) int {
	depth := 0
	for j := i; j < len(body); j++ {
		switch c := body[j]; c {
		case '(', '[', '{':
			depth++
		case ')', ']', '}':
			depth--
		case '"', '\'':
			for j++; j < len(body); j++ {
				if body[j] == '\\' {
					j++
					continue
				}
				if body[j] == c {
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

// framePass rewrites one function body so that every pointer-typed object it
// declares has its address recorded in the frame's slot array, and returns the
// number of words recorded -- which is the size that array is given in the
// prologue.
//
// A temporary's word is given back at the end of the statement that declared it.
// A temporary lives inside one statement expression, and the statement
// expression is inside one statement; leaving its word set would keep whatever
// object it was last handed alive until the frame returned, which is the same
// hole the kills close for named variables (measured on the same shape: the
// `_a` a `new int[2M]` is built in kept the array alive for the rest of main
// after the variable that was supposed to own it had been cleared). The word is
// cleared, never the variable: what the temporary holds is read out of it by the
// statement expression that made it, and the clear happens after that.
//
// The scan does not stop at the end of a declaration: the initializer of one is
// a statement expression as often as not (`T* x = (T*)({ U* y = ...; y; })`),
// and `y` is a pointer-typed object of this frame like any other. Reading the
// declaration to its own `;` and continuing from there would leave every
// declaration inside it unnamed, which is what framePassRange exists to avoid.
// One shape is not registered: an emitter temporary that is a plain copy of a
// word the map already names, consumed within its own statement with nothing
// that reseats the source word or takes either word's address (the array
// temps of boundCheck/elemStore, and the receiver temp of a call on a named
// variable). copyTempExempt states the exact condition.
func framePass(body string, first int, named map[string]bool, regs bool) (string, int) {
	n := first
	var pending []framePending
	return framePassRange(body, &n, &pending, named, regs), n - first
}

// framePending is one temporary whose slot is given back at the statement's
// end. The name rides along so the word stops being one the map names when
// its slot is cleared: a copy of it after that point copies a stale word.
type framePending struct {
	slot int
	name string
}

// framePassRange is framePass over one range of a body: the body itself, or the
// initializer of a declaration the scan has just read the `=` of.
//
// `n` is the next slot index and `pending` the temporaries of the statement
// being scanned; both are shared with the enclosing call, because a temporary
// declared inside an initializer is a temporary of the same statement and is
// given its word back at the same statement end.
//
// `named` (the words the map names so far) is shared with the enclosing call
// for the same reason: a copy of a word registered before the enclosing
// declaration is a copy of a named word there too.
//
// The range begins at a declaration position, so the scan looks for one there
// and not only after a separator: the first statement of a body is a declaration
// as often as any other, and a scan that only looked just past a `;` or a `{`
// left the first one out. A declaration inside a loop is registered once per
// iteration with the same index (see the fixed-site note below).
//
// With `regs` false no registration is written at all: the marker text is
// still consumed and initialisers still recursed into, but no `ty_frame_put`
// reaches the output. That is the shape of a body with no map (see
// emitMappedBody's leaf case), whose words nobody reads precisely because
// nothing in it can stop a thread.
func framePassRange(s string, n *int, pending *[]framePending, named map[string]bool, regs bool) string {
	var out strings.Builder
	out.Grow(len(s) + len(s)/8)
	for i := 0; i < len(s); {
		if strings.HasPrefix(s[i:], frameStmtEnd) {
			// The statement that just ended can no longer have a value in
			// flight, so the words its temporaries were recorded in go back.
			for _, p := range *pending {
				fmt.Fprintf(&out, " %s(&%s, %d, NULL);", framePut, frameVar, p.slot)
				delete(named, p.name)
			}
			*pending = (*pending)[:0]
			i += len(frameStmtEnd)
			continue
		}
		if strings.HasPrefix(s[i:], frameFieldsMark) {
			// The reference fields of an object the emitter laid out in this
			// frame: words of this frame that no declaration names, named here
			// because the emitter knows the class's layout and the pass does
			// not. They are not given back at the statement's end -- the object
			// outlives the statement -- so a dead object's field is retention
			// until the frame returns, which is this file's usual direction.
			end := strings.Index(s[i:], "*/")
			if end < 0 {
				out.WriteString(s[i:])
				break
			}
			for _, nm := range strings.Fields(s[i+len(frameFieldsMark) : i+end]) {
				if regs {
					fmt.Fprintf(&out, " %s(&%s, %d, (void*)&%s);", framePut, frameVar, *n, nm)
					*n++
				}
			}
			i += end + len("*/")
			continue
		}
		if i == 0 || strings.IndexByte(";{(\n}", s[i-1]) >= 0 {
			name, isCatch, eq, end, ok := frameDeclAt(s, i)
			if ok {
				/* A site has a fixed index, not a running one. A declaration
				   inside a loop is registered once per iteration, and a
				   counter that advanced each time would walk off the end of
				   the slot array on the second one; writing the same index
				   again is the same word. */
				// A _tl temporary is a bindCallAs receiver bound for a leaf
				// callee (emit_expr.go): no collection can run while it
				// holds the receiver -- the callee has no collecting call
				// and bindCallAs only takes the name when every rendered
				// argument is call-free too -- so registering it would
				// only take its address and spill it in a loop.
				//
				// A pointer to a stack-promoted object (stackObjectPointer)
				// is not a heap reference at all: the object is a struct in
				// this frame whose reference fields have their own slots
				// (frameFieldsMark), and the collector's validity test
				// rejects a stack address. Registering it would only take
				// the pointer's address, which keeps it -- and the object it
				// points at, whose address reaches it -- in memory: measured
				// on examples/bench_alloc, 0.87 s to 0.34 s for 800M cells at
				// -O2, and the whole promoted object is then scalarized away.
				exempt := regs && !isCatch && eq >= 0 &&
					(stackObjectPointer(s[eq+1:end-1]) ||
						strings.HasPrefix(name, "_") &&
							(strings.HasPrefix(name, "_tl") || copyTempExempt(s, eq, end, name, named)))
				if eq >= 0 {
					// The initializer is scanned for declarations of its own;
					// the registration of this one is written after them, and
					// after the `;` that ends it.
					out.WriteString(s[i:eq])
					out.WriteString(framePassRange(s[eq:end], n, pending, named, regs))
				} else {
					out.WriteString(s[i:end])
				}
				if exempt {
					// No registration, no slot, no statement-end give-back:
					// the word this copy was copied from names the object
					// for the copy's whole life (copyTempExempt), so naming
					// the copy would only take its address -- which keeps
					// it in memory in a loop, where its only job is a null
					// test and a length load.
					i = end
					continue
				}
				if regs {
					if isCatch {
						// The pending exception is the one reference a catch frame
						// holds.
						fmt.Fprintf(&out, " %s(&%s, %d, (void*)&%s.ex);", framePut, frameVar, *n, name)
					} else {
						fmt.Fprintf(&out, " %s(&%s, %d, (void*)&%s);", framePut, frameVar, *n, name)
						named[name] = true
						// The emitter's own temporaries start with an underscore;
						// the variables of the source do not. Only a temporary is
						// given back by the statement that declared it.
						if strings.HasPrefix(name, "_") {
							*pending = append(*pending, framePending{slot: *n, name: name})
						}
					}
					*n++
				}
				i = end
				continue
			}
		}
		out.WriteByte(s[i])
		i++
	}
	return out.String()
}

// copyTempExempt: temporary `name` declared at s[eq:end] needs no
// registration iff it is a plain copy of a named identifier, its last use
// is before the statement end, and no statement-expression, indirect call,
// goto and no assignment/inc/dec/address-of of source or temporary
// intervenes. A plain call may intervene: the word copied from is named by
// the map and is neither reseated nor address-taken in between, so at any
// collection the call triggers the object is still named by its source word.
// See regionBreaksExemption for the proof.
func copyTempExempt(s string, eq, end int, name string, named map[string]bool) bool {
	src, ok := simpleCopySource(s[eq+1 : end-1])
	strict := false
	if !ok || !named[src] {
		// A copy of a static field's current value needs no word either:
		// the static is a GC root the collector walks by address, so the
		// object is named for the copy's whole life -- provided nothing
		// between the copy and its last use can reseat the static.
		// regionBreaksExemption with strict=true admits only runtime
		// helpers that never write the static's cell (among them the
		// array-store barrier), so a user call that might store to the
		// field keeps the registration.
		g, gok := staticCopySource(s[eq+1 : end-1])
		if !gok {
			return false
		}
		src, strict = g, true
	}
	occ := wordOccurrences(s[end:], name)
	if len(occ) == 0 {
		return true
	}
	last := end + occ[len(occ)-1] + len(name)
	if idx := strings.Index(s[end:], frameStmtEnd); idx >= 0 && last > end+idx {
		return false
	}
	// The final use's own continuation is part of the region: a reseat or a
	// call grammatically inside it (a comma operand, a later argument) is
	// past the last occurrence but can still run before the temp is loaded
	// (C leaves operand order unspecified). Extend to the next ';' or the
	// statement-end marker, whichever comes first.
	ext := len(s) - last
	if i := strings.IndexByte(s[last:], ';'); i >= 0 && i < ext {
		ext = i
	}
	if i := strings.Index(s[last:], frameStmtEnd); i >= 0 && i < ext {
		ext = i
	}
	return !regionBreaksExemption(s[end:last+ext], src, name, strict)
}

// stackObjectPointer reports whether an initializer is the address of a
// stack-promoted object -- `&_stack_<name>`, the one shape emit_stmt.go's
// stackNew writes for the pointer a promoted local is bound to.
//
// Such a word cannot name a heap object: the object is the struct that lives in
// this very frame, so the only value the pointer can hold is its address (the
// collector's validity test rejects anything outside the heap's slabs), and its
// reference fields are separately registered where the emitter lays the struct
// out (frameFieldsMark, stackFieldWords). Registering the pointer would take its
// address for no root, which is not free: the word then lives in memory for the
// whole scope, and so does everything its address reaches, so a loop that
// promotes one small object per iteration pays a store, a cap test and an
// extent update per iteration and the object's fields are never promoted to
// registers.
//
// What makes it safe to leave out is that the pointer is never reseated with a
// heap object: findStackLocals refuses to promote a variable that is assigned
// after its declaration (except `= null`), so a promoted local's pointer can
// only ever hold the `_stack_` struct's address. A variable that is reseated
// stays on the heap, is declared like any other local, and its word is
// registered like any other.
func stackObjectPointer(init string) bool {
	t := strings.TrimSpace(init)
	if !strings.HasPrefix(t, "&") {
		return false
	}
	t = strings.TrimSpace(t[1:])
	if !strings.HasPrefix(t, "_stack_") || len(t) == len("_stack_") {
		return false
	}
	for i := range len(t) {
		c := t[i]
		if c > 127 || !isIdentByte(c) {
			return false
		}
	}
	return t[0] < '0' || t[0] > '9'
}

// simpleCopySource strips casts and wrapping parentheses from an initializer
// and reports the identifier that remains, if that is all there is. A string
// literal inside the initializer can only make this reject: the paren scan
// does not skip literals, so a literal parenthesis either leaves a quote in
// the remainder (not an identifier, not a cast) or no match at all.
func simpleCopySource(init string) (string, bool) {
	t := strings.TrimSpace(init)
	for strings.HasPrefix(t, "(") {
		match := matchingParen(t)
		if match == -1 {
			return "", false
		}
		rest := strings.TrimSpace(t[match+1:])
		if rest == "" {
			t = strings.TrimSpace(t[1:match])
			continue
		}
		if !isCastInner(t[1:match]) {
			return "", false
		}
		t = rest
	}
	for i, c := range t {
		if c > 127 || !isIdentByte(byte(c)) {
			return "", false
		}
		if i == 0 && c >= '0' && c <= '9' {
			return "", false
		}
	}
	if t == "" {
		return "", false
	}
	return t, true
}

// staticCopySource reports the static field a copy initializer loads, when
// the initializer is that load and nothing else: casts and wrapping
// parentheses stripped, and a comma is read as the class-initialisation
// guard the emitter writes before a static read, whose value operand is the
// load. The name has the `G_` prefix every static field's C name carries;
// a local never does.
func staticCopySource(init string) (string, bool) {
	t := strings.TrimSpace(init)
	for strings.HasPrefix(t, "(") {
		match := matchingParen(t)
		if match == -1 {
			return "", false
		}
		rest := strings.TrimSpace(t[match+1:])
		if rest == "" {
			t = strings.TrimSpace(topLevelLastOperand(t[1:match]))
			continue
		}
		if !isCastInner(t[1:match]) {
			return "", false
		}
		t = rest
	}
	src, ok := simpleCopySource(strings.TrimSpace(topLevelLastOperand(t)))
	if !ok || !strings.HasPrefix(src, "G_") {
		return "", false
	}
	return src, true
}

// topLevelLastOperand returns the text after the last comma at bracket
// depth zero. A comma inside a string literal mispredicts it, which can
// only make the caller reject: the remainder is then not an identifier.
func topLevelLastOperand(t string) string {
	last := 0
	depth := 0
	for i := 0; i != len(t); i++ {
		switch t[i] {
		case '(', '[', '{':
			depth++
		case ')', ']', '}':
			depth--
		case ',':
			if depth == 0 {
				last = i + 1
			}
		}
	}
	return t[last:]
}

func matchingParen(t string) int {
	depth := 0
	for i := range t {
		switch t[i] {
		case '(':
			depth++
		case ')':
			depth--
			if depth == 0 {
				return i
			}
		}
	}
	return -1
}

func isCastInner(s string) bool {
	star := false
	for _, c := range s {
		switch {
		case c == '*':
			star = true
		case c == ' ' || c == '\t' || (c <= 127 && isIdentByte(byte(c))):
		default:
			return false
		}
	}
	return star && strings.TrimSpace(s) != ""
}

// wordOccurrences returns the offsets of whole-word occurrences of name.
// Occurrences inside literals count too: that can only widen the span the
// caller checks, never narrow it.
func wordOccurrences(s, name string) []int {
	var out []int
	for i := 0; i+len(name) <= len(s); {
		j := strings.Index(s[i:], name)
		if j == -1 {
			break
		}
		at := i + j
		after := at + len(name)
		if (at == 0 || !isIdentByte(s[at-1])) && (after == len(s) || !isIdentByte(s[after])) {
			out = append(out, at)
		}
		i = at + len(name)
	}
	return out
}

// regionBreaksExemption scans the text between a copy's declaration and its
// last use for the things that disqualify it: a goto, the indirect-call
// shapes `(*` and `](`, a statement expression, and an assignment,
// increment, decrement or address-of of the source or the temporary.
// A plain call does not disqualify: it may collect, but while it runs the
// source word still names the same object (nothing in the region reseats
// it, and its address is never taken, so the callee cannot reseat it
// either), and the copy is passed to it by value. A reseat of the source
// leaves the copy alone with the object, which is what the scan below
// rejects; the indirect shapes stay rejected because the text scan cannot
// see what a function pointer loaded from memory will do with a pointer
// argument -- and it is also never produced for a plain copy temp. The
// switch below therefore has no rejecting arm any more; it is kept so the
// scan's shape stays readable next to the goto arm.
func regionBreaksExemption(region, src, name string, strict bool) bool {
	if strings.Contains(region, "({") || strings.Contains(region, "(*") || strings.Contains(region, "](") {
		return true
	}
	for i := 0; i < len(region); {
		c := region[i]
		if !isIdentByte(c) || (c >= '0' && c <= '9') {
			i++
			continue
		}
		j := i
		for j < len(region) && isIdentByte(region[j]) {
			j++
		}
		word := region[i:j]
		if word == "goto" {
			return true
		}
		k := j
		for k < len(region) && (region[k] == ' ' || region[k] == '\t' || region[k] == '\n') {
			k++
		}
		// A comment between the callee and its '(' is not skipped around:
		// the scan cannot tell what it hides, so it breaks the exemption.
		if k+1 < len(region) && region[k:k+2] == "/*" {
			return true
		}
		if k < len(region) && region[k] == '(' {
			switch word {
			default:
				if strict {
					// The source is a static field (see copyTempExempt):
					// only a runtime helper that cannot write the
					// static's cell may run in between. Anything else
					// could store a new array into the field and leave
					// the copy as the only name of the old one.
					switch word {
					case "ty_npe_msg", "ty_aioobe", "ty_ioobe", "ty_array_store_ref", "ty_frame_put", "if", "while", "for", "switch", "sizeof", "return":
					default:
						return true
					}
				}
			}
		}
		i = j
	}
	for _, w := range []string{src, name} {
		for _, at := range wordOccurrences(region, w) {
			p := at
			for p > 0 && (region[p-1] == ' ' || region[p-1] == '\t' || region[p-1] == '\n') {
				p--
			}
			if p >= 2 && (region[p-2:p] == "++" || region[p-2:p] == "--") {
				return true
			}
			if p > 0 && region[p-1] == '&' && (p == 1 || region[p-2] != '&') {
				return true
			}
			q := at + len(w)
			for q < len(region) && (region[q] == ' ' || region[q] == '\t' || region[q] == '\n') {
				q++
			}
			if q >= len(region) {
				continue
			}
			if q+1 < len(region) && (region[q:q+2] == "++" || region[q:q+2] == "--") {
				return true
			}
			c := region[q]
			if c == '=' && (q+1 >= len(region) || region[q+1] != '=') {
				return true
			}
			if strings.IndexByte("+-*/%&|^", c) >= 0 && q+1 < len(region) && region[q+1] == '=' {
				return true
			}
			if q+2 < len(region) && region[q+1] == '=' && (region[q:q+2] == "<<" || region[q:q+2] == ">>") {
				return true
			}
		}
	}
	return false
}

// ---------------------------------------------------------------- the kills

// blockKills decides where a block's own variables stop being references, and
// is the whole of the analysis: for each variable the block declares, the last
// statement *of that block* whose text mentions it. The null store goes there.
//
// Three things about that rule are what make it safe rather than clever, and
// each of them is a shape a more precise rule would get wrong:
//
//   - the unit is the statement, and a statement's text includes every nested
//     block inside it. A variable used in a loop body has its last mention at
//     the *loop* statement, so its kill is written after the loop and never
//     inside it: a kill inside the body would be seen by the next iteration,
//     which reads a variable the program believes it still has.
//
//   - only the declaring block decides. A variable declared in the enclosing
//     block and used in a branch keeps living after the branch, and a kill
//     written inside the branch -- where the analysis of the branch alone would
//     put it -- would clear a value the statements after the branch read.
//
//   - nothing is decided for a variable the block does not declare: a foreach
//     variable, a pattern binding, a capture bound to the closure's field, and
//     a variable of an enclosing function's frame all keep their object for as
//     long as their storage does. That is retention, which is what every gap in
//     this file costs; the other direction would be a reference the program
//     still needs, cleared.
//
// The `try` in the caller is why this matters at all: a method containing one
// emits all of its locals volatile, the C compiler may not then drop a store to
// one, and a dead reference therefore sits in memory for the whole of the
// method keeping its object alive. That is the shape the red test is.

// declInBlock lists the variables a block declares itself, by the C name they
// are bound to. A variable bound to anything but a plain C name -- a capture,
// which is a field of the closure -- is left out.
func (e *Emitter) declInBlock(b *ast.Block) map[*ast.Var]bool {
	out := map[*ast.Var]bool{}
	if b == nil {
		return out
	}
	var mark func(v *ast.Var)
	mark = func(v *ast.Var) {
		if v == nil || !ast.IsRef(v.Type) || v.ID < 0 {
			return
		}
		if n, ok := e.locals[v]; ok && (strings.HasPrefix(n, "this->") || n == "this") {
			return
		}
		out[v] = true
	}
	for _, s := range b.Stmts {
		if lv, ok := s.(*ast.LocalVar); ok {
			for _, d := range lv.Vars {
				mark(d.Sym)
			}
		}
	}
	return out
}

// frameLeave is the epilogue every mapped frame runs before it returns: the
// record has to leave the chain the collector walks. Written before every
// `return`, including the ones inside a finally, so a frame never outlives its
// storage. A body that falls off its end gets one too.
func frameLeave(body string) string {
	lines := strings.Split(body, "\n")
	for i, ln := range lines {
		t := strings.TrimLeft(ln, " \t")
		if strings.HasPrefix(t, "return ") || strings.HasPrefix(t, "return;") {
			indent := ln[:len(ln)-len(t)]
			lines[i] = indent + "ty_frame_leave(&" + frameVar + "); " + t
		}
	}
	return strings.Join(lines, "\n")
}

// frameID is the map's identity, for a diagnostic that has to say which function
// a suspicious word came from without putting a name in the executable: a hash
// of the function's C name, which the emitted comment beside the function spells
// out so a report can be read back to a name.
func frameID(cname string) int32 {
	h := fnv.New32a()
	h.Write([]byte(cname))
	return int32(h.Sum32() & 0x7fffffff)
}

// frameReset drops the frame context while another function's body is emitted
// inside this one. The emitters for a synthetic wrapper and for a lambda write a
// function of their own from where they are called, which can be inside the body
// of the method being mapped: the statements of that nested body are not this
// frame's, and the map being built must not claim their words.
func (e *Emitter) frameReset() func() {
	prevMap, prevUse, prevTemps, prevBase, prevUsed := e.frameMap, e.useNow, e.frameTemps, e.frameBase, e.frameUsed
	e.frameMap, e.useNow = false, nil
	return func() {
		e.frameMap, e.useNow, e.frameTemps, e.frameBase, e.frameUsed = prevMap, prevUse, prevTemps, prevBase, prevUsed
	}
}

// emitMappedBody writes a function body with its frame map around it: the
// prologue that declares the map and links it into the thread's chain, the body
// with the address of every pointer-typed object it declares recorded in it, and
// the leave before every return.
//
// `extra` are the reference words the body does not declare -- the C parameters,
// whose storage is the caller's outgoing argument area and the callee's own
// frame, and which are registered here because a parameter is a reference a
// program keeps and the map has to name it like any other.
//
// A function whose frame holds no reference at all -- an arithmetic helper, a
// getter over a primitive field -- records nothing, emits no map, and is scanned
// by the collector the way the runtime's own frames are. That is deliberate: a
// frame with no map in it costs the collector nothing and can hide nothing,
// because the conservative pass covers exactly the frames the maps do not.
func (e *Emitter) emitMappedBody(cname string, extra []string, m *ast.Method, body func()) {
	if frameMapsOff {
		// The body as it was before any of this: no map, no kill stores, no
		// words for values in flight. The collector scans the frame the way it
		// scans the runtime's own. See frameMapsOff.
		body()
		return
	}
	prevMap, prevUse := e.frameMap, e.useNow
	e.frameMap = true
	text := e.capture(body)
	e.frameMap, e.useNow = prevMap, prevUse
	if len(e.frameTemps) == 0 && leafBodyNoCollect(text) {
		// The pass still runs, with no registrations: it consumes the
		// statement-end markers the emitter left in the text.
		if e.leafFuncs == nil {
			e.leafFuncs = map[string]bool{}
		}
		e.leafFuncs[cname] = true
		reg, _ := framePass(text, 0, make(map[string]bool), false)
		e.code.WriteString(reg)
		return
	}
	if len(e.frameTemps) == 0 && callerRootedBody(text, extra) {
		// No map either, but for the opposite reason from the leaf above:
		// this body may stop the world at its calls, yet every reference
		// live at those calls is a parameter the caller handed in, named
		// in the caller's map (or reached through a word that is) for the
		// whole call -- see callerRootedBody. Not recorded in leafFuncs:
		// the body does collect, so a caller must keep registering its
		// receiver temp for it.
		reg, _ := framePass(text, 0, make(map[string]bool), false)
		e.code.WriteString(reg)
		return
	}
	if !factoryOff && len(e.frameTemps) == 0 && e.factoryBodyNoCollect(m, text) {
		// No map either, but neither of the reasons above: this body
		// DOES collect, at its allocation, and is safe unmapped only
		// because at that stop point no reference word of this frame is
		// live yet and at every stop point after it there is none --
		// see factoryBodyNoCollect for the proof per stop point. Not a
		// leafFunc: bindCallAs's receiver-temp exemption rests on the
		// callee collecting nowhere, and this one collects at ty_alloc.
		//
		// No frame temps: one would be a word holding a value across a
		// sibling call, which is exactly the shape this elision has
		// proved cannot occur -- a body that needed one keeps its map.
		// With no registrations written the pass emits no words and no
		// releases either, so the body goes out as it was captured.
		reg, _ := framePass(text, 0, make(map[string]bool), false)
		e.code.WriteString(reg)
		return
	}
	temps := e.frameTemps
	words := append(append([]string{}, extra...), temps...)
	// The words the prologue registers itself -- parameters and values in
	// flight -- are named from the start, so a copy of one of them can be
	// exempt from its own registration (copyTempExempt).
	named := make(map[string]bool, len(words))
	for _, nm := range words {
		named[nm] = true
	}
	reg, n := framePass(text, len(words), named, true)
	if n == 0 && len(words) == 0 {
		e.code.WriteString(reg)
		return
	}
	reg = frameLeave(reg)
	n += len(words)
	e.line("tyframe %s;\n", frameVar)
	for _, nm := range temps {
		// NULL, because the word is in the map from the moment the frame is
		// entered and a word nothing has written yet is whatever the stack
		// held.
		e.line("void *%s = NULL;\n", nm)
	}
	// Zeroed: a word whose registration has not run yet -- a declaration inside
	// a branch or a loop body that this execution has not reached -- holds
	// nothing, and a word holding whatever the stack had would be believed by
	// the collector as a reference.
	e.line("void *%s[%d] = {0};\n", frameSlots, n)
	e.line("ty_frame_enter(&%s, %s, %d, %d); /* frame %s */\n",
		frameVar, frameSlots, n, frameID(cname), cname)
	for i, nm := range words {
		e.line("%s(&%s, %d, (void*)&%s);\n", framePut, frameVar, i, nm)
	}
	e.code.WriteString(reg)
	e.line("ty_frame_leave(&%s);\n", frameVar)
}

// leafBodyNoCollect reports whether an emitted body has no call that could
// run the collector or park this thread while the frame is live. The check
// is on the emitted text, so it answers for what the C compiler runs,
// including runtime calls hidden in an expression lowering (class
// initialisation, an array store barrier, string concatenation).
//
// Safety: collection is cooperative -- another thread parks this one only
// at a safepoint, and this thread collects only on an allocation slow
// path or in a waiting call. A body with neither cannot be stopped, and
// cannot stop itself, while its words are live. Caller-handed words are
// named in the caller's frame for the whole call (values in flight), and
// every other word copies one of those or reaches through one, with no
// call to reseat its source. So when a collection can run, its objects
// are named without this frame, or the frame is gone. bench_oop's
// Rect.area is the shape: devirtualised, inlined by clang, yet paying a
// noinline ty_frame_enter_, a registration and a leave per call.
//
// Allowances: ty_npe_msg/ty_aioobe throw out and never return, so a live
// word is dead before anything they allocate can collect (a catching
// body lowers to rejected calls, so this frame never unwinds into its
// own handler); keywords and __typeof__ are not calls. Rejected also:
// the indirect call shape, goto, volatile (the try shape) and a
// stack-promoted field mark (words no declaration scan can see).
func leafBodyNoCollect(text string) bool {
	if strings.Contains(text, frameFieldsMark) || strings.Contains(text, "goto") || strings.Contains(text, "volatile") {
		return false
	}
	n := len(text)
	idx := 0
	for {
		p := strings.Index(text[idx:], "(*")
		if p == -1 {
			break
		}
		at := idx + p
		closeRel := strings.Index(text[at:], ")")
		if closeRel == -1 {
			return false
		}
		rest := strings.TrimLeft(text[at+closeRel+1:], " \t\n")
		if strings.HasPrefix(rest, "(") {
			return false
		}
		idx = at + 2
	}
	i := 0
	for i != n {
		c := text[i]
		if !isIdentByte(c) || strings.ContainsRune("0123456789", rune(c)) {
			i++
			continue
		}
		j := i
		for j != n && isIdentByte(text[j]) {
			j++
		}
		word := text[i:j]
		k := j
		for k != n && (text[k] == ' ' || text[k] == '\t' || text[k] == '\n') {
			k++
		}
		if k != n && text[k] == '(' {
			switch word {
			case "ty_npe_msg", "ty_aioobe", "if", "while", "for", "switch", "sizeof", "return", "__typeof__", "__typeof", "__alignof__":
			default:
				return false
			}
		}
		i = j
	}
	return true
}

// callerRootedBody reports whether a body may drop its frame map although
// it makes calls that can collect or park the thread. It is the shape of
// java.lang.reflect.Method.invoke: a few parameters forwarded to the
// runtime, a conditional cold call, and a return of one native call.
//
// Not emitting a map is safe by itself -- a frame with no record is
// scanned conservatively, in the gap between the mapped extents around it
// (scan_unmapped) -- so what this rule decides is the one thing that
// costs something: precision. The frame's map would name its parameters
// and nothing else, and every one of those words holds what the caller
// handed in, which the caller's own map names for the whole of the call
// (a local, its own parameter, a value-in-flight temp, or a static).
// Arguments read through a parameter are reachable from that parameter.
// So at a collection inside this body the objects its map would have kept
// are kept anyway, and dropping it removes a ty_frame_enter_, a
// registration per parameter and a leave per call -- measured on
// examples/bench_invoke's loop, 16.5 ns to 12.0 ns an iteration, where
// the frame's words were the receiver and the argument array alone.
//
// The three conditions below all keep the frame's words to exactly those
// parameters, which is what makes the trade free rather than merely safe:
//
//   - no pointer-typed declaration of its own, and no frame temps (the
//     caller checks those): the frame holds no word of its own that a
//     collection would find through the conservative scan and that the
//     frame's kills would have released before the return.
//   - a parameter is never reseated and its address is never taken: the
//     parameter word keeps answering what the caller named, so the two
//     words (the caller's and this frame's copy) cannot disagree about
//     what is live.
//   - at most one counted call per statement: a body that calls twice in
//     one statement (`f(g(), h())`) could hold g()'s object in a register
//     across h() -- the shape frameTemp exists for -- and in a body
//     without a map that value would be found only if some callee happened
//     to spill it. It is safe (the word a spill lands in is real) but it
//     is the accident this rule does not want to depend on, and such a
//     body is exactly the one whose frame grows a temp word anyway.
//     ty_npe_msg/ty_aioobe do not count: they never return.
//
// Rejected as in leafBodyNoCollect: the indirect-call shape, goto,
// volatile (the try shape, whose catch words this scan cannot see) and a
// stack-promoted field mark. The scans are textual, like the leaf rule's,
// so a string literal containing a declaration or a call shape only ever
// rejects.
func callerRootedBody(text string, params []string) bool {
	if strings.Contains(text, frameFieldsMark) || strings.Contains(text, "goto") || strings.Contains(text, "volatile") {
		return false
	}
	// No pointer-typed declaration, at the same positions the frame pass
	// scans (framePassRange): a declaration here is a word that could
	// hold a created object across a call. frameDeclAt already refuses
	// primitive types, so loop counters and the like do not count.
	for i := 0; i < len(text); i++ {
		if i == 0 || strings.IndexByte(";{(\n}", text[i-1]) >= 0 {
			if _, _, _, _, ok := frameDeclAt(text, i); ok {
				return false
			}
		}
	}
	// No indirect call: the leaf scan's shape.
	idx := 0
	for {
		p := strings.Index(text[idx:], "(*")
		if p == -1 {
			break
		}
		at := idx + p
		closeRel := strings.Index(text[at:], ")")
		if closeRel == -1 {
			return false
		}
		rest := strings.TrimLeft(text[at+closeRel+1:], " \t\n")
		if strings.HasPrefix(rest, "(") {
			return false
		}
		idx = at + 2
	}
	// Parameters are read-only here.
	for _, w := range params {
		for _, at := range wordOccurrences(text, w) {
			// Address taken (or a bitwise-and spelled before it, treated
			// the same way): reject. `&&` is not an address-of.
			k := at - 1
			for k >= 0 && (text[k] == ' ' || text[k] == '\t' || text[k] == '\n') {
				k--
			}
			if k >= 0 && text[k] == '&' && (k == 0 || text[k-1] != '&') {
				return false
			}
			if k >= 1 && text[k] == '+' && text[k-1] == '+' {
				return false
			}
			if k >= 1 && text[k] == '-' && text[k-1] == '-' {
				return false
			}
			j := at + len(w)
			for j < len(text) && (text[j] == ' ' || text[j] == '\t' || text[j] == '\n') {
				j++
			}
			if j < len(text) {
				if text[j] == '+' || text[j] == '-' {
					if j+1 < len(text) && (text[j+1] == text[j] || text[j+1] == '=') {
						return false
					}
				}
				if strings.HasPrefix(text[j:], "=") && !strings.HasPrefix(text[j:], "==") {
					return false
				}
				for _, op := range []string{"*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>="} {
					if strings.HasPrefix(text[j:], op) {
						return false
					}
				}
			}
		}
	}
	// At most one counted call per statement. Statements end at the
	// marker the emitter writes after each of them (emitBlockInner); a
	// compound statement's header shares a chunk with its first inner
	// statement, which only ever rejects.
	for _, stmt := range strings.Split(text, frameStmtEnd) {
		calls := 0
		for i := 0; i < len(stmt); {
			c := stmt[i]
			if !isIdentByte(c) || strings.ContainsRune("0123456789", rune(c)) {
				i++
				continue
			}
			j := i
			for j < len(stmt) && isIdentByte(stmt[j]) {
				j++
			}
			word := stmt[i:j]
			k := j
			for k < len(stmt) && (stmt[k] == ' ' || stmt[k] == '\t' || stmt[k] == '\n') {
				k++
			}
			if k < len(stmt) && stmt[k] == '(' {
				switch word {
				case "ty_npe_msg", "ty_aioobe", "if", "while", "for", "switch", "sizeof", "return", "__typeof__", "__typeof", "__alignof__":
				default:
					calls++
					if calls > 1 {
						return false
					}
				}
			}
			i = j
		}
	}
	return true
}

// factoryBodyNoCollect reports whether a body may drop its frame map
// although it allocates: the one-statement factory
//
//	return new C(args...)
//
// whose constructor can run no collecting call at all. The argument is
// stop-point liveness, stated for each place collection can happen in
// the emitted text, because the emitted shape's words are the ones at
// risk when this function inlines into a mapped caller (whose map
// then covers this frame's extent and skips it):
//
//   - ty_alloc, the allocation itself: the fresh object's word (`_tN`
//     in newExpr) has not been assigned yet -- the allocation is its
//     initializer -- and this frame holds no other reference word:
//     the body is one return statement, so there are no locals, and
//     the parameters and receiver are copies of caller-handed values
//     named in the caller's frame for the whole call (the callerRooted
//     argument above). Nothing the collector must keep is named only
//     here.
//   - the class-initialisation guard newExpr writes after the
//     allocation, while the fresh word is live: rejected outright
//     (needsClinit, and a ty_clinit text check as a belt), so this
//     stop point does not exist.
//   - evaluating the constructor's arguments, between the allocation
//     and the call, while the fresh word is live: each argument is
//     restricted to factoryArgNoCollect -- a literal, a name, `this`,
//     a cast or a plain unary over those -- which renders to loads
//     and arithmetic with no call, no allocation and no
//     clinit-guarded static read, so it cannot stop. (A call, a
//     `new`, a boxing conversion or a field read through a fresh
//     receiver would each be a stop point with the fresh object named
//     only by its unregistered word.)
//   - the constructor call itself, while the fresh word is live and
//     passed as the receiver: proved collect-free by the callee-graph
//     fixpoint (methodNeverCollects): the constructor's whole body,
//     its field initializers, its super constructor and every method
//     it calls exactly (private, final, static, super -- never a
//     virtual dispatch) can run no allocation, no unknown call and no
//     other stop point. By induction on that graph, no collection
//     happens on any execution of the constructor.
//
// After the constructor returns, the fresh value sits in newExpr's
// own temporary and is handed straight back as the return value; no
// call intervenes (the body is one return statement), so nothing
// collects while only this frame names it. If the frame is not
// inlined, it is scanned conservatively like any unmapped frame,
// which covers the same words anyway.
//
// bench_escape's make() is the shape: `return new EscCell(v)` with a
// primitive-field constructor. Its map cost a ty_frame_enter_, two
// registrations and two releases per call.
func (e *Emitter) factoryBodyNoCollect(m *ast.Method, text string) bool {
	if m == nil || e.prog == nil || m.IsCtor || m.Mods.Has(ast.ModSynchronized) {
		return false
	}
	if strings.Contains(text, frameFieldsMark) || strings.Contains(text, "goto") ||
		strings.Contains(text, "volatile") || strings.Contains(text, "ty_clinit") {
		return false
	}
	body := bodyOf(m)
	if body == nil || len(body.Stmts) != 1 {
		return false
	}
	ret, ok := body.Stmts[0].(*ast.Return)
	if !ok || ret.X == nil {
		return false
	}
	if _, lowered := e.prog.Lowered(ret.X); lowered {
		return false
	}
	nw, ok := ret.X.(*ast.New)
	if !ok || nw.Body != nil || nw.Outer != nil || nw.Ctor == nil || nw.Ctor.Varargs {
		return false
	}
	ct, ok := e.prog.Erased(nw.GetType()).(*ast.ClassType)
	if !ok || ct.Class == nil {
		return false
	}
	cl := ct.Class
	if cl.Inner || cl.Special != "" || cl.Anon {
		return false
	}
	if _, special := specialNew[cl.Name]; special {
		return false
	}
	if _, native := nativeTable[nativeKey(nw.Ctor)]; native {
		return false
	}
	if _, _, delegating := e.nativeDelegatingCtor(nw.Ctor); delegating {
		return false
	}
	if len(e.prog.CapturedVars(cl)) > 0 || len(nw.Args) > len(nw.Ctor.Params) {
		return false
	}
	if needsClinit(cl, map[*ast.Class]bool{}) {
		return false
	}
	for _, a := range nw.Args {
		if !e.factoryArgNoCollect(a) {
			return false
		}
	}
	return e.methodNeverCollects(nw.Ctor)
}

// factoryArgNoCollect reports whether an argument expression renders
// to code with no call at all: a literal, a local or parameter name,
// an instance field read through `this`, a non-clinit static read, a
// cast or a plain unary over those. See factoryBodyNoCollect for why
// anything else -- a call, an allocation, a conversion (boxing
// allocates), a read through a receiver (its null test is a call) --
// disqualifies: it would run while the fresh object is named only by
// the word newExpr declared for it.
func (e *Emitter) factoryArgNoCollect(x ast.Expr) bool {
	if absent(x) {
		return false
	}
	if _, lowered := e.prog.Lowered(x); lowered {
		return false
	}
	switch v := x.(type) {
	case *ast.Literal, *ast.This:
		return true
	case *ast.Ident:
		switch r := v.Ref.(type) {
		case *ast.Var:
			return r != nil
		case *ast.Field:
			if r == nil {
				return false
			}
			if r.ConstVal != nil {
				return true
			}
			if r.Mods.Has(ast.ModStatic) {
				return r.Owner != nil && !needsClinit(r.Owner, map[*ast.Class]bool{})
			}
			return true
		}
		return false
	case *ast.Cast:
		return e.factoryArgNoCollect(v.X)
	case *ast.Unary:
		switch v.Op {
		case "+", "-", "!", "~":
			return e.factoryArgNoCollect(v.X)
		}
	}
	return false
}

// methodNeverCollects reports whether m's body can run no call that
// collects or parks the thread, on any execution: no allocation, no
// native or external call, no virtual dispatch (whose target the
// graph cannot name), no class initialisation, no lock, no string
// concatenation, no boxing. The fixpoint is over the callee graph of
// the whole program, computed once from the AST (computeNeverCollects),
// so it does not depend on emission order the way leafFuncs does: a
// factory written before its constructor's class still gets the
// elision, and a constructor whose callee collects is refused however
// the classes are ordered.
func (e *Emitter) methodNeverCollects(m *ast.Method) bool {
	if m == nil || e.prog == nil {
		return false
	}
	if !e.neverCollectsDone {
		e.computeNeverCollects()
	}
	return e.neverCollects[m]
}

// computeNeverCollects builds the fixpoint. A method is "bad" (can
// collect) when its own body has a stop point collectWalk can see, or
// when a method it calls exactly is bad; badness propagates backwards
// over exact-call edges. What is left is never-collecting by the
// usual greatest-fixpoint argument: a cycle of methods none of which
// has a stop point of its own collects nowhere on any execution,
// because collection would have to happen at a first stop point.
//
// A method with no body to walk -- abstract, native, external, a
// synthetic the emitter generates rather than writes -- is bad
// unless it is a constructor, whose emitted parts (super call, field
// initializers, body statements) collectWalk enumerates itself.
// Calls whose target this analysis cannot name exactly are bad at
// the call site, never edges: a virtual call can reach an override
// the graph has not proved.
func (e *Emitter) computeNeverCollects() {
	e.neverCollectsDone = true
	known := map[*ast.Method]bool{}
	var methods []*ast.Method
	add := func(m *ast.Method) {
		if m != nil && !known[m] {
			known[m] = true
			methods = append(methods, m)
		}
	}
	for _, cl := range e.prog.Classes {
		for _, m := range cl.Ctors {
			add(m)
		}
		for _, ms := range cl.Methods {
			for _, m := range ms {
				add(m)
			}
		}
		add(cl.ClInit)
	}
	bad := map[*ast.Method]bool{}
	callers := map[*ast.Method][]*ast.Method{}
	for _, m := range methods {
		w := &collectWalk{e: e, owner: m.Owner, known: known}
		w.method(m)
		if w.bad || m.External || (!m.IsCtor && bodyOf(m) == nil) {
			bad[m] = true
		}
		for _, t := range w.targets {
			callers[t] = append(callers[t], m)
		}
	}
	queue := make([]*ast.Method, 0, len(bad))
	for m := range bad {
		queue = append(queue, m)
	}
	for len(queue) > 0 {
		t := queue[len(queue)-1]
		queue = queue[:len(queue)-1]
		for _, c := range callers[t] {
			if !bad[c] {
				bad[c] = true
				queue = append(queue, c)
			}
		}
	}
	e.neverCollects = make(map[*ast.Method]bool, len(methods))
	for _, m := range methods {
		e.neverCollects[m] = !bad[m]
	}
}

// collectWalk is the per-method walk behind computeNeverCollects: it
// records whether the body has a stop point of its own (bad) and the
// exact call targets it makes (targets). Anything the walk does not
// recognise is bad, so a construct added to the language is refused
// until someone teaches the walk what it lowers to.
type collectWalk struct {
	e       *Emitter
	owner   *ast.Class
	known   map[*ast.Method]bool
	bad     bool
	targets []*ast.Method
}

func (w *collectWalk) method(m *ast.Method) {
	if m.Mods.Has(ast.ModSynchronized) {
		w.bad = true
	}
	// A lambda's synthetic members are emitted by emitLambdaMethod, which
	// writes no constructor body at all -- there is no text here to reason
	// about, so the walk refuses them.
	if m.SynthKind == "lambda" || m.SynthKind == "lambda-ctor" {
		w.bad = true
	}
	if m.IsCtor {
		if _, _, delegating := w.e.nativeDelegatingCtor(m); delegating {
			w.bad = true
		}
		// The super- or this-call emitCtorBody writes when the body
		// has no explicit one (an explicit one is a Call the body
		// walk below already sees).
		body := bodyOf(m)
		idx := -1
		if body != nil {
			idx = ctorCallIndex(body)
		}
		// emitCtorBody chains to Forward for an anon-ctor whether or not
		// the body has an explicit this() call of its own, so the edge is
		// added either way; the explicit call is an edge of its own from
		// the body walk.
		if m.SynthKind == "anon-ctor" && m.Forward != nil {
			w.edge(m.Forward)
		} else if idx < 0 {
			if sup := w.implicitSuper(m); sup != nil {
				w.edge(sup)
			}
		}
		// Instance field initializers and initializer blocks, in the
		// order emitFieldInits runs them.
		if cl := m.Owner; cl != nil && cl.Decl != nil {
			for _, mem := range cl.Decl.Members {
				switch v := mem.(type) {
				case *ast.FieldDecl:
					for _, vd := range v.Vars {
						if vd.Fld != nil && vd.Fld.Mods.Has(ast.ModStatic) {
							continue
						}
						if vd.Init != nil {
							w.expr(vd.Init)
						}
						if vd.Fld != nil && vd.Fld.DefaultExpr != nil {
							w.bad = true
						}
					}
				case *ast.InitBlock:
					if !v.Static {
						w.stmt(v.Body)
					}
				}
			}
		}
	}
	if b := bodyOf(m); b != nil {
		w.stmt(b)
	}
}

// implicitSuper is the superclass constructor emitCtorBody chains to
// when the body does not: none for Object itself, whose chain the
// emitter writes as nothing.
func (w *collectWalk) implicitSuper(m *ast.Method) *ast.Method {
	cl := m.Owner
	if cl == nil || cl.Super == nil || cl.Super.Class == nil {
		return nil
	}
	if w.e.prog.Builtins.Object != nil && cl.Super.Class == w.e.prog.Builtins.Object {
		return nil
	}
	return w.e.findSuperCtor(cl)
}

func (w *collectWalk) edge(t *ast.Method) {
	if t == nil || !w.known[t] {
		w.bad = true
		return
	}
	w.targets = append(w.targets, t)
}

func (w *collectWalk) stmt(s ast.Stmt) {
	if absent(s) {
		return
	}
	switch v := s.(type) {
	case *ast.Block:
		for _, st := range v.Stmts {
			w.stmt(st)
		}
	case *ast.Empty, *ast.Break, *ast.Continue:
	case *ast.LocalVar:
		for _, d := range v.Vars {
			w.expr(d.Init)
		}
	case *ast.ExprStmt:
		w.expr(v.X)
	case *ast.If:
		w.expr(v.Cond)
		w.stmt(v.Then)
		w.stmt(v.Else)
	case *ast.While:
		w.expr(v.Cond)
		w.stmt(v.Body)
	case *ast.DoWhile:
		w.stmt(v.Body)
		w.expr(v.Cond)
	case *ast.For:
		for _, i := range v.Init {
			w.stmt(i)
		}
		w.expr(v.Cond)
		for _, u := range v.Update {
			w.expr(u)
		}
		w.stmt(v.Body)
	case *ast.ForEach:
		w.expr(v.X)
		if _, isArr := w.e.prog.Erased(v.X.GetType()).(*ast.ArrayType); !isArr {
			w.bad = true
		}
		w.stmt(v.Body)
	case *ast.Return:
		w.expr(v.X)
	case *ast.Try:
		// A catch lowers to a handler frame and volatile locals; the
		// leaf rule rejects that shape for the same reason.
		w.bad = true
		for _, r := range v.Resources {
			w.stmt(r)
		}
		w.stmt(v.Body)
		for _, c := range v.Catches {
			w.stmt(c.Body)
		}
		w.stmt(v.Finally)
	case *ast.Switch:
		w.expr(v.X)
		for _, cs := range v.Cases {
			w.expr(cs.Guard)
			for _, st := range cs.Body {
				w.stmt(st)
			}
		}
	case *ast.Sync:
		w.bad = true
		w.expr(v.Lock)
		w.stmt(v.Body)
	case *ast.Labeled:
		w.stmt(v.Body)
	case *ast.Assert:
		w.bad = true
		w.expr(v.Cond)
		w.expr(v.Msg)
	case *ast.Throw, *ast.Yield:
		w.bad = true
		w.expr(stmtValue(s))
	default:
		w.bad = true
	}
}

func (w *collectWalk) expr(x ast.Expr) {
	if absent(x) {
		return
	}
	if lo, ok := w.e.prog.Lowered(x); ok && lo != x {
		w.expr(lo)
		return
	}
	switch v := x.(type) {
	case *ast.Literal, *ast.This, *ast.SuperExpr:
	case *ast.Ident:
		// An unqualified name can be a static field read, and that
		// read carries the class's initialisation guard
		// (fieldAccess): ty_clinit runs after the fresh object's
		// word is live, so it must be refused. A property name lowers
		// to its getter at a call site this walk does not model.
		if f, ok := v.Ref.(*ast.Field); ok && f != nil {
			if f.IsProp {
				w.bad = true
			}
			if f.Mods.Has(ast.ModStatic) && f.Owner != nil &&
				needsClinit(f.Owner, map[*ast.Class]bool{}) {
				w.bad = true
			}
		}
	case *ast.Select:
		w.expr(v.X)
		if f, ok := v.Ref.(*ast.Field); ok && f != nil {
			if f.IsProp {
				w.bad = true
			}
			if f.Mods.Has(ast.ModStatic) && f.Owner != nil &&
				needsClinit(f.Owner, map[*ast.Class]bool{}) {
				w.bad = true
			}
		}
	case *ast.Index:
		w.expr(v.X)
		w.expr(v.Index)
	case *ast.Call:
		w.expr(v.Recv)
		for _, a := range v.Args {
			w.expr(a)
		}
		if t, ok := w.exactCallTarget(v); ok {
			w.edge(t)
		} else {
			w.bad = true
		}
	case *ast.New, *ast.NewArray, *ast.ArrayInit, *ast.Lambda, *ast.MethodRef, *ast.ClassLit:
		w.bad = true
	case *ast.Unary:
		// ++ and -- on a boxed target re-box the result, and on a
		// static one they carry the initialisation guard; neither is
		// a shape a constructor needs.
		switch v.Op {
		case "++pre", "--pre", "post++", "post--":
			w.bad = true
		}
		w.expr(v.X)
	case *ast.Binary:
		w.expr(v.X)
		w.expr(v.Y)
		if v.Op == "/" || v.Op == "%" {
			w.bad = true
		}
		if v.Op == "+" && ast.IsRef(v.GetType()) {
			w.bad = true
		}
	case *ast.Assign:
		w.expr(v.X)
		w.expr(v.Y)
		if v.Op != "=" && ast.IsRef(v.GetType()) {
			w.bad = true
		}
	case *ast.Cond:
		w.expr(v.C)
		w.expr(v.X)
		w.expr(v.Y)
	case *ast.Cast:
		w.expr(v.X)
		if primRefMismatch(v.X.GetType(), v.GetType()) {
			w.bad = true
		}
	case *ast.Conv:
		w.expr(v.X)
		if primRefMismatch(v.X.GetType(), v.GetType()) {
			w.bad = true
		}
	case *ast.InstanceOf:
		w.expr(v.X)
	case *ast.SwitchExpr:
		w.stmt(v.S)
	default:
		w.bad = true
	}
}

// primRefMismatch reports whether a cast or conversion crosses
// between primitive and reference, which is boxing or unboxing: a
// call that allocates. A missing type counts as a mismatch, so a
// synthesized node the walk cannot type is refused.
func primRefMismatch(a, b ast.Type) bool {
	if a == nil || b == nil {
		return true
	}
	return ast.IsRef(a) != ast.IsRef(b)
}

// exactCallTarget names the one method a call can reach, when the
// emitter binds it directly, mirroring callExpr's binding choices
// conservatively: directBind (final), private, static, super and
// constructor chaining bind; everything else -- a virtual or
// interface dispatch, a devirtualisation the walk cannot reproduce
// for this call site, a native or external callee -- is refused, and
// the caller treats the call as collecting. A static call through a
// receiver may run the owner's class initialisation first
// (clinitCall), so it is refused when the owner needs it.
func (w *collectWalk) exactCallTarget(v *ast.Call) (*ast.Method, bool) {
	if v.ThisCtor {
		if v.Method == nil {
			return nil, false
		}
		return v.Method, true
	}
	m := v.Method
	if m == nil || m.External {
		return nil, false
	}
	if _, native := nativeTable[nativeKey(m)]; native {
		return nil, false
	}
	if v.Super {
		return m, true
	}
	if m.IsStatic() || v.Static {
		if v.Recv != nil && m.Owner != nil &&
			needsClinit(m.Owner, map[*ast.Class]bool{}) {
			return nil, false
		}
		return m, true
	}
	if v.Recv == nil {
		if directBind(m) || m.Mods.Has(ast.ModPrivate) {
			return m, true
		}
		if w.owner != nil && finalClass(w.owner) && !w.e.libraryCodeFor(w.owner) {
			if m.Selector >= 0 {
				if impl := w.e.selectorImpl(w.owner, m.Selector); impl != nil {
					return impl, true
				}
				return nil, false
			}
			return m, true
		}
		return nil, false
	}
	if m.Mods.Has(ast.ModPrivate) || directBind(m) {
		return m, true
	}
	if impl := w.finalReceiverImpl(m, v.Recv.GetType()); impl != nil {
		return impl, true
	}
	return nil, false
}

// libraryCodeFor is libraryCode for a class the walk is analysing,
// not for whichever method happens to be emitting when the fixpoint
// runs: the walk's answers must not depend on the ambient emission.
func (e *Emitter) libraryCodeFor(cl *ast.Class) bool {
	return cl != nil && cl.Prelude()
}

// finalReceiverImpl is finalReceiverImpl without its libraryCode
// gate: a final class cannot gain a subclass in any later unit, so
// its implementation is fixed however incomplete the program the
// walk sees is.
func (w *collectWalk) finalReceiverImpl(m *ast.Method, t ast.Type) *ast.Method {
	ct, ok := t.(*ast.ClassType)
	if !ok || !finalClass(ct.Class) {
		return nil
	}
	if m.Selector < 0 {
		return m
	}
	return w.e.selectorImpl(ct.Class, m.Selector)
}

// frameTemp returns a C expression whose value is `v` -- a reference-valued
// expression already rendered -- held in a word of the current frame.
//
// It is what a value in flight needs. `f(g(), h())` evaluates g(), then h(),
// then calls f, and the object g() returned has to survive h(): the C compiler
// keeps it in a callee-saved register, or saves that register in a frame of its
// own, or spills it into a word of this frame, and none of those is a word the
// map can name. Putting the value in a frame word of our own first makes it one
// the map does name, for exactly as long as the statement runs -- which is as
// long as any value can still be waiting for the call that consumes it.
//
// A site has one word for the whole function, and a site inside a loop writes
// the same word every iteration: the value the previous iteration left there is
// dead by the time the next one writes, and the statement end gives the word
// back anyway (emitBlockInner).
func (e *Emitter) frameTemp(t ast.Type, v string) string {
	k := len(e.frameTemps)
	name := fmt.Sprintf("_tyft%d", k)
	e.frameTemps = append(e.frameTemps, name)
	// Remember that this statement put a value in the word, so its end gives that
	// one back and not every word of the frame. A site written twice in one
	// statement is still one word.
	seen := false
	for _, u := range e.frameUsed {
		if u == k {
			seen = true
			break
		}
	}
	if !seen {
		e.frameUsed = append(e.frameUsed, k)
	}
	return fmt.Sprintf("({ %s = (void*)(%s); (%s)%s; })", name, v, e.ctype(t), name)
}

// frameWrap is which expressions have their value put in a frame word. It is
// the ones that *create* the object they answer with: a call, an allocation, a
// closure, a boxing conversion, a string concatenation (which the emitter lowers
// to a call that builds one), and a switch expression (which the emitter lowers
// to a block with a local in it).
//
// A field or an element read is deliberately not here, and does not need to be:
// the object it answers with is reachable from the object it was read out of,
// and that one is either a word of the map (a variable), a static the collector
// walks by address, or the result of one of the expressions above -- which is in
// a word of the map by this rule.
func (e *Emitter) frameWrap(x ast.Expr) bool {
	if frameTempsOff || !e.frameMap || x == nil {
		return false
	}
	t := x.GetType()
	if t == nil || !ast.IsRef(t) {
		return false
	}
	switch x.(type) {
	case *ast.Call, *ast.New, *ast.NewArray, *ast.ArrayInit, *ast.Lambda, *ast.MethodRef,
		*ast.SwitchExpr, *ast.Conv, *ast.Binary:
		return true
	}
	return false
}

// funcParams returns the C names of a method's reference-typed parameters, with
// the receiver first when there is one. These are the frame's words that are not
// declarations the body makes.
func (e *Emitter) funcParams(m *ast.Method) []string {
	var out []string
	if m != nil && !m.IsStatic() {
		out = append(out, "this")
	}
	if m == nil {
		return out
	}
	for i, t := range m.Params {
		if !ast.IsRef(t) {
			continue
		}
		out = append(out, fmt.Sprintf("a%d", i))
	}
	return out
}

// The switches for the diagnosis of the mechanism itself, read from the
// environment so that a run can be repeated with one part of it off without the
// compiler being rebuilt either way. They exist for the same reason
// TEYRU_GC_NOEXCL does.
var (
	frameTempsOff = os.Getenv("TEYRU_NO_FRAME_TEMPS") != ""
	killsOff      = os.Getenv("TEYRU_NO_KILLS") != ""
	// factoryOff turns off the factory elision (factoryBodyNoCollect) alone,
	// which is what an A/B of that one decision needs: the factory keeps its
	// frame -- prologue, entry, registrations and releases -- and everything
	// else stays as it is.
	factoryOff = os.Getenv("TEYRU_NO_FACTORY_ELISION") != ""
	// frameMapsOff turns the mechanism off: the body is emitted as it was
	// before any of this, the collector scans the frame the way it scans the
	// runtime's own, and neither the kills nor the words for values in flight
	// are written. It is the switch that says whether a difference the maps
	// make is what broke a program, and it exists because a change to the root
	// set has to be able to be taken back out in one word.
	frameMapsOff = os.Getenv("TEYRU_NO_FRAME_MAPS") != ""
)
