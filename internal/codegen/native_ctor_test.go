package codegen

import (
	"strings"
	"testing"

	"github.com/teyru-lang/Teyru/internal/ast"
	"github.com/teyru-lang/Teyru/internal/parser"
	"github.com/teyru-lang/Teyru/internal/sema"
	"github.com/teyru-lang/Teyru/internal/source"
	"github.com/teyru-lang/Teyru/lib"
)

// A String constructor whose whole body is one this(...) to a native
// constructor must return the native call's result: the native constructor
// allocates a new tystr and mutates nothing, so the ordinary void-constructor
// shape discards it and the new String comes back empty. The test reads the
// generated C for the returning shape String(byte[], Charset) has in the
// prelude, and for the call site taking the delegating constructor's value
// instead of an allocation.
func TestNativeDelegatingCtorReturnsDelegate(t *testing.T) {
	c := emitFrameCase(t, `
class DelegatingMain {
  public static void main(String[] args) {
    String s = new String(new byte[] { 0x41, 0x42 }, StandardCharsets.UTF_16LE)
    System.out.println(s)
  }
}`)
	if !strings.Contains(c, "return (C_teyru_String*)ty_str_of_chars(") {
		t.Error("the charset String constructor does not return the native char[] constructor's result")
	}
	if !strings.Contains(c, "M_teyru_String__init__6((C_teyru_String*)NULL") {
		t.Error("no new-expression takes the delegating constructor's returned value")
	}
}

// emitLLVMCase compiles one program the way emitFrameCase does and returns
// the LLVM IR.
func emitLLVMCase(t *testing.T, src string) string {
	t.Helper()
	diags := &source.Diagnostics{}
	var files []*ast.File
	for _, f := range lib.Files() {
		files = append(files, parser.Parse(source.NewFile("<lib>/"+f.Name, f.Source), diags))
	}
	files = append(files, parser.Parse(source.NewFile("native_ctor_test.teyru", src), diags))
	if diags.HasErrors() {
		t.Fatalf("parse: %v", diags)
	}
	prog := sema.Check(files, diags)
	if diags.HasErrors() {
		t.Fatalf("semantic errors in the test program: %v", diags)
	}
	ir, ref := EmitLLVM(prog)
	if ref != nil {
		t.Fatalf("llvm refused: %v", ref)
	}
	return ir
}

// The LLVM back end mirrors the C one: the charset String constructor
// returns the native char[] constructor's result, and a new-expression
// takes that returned pointer instead of allocating an object to discard.
func TestLLVMNativeDelegatingCtorReturnsDelegate(t *testing.T) {
	ir := emitLLVMCase(t, `
class DelegatingMain {
  public static void main(String[] args) {
    String s = new String(new byte[] { 0x41, 0x42 }, StandardCharsets.UTF_16LE)
    System.out.println(s)
  }
}`)
	sig := "define internal ptr @M_teyru_String__init__6("
	di := strings.Index(ir, sig)
	if di < 0 {
		t.Fatalf("no definition of the charset String constructor returning ptr; IR:\n%s", ir)
	}
	body := ir[di:]
	if end := strings.Index(body, "\n}\n"); end >= 0 {
		body = body[:end]
	}
	if !strings.Contains(body, "= call ptr @ty_str_of_chars(") {
		t.Error("the charset String constructor does not call the native char[] constructor")
	}
	if !strings.Contains(body, "ret ptr %") {
		t.Error("the delegating constructor does not return the native call's result")
	}
	if !strings.Contains(ir, "call ptr @M_teyru_String__init__6(ptr null") {
		t.Error("no new-expression takes the delegating constructor's returned value")
	}
}
