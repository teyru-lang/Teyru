/* tyrt.h - Teyru native runtime: objects, strings, arrays, exceptions, GC. */
#ifndef TYRT_H
#define TYRT_H

#include <stdint.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>

/* Every operating system call the runtime makes is behind this header: the
   locks, the threads, the clock, and the sockets. Nothing below this line
   includes a system header for one of them, so this runtime has one platform
   layer to port rather than one per file. */
#include "tyrt_plat.h"

typedef struct tyclass tyclass;
typedef struct tyobj tyobj;

struct tyobj {
  tyclass *cls;
};

/* A string is WTF-8 bytes and the two lengths Java needs, in one allocation.

   `blen` counts the bytes; `ulen` counts the UTF-16 code units they spell,
   which is the measure Java has for a string. The two agree below 0x80 and part
   company above it, where one code unit is two or three bytes.

   Java strings are sequences of UTF-16 code units, and a sequence need not be
   well formed: "\uD800" on its own is a string Java holds, and substring can
   cut an astral character in half. WTF-8 is UTF-8 extended to encode a
   surrogate standing alone (as the three-byte form UTF-8 reserves for it), so
   those strings are representable here; a high surrogate followed by its low
   one is stored as the single four-byte sequence they are as a code point.
   That joining rule is what makes byte equality and UTF-16 equality the same
   relation, which is what lets the equality and comparison helpers stay byte
   comparisons.

   flags is TY_SF_ASCII when no byte has the high bit set -- then a code unit
   index and a byte offset are the same number, and the index conversions are
   the identity -- and TY_SF_BC once the breadcrumb table has been built. The
   table stores the byte offset of unit 64*k, complemented if it is the low
   half of a pair. Indexing starts at that sequence rather than byte zero.
   It lives inside the string's own block (so the collector has nothing new
   to trace) and is
   built on first use, because a string that is never indexed should not pay
   for it. */
typedef struct tystr {
  tyobj obj;
  int64_t blen;
  int32_t ulen;
  uint32_t flags;
} tystr;

#define TY_SF_ASCII 1u
#define TY_SF_BC 2u
/* Breadcrumb granularity, in code units. */
#define TY_BC_UNITS 64

/* The bytes follow the header, and the breadcrumbs follow the terminating NUL
   (padded up to the alignment an int32 needs). Offsets rather than pointers,
   because the bytes are the string's own tail: there is nothing to point at. */
#define TY_STR_DATA(s) ((char *)(s) + sizeof(tystr))
/* Where the breadcrumb table starts, from the byte length: after the bytes and
   their terminator, raised to the alignment an int32 needs. It is separate from
   the accessor because a compiler-emitted literal is a C struct whose table has
   to land exactly here, and the generated code asserts that it does. */
#define TY_STR_BC_OFF(blen) ((sizeof(tystr) + (size_t)(blen) + 1 + 3) & ~(size_t)3)
#define TY_STR_BC(s) ((int32_t *)((char *)(s) + TY_STR_BC_OFF((s)->blen)))
/* Entries, one per 64 code units, plus the entry for unit zero. Only exists
   when the string is not ASCII; an ASCII string needs no index. */
#define TY_STR_ASCII(s) ((__atomic_load_n(&(s)->flags, __ATOMIC_RELAXED) & TY_SF_ASCII) != 0)
#define TY_STR_NBC(s) (TY_STR_ASCII(s) ? 0 : (s)->ulen / TY_BC_UNITS + 1)

typedef struct tyarr {
  tyobj obj;
  int64_t len;
  char *data;
  int32_t esize;
  int32_t refs; /* 1 when elements are object references */
  /* The class the array promised for its elements, recorded by the `new T[]`
     the array came from. Java's arrays are covariant but their element type is
     fixed at creation, so a store through a wider view (Object[] o = new
     String[2]) has to reject a value the array never promised; elemcls is what
     ty_array_store_ref compares against. NULL means the array carries no
     promise and accepts any reference, which is what every array the runtime
     itself creates does. */
  tyclass *elemcls;
} tyarr;

typedef struct tymap {
  int32_t sel;
  void *fn;
} tymap;

/* ---- reflection metadata ----------------------------------------------

   One static table per class, written by the compiler, read by
   java.lang.reflect. Nothing here is built at run time, no object carries any
   of it, and the collector never walks it: a program pays for reflection in
   .data and in code, never in the object header or in a call.

   A method's fn is an invoker rather than the method itself: it takes the
   receiver and a void** of boxed arguments and answers with a boxed result,
   which is what Method.invoke has to do. The invoker is what the compiler
   emits per method, and it is the only place that knows the method's C
   signature. */

/* tymethod.kind */
#define TY_METH_INSTANCE 0
#define TY_METH_STATIC 1
#define TY_METH_CTOR 2
#define TY_METH_VARARGS 4

/* ---- annotations --------------------------------------------------------

   An annotation as this runtime carries it: the annotation type, and its
   elements as name/value pairs. Java hands back an implementation of the
   annotation interface, so a program writes ann.value(); that needs a class
   per annotation type, which the compiler does not synthesize yet, so an
   element is read by name here. The difference is in AGENTS.md §10. */

#define TY_ANN_UNSUPPORTED 0 /* an element value typing cannot carry yet */
#define TY_ANN_STRING 1
#define TY_ANN_INT 2
#define TY_ANN_LONG 3
#define TY_ANN_DOUBLE 4
#define TY_ANN_BOOL 5
#define TY_ANN_CLASS 6
#define TY_ANN_ENUM 7

typedef struct tyannoarg {
  const char *name;
  int32_t kind;
  int64_t ival;     /* int, long and boolean */
  double dval;
  const char *sval; /* a string, or an enum constant's name */
  tyclass *cval;    /* a class literal, or the enum's class */
} tyannoarg;

typedef struct tyannotation {
  tyclass *type;
  const tyannoarg *args;
  int32_t nargs;
} tyannotation;

/* A generic signature: the erased raw type and one level of type arguments,
   which is all the language keeps (see internal/codegen/reflect.go).

   nargs < 0 means the declaration is generic in a way this runtime cannot
   represent -- a wildcard, a type variable, or a type argument that is itself
   parameterized. Reflection refuses such a signature with
   UnsupportedOperationException rather than answering the erased type, because
   the erased type is a different answer and not a shorter one. */
typedef struct tysig {
  tyclass *raw;
  const tyclass **args;
  int32_t nargs;
  const char *why; /* why the signature cannot be represented, when nargs < 0 */
} tysig;

typedef struct tyfield {
  const char *name;
  tyclass *type;
  tyclass *owner;
  int32_t off;  /* byte offset of the field in an instance, -1 for a static */
  int32_t mods; /* java.lang.reflect.Modifier bits */
  void *addr;   /* address of a static field, NULL for an instance field */
  int32_t prim; /* primitive kind when the type is a primitive, else 0 */
  const tyannotation *annos; /* the annotations written on the field, or NULL */
  int32_t nannos;
  /* the declared element type of a container field: the element of a Collection
     or an array, the value type of a Map, and NULL when the declared type
     carries none. Reflection erases it -- a List<Person> is a List -- so a
     reader that only has the erased type reads it here
     (Field.getElementType, lib/26_reflect.teyru). */
  tyclass *elem;
  /* the declared generic type: raw type plus one level of arguments, or NULL
     when the declared type is not parameterized (Field.getGenericType). */
  const tysig *gsig;
} tyfield;

typedef struct tymethod {
  const char *name;
  void *fn; /* void *(*)(void *self, void **args), boxed in and out */
  tyclass *owner;
  tyclass *ret;
  const tyclass **params;
  int32_t nparams;
  int32_t mods;
  int32_t kind;
  int32_t primret; /* primitive kind of the result, else 0 */
  const tyannotation *annos; /* the annotations written on the method, or NULL */
  int32_t nannos;
  /* reflection: one annotation list per parameter, and how many each holds.
     A parameter's annotations are written on the parameter, which is where
     @Value and @Autowired are read from. */
  const tyannotation *const *pannos;
  const int32_t *pnannos;
  /* the parameter names, which is what Java keeps when a program is compiled
     with -parameters and what a handler binding a request reads a parameter
     from: a route's @RequestParam takes the name the parameter was written
     with unless the annotation says otherwise. */
  const char *const *pnames;
  /* the declared generic signature of the result and of each parameter, one
     level deep (Method.getGenericReturnType/getGenericParameterTypes). A NULL
     entry means the parameter's type is not parameterized. */
  const tysig *gret;
  const tysig *const *gparams;
} tymethod;

struct tyclass {
  const char *name;
  int32_t id;
  int32_t flags; /* 1 = interface, 2 = array, 4 = primitive wrapper */
  tyclass *super;
  int32_t niface;
  tyclass **ifaces;
  int32_t nvt;
  void **vtable;
  void *clinit;
  int32_t isize;
  int32_t isel;
  tymap *imap;
  int32_t nsub;
  tyclass **subs;
  int32_t nref;     /* number of traced reference fields */
  int32_t *refoffs; /* byte offsets of reference fields */
  /* reflection: the class's own modifiers, its fields, its methods (with the
     constructors), and its enum constants when it is an enum. Everything is
     static data; a class with nothing to report carries NULL and 0. */
  int32_t mods; /* java.lang.reflect.Modifier bits */
  int32_t prim; /* primitive kind when this class *is* a primitive, else 0 */
  const tyfield *fields;
  int32_t nfields;
  const tymethod *methods;
  int32_t nmethods;
  void **consts; /* enum constants, in declaration order */
  int32_t nconsts;
  /* reflection: the annotations written on the class itself */
  const tyannotation *annos;
  int32_t nannos;
  /* The name this class reports where a program is shown a class name -- D8 of
     the fix plan: the JDK class it stands in for, so the string class reports
     "java.lang.String" rather than "teyru.String". NULL when the two names are
     the same, which is every class a program declares itself, and the generated
     code writes it only for the standard library's classes. `name` stays the
     binary name: that is what Class.forName looks a class up by, and a program
     may write either spelling there. */
  const char *jname;
  /* The component class of an array class, NULL for everything else. It is
     what Class.getComponentType answers. */
  tyclass *comp;
  /* The declared generic superclass: raw type plus one level of arguments, or
     NULL when the superclass is not parameterized (Class.getGenericSuperclass).
     It is written beside the class record rather than in the member tables
     because it describes the class itself. */
  const tysig *gsig;
};

/* Class handles installed by generated startup code. */
extern tyclass *TY_STRING;
extern tyclass *TY_ARRAY;
extern tyclass *TY_BOX[9];
extern tyclass *TY_OBJECT;

/* ---- exceptions ------------------------------------------------------- */
typedef struct tycatch {
  jmp_buf buf;
  struct tycatch *prev;
  tyobj *ex;
  /* The frame chain as it was when this catch frame was armed. A longjmp lands
     in the frame that armed the setjmp and drops every frame between the throw
     and the landing point, and those frames' map records are storage that is
     about to be reused: ty_throw rewinds the chain to this value before it
     jumps, so the collector walks the landing frame's map and not a dead
     frame's. Getting this wrong is not retention but a missing root -- the
     live frames below the rewound point would not be walked at all. */
  struct tyframe *frames;
} tycatch;

/* A reflective-invoke wrap marker: the lazy replacement for the setjmp catch
   frame call_invoker used to arm around every invoker call. Arming a jmp_buf
   per invoke cost ~5.8 ns on the bench_invoke loop (AGENTS.md section 10),
   paid on every call for the rare throw. A marker is two words pushed on the
   invoking thread's wrap_chain (a field of tythread, so a virtual thread
   carries its own across a carrier switch exactly as it carries its catch
   chain), and ty_throw is the only reader: when a throw's landing frame is
   the marker's `below` -- the catch frame that was innermost when the invoke
   began -- the exception escaped the invoked method, so ty_throw pops the
   marker and wraps the exception in InvocationTargetException before the
   jump, which is the landing the setjmp frame used to make. A throw caught
   inside the invoked method never has `below` as its landing frame, so its
   marker is untouched, and a rethrow out of a handler steps the landing
   frame outward (generated catch code restores ty_cur_catch to prev before
   rethrowing) until it reaches `below` if the exception still escapes. */
typedef struct tywrap {
  struct tywrap *prev;
  struct tycatch *below;
} tywrap;

/* Per thread: see tyrt_thread.c's empty catch frames and ty_throw. */
extern _Thread_local tycatch *ty_cur_catch;

void ty_throw(void *e) __attribute__((noreturn));
void ty_uncaught(void *e) __attribute__((noreturn));

/* Stack traces: addresses captured once, at the first throw of an object
   (tyrt.c's ty_trace_capture, from ty_throw), resolved lazily here. The
   count and the per-frame class and method names are what
   Throwable.getStackTrace (lib/06_errors.teyru) builds
   StackTraceElements from; an index is into the filtered trace, which
   holds generated (M_*) frames only, innermost first. */
int64_t ty_trace_count(void *e);
tystr *ty_trace_class(void *e, int64_t i);
tystr *ty_trace_method(void *e, int64_t i);
/* The source line and file name of one filtered frame, from the executable's
   DWARF line program (tyrt.c's ty_line_lookup): a -g build's #line regions
   name the .teyru file a statement was written in, so both answer for real
   there. Without DWARF -- no -g, a stripped binary, another platform -- the
   line is -2 and the file NULL, the JDK's answers for a frame it cannot
   name, which is what getLineNumber and getFileName then report. */
int64_t ty_trace_line(void *e, int64_t i);
tystr *ty_trace_file(void *e, int64_t i);

/* CPU sampling profiler (tyrt.c's profiler section; lib/83_profile.teyru).
   Armed by Profiler.start() or TEYRU_PROFILE in ty_init (ty_prof_init_env,
   which also registers the at-exit dump to stderr); unarmed, no timer is
   installed. ty_prof_stop_report stops sampling and returns the report:
   a samples line, then the top self frames (leaf PCs, with counts and
   percent) and top caller frames, symbols resolved lazily like a trace.
   On a platform with no ELF symtab/backtrace, start answers 0 and the
   report says the profiler is unavailable. */
int32_t ty_prof_start(void);
int32_t ty_prof_running0(void);
tystr *ty_prof_stop_report(void);
void ty_prof_init_env(void);

/* Preallocated exception classes (filled by generated code at startup). */
extern tyclass *TY_NPE, *TY_AIOOBE, *TY_SIOOBE, *TY_ARITH, *TY_CCE, *TY_NEGARR, *TY_ASSERT,
    *TY_ILLARG, *TY_ILLSTATE, *TY_NOSUCHELEM, *TY_UNSUP, *TY_ARRAYSTORE,
    *TY_ILLMON, *TY_SOE, *TY_EIIE, *TY_NCDFE, *TY_ERROR, *TY_IOOBE;

/* The exceptions java.lang.reflect throws by name. A program that never
   reflects never names one, and the generated startup leaves the pointer NULL
   then; the reflection entry points are the only code that reads them. */
extern tyclass *TY_CNF, *TY_NSFE, *TY_NSME, *TY_ILLACCESS, *TY_INVOCATION,
    *TY_INSTANTIATION;

void *ty_npe(void);
void *ty_npe_msg(const char *action, const char *cause);
void *ty_aioobe(int64_t idx, int64_t len);
void *ty_sioobe(int64_t idx, int64_t len);
/* IndexOutOfBoundsException, the parent: the JDK throws it with no message at
   all from String.offsetByCodePoints, and with Objects.checkFromToIndex's
   "Range [from, to) out of bounds for length len" from the code point count
   of a String or a builder. */
void *ty_ioobe(void);
void *ty_ioobe_range(int64_t from, int64_t to, int64_t len);
void *ty_arith(const char *msg);
void *ty_cce(tyclass *from, tyclass *to);
void *ty_negarr(int64_t len);
void *ty_arraystore(void *v);
void *ty_eiie(void *cause);
void *ty_ncdfe(const char *name);
void *ty_assertfail(const char *msg);

/* ---- the stack limit --------------------------------------------------

   Java answers a recursion that went too deep with a StackOverflowError the
   program can catch, and the machine this runtime runs on answers it with a
   fault that ends the process. Which of the two a Teyru program gets is this
   section's business, and it takes two mechanisms, because neither covers the
   other:

   - every generated function body begins with ty_stack_check, which compares
     its own frame address against the limit below and throws when it is past
     it. That is the answer a program catches, and it is exact for as long as
     the frames that recurse are frames the compiler emitted a check for.
   - a thread that runs out of stack without passing a check -- a call from the
     generated code into C, a frame larger than the margin -- faults, and
     ty_stack_fault turns a fault inside the stack's own guard region into a
     named message and an abort. It is a backstop and not a recovery: there is
     nothing to longjmp to from a handler entered because the stack ran out.

   ty_stack_limit is per thread and holds the lowest address a frame may have.
   It is a plain thread-local rather than a field of tythread so that the check
   needs no thread state: zero is the whole of "no limit read yet", and every
   address a frame can have is above it. */
extern _Thread_local char *ty_stack_limit;

/* The backstop's half of the second mechanism: whether a fault at `addr` is
   that thread's stack running into its guard region. 0 for any other fault,
   which the platform layer then lets die the way it would have without a
   handler. Runs inside a signal handler: no allocation, no lock. */
int ty_stack_fault(void *addr);

/* Throw the calling thread's preallocated StackOverflowError. Never returns,
   allocates nothing, and does not recurse: the frame it is called from has at
   most the margin left, so anything that needed a frame of its own would be
   asking the same question. */
void ty_stack_overflow(void) __attribute__((noreturn));

/* Build this thread's preallocated StackOverflowError, and keep it a root for
   as long as the thread is in the registry.

   The generated startup calls this once, right after it installs the class
   handles, and every thread start calls it for the thread it is starting.
   Nothing on the throw path may allocate, so the object cannot be made when it
   is first wanted. */
void ty_stack_overflow_reserve(void);

/* The prologue check every generated function body begins with, inlined into
   it: the address of the frame that is about to run, against the limit. It is
   always_inline because a compiler that did not inline it at -O0 would take
   the address of a frame of its own, one frame below the caller's -- which is
   conservative (the check would answer early, never late) but would make the
   depth a program can reach depend on the optimisation level.

   The comparison is on uintptr_t and not on the pointers: ty_stack_limit is
   NULL until a thread has read its bounds, and `frame < NULL` is undefined
   where `(uintptr_t)frame < (uintptr_t)NULL` is false, which is the answer that
   is wanted. */
static inline __attribute__((always_inline)) void ty_stack_check(void) {
  if ((uintptr_t)__builtin_frame_address(0) < (uintptr_t)ty_stack_limit) ty_stack_overflow();
}

/* ---- allocation / GC -------------------------------------------------- */

/* The fast path lives in the header so the generated program allocates with an
   inlined bump-pointer check; only a full page or a pending collection falls
   back into the runtime. */
/* class flags: the class has been initialised */
#define TY_CLS_INIT 8
/* a thread is running this class's initializer right now. Set and cleared under
   the class's own monitor, which that thread holds for the whole initializer,
   so the only thread that can find it set is the one that set it -- which is
   what tells an initializer that reaches its own class (a cache built by the
   factory that reads it) apart from a thread arriving while another one
   initializes. The bit TY_CLS_INIT means "finished", and it is published only
   once the initializer has returned; this one means "running". */
#define TY_CLS_BUSY 32
/* the class's initializer threw. JLS 12.4.2 calls such a class erroneous: the
   first use that ran the initializer sees the failure, and every use after it
   is refused with NoClassDefFoundError rather than running the initializer
   again. Published under the class's own monitor, like TY_CLS_INIT, and read
   under it -- the flag is never the only thing standing between a thread and a
   half-built class. */
#define TY_CLS_ERR 64
/* the class describes an array: its payload is a tyarr whose element slots the
   collector has to trace when the array holds references */
#define TY_CLS_ARRAY 2
/* the class is a record: Java answers Class.isRecord with it, and a record's
   canonical constructor is the one its binding reads */
#define TY_CLS_RECORD 16
#define TY_HDR 16
#define TY_ALIGN 16

/* How many blocks a thread takes out of the heap's free lists at once. The
   sweep of a collection hands a whole slab of dead blocks back to those lists,
   and a thread that then allocates them one at a time pays the heap lock, the
   safepoint around it and a free-list write for every one of the thousands of
   them: measured at 14 ns an allocation, 31% of bench_invoke. A batch pays that
   once for TY_BATCH of them instead.

   It is a bound on memory a collection cannot reuse rather than a tuning knob:
   worst case a thread holds TY_BATCH blocks of every size class, and the
   classes run to 1 KB, so a thread that allocates one block of every class and
   then stops still holds under 2 MB. TY_NCLASS in tyrt.c is the number of
   classes and the size of the table below. */
#define TY_BATCH 64
#define TY_BATCH_CLASSES 64

/* ---- frame maps --------------------------------------------------------

   A frame map is what the compiler knows about a generated function's frame and
   the collector does not: which of its words hold references, and where the
   frame's own storage begins and ends. A function that has no reference of its
   own in its frame -- no object-typed parameter, local or temporary -- emits no
   map at all, and the collector treats its frame the way it treats the
   runtime's own: conservatively, over the words between the mapped frames
   around it. A function that has one emits a `tyframe` in its frame, records
   the *addresses* of those words in it, and links the record into the thread's
   chain at entry and unlinks it at every return.

   Why addresses and not a bitmap over the frame: the frame's layout is the C
   compiler's, not ours. We can say where our variables are; we cannot say what
   is in the words around them, and a bitmap would have to be over the
   compiler's layout. The set of words we can name is exactly the set we can
   keep precise. A generated frame that registers nothing is scanned
   conservatively, the old way; a frame that registers is read through its list
   and its interior is *not* scanned (see the complement below), so a word of
   such a frame that the emitter could have named and did not is a missing root
   and not retention. That is the direction the emitter's side of this is
   written to: every word it can name, it names -- the check is
   internal/codegen/frames_test.go's TestEveryFrameWordIsMapped, which reads the
   C of real programs. What covers the words it cannot name -- the compiler's
   spill slots, the registers it saves, the outgoing arguments of the call in
   flight -- is the register half of the map and the deliberately low floor
   below, and the emitter's rule that a value created mid-expression goes into a
   frame word first. The cost of the named words is retention, and the kill
   store the emitter writes after a reference's last use (see tyrt.c's
   `ty_gc_locked` and the emitter's frameSlots) is what stops them from holding
   an object the program has dropped.

   `lo` and `hi` are the frame's own C-stack extent. The collector scans the
   *complement* of the mapped extents, so the runtime's frames -- which are not
   mapped and hold objects in their own locals -- are still scanned exactly as
   they were before; a mapped frame's interior is not, which is where its
   precise word list replaces the walk. `lo` is deliberately a little below the
   frame's floor and `hi` a little above its frame address: an extent that is
   too small would exclude words that belong to a frame below (a runtime frame's
   spilled registers, most of all), and that is the one direction that loses a
   root instead of retaining one.

   `saved` is the register half of the map. A value a generated frame holds only
   in a callee-saved register is invisible to any word list, and the ABI hands
   `ty_frame_enter` those registers' values as they were at the call: a
   callee-saved register is preserved across the call, so its value inside
   ty_frame_enter *is* the caller's. Every one of them is taken, whether it
   holds a reference or not: deciding would mean knowing the C compiler's
   register allocation, and the alternative -- not taking one that does -- is a
   missing root. A non-reference word that happens to name an object costs one
   object retained; TY_FRAME_REGS is the ABI's count of callee-saved registers,
   which is 5 on x86-64 (rbx, r12-r15) and 10 on arm64 (x19-x28). */
#define TY_FRAME_REGS 10

typedef struct tyframe {
  struct tyframe *prev; /* the frame that called this one */
  /* The addresses of the frame's reference words. Written by the frame's own
     prologue, read by the collector while the frame is stopped or while it is
     the collector's own frame. */
  void **slots;
  int32_t nslots;
  /* How many words the frame's slot array has room for. The generated code
     writes through ty_frame_put, which checks this: a registration whose index
     is past the end of the array would be a write into whatever the C compiler
     put next to it, and that is a mistake this mechanism must not be able to
     make quietly -- it is the map, and the map's failure mode is a missing
     root, which nobody sees until the program reads a freed object. */
  int32_t cap;
  /* The map's identity: which function emitted it, as an index into the
     program's frame-name table. Diagnostics only, and the reason a report can
     say which function a suspicious word came from. */
  int32_t fno;
  char *lo, *hi; /* the frame's extent, [lo, hi) */
  void *saved[TY_FRAME_REGS]; /* the callee-saved registers as of entry */
} tyframe;

/* The chain of frames this thread is inside. A collection reads the thread's
   published copy (tythread.frames) and the collector reads its own through
   this. */
extern _Thread_local tyframe *ty_frames;

/* Declare the map of a function whose frame holds at least one reference.
 *
 * noinline, and it is not a hint about performance: `lo` is the caller's stack
 * pointer, and the only way to see it is from a frame below the caller's. A
 * compiler that inlines this -- link-time optimisation did, and the two bounds
 * then came out equal, which made the map's extent empty and the frame look like
 * one that describes nothing. `lo` is worked out from this function's own frame
 * address, which is the frame record of the call itself; the C ABI puts the
 * caller's stack pointer 16 bytes above it on every architecture this builds
 * for. */
__attribute__((noinline)) void ty_frame_enter_(tyframe *f, void **slots, int32_t nslots, int32_t fno,
                                               char *frame_addr);
/* Undo it. A no-op when this frame is not the innermost one, which is what
   makes it safe after a longjmp has already rewound the chain past it. */
void ty_frame_leave(tyframe *f);
/* Record one word of the frame's map. Aborts by name if the index is outside
   the array the prologue declared for it. */
void ty_frame_put(tyframe *f, int32_t k, void *p);

/* __builtin_frame_address(0) is this function's own frame address, which is
   what the map records as `hi`; ty_frame_enter_ derives `lo` from its own
   frame, which is one call below the frame being mapped. */
#define ty_frame_enter(f, slots, nslots, fno) \
  ty_frame_enter_((f), (slots), (nslots), (fno), (char *)__builtin_frame_address(0))

/* ---- threads and the per-thread state ---------------------------------

   Everything the runtime keeps for one thread lives in the struct below,
   reached through one thread-local pointer. It is a struct rather than a set of
   thread-local variables because two of its fields have to be written by
   *another* thread: the collector resets a stopped thread's allocation budget
   after a collection and reads the stack pointer it parked at, and C11 has no
   way to address another thread's thread-local storage.

   The first four fields are the allocation buffer the fast path below bumps,
   which is why this header carries the struct at all: allocation is inlined
   into the generated program, so the layout it walks has to be visible to it.
   tyrt_thread.c explains the protocol these fields take part in. */
typedef struct tythread tythread;
struct tythread {
  /* The thread's own slab of the heap. `bump` walks it and `bump_end` is where
     it ends, so an allocation is a pointer comparison and a pointer bump; only
     a refill -- the slab running out, or the collection budget running out --
     enters the runtime at all, and one the batch below can serve does it
     without the heap lock. `chunk` is the slab itself, a tychunk the heap owns
     and the collector walks. */
  char *bump, *bump_end;
  int64_t alloc_since;
  void *chunk;
  /* The thread's own share of the free lists: what one batch taken from them
     under the heap lock left behind, indexed by the size class the blocks were
     filed under -- and a block's class is its size, so a block handed out here
     is exactly the size the request asked for and nothing is searched. This is
     where the drain of a collection's dead blocks is served from without the
     lock. collect_slabs empties every thread's table before the sweep rebuilds
     the free lists, so that no thread is left holding a link into a list the
     sweep rewrote. */
  void *batch[TY_BATCH_CLASSES];
  /* The shadow stack: the roots the runtime's own C code pushes around an
     object it holds across a call (tyrt_net.c and tyrt_reflect.c). Generated
     code needs none: its live references are on the C stack, which the
     collector scans conservatively. */
  void **roots;
  int64_t sp;
  /* The C stack this thread runs on, as the collector sees it: `stack_base` is
     the lowest address of the stack and `stack_top` the highest. `park_sp` is
     the stack pointer taken the last time the thread stopped, and a stopped
     thread is scanned from there upwards. It only ever moves down, so it stays
     a lower bound on what has to be scanned. */
  char *stack_base, *stack_top, *park_sp;
  /* The thread's frame chain as of the last time it stopped, published here for
     the same reason park_sp is: the collector reads it from another thread, and
     C11 has no way to reach another thread's thread-local storage. It is the
     precise half of the scan -- the map of every generated frame the thread is
     inside -- and the ranges it covers are the ones the conservative pass
     leaves alone. */
  tyframe *frames;
  typlat_thread tid;
  typlat_mutex mtx; /* guards the fields below, and signals a joiner */
  typlat_cond cv;
  int64_t id;             /* what Thread.getId() reports */
  void *obj;              /* the Teyru Thread object, NULL before one is bound */
  tystr *name;            /* the thread's name, for an uncaught exception */
  /* This thread's preallocated StackOverflowError, NULL until the thread
     reserves one (ty_stack_overflow_reserve). The throw path may not allocate,
     so it is made at thread start and reused; it is a root for as long as the
     thread is in the registry, which is what keeps a collection from sweeping
     the one object the thread cannot re-make under itself (ty_gc_locked marks
     it with the thread's shadow stack). */
  void *soe;
  int32_t state;          /* one of TY_TH_* below */
  /* Java's Thread.State, as getState() reports it: a different question from
     `state`, which is what the collector cares about. Kept beside it rather
     than derived, because WAITING and BLOCKED are both TY_TH_BLOCKED to the
     collector and different answers to a program. */
  int32_t jstate;
  /* Thread.getPriority(). A hint with no scheduling effect here -- the operating
     system decides -- but Java stores and inherits it, and a program reads it
     back. */
  int32_t jpriority;
  /* How many stop points this thread is inside. Stopping is not nested -- no
     path in the runtime blocks inside another blocking call -- and the depth is
     what keeps the transitions honest anyway: only the transition from 0 to 1
     takes the thread out of the collector's way, and only 1 to 0 puts it back. */
  int32_t stop_depth;
  /* Whether the thread collecting was itself stopped when it started, which is
     what a collection started from an allocation does: it holds the heap lock,
     and waiting for that lock counts as stopped. The collector must not count
     itself among the threads it is waiting for. */
  int32_t was_stopped_for_gc;
  /* Set by the thread itself as its last act before it returns: what join()
     waits for, and what isAlive() answers. The registry entry is not the
     thread's stack -- it outlives the thread -- so this, and not the operating
     system's idea of the thread, is what the program asks about. */
  int32_t finished;
  /* Interrupt status: set by Thread.interrupt, read and cleared by the blocked
     calls that throw InterruptedException and by Thread.interrupted(). It is
     written by another thread, so every access goes through __atomic; the
     blocking calls test it under the mutex of whatever they wait on, which is
     what makes the wake-up and the test one operation rather than two. */
  int32_t interrupted;
  /* What this thread is waiting for, so that interrupt() can reach the
     condition variable it is asleep on: the monitor it is inside Object.wait
     for, or the registry entry it is joining. Both are published and read with
     seq_cst atomics; see the comment on interrupt_wake in tyrt_thread.c for why
     the lost-wakeup argument needs that and not a release store. */
  void *wait_mon;
  void *join_target;
  /* Daemon status, as set before start(). The process ends when the last
     non-daemon thread does, which is what ty_thread_join_all waits for. */
  int32_t daemon;
  /* Whether start() has run. A Thread object gets a registry entry when it is
     built -- interrupt status is a property of the object, and java.lang.Thread
     lets a program interrupt one that has not started -- and that entry is not
     live until this is set. */
  int32_t started;
  /* ---- virtual threads (tyrt_thread.c) ---------------------------------

     A virtual thread is a registry entry like any other -- it has an id, a
     name, a Thread object, interrupt status, and a stack the collector scans --
     but it is not an operating system thread. It runs on a carrier, and when
     it blocks it is switched off that carrier and left here with `vstate`
     saying what it is waiting for. The fields below are the scheduler's; the
     stop-the-world protocol uses the ordinary ones above (`park_sp`,
     `stack_base`, `stack_top`, `frames`, `stop_depth`, `state`) exactly as it
     does for a platform thread, because a parked virtual thread is a stopped
     thread with a stack that does not move.

     `is_virtual` is the one flag every other file may read: the blocking
     primitives ask it to decide whether to park or to wait on the platform. */
  int32_t is_virtual;
  /* TY_VT_* below. Guarded by the scheduler lock in tyrt_thread.c. */
  int32_t vstate;
  /* Set when a wake arrives while the thread is still running: the park it is
     about to perform must return without switching out. */
  int32_t vwake_pending;
  /* Set by the scheduler when it made the thread runnable because its deadline
     passed, and read by the blocking call when it resumes. */
  int32_t vt_timedout;
  /* What the parked thread waits for: a descriptor (-1 for none), the poll
     events for it, and a monotonic deadline in nanoseconds (0 for none). */
  int32_t vfd;
  int32_t vevents;
  int64_t vdeadline;
  /* Links: the scheduler's run queue and blocked list use vprev/vnext, and a
     condition variable's list of virtual waiters uses vwprev/vwnext. A thread
     is on at most one scheduler list and at most one condition list at a time. */
  struct tythread *vprev, *vnext;
  struct tythread *vwprev, *vwnext;
  /* A carrier's private batch of runnable threads, taken from the shared run
     queue a handful at a time so that the queue's lock is not touched once per
     switch. Only the carrier that owns the batch touches these. */
  struct tythread *vlocal_head, *vlocal_tail;
  /* The condition variable this thread is parked on, or NULL. Kept so that a
     wake that is not a notification -- an interrupt, or a deadline -- can take
     the thread off that variable's list, rather than leaving a notification to
     be spent on a thread that is no longer waiting. */
  void *vwait_cv;
  /* The waiter-list entry for vwait_cv, so taking the thread off that list is
     a pointer write rather than a hash lookup. */
  void *vwait_q;
  /* The continuation: a ucontext_t on POSIX (NULL on Windows, where virtual
     threads are refused), and the mmap'd stack it runs on. */
  /* The body object when Thread.start wrapped run() for an uncaught handler;
     NULL means the Thread object itself is the body. */
  void *vbody;
  void *vctx;
  char *vstack;
  size_t vstack_bytes;
  /* The carrier this thread is running on, or ran on last. Written by the
     carrier before it switches in and read by the thread when it parks. */
  struct tythread *vcarrier;
  /* Saved across a context switch: the exception handler chain, and this
     thread's stack limit (ty_stack_limit is per thread and a carrier serves
     many). `frames` above is the third one, published by park_point. */
  void *catch_chain;
  char *stack_limit;
  /* The interface selector of Runnable.run, which the virtual thread's entry
     uses to reach the program's own run() the way thread_body does. */
  int32_t vsel;
  struct tythread *next;  /* the registry the collector walks */
  /* Head of this thread's reflective-invoke wrap markers (tywrap above).
     Appended after `next` so every earlier offset -- the ones the LLVM back
     end's truncated tythreadLayout names -- is unchanged; only C runtime
     code reads it, and a thread entry is calloc'd, so it starts NULL. */
  struct tywrap *wrap_chain;
};

/* What a thread is doing, as the stop-the-world protocol cares: a RUNNING
   thread is the only kind that can be holding a reference the collector has not
   seen yet, and so the only kind a collection waits for. A thread is PARKED at
   a safepoint (see ty_safepoint) or BLOCKED inside a runtime call that waits
   (a sleep, a join, a monitor); DONE threads are not scanned at all -- their
   stacks are going away with them. */
#define TY_TH_RUNNING 0
#define TY_TH_PARKED 1
#define TY_TH_BLOCKED 2
#define TY_TH_DONE 3

/* A virtual thread's scheduler state. RUNNING is on a carrier; RUNNABLE is in
   the run queue; PARKING is between "I am about to switch out" and the carrier
   having saved the context; PARKED is off every carrier and waiting; DONE is
   finished and its stack is being released. */
#define TY_VT_RUNNING 0
#define TY_VT_RUNNABLE 1
#define TY_VT_PARKING 2
#define TY_VT_PARKED 3
#define TY_VT_DONE 4

extern _Thread_local tythread *ty_self;

#define TY_SHADOW_MAX (1 << 20)
/* A spawned thread's shadow stack. The runtime pushes a handful of roots at a
   time -- one per native call that holds an object across a call that can
   collect -- so this is far more than any thread needs; the main thread keeps
   the larger static block it has always had. */
#define TY_SHADOW_THREAD (1 << 16)
#define TY_ROOT_PUSH(v) (ty_self->roots[ty_self->sp++] = (void *)(v))
#define TY_ROOT_POP() (--ty_self->sp)

/* ---- stop the world ----------------------------------------------------

   Set while a collection is stopping the world: a thread that reads it set has
   to park before it touches the heap again. It is read through __atomic and not
   through a lock, because the check sits on loop back-edges and has to cost one
   load and one predictable branch. */
extern int32_t ty_stw_request;
void ty_safepoint_slow(void);

/* ty_safepoint is the cooperative half of the stop-the-world protocol. A thread
   that arrives here while a collection is running stops -- its stack and
   registers made visible to the collector -- and runs again only once the
   collection is over. The generated code puts one at the top of every loop
   body, so a loop that allocates nothing and calls nothing still gets stopped;
   the runtime puts one on the allocation slow path and inside every call that
   blocks.

   What is *not* a safepoint, and what it costs: a thread inside a call that
   neither loops nor allocates nor waits -- a long calculation in a native
   method -- never reaches one, and a collection waits for every running thread
   to reach one. Such a thread therefore stalls the collector (and with it every
   other thread that wants to allocate) until it comes back. Every call in this
   runtime that waits for data to arrive or to be accepted is a stop point, so
   the waits a Teyru program can be held in -- a socket read or write, an
   accept, a connect, a TLS call, a file or pipe read or write, a line from the
   console, a sleep, a join, a monitor -- are not among them. This is documented
   at the top of tyrt_thread.c together with the rest of the protocol. */
static inline void ty_safepoint(void) {
  if (__atomic_load_n(&ty_stw_request, __ATOMIC_ACQUIRE)) ty_safepoint_slow();
}

/* ---- allocation -------------------------------------------------------- */

extern int64_t ty_gc_threshold;
void *ty_alloc_slow(size_t total);
/* The same allocation with the payload left unwritten. Only for a caller
   that writes every field of the object before anything can collect, and
   whose class has no reference fields for a collection to trace through the
   unwritten words in between: string construction (str_alloc in tyrt.c)
   qualifies -- it stores the class word and both lengths immediately,
   with no call in between, and overwrites the whole payload besides. */
void *ty_alloc_slow_nz(size_t total);

static inline void *ty_alloc(size_t size) {
  size_t total = (size + TY_HDR + TY_ALIGN - 1) & ~(size_t)(TY_ALIGN - 1);
  tythread *me = ty_self;
  char *p = me->bump;
  /* The arithmetic is done in uintptr_t rather than on `p`, because `p` is NULL
     while the thread's slab is detached -- a state a collection leaves it in --
     and forming `p + total` on a null pointer is undefined, so a compiler may
     assume p is non-NULL and move the stores below past this test. UBSan reports
     the old form on every program ("applying non-zero offset 48 to null
     pointer"), and the optimiser acts on it once the sizes change: with TY_ALIGN
     at 32, examples/bench_escape segfaults at every scale (measured; the same
     variant runs to completion under -fsanitize=address, which is what made the
     cause findable). Integers have no such rule, and this compiles to the add
     and compare the old form did. */
  if ((uintptr_t)p + total > (uintptr_t)me->bump_end || me->alloc_since > ty_gc_threshold) {
    return ty_alloc_slow(total);
  }
  me->bump = p + total;
  me->alloc_since += (int64_t)total;
  *(uint64_t *)p = (uint64_t)total;
  *(uint64_t *)(p + 8) = 0;
  void *obj = p + TY_HDR;
  memset(obj, 0, total - TY_HDR);
  return obj;
}

/* ty_alloc without the zeroing: see ty_alloc_slow_nz. The size and budget
   tests are ty_alloc's, in the same order, so a budget that has run out
   still collects before the block is handed out. */
static inline void *ty_alloc_nz(size_t size) {
  size_t total = (size + TY_HDR + TY_ALIGN - 1) & ~(size_t)(TY_ALIGN - 1);
  tythread *me = ty_self;
  char *p = me->bump;
  if ((uintptr_t)p + total > (uintptr_t)me->bump_end || me->alloc_since > ty_gc_threshold) {
    return ty_alloc_slow_nz(total);
  }
  me->bump = p + total;
  me->alloc_since += (int64_t)total;
  *(uint64_t *)p = (uint64_t)total;
  *(uint64_t *)(p + 8) = 0;
  return p + TY_HDR;
}
void *ty_alloc_arr(int64_t len, size_t elemsize);
void ty_gc_init(void);
void ty_gc(void);
/* The live set as of the last collection, for System.liveBytes(). */
int64_t ty_gc_live_bytes(void);
void ty_gc_register_static(void *p);
void ty_free_block(void *payload, size_t total);

/* ---- narrowing a floating-point value to an integer -------------------- */

/* Java's narrowing conversion of a floating-point value to an integral type is
   not C's: C leaves a value that does not fit undefined, and what a machine
   does with it is not an answer -- x86-64's cvttsd2si gives 0x80000000, another
   machine traps, and an optimiser folding a constant expression may give
   anything at all (the four builds of `(long) 1.0e20` this replaced answered
   160, 0, -9223372036854775808 and 48). JLS 5.1.3 gives the answer instead:
   NaN is 0, either infinity is the maximum, a value too large is the maximum,
   a value too small is the minimum, and anything else is the value truncated
   toward zero.

   Both back ends call these for a conversion from float or double to an
   integral type. A conversion to a type narrower than int is this int and then
   the truncation to that type, which is the two steps JLS 5.1.3 states; the
   callers do the second step. A float source is widened to double on the way
   in, which is exact and is the order the conversion is defined in. */
int32_t ty_d2i(double d);
int64_t ty_d2l(double d);

/* ---- the heap, as tyrt_thread.c needs to see it ------------------------ */

/* The lock every thread takes to refill its slab and to sweep. It is not the
   lock the stop-the-world protocol uses: a collector holds this one across the
   whole collection, so a thread parking for that collection cannot be waiting
   for it. */
void ty_heap_lock(void);
void ty_heap_unlock(void);
/* Publish this thread's slab watermark. The inlined fast path bumps a pointer
   and nothing else, so the slab's `used` watermark trails behind it; the
   collector walks slabs by that watermark and has to see the true one. Called
   wherever a thread stops (it is about to be walked) and by the thread that
   hands its own slab back. */
void ty_heap_sync(void);
/* Give this thread's slab back to the shared heap, which is what makes its
   free space available to the other threads and lets a collection reclaim the
   whole slab once nothing in it is live. */
void ty_heap_detach(void);
/* The collection itself, for a caller that already holds the heap lock -- the
   allocation slow path, which is where nearly every collection is asked for. */
void ty_gc_locked(void);

/* ---- the registry, as tyrt.c needs to see it --------------------------- */

tythread *ty_thread_list(void);
void ty_thread_init(void);
void ty_gc_stop_world(void);
void ty_gc_resume_world(void);

/* Stop the calling thread for a collection, from here until the matching
   ty_thread_stopped_end: the caller is doing something that leaves it out of the
   heap (waiting for the heap lock, most of all), and a collection must not wait
   for it. Both are tyrt_thread.c's; tyrt.c's heap lock is the caller that
   matters. */
void ty_thread_stopped_begin(void);
void ty_thread_stopped_end(void);

/* ---- threads ----------------------------------------------------------- */

/* The body of a spawned thread: typlat_thread_begin is handed this, it installs
   the new thread's runtime state (its shadow stack, its stack bounds, its place
   in the registry), runs fn(arg), marks itself finished and wakes a joiner. It
   returns NULL. */
void *ty_thread_start(void *(*fn)(void *), void *arg);

/* Create a thread that runs ty_thread_start(fn, arg). obj is the Teyru Thread
   object the thread runs for: it stays a root for as long as the thread lives
   (the thread pushes it onto its own shadow stack), and it is what
   Thread.currentThread() answers with inside the new thread. id is the id that
   object was given when it was built, so Thread.getId() is the same number
   before and after start(). name is what an uncaught exception prints. Returns
   id. */
int64_t ty_thread_spawn(void *(*fn)(void *), void *arg, void *obj, int64_t id, tystr *name,
                        int32_t daemon);
/* The id Thread.getId() reports for a Thread object, assigned when the object
   is built: a counter that only ever goes up, as java.lang.Thread's does. It
   also makes the object's registry entry, which is where interrupt status
   lives before start(); the entry is not live until ty_thread_spawn runs. */
int64_t ty_thread_next_id(void);
/* Wait for the thread to finish. Answers 1 when the calling thread was
   interrupted instead, in which case the interrupt status is already cleared
   and the prelude throws InterruptedException. */
int32_t ty_thread_join(int64_t id);
int32_t ty_thread_join_timeout(int64_t id, int64_t timeout_ns);

/* Java's Thread.State, as getState() numbers it. */
#define TY_JS_NEW 0
#define TY_JS_RUNNABLE 1
#define TY_JS_BLOCKED 2
#define TY_JS_WAITING 3
#define TY_JS_TIMED_WAITING 4
#define TY_JS_TERMINATED 5
int32_t ty_thread_jstate(int64_t id);
int32_t ty_thread_priority(int64_t id);
int32_t ty_thread_priority_current(void);
int32_t ty_holds_lock(void *obj);
void ty_thread_set_priority(int64_t id, int32_t priority);
int32_t ty_thread_alive(int64_t id);
/* Sleep for the duration, or until interrupted. Answers 1 when interrupted, in
   which case the interrupt status is cleared. */
int32_t ty_thread_sleep_ms(int64_t millis);
/* Set the thread's interrupt status and wake it out of sleep, join or
   Object.wait. No effect on a thread that has finished or never started. */
void ty_thread_interrupt(int64_t id);
/* The thread's interrupt status, without clearing it. */
int32_t ty_thread_is_interrupted(int64_t id);
/* The calling thread's interrupt status, cleared. Thread.interrupted(). */
int32_t ty_thread_clear_interrupted(void);
/* The calling thread's daemon status, for a Thread object built inside a
   daemon thread: java.lang.Thread inherits it from the thread that makes it. */
int32_t ty_thread_current_daemon(void);
int64_t ty_thread_current_id(void);
void ty_thread_yield(void);
/* The Teyru Thread object of the calling thread, or NULL when the calling
   thread has none yet (the main thread before anything asks for it). */
void *ty_thread_current_obj(void);
/* Bind this object to the calling thread, so that currentThread() answers with
   it from here on. The prelude's Thread.currentThread() uses it for the main
   thread, which no start() ever created an object for. */
void ty_thread_bind(void *obj);
/* Wait for every other thread to finish, which is what the end of main does:
   Java's process ends when its last non-daemon thread does, and a program that
   starts a thread and returns should not lose the thread's output. */
void ty_thread_join_all(void);

/* The C half of lib/35_thread.teyru's Thread.start(): obj is the Thread object
   to run, sel is the interface selector of Runnable.run, which is how a thread
   reaches the program's own run() without the runtime knowing the layout of a
   class it was not compiled against. */
int64_t ty_thread_start0(void *obj, int64_t id, tystr *name, int32_t daemon, int32_t sel);
int64_t ty_thread_start_body(void *obj, void *body, int64_t id, tystr *name, int32_t daemon, int32_t sel);

/* The C half of Thread.ofVirtual().start(): the same arguments as
   ty_thread_start0, without a daemon flag because a virtual thread is counted
   as a user thread (the process waits for it) and cannot be made a daemon. It
   creates the continuation and the stack, registers the thread, and hands it
   to a carrier; it does not create an operating system thread. On Windows,
   where the runtime has no fibers, it throws UnsupportedOperationException
   rather than silently running the work on a platform thread. */
int64_t ty_thread_start_virtual0(void *obj, int64_t id, tystr *name, int32_t sel);
int64_t ty_thread_start_virtual_body(void *obj, void *body, int64_t id, tystr *name, int32_t sel);

/* ---- virtual thread waits ---------------------------------------------

   The blocking primitives ask these instead of the platform layer's, so that a
   virtual thread parks -- leaving its carrier free for other virtual threads --
   where a platform thread would block. A platform thread's call is the same
   platform call it made before.

   ty_cond_wait and ty_cond_timedwait wait on a condition variable, releasing
   `m` for the duration as pthread_cond_wait does. A negative timeout waits
   forever. The timed form answers 1 when the timeout passed.

   ty_wait_fd waits until `fd` is ready for reading (events == 1) or writing
   (events == 2), or until timeout_ms passes (-1 waits forever). It answers 1
   ready, 0 timed out, or a negative error code. */
void ty_cond_wait(typlat_cond *c, typlat_mutex *m);
int32_t ty_cond_timedwait(typlat_cond *c, typlat_mutex *m, int64_t timeout_ns);
void ty_cond_signal(typlat_cond *c);
void ty_cond_broadcast(typlat_cond *c);
int32_t ty_wait_fd(int32_t fd, int32_t events, int32_t timeout_ms);

/* A thread's uncaught exception: the same line the main thread's handler
   prints, with the thread's name, after which the thread ends and the process
   carries on -- again, what Java does. */
void ty_uncaught_thread(void *e, tythread *t);

/* ---- monitors ---------------------------------------------------------- */

/* The monitor of an object: a mutex, an owner and a recursion count, kept in a
   hash table keyed by the object's address rather than in a field of every
   object. A field would cost eight bytes in every allocation in the program --
   including every program that never synchronizes on anything -- and would
   change the instance layout the compiler computes field offsets from. */
/* ty_sync_enter/ty_sync_exit are what a `synchronized` block compiles to, and
   they are declared with the rest of the runtime below; what Object.wait below
   needs is the same monitor, held or given up. */
/* Object.wait/monitor's own semantics: release the monitor, wait for a notify
   or for `millis` to pass, take it back. A negative timeout waits forever. */
int32_t ty_mon_wait(void *obj, int64_t millis);
void ty_mon_notify(void *obj);
void ty_mon_notify_all(void *obj);

/* ---- strings ---------------------------------------------------------- */
/* ty_str_new takes canonical WTF-8 -- the runtime's own bytes. Bytes that came
   from outside go through ty_str_of_utf8, which validates them and replaces
   what is not a well-formed sequence with U+FFFD, and ty_str_of_bytes does the
   same for a range of a byte[]. */
tystr *ty_str_new(const char *data, int64_t len);
tystr *ty_str_intern(const char *data);
/* The two representations of a string's text meet here. A String is WTF-8
   bytes; a StringBuilder's buffer is UTF-16 code units, because that is what
   every index the builder takes counts. ty_str_of_units builds a string out of
   units -- a high surrogate followed by its low one becomes the one four-byte
   sequence they are -- and ty_str_units writes a string's units into a caller's
   array, which must hold ty_str_len of them. */
tystr *ty_str_of_units(const uint16_t *u, int64_t n);
int64_t ty_str_units(tystr *s, uint16_t *out);
tystr *ty_str_of_utf8(const char *data, int64_t len);
tystr *ty_str_of_bytes(tyarr *b, int32_t off, int32_t len);
tystr *ty_str_of_bytes_all(tyarr *b);
/* The two lengths of a string: `ty_str_len` is the UTF-16 code unit count,
   which is what `String.length()` answers and what every index in the Java API
   counts, and `ty_str_blen` is the byte count, which is what the byte-oriented
   boundary -- getBytes, a socket, a file -- means. They agree below 0x80. */
int64_t ty_str_len(tystr *s);
int64_t ty_long_dec_len(int64_t v);
int64_t ty_int_strip_digits(int32_t start, int64_t *end);
int64_t ty_str_blen(tystr *s);
tystr *ty_str_concat(tystr *a, tystr *b);
tystr *ty_str_concatN(int64_t n, tystr **parts);
/* ty_str_concatV is ty_str_concatN for a chain whose parts include
   primitives: kinds[i] says what part i is, and formatting a primitive part
   into the result directly -- instead of building a temporary string for it
   first, as ty_str_of_long and friends do -- is the whole point, because
   `base + "-" + i` allocated two strings per iteration where the JDK's
   invokedynamic concat allocates one byte array and writes the digits into
   it. For a TY_CONCAT_LONG part prims[i] is the value, for TY_CONCAT_CHAR the
   code unit, for TY_CONCAT_BOOL 0 or 1; parts[i] is ignored for those and
   prims[i] ignored for a string part (kind 0). Only the kinds whose text
   length is known without formatting them are offered: a long's digit count
   comes from comparing against powers of ten, a char's and a bool's from
   the value, while a double's or float's length is known only after
   formatting it, and formatting twice would cost more than the one
   allocation it saved -- so those keep arriving as ordinary string parts. */
#define TY_CONCAT_LONG 1
#define TY_CONCAT_CHAR 2
#define TY_CONCAT_BOOL 3
tystr *ty_str_concatV(int64_t n, tystr **parts, const int64_t *prims,
                      const int32_t *kinds);
int32_t ty_str_eq(tystr *a, tystr *b);
int32_t ty_str_cmp(tystr *a, tystr *b);
int32_t ty_str_hash(tystr *s);
tystr *ty_str_of_int(int64_t v);
tystr *ty_str_of_bool(int32_t v);
tystr *ty_str_of_char(uint16_t c);
tystr *ty_str_of_double(double v);
tystr *ty_str_of_float(float v);
tystr *ty_str_of_long(int64_t v);
tystr *ty_str_of_obj(void *o);
int32_t ty_obj_hash(void *o);
int32_t ty_obj_eq(void *a, void *b);
tystr *ty_str_upper(tystr *s);
tystr *ty_str_lower(tystr *s);
tystr *ty_str_trim(tystr *s);
tystr *ty_str_sub(tystr *s, int32_t from, int32_t to);
int32_t ty_str_indexof(tystr *s, tystr *sub);
int32_t ty_str_charat(tystr *s, int32_t i);
int32_t ty_str_contains(tystr *s, tystr *sub);
int32_t ty_str_starts(tystr *s, tystr *p);
int32_t ty_str_ends(tystr *s, tystr *p);
tystr *ty_str_replace(tystr *s, uint16_t a, uint16_t b);
int32_t ty_str_isempty(tystr *s);
int32_t ty_str_toint(tystr *s);

/* ---- interfaces / casts ---------------------------------------------- */
/* Declared before the arrays: the array store test below calls ty_instanceof
   for the values whose class is not the one the array promised. */
void ty_itab_slow(void) __attribute__((noreturn));

/* Interface dispatch.
 *
 * The per-class map is sparse: one entry per selector the class answers for,
 * sorted by selector, so a class pays for what it implements rather than for
 * every selector the program declares. The dense table this replaced was one
 * slot per selector -- 4.4 KB of .data per class, 792 KB in a hello world.
 *
 * It is inline because nearly every call site passes a selector the compiler
 * folded to a constant, and then this is a compare against that constant
 * instead of a loop: a class that answers for one method, which is most of
 * them, costs one load of the map and one of the entry. Out of line it was a
 * call plus the loop's bookkeeping, and 2,000,000 dispatches in bench_oop
 * were 20% slower than the indexed load it replaced. bench_oop is back to
 * where it was with this. */
static inline void *ty_itab(void *p, int32_t sel) {
  tyobj *o = (tyobj *)p;
  if (!o) ty_npe();
  for (tyclass *k = o->cls; k; k = k->super) {
    tymap *m = k->imap;
    for (int32_t i = 0, n = k->isel; i < n; i++) {
      if (m[i].sel == sel) return m[i].fn;
    }
  }
  /* No class in the chain answers for the selector. There is no function to
     call, so this never comes back: it throws a catchable error. */
  ty_itab_slow();
}

int32_t ty_instanceof(void *o, tyclass *c);
void *ty_checkcast(void *o, tyclass *c);

/* ty_class_is_sub reports whether k is c, or inherits from it: the walk both
   instanceof and Class.isAssignableFrom need, in one place. */
int32_t ty_class_is_sub(tyclass *k, tyclass *c);

/* ty_class_target answers with the class a Class value names, for either form
   the value comes in as (see ty_class_target in tyrt_reflect.c). ty_class_make
   builds the wrapper for a class, which is what Class.forName and the members
   handed back by reflection need. */
tyclass *ty_class_target(void *c);
void *ty_class_make(int64_t h, tyclass *clscls);

/* ---- arrays ----------------------------------------------------------- */
tyarr *ty_array_new(int64_t len, int64_t elemsize);
int64_t ty_array_len(tyarr *a);
tyarr *ty_array_clone(tyarr *a, int64_t elemsize);

/* Store the reference v into element i of a, applying the array store check
   Java applies to a covariant store: a value whose class the array's element
   class never promised is an ArrayStoreException, not a silent write. The null
   test and the bounds test come first, in Java's order.

   selem is the element class at the store site. It lets the two common cases
   skip the test, which is what keeps the check off the hot path:

   - an array that carries no promise (elemcls == NULL) accepts anything, as it
     did before element classes were recorded;
   - an array whose promise is exactly selem cannot fail this store. The
     compiler accepted the store, so the value's static type is assignable to
     selem, and assignability is about the class hierarchy: whatever value
     arrives, its class is a subtype of selem -- which is the class this array
     promised. The test would always pass, so it is not made.

   Anything else is checked: the value's own class first, then its subtyping,
   so `Object[] o = new String[2]; o[0] = "x"` costs one compare.

   The first test is deliberately `a->elemcls != selem` rather than the two
   tests it spells out, so that the case a caller spends its time in -- a store
   into an array that really is an selem[] -- costs one load, one compare and
   one branch. Everything the first test does not answer falls into the second
   test, which is written the long way round because it has to be right, not
   quick.

   The generated code inlines this, so the fast path is a compare and a store;
   the compiler's generated store sites pass &cls_<element type> for selem. */
void ty_array_check_value(tyclass *component, void *v);
static inline void ty_array_store_ref(tyarr *a, tyclass *selem, int64_t i, void *v) {
  if (!a) ty_npe();
  if (i < 0 || i >= a->len) ty_aioobe(i, a->len);
  if (__builtin_expect(a->elemcls != selem, 0)) ty_array_check_value(a->elemcls, v);
  ((void **)a->data)[i] = v;
}
static inline void *ty_array_set_ref(tyarr *a, tyclass *selem, int64_t i, void *v) {
  ty_array_store_ref(a, selem, i, v);
  return v;
}
void *ty_arr_ptr(tyarr *a, int64_t i);
void *ty_arr_slot_ref(tyarr *a, int64_t i);
void *ty_arr_ref(tyarr *a, int64_t i);

/* ---- boxing -----------------------------------------------------------
   Boxing, unboxing, the six Number conversions, the wrappers' hashing,
   equality, ordering and text forms are Teyru: lib/04_boxing.teyru holds them
   as methods of the wrapper classes, and the compiler calls those methods
   where it used to call a helper here. What stays in C is what the language
   cannot state -- the box's memory (the tyintbox..tyshortbox structs at the
   end of this file, which the reflection path reads through a raw pointer)
   and the bit views of a float and a double (ty_double_bits, ty_float_bits
   and the raw forms beside them). */

/* Primitive type patterns (JEP 507). ty_prim_match reports whether the operand
   matches the requested primitive kind and stores the converted value through
   out. kind uses the same numbering as TY_BOX: 1 boolean, 2 byte, 3 short,
   4 char, 5 int, 6 long, 7 float, 8 double.

   boxed says the operand was a reference and therefore carries a box: JEP 507
   then requires the box to be exactly the pattern's type (an Integer matches
   `int i` but not `long l`). When the operand was a primitive, which the
   compiler boxes to get here, only the conversion has to be exact, so
   `long v = 5; v instanceof int i` matches but 5000000000L does not. */
int32_t ty_prim_match(void *o, int32_t kind, void *out, int32_t boxed);

/* ---- misc ------------------------------------------------------------- */
void ty_sync_enter(void *lock);
void ty_sync_exit(void *lock);
void ty_println_str(tystr *s);
void ty_print_str(tystr *s);
/* Writes a string to a stream the way the JDK's UTF-8 encoder would. The stored
   bytes are already that encoding of everything a string can hold except a
   surrogate with no partner, which UTF-8 has no encoding for and which the
   encoder writes as one '?' -- the same rule getBytes follows, so a program
   that prints and a program that encodes write the same bytes. Every text write
   in the runtime goes through this. */
void ty_str_write(FILE *f, tystr *s);
void ty_print_int(int64_t v);
void ty_println_int(int64_t v);
void ty_print_double(double v);
void ty_println_double(double v);
void ty_print_float(float v);
void ty_println_float(float v);
void ty_print_char(uint16_t c);
void ty_println_char(uint16_t c);
void ty_print_bool(int32_t v);
void ty_println_bool(int32_t v);
void ty_print_obj(void *o);
void ty_println_obj(void *o);
void ty_println_void(void);
void ty_init(void);
tystr *ty_readln(void);
void ty_unimplemented(const char *what) __attribute__((noreturn));

/* ---- test-runner output capture ---------------------------------------

   `teyru test` captures one test's stdout and prints it only when the test
   fails. begin() sends everything written to stdout into a private temporary
   file and end() puts stdout back and answers what was written (an empty
   string when no capture was running). The redirection is a descriptor
   operation, which is why it is native; the runner's generated entry point is
   the only caller. Nested begins are a no-op: a test that calls a test helper
   still has one capture. */
void ty_test_capture_begin(void);
tystr *ty_test_capture_end(void);

/* ty_random_bytes_fill fills the array with bytes from the system CSPRNG and
   answers the number filled, or a negative error code when the system has no
   source. java.security.SecureRandom is written on it; it is deliberately not
   rand() and not seeded from a clock. */
int64_t ty_random_bytes_fill(tyarr *out);

/* ---- java.nio -----------------------------------------------------------
   The C half of lib/51_nio.teyru, in tyrt_nio.c: datagrams (sendto/recvfrom),
   non-blocking reads and writes, and the readiness poll a Selector is written
   on. The convention is tyrt_net.c's. */
int32_t ty_nio_open_udp(void);
int32_t ty_nio_bind_udp(int32_t fd, tystr *host, int32_t port);
int32_t ty_nio_sendto(int32_t fd, tyarr *buf, int32_t off, int32_t len, tystr *host, int32_t port);
int32_t ty_nio_recvfrom(int32_t fd, tyarr *buf, int32_t off, int32_t len, tyarr *out);
tystr *ty_nio_sender0(void);
int32_t ty_nio_close(int32_t fd);
int32_t ty_nio_write_some(int32_t fd, tyarr *buf, int32_t off, int32_t len);
int32_t ty_nio_read(int32_t fd, tyarr *buf, int32_t off, int32_t len);
int32_t ty_nio_nonblocking(int32_t fd, int32_t on);
int32_t ty_nio_poll(tyarr *fds, tyarr *events, tyarr *revents, int32_t timeout_ms);
int32_t ty_nio_open_tcp(void);
int32_t ty_nio_connect_start(int32_t fd, tystr *host, int32_t port);
int32_t ty_nio_connect_finish(int32_t fd);
int32_t ty_nio_accept(int32_t fd);
int32_t ty_nio_listen(int32_t port, int32_t backlog);
int32_t ty_nio_local_port(int32_t fd);
int32_t ty_nio_set_blocking(int32_t fd, int32_t on);
int32_t ty_nio_shutdown_write(int32_t fd);
tystr *ty_nio_strerror(int32_t code);

/* ---- processes ---------------------------------------------------------
   The C half of ProcessBuilder, in tyrt_proc.c. The convention is tyrt_net.c's: a
   negative answer is -errno and the Teyru half turns it into an exception;
   ty_proc_spawn writes what it found into a long[] the caller owns. */
int32_t ty_proc_spawn(tyarr *argv, tyarr *env, tystr *dir, int32_t merge, tyarr *out);
int32_t ty_proc_wait(int64_t pid, tyarr *status);
int32_t ty_proc_poll(int64_t pid, tyarr *status);
int32_t ty_proc_kill(int64_t pid);
int32_t ty_proc_read(int32_t fd, tyarr *buf, int32_t off, int32_t len);
int32_t ty_proc_write(int32_t fd, tyarr *buf, int32_t off, int32_t len);
int32_t ty_proc_write_str(int32_t fd, tystr *s);
int32_t ty_proc_close(int32_t fd);
tystr *ty_proc_strerror(int32_t code);

/* ---- prelude helpers --------------------------------------------------- */
void ty_clinit(tyclass *c);
void *ty_class_of(void *o);
/* The name a class reports: the JDK name of the class it stands in for, or its
   own binary name when it has none. NULL answers "?". */
const char *ty_class_jname(const tyclass *k);
tystr *ty_class_name(void *c);

/* ---- reflection ---------------------------------------------------------

   The natives java.lang.reflect is written on. Everything here reads the
   static tables the compiler emits; nothing builds a table at run time.

   cm arguments are a Class *value* cast through int64_t: the prelude holds one
   in a long field, because a Class value is either the object ty_class_of_cls
   returns or the raw handle a class literal produces, and both are accepted by
   ty_class_target. i arguments are indices into the class's own tables, and
   the prelude only asks for indices a count it read first allows. */

/* The tyclass a Class value names, whichever form it came in as. */
tyclass *ty_class_target(void *c);

/* Every entry point below takes cm: a Class value cast through int64_t, which
   is how the prelude holds one (a Class value is either the object
   ty_class_of_cls returns or the raw handle a class literal produces). One
   that hands a class back returns another cm, 0 for null. */
int64_t ty_class_handle(void *c);
int32_t ty_class_mods(int64_t cm);
int32_t ty_class_primkind(int64_t cm);
int32_t ty_class_isprim(int64_t cm);
int32_t ty_class_isarray(int64_t cm);
int32_t ty_class_isenum(int64_t cm);
int32_t ty_class_isrecord(int64_t cm);
int32_t ty_class_isannotation(int64_t cm);
int32_t ty_class_isinterface(int64_t cm);
int32_t ty_class_isinstance(int64_t cm, void *o);
int32_t ty_class_assignable(int64_t cm, int64_t other);
int32_t ty_class_ifacecount(int64_t cm);
int64_t ty_class_ifaceat(int64_t cm, int32_t i);
tystr *ty_class_simplename(int64_t cm);
int32_t ty_class_enumcount(int64_t cm);
void *ty_class_enumat(int64_t cm, int32_t i);
int64_t ty_class_superof(int64_t cm);
/* The component class of an array class, 0 for anything else. */
int64_t ty_class_component(int64_t cm);
/* The array class whose component is comp, from the table the program emits,
   or NULL when that array class was not emitted. */
tyclass *ty_prog_array_of(tyclass *comp);
/* Class.arrayOf: the array class of a component, as a Class value (NULL when
   the program carries no such array class). */
void *ty_class_arrayof(void *c, tyclass *clscls);

/* Generic signatures. Each takes the handle of a tysig record, which is static
   data; 0 means "not parameterized", and the prelude answers the erased type
   in that case. */
int64_t ty_field_sig(int64_t cm, int32_t declared, int32_t i);
int64_t ty_method_sigret(int64_t cm, int32_t declared, int32_t i);
int64_t ty_method_sigparam(int64_t cm, int32_t declared, int32_t i, int32_t p);
int64_t ty_ctor_sigparam(int64_t cm, int32_t i, int32_t p);
int64_t ty_class_sig(int64_t cm);
int64_t ty_sig_raw(int64_t sig);
int32_t ty_sig_argcount(int64_t sig);
int64_t ty_sig_arg(int64_t sig, int32_t i);
int32_t ty_sig_ok(int64_t sig);
tystr *ty_sig_why(int64_t sig);

/* forName: the name is matched against the program's own class names, the
   binary names Java uses ("teyru.List", "main.Outer$Inner"). clscls is the
   program's teyru.Class, which the call site hands over so the object it
   returns is an instance of it. */
/* Annotations. Every entry takes the handle of a tyannotation record, which is
   static data: the prelude holds one in a long, the way it holds a class. */
int64_t ty_ann_type(int64_t ah);
int32_t ty_ann_argcount(int64_t ah);
tystr *ty_ann_argname(int64_t ah, int32_t i);
int32_t ty_ann_argkind(int64_t ah, int32_t i);
int64_t ty_ann_argint(int64_t ah, int32_t i);
double ty_ann_argdouble(int64_t ah, int32_t i);
tystr *ty_ann_argstr(int64_t ah, int32_t i);
int64_t ty_ann_argclass(int64_t ah, int32_t i);
int32_t ty_ann_argindex(int64_t ah, tystr *name); /* -1 when absent */
int32_t ty_ann_same(int64_t a, int64_t b);

int32_t ty_class_anncount(int64_t cm);
int64_t ty_class_annat(int64_t cm, int32_t i);
int32_t ty_field_anncount(int64_t cm, int32_t declared, int32_t i);
int64_t ty_field_annat(int64_t cm, int32_t declared, int32_t i, int32_t at);
int32_t ty_method_anncount(int64_t cm, int32_t declared, int32_t i);
int32_t ty_method_paramanncount(int64_t cm, int32_t declared, int32_t i, int32_t p);
tystr *ty_method_paramname(int64_t cm, int32_t declared, int32_t i, int32_t p);
int64_t ty_method_paramannat(int64_t cm, int32_t declared, int32_t i, int32_t p, int32_t at);
int64_t ty_method_annat(int64_t cm, int32_t declared, int32_t i, int32_t at);
int32_t ty_ctor_anncount(int64_t cm, int32_t i);
int64_t ty_ctor_annat(int64_t cm, int32_t i, int32_t at);
int32_t ty_ctor_paramanncount(int64_t cm, int32_t i, int32_t p);
tystr *ty_ctor_paramname(int64_t cm, int32_t i, int32_t p);
int64_t ty_ctor_paramannat(int64_t cm, int32_t i, int32_t p, int32_t at);

/* forName: the name is matched against the table the call site passes -- the
   program's own class names, the binary names Java uses ("teyru.List",
   "main.Outer$Inner"). clscls is the program's teyru.Class, handed over so the
   object returned is an instance of it.

   The table is an argument rather than a global because of what a global
   costs: an array naming every class pins every class, its tables and its
   interface tables into every executable, whether or not the program can ever
   reach forName. The emitter writes it inside the generated forNameOf, where
   link-time optimisation drops it together with the function. */
void *ty_class_forname_in(tystr *name, tyclass **table, int32_t count, tyclass *clscls);

int32_t ty_class_fieldcount(int64_t cm, int32_t declared);
tystr *ty_field_name(int64_t cm, int32_t declared, int32_t i);
int64_t ty_field_type(int64_t cm, int32_t declared, int32_t i);
int64_t ty_field_elem(int64_t cm, int32_t declared, int32_t i);
int64_t ty_field_owner(int64_t cm, int32_t declared, int32_t i);
int32_t ty_field_mods(int64_t cm, int32_t declared, int32_t i);
void *ty_field_get(int64_t cm, int32_t declared, int32_t i, void *self);
/* accessible is Field.setAccessible(true), which is what lets a final field be
   written, as it is in Java. */
void ty_field_set(int64_t cm, int32_t declared, int32_t i, void *self, void *v, int32_t accessible);

int32_t ty_class_methodcount(int64_t cm, int32_t declared);
tystr *ty_method_name(int64_t cm, int32_t declared, int32_t i);
int64_t ty_method_owner(int64_t cm, int32_t declared, int32_t i);
int32_t ty_method_mods(int64_t cm, int32_t declared, int32_t i);
int32_t ty_method_kind(int64_t cm, int32_t declared, int32_t i);
int64_t ty_method_ret(int64_t cm, int32_t declared, int32_t i);
int32_t ty_method_paramcount(int64_t cm, int32_t declared, int32_t i);
int64_t ty_method_param(int64_t cm, int32_t declared, int32_t i, int32_t p);
void *ty_method_invoke(int64_t cm, int32_t declared, int32_t i, void *self, tyarr *args);

int32_t ty_class_ctorcount(int64_t cm);
int32_t ty_ctor_mods(int64_t cm, int32_t i);
int32_t ty_ctor_paramcount(int64_t cm, int32_t i);
int64_t ty_ctor_param(int64_t cm, int32_t i, int32_t p);
void *ty_ctor_new(int64_t cm, int32_t i, tyarr *args);
void *ty_class_newinst(int64_t cm);

/* Argument conversion for Method.invoke and Constructor.newInstance. Java boxes
   the arguments and checks each one against the parameter's type: a null or a
   foreign box for a primitive parameter is an IllegalArgumentException, and so
   is a reference of the wrong class. The plain ty_unbox_* helpers read the box
   they are given without asking what it is, which is right for the prelude --
   it knows -- and wrong here, where the argument came from a caller that does
   not. */
int32_t ty_rv_int(void *o);
int64_t ty_rv_long(void *o);
double ty_rv_double(void *o);
float ty_rv_float(void *o);
int16_t ty_rv_short(void *o);
int8_t ty_rv_byte(void *o);
uint16_t ty_rv_char(void *o);
int32_t ty_rv_bool(void *o);
void *ty_rv_ref(void *o, tyclass *want);

/* Direct result boxing for a reflective invoker (emitInvokerBody): builds
   the wrapper around v without a call through the prelude's valueOf method,
   whose generated frame and cache array indexing cost more per invoke than
   the allocation itself. Only kinds the caller has already established are
   outside valueOf's cache range (or uncached: float, double) may use these;
   inside the range valueOf's singleton is the observable object and the
   invoker still calls it. */
void *ty_box_short(int16_t v);
void *ty_box_char(uint16_t v);
void *ty_box_int(int32_t v);
void *ty_box_long(int64_t v);
void *ty_box_float(float v);
void *ty_box_double(double v);

/* SHA-1 of a byte array, which RFC 6455's handshake asks for. */
tyarr *ty_sha1_bytes(tyarr *data);

/* java.lang.reflect.Array */
void *ty_reflect_array_new(int64_t component, int32_t len);
int32_t ty_reflect_array_len(void *a);
void *ty_reflect_array_get(void *a, int32_t i);
void ty_reflect_array_set(void *a, int32_t i, void *v);

tystr *ty_str_ident(tystr *s);
tystr *ty_str_copy(tystr *s);
int32_t ty_str_eq_obj(tystr *s, void *o);
tystr *ty_str_sub_from(tystr *s, int32_t from);
int64_t ty_str_tolong(tystr *s);
double ty_str_todouble(tystr *s);
float ty_str_tofloat(tystr *s);
int32_t ty_str_tobool(tystr *s);
int32_t ty_abs_int(int32_t v);
int64_t ty_abs_long(int64_t v);
double ty_abs_double(double v);
float ty_abs_float(float v);
int32_t ty_max_int(int32_t a, int32_t b);
int32_t ty_min_int(int32_t a, int32_t b);
int64_t ty_max_long(int64_t a, int64_t b);
int64_t ty_min_long(int64_t a, int64_t b);
double ty_max_double(double a, double b);
double ty_min_double(double a, double b);
float ty_max_float(float a, float b);
float ty_min_float(float a, float b);
int64_t ty_round(double v);
int32_t ty_round_float(float v);
int32_t ty_floor_div_int(int32_t a, int32_t b);
int64_t ty_floor_div_long(int64_t a, int64_t b);
int32_t ty_floor_mod_int(int32_t a, int32_t b);
int64_t ty_floor_mod_long(int64_t a, int64_t b);
double ty_signum_double(double v);
float ty_signum_float(float v);
double ty_to_radians(double deg);
double ty_to_degrees(double rad);
double ty_random(void);
int32_t ty_isnan(double v);
int64_t ty_millis(void);
int64_t ty_nanos(void);
void ty_exit(int32_t code);
void ty_arraycopy(void *src, int32_t spos, void *dst, int32_t dpos, int32_t len);
void *ty_illarg(const char *msg);
void *ty_illegal_state(const char *msg);
void *ty_make_ex(tyclass *c, const char *msg);
int32_t ty_obj_equal(void *a, void *b);
int32_t ty_enum_ordinal(void *o);
void *ty_enum_name(void *o);
int32_t ty_enum_compare(void *a, void *b);

typedef struct { tyobj obj; int32_t v; } tyintbox;
typedef struct { tyobj obj; int64_t v; } tylongbox;
typedef struct { tyobj obj; double v; } tydoublebox;
typedef struct { tyobj obj; float v; } tyfloatbox;
typedef struct { tyobj obj; uint16_t v; } tycharbox;
typedef struct { tyobj obj; int32_t v; } tyboolbox;
typedef struct { tyobj obj; int8_t v; } tybytebox;
typedef struct { tyobj obj; int16_t v; } tyshortbox;
/* Every box is a header and a payload of at most eight bytes, which is what
   lets the reflection path open one with a single width-sized copy
   (tyrt_reflect.c) while each wrapper class holds its value in a field of its
   own (lib/04_boxing.teyru). The compiler asserts the same shape of the classes
   it emits, field by field (emit.go's structOf), so a wrapper whose value grew
   would stop both builds here rather than at the first reflection call that
   read or wrote past the end of one. */
_Static_assert(sizeof(tyboolbox) == sizeof(tyobj) + 8, "a box is a header and a payload");
_Static_assert(sizeof(tybytebox) == sizeof(tyobj) + 8, "a box is a header and a payload");
_Static_assert(sizeof(tyshortbox) == sizeof(tyobj) + 8, "a box is a header and a payload");
_Static_assert(sizeof(tycharbox) == sizeof(tyobj) + 8, "a box is a header and a payload");
_Static_assert(sizeof(tyintbox) == sizeof(tyobj) + 8, "a box is a header and a payload");
_Static_assert(sizeof(tylongbox) == sizeof(tyobj) + 8, "a box is a header and a payload");
_Static_assert(sizeof(tyfloatbox) == sizeof(tyobj) + 8, "a box is a header and a payload");
_Static_assert(sizeof(tydoublebox) == sizeof(tyobj) + 8, "a box is a header and a payload");
typedef struct { tyobj obj; int32_t ordinal; tystr *name; } tyEnumBase;
/* A StringBuilder's buffer holds UTF-16 code units, not bytes: Java's builder
   is a char[] and every index it takes or answers -- length, charAt, insert,
   delete, substring, capacity -- is an index into that. The bytes a String is
   stored as are the builder's business only at toString and at append(String),
   which is where the two representations meet. `len` and `cap` are therefore
   units; `buf` is malloc'd rather than collected, which is why StringBuffer
   declares its three fields as `long` (lib/02_string.teyru) and the collector
   never follows it. */
typedef struct { tyobj obj; int64_t len, cap; uint16_t *buf; } tySB;

void *ty_sb_new(void);
void *ty_sb_init(void *sb, int64_t cap);
/* Room for `extra` more code units in the builder's buffer. Internal: every
   mutator in the two runtime files that grows a buffer calls it, so the
   doubling rule lives in one place. */
void ty_sb_reserve(void *sb, int64_t extra);
void *ty_sb_append_str(void *sb, tystr *s);
void *ty_sb_append_int(void *sb, int64_t v);
void *ty_sb_append_long(void *sb, int64_t v);
void *ty_sb_append_double(void *sb, double v);
void *ty_sb_append_bool(void *sb, int32_t v);
void *ty_sb_append_obj(void *sb, void *o);
void *ty_sb_append_char(void *sb, uint16_t c);
tystr *ty_sb_tostring(void *sb);
int32_t ty_sb_len(void *sb);

/* Object methods dispatched from generated code */
tystr *ty_object_tostring(void *o);
int32_t ty_object_hash(tyobj *o);
int32_t ty_object_equals(tyobj *a, tyobj *b);

/* enum helpers */

int32_t ty_div_int(int32_t a, int32_t b);
int64_t ty_div_long(int64_t a, int64_t b);
int32_t ty_rem_int(int32_t a, int32_t b);
int64_t ty_rem_long(int64_t a, int64_t b);

/* ---------------------------------------------------------------- java.lang
 *
 * The rest of java.lang. Every helper here exists because Java's answer to a
 * question differs from C's answer to the same question: rounding at the ends
 * of a range, the order of the two zeros, the radix of a number, what counts as
 * a letter, what String.format prints. The prelude declares the method and this
 * header declares the helper it runs, so a class in lib/ and its C are two
 * halves of one function.
 */

/* Math: Java's semantics where C's differ. abs and max/min for the integer
   types are the ones tyrt2.c already had, moved here because negating the most
   negative value is undefined in C and Java defines it. */
int32_t ty_math_abs_int(int32_t v);
int64_t ty_math_abs_long(int64_t v);
float ty_abs_float(float v);
double ty_math_max_double(double a, double b);
double ty_math_min_double(double a, double b);
float ty_math_max_float(float a, float b);
float ty_math_min_float(float a, float b);
int64_t ty_math_round_long(double v);
int32_t ty_math_round_int(float v);
int32_t ty_math_floor_div_int(int32_t a, int32_t b);
int64_t ty_math_floor_div_long(int64_t a, int64_t b);
int32_t ty_math_floor_mod_int(int32_t a, int32_t b);
int64_t ty_math_floor_mod_long(int64_t a, int64_t b);
double ty_signum_double(double v);
float ty_signum_float(float v);
double ty_math_to_radians(double deg);
double ty_math_to_degrees(double rad);

/* System */
tystr *ty_getenv(tystr *name);
tystr *ty_get_property(tystr *key);
int32_t ty_in_read(void *self);
tystr *ty_in_readln(void *self);

/* Character */
/*
 * The classification and the case mappings are Unicode's, from the tables
 * genunicode generates into tyrt_unicode.c (Unicode 15.0.0, the release the
 * reference implementation OpenJDK 21 carries). A code point is an int32_t
 * everywhere below, not a uint16_t: most of the classification is only
 * answerable for a supplementary code point, and the JDK's own methods take an
 * int for the same reason. The char-shaped methods in lib/04_boxing.teyru call
 * these with the value of the char, which is what the JDK's char methods do too.
 */
int32_t ty_is_digit(int32_t cp);
int32_t ty_is_letter(int32_t cp);
int32_t ty_is_letter_or_digit(int32_t cp);
int32_t ty_is_alphabetic(int32_t cp);
int32_t ty_is_upper_case(int32_t cp);
int32_t ty_is_lower_case(int32_t cp);
int32_t ty_is_title_case(int32_t cp);
int32_t ty_is_whitespace(int32_t cp);
int32_t ty_is_space_char(int32_t cp);
int32_t ty_is_defined(int32_t cp);
int32_t ty_char_type(int32_t cp);
int32_t ty_char_upper(int32_t cp);
int32_t ty_char_lower(int32_t cp);
int32_t ty_char_title(int32_t cp);
int32_t ty_char_numeric(int32_t cp);
int32_t ty_char_digit(int32_t cp, int32_t radix);

/* The longest expansion any code point has in the full case mappings, which is
   what a caller's buffer has to hold: U+FB03 is "FFI". genunicode refuses data
   that needs more than this. */
#define TY_UC_MAX_EXPANSION 3

/* The general categories, as Character's constants are numbered: Character.getType
   answers with these numbers and a program compares its answer against the
   constants, so the numbers are part of the API rather than an encoding. The
   generator writes the tables in the same numbering, and
   internal/tools/genunicode checks this block against it. */
#define TY_UC_UNASSIGNED 0
#define TY_UC_UPPERCASE_LETTER 1
#define TY_UC_LOWERCASE_LETTER 2
#define TY_UC_TITLECASE_LETTER 3
#define TY_UC_MODIFIER_LETTER 4
#define TY_UC_OTHER_LETTER 5
#define TY_UC_NON_SPACING_MARK 6
#define TY_UC_ENCLOSING_MARK 7
#define TY_UC_COMBINING_SPACING_MARK 8
#define TY_UC_DECIMAL_DIGIT_NUMBER 9
#define TY_UC_LETTER_NUMBER 10
#define TY_UC_OTHER_NUMBER 11
#define TY_UC_SPACE_SEPARATOR 12
#define TY_UC_LINE_SEPARATOR 13
#define TY_UC_PARAGRAPH_SEPARATOR 14
#define TY_UC_CONTROL 15
#define TY_UC_FORMAT 16
#define TY_UC_PRIVATE_USE 18
#define TY_UC_SURROGATE 19
#define TY_UC_DASH_PUNCTUATION 20
#define TY_UC_START_PUNCTUATION 21
#define TY_UC_END_PUNCTUATION 22
#define TY_UC_CONNECTOR_PUNCTUATION 23
#define TY_UC_OTHER_PUNCTUATION 24
#define TY_UC_MATH_SYMBOL 25
#define TY_UC_CURRENCY_SYMBOL 26
#define TY_UC_MODIFIER_SYMBOL 27
#define TY_UC_OTHER_SYMBOL 28
#define TY_UC_INITIAL_QUOTE_PUNCTUATION 29
#define TY_UC_FINAL_QUOTE_PUNCTUATION 30

/* The generated tables (tyrt_unicode.c). They are read through these and not
   directly: the layout of an entry is the generator's business. */
int32_t ty_uc_category(int32_t cp);
int32_t ty_uc_props(int32_t cp);
int32_t ty_uc_case(int32_t cp, int32_t which);
int32_t ty_uc_digit_value(int32_t cp);
int32_t ty_uc_numeric_value(int32_t cp);
int32_t ty_uc_special(int32_t cp, int32_t upper, int32_t *out, int32_t cap);
/* The property bits of the second table, as Character's predicates are. */
#define TY_UC_WHITE_SPACE 1
#define TY_UC_OTHER_ALPHABETIC 2
#define TY_UC_OTHER_UPPERCASE 4
#define TY_UC_OTHER_LOWERCASE 8
#define TY_UC_IDEOGRAPHIC 16

/* The wrappers: parsing, radix formatting and the bit twiddling Integer and
   Long expose. A parse either succeeds or throws, which is why each type has a
   parsable test beside the conversion it guards. */
int32_t ty_str_parsable_int(tystr *s, int32_t radix);
int64_t ty_str_parsable_long(tystr *s, int32_t radix);
int32_t ty_str_parsable_double(tystr *s);
int32_t ty_str_parsable_float(tystr *s);
int32_t ty_str_toint_radix(tystr *s, int32_t radix);
int64_t ty_str_tolong_radix(tystr *s, int32_t radix);
tystr *ty_radix_string_int(int32_t v, int32_t radix);
tystr *ty_radix_string_long(int64_t v, int32_t radix);
tystr *ty_unsigned_string_int(int32_t v, int32_t radix);
tystr *ty_unsigned_string_long(int64_t v, int32_t radix);
float ty_str_tofloat_val(tystr *s);
double ty_str_todouble_val(tystr *s);
int32_t ty_int_bit_count(int32_t v);
int32_t ty_long_bit_count(int64_t v);
int32_t ty_int_nlz(int32_t v);
int32_t ty_int_ntz(int32_t v);
int32_t ty_long_nlz(int64_t v);
int32_t ty_long_ntz(int64_t v);
int32_t ty_int_highest_one(int32_t v);
int32_t ty_int_lowest_one(int32_t v);
int64_t ty_long_highest_one(int64_t v);
int64_t ty_long_lowest_one(int64_t v);
int32_t ty_int_reverse(int32_t v);
int32_t ty_int_reverse_bytes(int32_t v);
int64_t ty_long_reverse(int64_t v);
int64_t ty_long_reverse_bytes(int64_t v);
int32_t ty_int_rotate_left(int32_t v, int32_t d);
int32_t ty_int_rotate_right(int32_t v, int32_t d);
int64_t ty_long_rotate_left(int64_t v, int32_t d);
int64_t ty_long_rotate_right(int64_t v, int32_t d);
int32_t ty_int_signum(int32_t v);
int64_t ty_long_signum(int64_t v);
int32_t ty_int_sum(int32_t a, int32_t b);
int64_t ty_long_sum(int64_t a, int64_t b);
double ty_double_sum(double a, double b);
float ty_float_sum(float a, float b);
int32_t ty_int_cmp_unsigned(int32_t a, int32_t b);
int64_t ty_long_cmp_unsigned(int64_t a, int64_t b);
int64_t ty_double_bits(double v);
double ty_bits_double(int64_t bits);
int32_t ty_float_bits(float v);
float ty_bits_float(int32_t bits);
int32_t ty_double_is_infinite(double v);
int32_t ty_float_is_infinite(float v);
int32_t ty_double_is_finite(double v);
int32_t ty_float_is_finite(float v);
int32_t ty_float_isnan(float v);
int64_t ty_double_raw_bits(double v);
int32_t ty_float_raw_bits(float v);
double ty_math_cbrt(double x);
/* System.identityHashCode: the Object hash without dispatching to an override,
   and 0 for a null, which is what Java answers. */
int32_t ty_identity_hash(void *o);

/* String */
int32_t ty_str_cmp_ic(tystr *a, tystr *b);
int32_t ty_str_eq_ic(tystr *a, tystr *b);
int32_t ty_str_starts_from(tystr *s, tystr *p, int32_t from);
int32_t ty_str_indexof_from(tystr *s, tystr *sub, int32_t from);
int32_t ty_str_indexof_ch(tystr *s, int32_t c);
int32_t ty_str_indexof_ch_from(tystr *s, int32_t c, int32_t from);
int32_t ty_str_lastindexof(tystr *s, tystr *sub);
int32_t ty_str_lastindexof_from(tystr *s, tystr *sub, int32_t from);
int32_t ty_str_lastindexof_ch(tystr *s, int32_t c);
int32_t ty_str_lastindexof_ch_from(tystr *s, int32_t c, int32_t from);
int32_t ty_str_region_matches(tystr *s, int32_t ignore_case, int32_t toff,
                              tystr *o, int32_t ooff, int32_t len);
/* The code point family: the units a code point is made of, and the index
   arithmetic that walks over them. A supplementary code point is two units and
   lives in one four-byte sequence, so an index into the middle of one is a
   position Java allows a caller to land on and most of these refuse. */
int32_t ty_str_code_point_at(tystr *s, int32_t i);
int32_t ty_str_code_point_before(tystr *s, int32_t i);
int32_t ty_str_code_point_count(tystr *s, int32_t from, int32_t to);
int32_t ty_str_offset_by_code_points(tystr *s, int32_t i, int32_t n);
void ty_str_get_chars(tystr *s, int32_t from, int32_t to, tyarr *dst, int32_t at);
tystr *ty_str_of_ints(tyarr *cp, int32_t off, int32_t count);
tystr *ty_str_replace_str(tystr *s, tystr *a, tystr *b);
tystr *ty_str_repeat(tystr *s, int32_t n);
tystr *ty_str_strip(tystr *s);
tystr *ty_str_strip_leading(tystr *s);
tystr *ty_str_strip_trailing(tystr *s);
int32_t ty_str_isblank(tystr *s);
tyarr *ty_str_tochararray(tystr *s);
tyarr *ty_str_getbytes(tystr *s);
tystr *ty_str_of_chars(tyarr *chars);
tystr *ty_str_of_chars_part(tyarr *chars, int32_t off, int32_t count);
tystr *ty_str_interned(tystr *s);
/* The regex-shaped methods: Teyru has no regular expression engine, so these
   answer for a pattern that is a literal -- no metacharacter can change what it
   matches -- and fail loudly for one that is not. */
/* String.format */
tystr *ty_str_format(tystr *fmt, tyarr *args);

/* StringBuilder and StringBuffer */
void *ty_sb_insert_str(void *sb, int32_t at, tystr *s);
void *ty_sb_insert_obj(void *sb, int32_t at, void *o);
void *ty_sb_insert_int(void *sb, int32_t at, int64_t v);
void *ty_sb_insert_char(void *sb, int32_t at, uint16_t c);
void *ty_sb_insert_double(void *sb, int32_t at, double v);
void *ty_sb_insert_bool(void *sb, int32_t at, int32_t v);
void *ty_sb_insert_chars(void *sb, int32_t at, tyarr *chars);
void *ty_sb_delete(void *sb, int32_t from, int32_t to);
void *ty_sb_delete_charat(void *sb, int32_t at);
void *ty_sb_replace(void *sb, int32_t from, int32_t to, tystr *s);
void *ty_sb_reverse(void *sb);
void *ty_sb_set_charat(void *sb, int32_t at, uint16_t c);
int32_t ty_sb_charat(void *sb, int32_t at);
int32_t ty_sb_code_point_at(void *sb, int32_t at);
int32_t ty_sb_code_point_before(void *sb, int32_t at);
int32_t ty_sb_code_point_count(void *sb, int32_t from, int32_t to);
int32_t ty_sb_capacity(void *sb);
int32_t ty_sb_indexof(void *sb, tystr *s);
int32_t ty_sb_indexof_from(void *sb, tystr *s, int32_t from);
int32_t ty_sb_lastindexof(void *sb, tystr *s);
void *ty_sb_set_length(void *sb, int32_t n);
void *ty_sb_ensure(void *sb, int32_t cap);
tystr *ty_sb_substring(void *sb, int32_t from);
tystr *ty_sb_substring_to(void *sb, int32_t from, int32_t to);
void *ty_sb_append_float(void *sb, float v);
void *ty_sb_append_chars(void *sb, tyarr *chars);
void *ty_sb_insert_long(void *sb, int32_t at, int64_t v);
void *ty_sb_insert_float(void *sb, int32_t at, float v);
int32_t ty_sb_isempty(void *sb);
tystr *ty_str_format_arg(tyarr *args, int32_t i);

#endif /* TYRT_H */
