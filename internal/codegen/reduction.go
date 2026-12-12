package codegen

import "github.com/teyru-lang/Teyru/internal/ast"

func singleStatement(s ast.Stmt) ast.Stmt {
	if b, ok := s.(*ast.Block); ok && len(b.Stmts) == 1 {
		return b.Stmts[0]
	}
	return s
}

// A repeated integer reduction can reuse the first pass's delta when the
// accumulator is its only write and no input depends on the outer iteration.
// Keep the first pass intact, including all possible null and bounds errors.
func (e *Emitter) repeatedReduction(outer *ast.For) (*ast.Var, *ast.Var) {
	inner, ok := singleStatement(outer.Body).(*ast.For)
	if !ok || len(outer.Init) != 1 || len(outer.Update) != 1 || !e.spElideFor(inner) {
		return nil, nil
	}
	init, ok := outer.Init[0].(*ast.LocalVar)
	if !ok || len(init.Vars) != 1 {
		return nil, nil
	}
	i := init.Vars[0].Sym
	start, zero := spIntLiteral(init.Vars[0].Init)
	cond, test := outer.Cond.(*ast.Binary)
	up, step := outer.Update[0].(*ast.Unary)
	if !zero || start != 0 || i == nil || i.Captured || !ast.IsPrim(i.Type, ast.Int) ||
		!test || cond.Op != "<" || spIdentVar(cond.X) != i || !step || up.Op != "++" || spIdentVar(up.X) != i {
		return nil, nil
	}
	limit := spIdentVar(cond.Y)
	if limit == nil || limit == i || limit.Field != nil || limit.Captured || !ast.IsPrim(limit.Type, ast.Int) {
		return nil, nil
	}
	stmt, ok := singleStatement(inner.Body).(*ast.ExprStmt)
	if !ok {
		return nil, nil
	}
	add, ok := stmt.X.(*ast.Assign)
	if !ok || add.Op != "+=" || !ast.IsPrim(add.OpType, ast.Long) {
		return nil, nil
	}
	acc := spIdentVar(add.X)
	j := inner.Init[0].(*ast.LocalVar).Vars[0].Sym
	if acc == nil || acc == j || acc.Field != nil || acc.Captured || !ast.IsPrim(acc.Type, ast.Long) ||
		!e.invariantValue(add.Y, i, acc, false) {
		return nil, nil
	}
	return acc, limit
}

// Inside an exact getter only primitive instance fields and literals qualify.
// Outside it, reads are limited to local variables and indexed local arrays.
func (e *Emitter) invariantValue(x ast.Expr, outer, acc *ast.Var, getter bool) bool {
	if _, lowered := e.prog.Lowered(x); lowered {
		return false
	}
	if _, _, integral := spTypeRange(x.GetType()); !integral {
		return false
	}
	switch v := x.(type) {
	case *ast.Literal:
		return true
	case *ast.Ident:
		if getter {
			f, ok := v.Ref.(*ast.Field)
			return ok && f != nil && !f.Mods.Has(ast.ModStatic) && !f.Mods.Has(ast.ModVolatile) && !f.IsProp
		}
		s := spIdentVar(v)
		return s != nil && s != outer && s != acc && s.Field == nil && !s.Captured
	case *ast.Binary:
		switch v.Op {
		case "+", "-", "*", "/", "%", "&", "|", "^", "<<", ">>", ">>>":
			return e.invariantValue(v.X, outer, acc, getter) && e.invariantValue(v.Y, outer, acc, getter)
		}
	case *ast.Index:
		return !getter && e.invariantArray(v, outer, acc)
	case *ast.Call:
		ix, ok := v.Recv.(*ast.Index)
		if getter || !ok || len(v.Args) != 0 || !e.invariantArray(ix, outer, acc) {
			return false
		}
		m := e.devirtInterface(v.Method)
		if m == nil || m.IsStatic() || m.Mods.Has(ast.ModSynchronized) || m.External || m.SynthKind != "" ||
			m.Owner.Inner || m.Owner.Prelude() || len(m.Params) != 0 {
			return false
		}
		body := bodyOf(m)
		if body == nil || len(body.Stmts) != 1 {
			return false
		}
		r, ok := body.Stmts[0].(*ast.Return)
		return ok && r.X != nil && e.invariantValue(r.X, outer, acc, true)
	}
	return false
}

func (e *Emitter) invariantArray(ix *ast.Index, outer, acc *ast.Var) bool {
	s := spIdentVar(ix.X)
	return s != nil && s.Field == nil && !s.Captured && e.invariantValue(ix.Index, outer, acc, false)
}
