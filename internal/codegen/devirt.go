package codegen

import (
	"strings"

	"github.com/teyru-lang/Teyru/internal/ast"
)

// maxGuardClasses caps the class test a guarded call carries. Past it the
// test costs more than the vtable load it replaces, so the call dispatches.
const maxGuardClasses = 8

// This file is the class-hierarchy analysis behind call binding in
// emit_expr.go: for one virtual class method, which concrete bodies can a
// receiver of the owner's type actually dispatch to, over every class the
// checker loaded (the standard library and the program together).
//
// Two answers come out of it. When every such class resolves the method's
// vtable slot to the method itself, the call needs no dispatch at all
// (bindCall). When exactly one other body serves the whole hierarchy, the
// call is guarded by the receiver's class (guardedCall): the guard names the
// classes that resolve to that body, and anything else -- a class this
// analysis did not see, for whatever reason -- falls back to the vtable
// lookup. The guard form is sound by construction, because it fires only on
// an exact class-pointer match against a class whose resolution was walked
// here; its soundness does not depend on the enumeration being complete.
// The unconditional form does depend on it, so its callers gate it on the
// sets below.

// devirtPlan is classDevirt's answer for one method.
type devirtPlan struct {
	// impl is the one concrete body every receiver class in the owner's
	// hierarchy resolves to, or nil when there is none (no concrete body,
	// or more than one).
	impl *ast.Method
	// same is the classes whose slot resolves to impl, in prog.Classes
	// order. A class the guard can fire for is exactly a class in here.
	same []*ast.Class
	// unique says every concrete class in the hierarchy resolves to impl:
	// no class was skipped for resolving to an abstract body or to none.
	// Only then may a call be bound unconditionally.
	unique bool
}

// classDevirt analyses a virtual class method over the loaded program. It
// returns nil for anything that is not a virtual class method (interface
// methods go through devirtInterface, statics and privates never dispatch).
func (e *Emitter) classDevirt(m *ast.Method) *devirtPlan {
	if m == nil || e.prog == nil || e.libraryCode() || m.Selector >= 0 || m.VIndex < 0 ||
		m.IsStatic() || m.Owner == nil || m.Owner.IsInterface() {
		return nil
	}
	plan := &devirtPlan{unique: true}
	for _, cl := range e.prog.Classes {
		if cl.IsInterface() || !isSubclassOf(cl, m.Owner) {
			continue
		}
		res := slotImpl(cl, m.VIndex)
		if res == nil || res.Mods.Has(ast.ModAbstract) {
			plan.unique = false
			continue
		}
		if plan.impl == nil {
			plan.impl = res
		}
		if res == plan.impl {
			plan.same = append(plan.same, cl)
			continue
		}
		// A second concrete body: neither the unconditional nor the
		// single-body guard answer applies, and scanning further cannot
		// change that.
		return &devirtPlan{}
	}
	if plan.impl == nil {
		return &devirtPlan{}
	}
	return plan
}

// isSubclassOf reports whether cl is owner or descends from it.
func isSubclassOf(cl, owner *ast.Class) bool {
	for c := cl; c != nil; c = superOf(c) {
		if c == owner {
			return true
		}
	}
	return false
}

func superOf(cl *ast.Class) *ast.Class {
	if cl == nil || cl.Super == nil {
		return nil
	}
	return cl.Super.Class
}

// slotImpl is the body cl's vtable slot names: the first declaration of the
// slot walking from cl up its superclass chain. An overriding method carries
// the slot it overrides (sema assigns VIndex from the inherited table), so
// the first match on the walk is the dispatch answer.
func slotImpl(cl *ast.Class, slot int) *ast.Method {
	for c := cl; c != nil; c = superOf(c) {
		for _, list := range c.Methods {
			for _, mm := range list {
				if mm.VIndex == slot && !mm.IsStatic() && !mm.IsCtor {
					return mm
				}
			}
		}
	}
	return nil
}

// chaDirectOK reports whether a call whose hierarchy analysis came back
// unique on the owner itself may be bound unconditionally, for a receiver of
// static type t. The analysis enumerated prog.Classes, so the binding is
// only as sound as that enumeration is complete for this unit:
//
//   - library code gets no binding. In a split build the library unit is
//     compiled from the prelude alone and cached for every program, so a
//     program subclass that overrides the method is invisible there by
//     construction. In a one-unit build the enumeration is complete, but
//     binding library-internal calls reshapes the whole-program LTO layout
//     enough to move unrelated hot loops by double-digit percentages
//     (measured on bench_invoke's reflective loop), so the binding stays
//     where the enumeration is both complete and the gain is the program's
//     own: the program's code, in either build.
//   - Object is refused: an array's runtime class is not in prog.Classes,
//     and an Object-typed receiver can hold one.
//   - an enum owner is refused: a constant-specific subclass body is
//     synthesized per constant, and missing one from the enumeration would
//     bind its calls to the enum's own body.
//   - the receiver's static type must be the owner or a subclass of it, so
//     the runtime class is inside the enumerated hierarchy. A type variable
//     reaches here through its erasure, which is its bound.
func (e *Emitter) chaDirectOK(m *ast.Method, t ast.Type) bool {
	if e.libraryCode() || m.Owner == e.prog.ObjectClass() ||
		m.Owner.Kind == ast.KindEnum {
		return false
	}
	ct, ok := t.(*ast.ClassType)
	if !ok {
		ct, ok = e.prog.Erased(t).(*ast.ClassType)
	}
	return ok && ct != nil && ct.Class != nil && isSubclassOf(ct.Class, m.Owner)
}

// guardedCall dispatches a call whose hierarchy has exactly one concrete
// body, plan.impl, without giving up the vtable for receivers outside the
// classes that body serves. The receiver is bound once and null-tested
// exactly as virtCallTemp + virtCall test it; the class test then chooses
// between the direct call and the ordinary vtable lookup, so a receiver of
// any other class -- including one this program's analysis never saw --
// takes the lookup and can never reach the wrong body.
func (e *Emitter) guardedCall(plan *devirtPlan, m *ast.Method, recv ast.Expr, args []ast.Expr, call *ast.Call) string {
	rt := cname(m.Owner) + "*"
	n := e.tmpName()
	direct := e.callTo(e.argsFor(seqOperand{text: n}, args, plan.impl, call), e.cfunc(plan.impl)+"(", ")")
	virt := e.virtCall(m, rt, n, args, call)
	var guard []string
	for _, cl := range plan.same {
		guard = append(guard, "("+n+")->obj.cls == &cls_"+mangle(cl.Full))
	}
	npe := e.npeCall(e.npeInvokeSig(m), e.npeCauseOf(recv))
	if ret := e.ctype(m.Result); ret != "void" {
		// An overriding body may narrow the result type; cast the direct
		// call back to the type at this call site declares.
		return "({ " + rt + " " + n + " = (" + rt + ")" + e.expr(recv) + "; " +
			"((" + n + ") ? ((" + strings.Join(guard, " || ") + ") ? (" + ret + ")(" + direct + ") : (" + virt + ")) : (" + ret + ")((intptr_t)" + npe + ")); })"
	}
	return "({ " + rt + " " + n + " = (" + rt + ")" + e.expr(recv) + "; " +
		"((" + n + ") ? (void)((" + strings.Join(guard, " || ") + ") ? (" + direct + ") : (" + virt + ")) : (void)" + npe + "); })"
}
