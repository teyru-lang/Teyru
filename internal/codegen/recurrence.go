package codegen

import (
	"fmt"

	"github.com/teyru-lang/Teyru/internal/ast"
)

// Bound stack use independently of the input. Collisions merely recompute.
const memoSlots = 64

// Only branching integer recurrences over literals and the argument qualify.
// No heap reads, writes, implicit calls, boxing or throwing operators.
func (e *Emitter) memoizable(m *ast.Method, body *ast.Block) bool {
	integer := func(t ast.Type) bool { return ast.IsPrim(t, ast.Int) || ast.IsPrim(t, ast.Long) }
	if !m.IsStatic() || m.IsCtor || m.Mods.Has(ast.ModSynchronized) || m.Varargs ||
		len(m.Params) != 1 || len(m.ParamVars) != 1 || !integer(m.Params[0]) || !integer(m.Result) ||
		body == nil || len(body.Stmts) != 2 || needsClinit(m.Owner, map[*ast.Class]bool{}) {
		return false
	}
	base, ok := body.Stmts[0].(*ast.If)
	if !ok || base.Else != nil {
		return false
	}
	if _, ok := singleStatement(base.Then).(*ast.Return); !ok {
		return false
	}
	if _, ok := body.Stmts[1].(*ast.Return); !ok {
		return false
	}
	param := m.ParamVars[0]
	calls := 0
	valid := true
	(&reflectScan{}).walk(body, func(n any) {
		if x, ok := n.(ast.Expr); ok {
			if _, lowered := e.prog.Lowered(x); lowered || !(integer(x.GetType()) || ast.IsPrim(x.GetType(), ast.Boolean)) {
				valid = false
			}
		}
		switch x := n.(type) {
		case *ast.Block, *ast.If, *ast.Return, *ast.Literal:
		case *ast.Ident:
			valid = valid && spIdentVar(x) == param
		case *ast.Binary:
			switch x.Op {
			case "+", "-", "*", "&", "|", "^", "==", "!=", "<", "<=", ">", ">=":
			default:
				valid = false
			}
		case *ast.Call:
			if x.Method != m || x.Recv != nil || len(x.Args) != 1 {
				valid = false
				return
			}
			step, ok := x.Args[0].(*ast.Binary)
			if !ok || step.Op != "-" || spIdentVar(step.X) != param {
				valid = false
				return
			}
			delta, ok := spIntLiteral(step.Y)
			valid = valid && ok && delta > 0 && delta < memoSlots
			calls++
		default:
			valid = false
		}
	})
	return valid && calls >= 2
}

// The public entry owns the cache. Recursive calls share it only during this
// invocation; no roots, thread-local storage or cross-call state are needed.
func (e *Emitter) emitMemoized(m *ast.Method, body *ast.Block) {
	name := e.cfunc(m)
	arg, ret := e.ctype(m.Params[0]), e.ctype(m.Result)
	prev, prevRet := e.curClass, e.retType
	e.curClass, e.retType, e.memoMethod = m.Owner, m.Result, m
	e.locals[m.ParamVars[0]] = "a0"
	fmt.Fprintf(e.code, "struct memo_%s { %s key; %s value; int valid; };\n", name, arg, ret)
	fmt.Fprintf(e.code, "static %s memo_%s(%s a0, struct memo_%s *_memo) {\n", ret, name, arg, name)
	e.indent++
	e.stackCheck()
	e.line("struct memo_%s *_slot = &_memo[(uint64_t)a0 %% %d];\n", name, memoSlots)
	e.line("if (_slot->valid && _slot->key == a0) return _slot->value;\n")
	e.stmt(body.Stmts[0])
	x := body.Stmts[1].(*ast.Return).X
	e.line("%s _result = %s;\n", ret, e.coerce(e.expr(x), x.GetType(), m.Result))
	e.line("*_slot = (struct memo_%s){a0, _result, 1};\n", name)
	e.line("return _result;\n")
	e.indent--
	e.code.WriteString("}\n")
	fmt.Fprintf(e.code, "%s%s {\n", e.link, e.signature(m))
	e.indent++
	e.stackCheck()
	e.line("struct memo_%s _memo[%d] = {0};\n", name, memoSlots)
	e.line("return memo_%s(a0, _memo);\n", name)
	e.indent--
	e.code.WriteString("}\n\n")
	e.curClass, e.retType, e.memoMethod = prev, prevRet, nil
}
