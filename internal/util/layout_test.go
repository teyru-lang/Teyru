package util

import (
	"testing"

	"github.com/teyru-lang/Teyru/internal/ast"
)

func fieldForTest(owner *ast.Class, name string, typ ast.Type, mods ast.Mods, storage bool) *ast.Field {
	f := &ast.Field{Name: name, Type: typ, Mods: mods, Storage: storage, Owner: owner}
	if owner != nil {
		if owner.FieldMap == nil {
			owner.FieldMap = map[string]*ast.Field{}
		}
		owner.FieldMap[name] = f
	}
	return f
}

func TestFieldMember(t *testing.T) {
	strCls := &ast.Class{Name: "String", Full: "teyru.String"}
	strType := &ast.ClassType{Class: strCls}

	sup := &ast.Class{Name: "Sup", Full: "pkg.Sup"}
	supX := fieldForTest(sup, "x", ast.TInt, 0, true)
	supRef := fieldForTest(sup, "ref", strType, 0, true)
	supStatic := fieldForTest(sup, "stat", ast.TInt, ast.ModStatic, true)

	mid := &ast.Class{Name: "Mid", Full: "pkg.Mid", Super: &ast.ClassType{Class: sup}}

	sub := &ast.Class{Name: "Sub", Full: "pkg.Sub", Super: &ast.ClassType{Class: mid}}
	subX := fieldForTest(sub, "x", ast.TInt, 0, true)
	subRef := fieldForTest(sub, "ref", strType, 0, true)
	subY := fieldForTest(sub, "y", ast.TInt, 0, true)
	subStat := fieldForTest(sub, "stat", ast.TInt, 0, true)

	cases := []struct {
		name  string
		field *ast.Field
		want  string
	}{
		{"declared field keeps plain member", supX, "f_x"},
		{"ancestor field keeps plain member", supRef, "f_ref"},
		{"hiding int field is distinguished", subX, "f_7_pkg_Sub_x"},
		{"hiding reference field is distinguished", subRef, "f_7_pkg_Sub_ref"},
		{"non-hiding subclass field keeps plain member", subY, "f_y"},
		{"instance field over static ancestor field keeps plain member", subStat, "f_stat"},
		{"static ancestor field keeps plain member", supStatic, "f_stat"},
		{"ownerless field keeps plain member", &ast.Field{Name: "z", Type: ast.TInt, Storage: true}, "f_z"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if got := FieldMember(tc.field); got != tc.want {
				t.Errorf("FieldMember(%s) = %q, want %q", tc.field.Name, got, tc.want)
			}
		})
	}

	if FieldMember(subX) == FieldMember(supX) {
		t.Errorf("hiding field %q shares the hidden field's member %q", subX.Name, FieldMember(supX))
	}
	if FieldMember(subRef) == FieldMember(supRef) {
		t.Errorf("hiding field %q shares the hidden field's member %q", subRef.Name, FieldMember(supRef))
	}
}

// A hiding subclass layout carries both slots: the offsets are distinct, the
// size covers both, and the collector's reference offsets name both.
func TestFieldLayoutWithHiddenFields(t *testing.T) {
	strCls := &ast.Class{Name: "String", Full: "teyru.String"}
	strType := &ast.ClassType{Class: strCls}

	sup := &ast.Class{Name: "Sup", Full: "pkg.Sup"}
	supX := fieldForTest(sup, "x", ast.TInt, 0, true)
	supRef := fieldForTest(sup, "ref", strType, 0, true)
	sub := &ast.Class{Name: "Sub", Full: "pkg.Sub", Super: &ast.ClassType{Class: sup}}
	subX := fieldForTest(sub, "x", ast.TInt, 0, true)
	subRef := fieldForTest(sub, "ref", strType, 0, true)

	fields := []*ast.Field{supX, supRef, subX, subRef}
	offsets, size := FieldOffsets(fields, nil)
	if len(offsets) != 4 {
		t.Fatalf("got %d offsets, want 4", len(offsets))
	}
	seen := map[int64]string{}
	for i, f := range fields {
		if prev, dup := seen[offsets[i]]; dup {
			t.Errorf("fields %s and %s share offset %d", prev, f.Name, offsets[i])
		}
		seen[offsets[i]] = f.Name
	}
	// header (8) + int at 8, ref aligned to 16, int at 24, ref at 32; size 40.
	want := []int64{8, 16, 24, 32}
	for i := range want {
		if offsets[i] != want[i] {
			t.Errorf("offset[%d] = %d, want %d", i, offsets[i], want[i])
		}
	}
	if size != 40 {
		t.Errorf("size = %d, want 40", size)
	}

	refOffsets, refSize := FieldLayout(fields, nil)
	if refSize != size {
		t.Errorf("FieldLayout size = %d, want %d", refSize, size)
	}
	if len(refOffsets) != 2 || refOffsets[0] != 16 || refOffsets[1] != 32 {
		t.Errorf("refOffsets = %v, want [16 32] (both the hidden and hiding ref slots)", refOffsets)
	}
}
