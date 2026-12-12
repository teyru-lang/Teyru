package codegen

import (
	"strconv"

	"github.com/teyru-lang/Teyru/internal/ast"
	"github.com/teyru-lang/Teyru/internal/util"
)

// The walk is postorder: a length call accounts for exactly one identifier
// visit. Keep the original object if any use can observe more than its length.
func (e *Emitter) lengthOnlyStrings(body *ast.Block) map[*ast.Var]bool {
	var candidates map[*ast.Var]bool
	var otherUses map[*ast.Var]int
	(&reflectScan{}).walk(body, func(node any) {
		switch t := node.(type) {
		case *ast.LocalVar:
			for _, d := range t.Vars {
				v := d.Sym
				if v == nil || v.Captured || v.Assigns != 0 || !e.isStringType(v.Type) || !e.canMeasureConcat(d.Init) {
					continue
				}
				if candidates == nil {
					candidates = make(map[*ast.Var]bool)
					otherUses = make(map[*ast.Var]int)
				}
				candidates[v] = true
			}
		case *ast.Ident:
			if v := spIdentVar(t); candidates[v] {
				otherUses[v]++
			}
		case *ast.Call:
			if v := spIdentVar(t.Recv); candidates[v] && t.Name == "length" && len(t.Args) == 0 {
				otherUses[v]--
			}
		}
	})
	for v := range candidates {
		if n, used := otherUses[v]; !used || n != 0 {
			delete(candidates, v)
		}
	}
	return candidates
}

// Only plain values: no toString, unboxing, volatile reads or side effects.
func (e *Emitter) canMeasureConcat(x ast.Expr) bool {
	b, ok := x.(*ast.Binary)
	return ok && b.Op == "+" && e.isStringType(b.GetType()) && e.measurablePart(b.X) && e.measurablePart(b.Y)
}

func (e *Emitter) measurablePart(x ast.Expr) bool {
	if _, lit := x.(*ast.Literal); !lit {
		if _, binary := x.(*ast.Binary); binary {
			return e.canMeasureConcat(x)
		}
		if v := spIdentVar(x); v == nil || v.Field != nil || v.Captured {
			return false
		}
	}
	if p, ok := x.GetType().(*ast.PrimType); ok {
		switch p.Kind {
		case ast.Byte, ast.Short, ast.Int, ast.Long, ast.Char, ast.Boolean:
			return true
		}
	}
	return e.isStringType(x.GetType())
}

// Surrogate joins affect byte length, never the sum of UTF-16 units.
func (e *Emitter) concatUnits(x ast.Expr) string {
	if b, ok := x.(*ast.Binary); ok {
		return "(" + e.concatUnits(b.X) + " + " + e.concatUnits(b.Y) + ")"
	}
	if p, ok := x.GetType().(*ast.PrimType); ok {
		switch p.Kind {
		case ast.Char:
			return "1LL"
		case ast.Boolean:
			return "(" + e.expr(x) + " ? 4LL : 5LL)"
		default:
			if s := e.strip; s != nil && spIdentVar(x) == s.counter {
				if s.digits == "" {
					s.digits = e.tmpName()
				}
				return s.digits
			}
			return "ty_long_dec_len(" + e.expr(x) + ")"
		}
	}
	if lit, ok := x.(*ast.Literal); ok {
		n, _ := util.StringUnits(lit.Str)
		return strconv.Itoa(n) + "LL"
	}
	if n, known := e.literalUnits[spIdentVar(x)]; known {
		return strconv.Itoa(n) + "LL"
	}
	s := e.expr(x)
	return "(" + s + " ? ((tystr*)" + s + ")->ulen : 4LL)"
}
