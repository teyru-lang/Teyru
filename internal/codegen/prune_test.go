package codegen

import (
	"strings"
	"testing"
)

// The two units of a split build, cut down to what the scan reads: a class
// record per class, a vtable per class, a method whose body dispatches, and the
// string literal the emitter lays out with a `_Static_assert` under it.
//
// The program's unit is the shape that matters: a unit of a split build defines
// everything with external linkage, so the scan reads a definition from any
// line that starts one, and the assertion under a literal is a line that starts
// like a function -- a name, a parenthesis, an argument list -- and ends like a
// declaration. Read as a function it has no body, so the scan that looks for the
// brace closing it runs on into the definitions below and swallows them.
const (
	pruneLibrary = `tyclass cls_teyru_Object = {
  .name = "teyru.Object", .id = 1, .flags = 0,
  .super = NULL, .niface = 0, .ifaces = if_teyru_Object,
  .nvt = 8, .vtable = vt_teyru_Object, .clinit = NULL,
};
tyclass* if_teyru_Object[] = {NULL};
void M_teyru_Object_toString_0(void* this) {
}
`
	pruneProgram = `tyclass cls_Main = {
  .name = "Main", .id = 2, .flags = 0,
  .super = &cls_teyru_Object, .niface = 0, .ifaces = if_Main,
  .nvt = 8, .vtable = vt_Main, .clinit = NULL,
};
tyclass* if_Main[] = {NULL};
struct S0_s { tystr h; char b[12]; int32_t bc[1]; };
struct S0_s S0 = {{&cls_teyru_Object, 11, 11, 1u}, "hello world", {0}};
_Static_assert(offsetof(struct S0_s, b) == sizeof(tystr), "a literal's bytes follow its header");
_Static_assert(offsetof(struct S0_s, bc) == TY_STR_BC_OFF(11), "a literal's breadcrumbs sit where TY_STR_BC looks");
void M_Main_main_0(C_Main* this) {
  ((void(*)(C_Main*))((this)->obj.cls->vtable[7]))((C_Main*)this);
  ((void(*)(C_Main*))((this)->obj.cls->vtable[7]))((C_Main*)this);
}
void* vt_Main[8] = {(void*)M_Main_main_0, (void*)M_Main_main_0, (void*)M_Main_main_0, (void*)M_Main_main_0, (void*)M_Main_main_0, (void*)M_Main_main_0, (void*)M_Main_main_0, (void*)M_Main_main_0};
int main(int argc, char** argv) {
  M_Main_main_0(0);
  return 0;
}
`
)

// A slot a live dispatch reads is a slot the program jumps through at run time,
// and pruning it to NULL is a crash rather than a wrong answer. What the scan
// has to survive is a definition it cannot read: an earlier one whose end it
// guesses wrong takes the definitions after it out of the reachability walk with
// it, and every dispatch written below them is lost.
func TestPruneKeepsWhatADefinitionAfterAnAssertionDispatches(t *testing.T) {
	rewritten, _ := pruneVtablesWith(pruneLibrary, pruneProgram)
	vt := lineWith(t, rewritten, "void* vt_Main[8]")
	if strings.Contains(vt, "vtable") {
		t.Fatalf("the scan did not rewrite the table: %q", vt)
	}
	slots := strings.Split(strings.TrimSuffix(strings.TrimPrefix(vt, "void* vt_Main[8] = {"), "};"), ", ")
	if len(slots) != 8 {
		t.Fatalf("the table came back with %d slots: %q", len(slots), vt)
	}
	// Slot 7 is the one the live method dispatches through.
	if slots[7] == "NULL" {
		t.Errorf("the slot a reached method dispatches through was dropped: %q", vt)
	}
	// And a slot nothing dispatches through is the thing pruning is for, so the
	// check above is not one that would pass with the scan switched off.
	if slots[4] != "NULL" {
		t.Errorf("a slot no dispatch reads was kept: %q", vt)
	}
	// What comes back is the program's unit: the library's lines were read and
	// are not returned, because the library's unit is the one a cache keeps and
	// carries no vtables to rewrite.
	if !strings.Contains(rewritten, "void M_Main_main_0") {
		t.Error("the program's own definitions are not in the result")
	}
	if strings.Contains(rewritten, "cls_teyru_Object = {") {
		t.Error("the library's part came back with the program's")
	}
}

// lineWith returns the one line of src that starts with prefix.
func lineWith(t *testing.T, src, prefix string) string {
	t.Helper()
	for _, l := range strings.Split(src, "\n") {
		if strings.HasPrefix(l, prefix) {
			return l
		}
	}
	t.Fatalf("no line starts with %q", prefix)
	return ""
}

// A static root is registered so the collector can find the object the field
// holds, and dropping a registration that is still needed frees a live object.
// The scan may therefore only drop one that no live definition can name -- and
// a definition a member table reaches counts, because that is how a reflective
// Field.set writes a static.
const pruneStaticProgram = `static void* G_live = NULL;
static void* G_dead = NULL;
static void* G_reflected = NULL;
static void* ft_Holder[] = {(void*)&G_reflected};
static void M_dead(void) {
  G_dead = NULL;
}
static void M_live(void) {
  G_live = NULL;
}
static void M_attach(void) {
  ft_Holder[0] = NULL;
}
int main(int argc, char** argv) {
	ty_gc_register_static((void*)&G_live);
	ty_gc_register_static((void*)&G_dead);
	ty_gc_register_static((void*)&G_reflected);
	ty_gc_register_static((void*)&G_not_in_this_unit);
  M_live();
  M_attach();
  return 0;
}
`

func TestPruneKeepsStaticRootsLiveCodeCanName(t *testing.T) {
	rewritten, _ := pruneVtables(pruneStaticProgram)
	cases := []struct {
		name string
		keep bool
		why  string
	}{
		{"G_live", true, "a method the program reaches writes it"},
		{"G_dead", false, "only a method nothing calls writes it"},
		{"G_reflected", true, "a live member table names its address, which is how Field.set reaches it"},
		{"G_not_in_this_unit", true, "a registration the scan cannot resolve is kept"},
	}
	for _, c := range cases {
		line := "ty_gc_register_static((void*)&" + c.name + ");"
		got := strings.Contains(rewritten, line)
		if got != c.keep {
			t.Errorf("%s: registration %s (want kept=%v: %s)", c.name, line, c.keep, c.why)
		}
	}
	// The rewrite may only empty a line, never remove one: a debug build's
	// #line directives name the generated file's line numbers.
	if n, want := strings.Count(rewritten, "\n"), strings.Count(pruneStaticProgram, "\n"); n != want {
		t.Errorf("the rewrite changed the line count: %d, want %d", n, want)
	}
}

// A static written only by its class initializer is kept when the class is
// live (main names it through ty_clinit, which names the class record, which
// names the initializer), and dropped when the class is never initialized --
// the initializer then cannot run, because every access that could trigger
// it is emitted as a ty_clinit prefix plus a literal use of the global.
const pruneStaticClinitProgram = `static void* G_clinit = NULL;
static void* G_clinit_dead = NULL;
static void* G_mainline = NULL;
static void M_clinit(void) {
  G_clinit = NULL;
}
static void M_clinit_dead(void) {
  G_clinit_dead = NULL;
}
static tyclass cls_Live = {
  .name = "Live", .id = 3, .flags = 0,
  .super = NULL, .niface = 0, .ifaces = if_Live,
  .nvt = 0, .vtable = NULL, .clinit = M_clinit,
};
tyclass* if_Live[] = {NULL};
static tyclass cls_Dead = {
  .name = "Dead", .id = 4, .flags = 0,
  .super = NULL, .niface = 0, .ifaces = if_Dead,
  .nvt = 0, .vtable = NULL, .clinit = M_clinit_dead,
};
tyclass* if_Dead[] = {NULL};
int main(int argc, char** argv) {
	ty_gc_register_static((void*)&G_clinit);
	ty_gc_register_static((void*)&G_clinit_dead);
	ty_gc_register_static((void*)&G_mainline);
  ty_clinit(&cls_Live);
  sink((void*)&G_mainline);
  return 0;
}
`

func TestPruneStaticRootsClinitAndMainline(t *testing.T) {
	rewritten, _ := pruneVtables(pruneStaticClinitProgram)
	cases := []struct {
		name string
		keep bool
		why  string
	}{
		{"G_clinit", true, "its class is initialized from main, so the initializer runs"},
		{"G_clinit_dead", false, "its class is never initialized and nothing live names it"},
		{"G_mainline", true, "a non-registration line of main names it"},
	}
	for _, c := range cases {
		line := "ty_gc_register_static((void*)&" + c.name + ");"
		if got := strings.Contains(rewritten, line); got != c.keep {
			t.Errorf("%s: registration %s (want kept=%v: %s)", c.name, line, c.keep, c.why)
		}
	}
}

// In a split build the live set is computed over both units: a program
// static named only from the library unit is kept (the library's lines come
// back untouched, but its references keep the program's roots alive).
const pruneStaticSplitLibrary = `void M_lib(void) {
  G_prog = NULL;
}
`

const pruneStaticSplitProgram = `static void* G_prog = NULL;
static void* G_prog_dead = NULL;
int main(int argc, char** argv) {
	ty_gc_register_static((void*)&G_prog);
	ty_gc_register_static((void*)&G_prog_dead);
  M_lib();
  return 0;
}
`

func TestPruneStaticRootsFromLibraryUnit(t *testing.T) {
	rewritten, _ := pruneVtablesWith(pruneStaticSplitLibrary, pruneStaticSplitProgram)
	if !strings.Contains(rewritten, "ty_gc_register_static((void*)&G_prog);") {
		t.Errorf("G_prog: registration dropped though the live library unit names it:\n%s", rewritten)
	}
	if strings.Contains(rewritten, "ty_gc_register_static((void*)&G_prog_dead);") {
		t.Errorf("G_prog_dead: registration kept though nothing live names it:\n%s", rewritten)
	}
}
