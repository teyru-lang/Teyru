package codegen

import (
	"strings"
	"testing"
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
