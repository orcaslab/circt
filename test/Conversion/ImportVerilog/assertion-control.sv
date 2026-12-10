// RUN: circt-translate --import-verilog %s | FileCheck %s
// RUN: circt-verilog --ir-moore %s
// REQUIRES: slang

// Internal issue in Slang v3 about jump depending on uninitialised value.
// UNSUPPORTED: valgrind

// `$assertoff`, `$asserton` and `$assertkill` (IEEE 1800-2017 § 20.12) set the
// enable flag of every class of assertions they control: the assertions that
// the same calls control. The flags gate the assertions.

// One flag per class, initially set.
// CHECK-COUNT-3: moore.global_variable @__assertion_control_{{[0-9]+}} : !moore.i1 init {
// CHECK-NEXT: moore.constant 1 : i1

// An immediate assertion with an action block, and one without, each under
// the flag of its class. In `l2`, the label `a1` is controlled by a call of
// its own; the other assertion only by the call controlling all.
// CHECK-LABEL: moore.module private @Leaf(
// CHECK: moore.procedure always_ff {
// CHECK: [[REF:%.+]] = moore.get_global_variable @__assertion_control_[[LABEL:[0-9]+]]
// CHECK: [[ON:%.+]] = moore.read [[REF]]
// CHECK: [[BIT:%.+]] = moore.to_builtin_int [[ON]]
// CHECK: cf.cond_br [[BIT]], ^[[CHECK:bb[0-9]+]], ^[[SKIP:bb[0-9]+]]
// CHECK: ^[[CHECK]]:
// CHECK: moore.builtin.severity error
// CHECK: ^[[SKIP]]:
// CHECK: moore.get_global_variable @__assertion_control_[[ALL:[0-9]+]]
// CHECK: moore.assert immediate
module Leaf(input logic clk, input logic [7:0] x);
  always_ff @(posedge clk) begin
    a1: assert (x != 8'd5) else $error("five");
    assert (x != 8'd6);
  end
endmodule

// The same body in `m.l`, where one call controls both assertions: a second
// lowering.
// CHECK-LABEL: moore.module private @Leaf_0(
// CHECK: moore.get_global_variable @__assertion_control_[[SCOPED:[0-9]+]]
// CHECK: moore.get_global_variable @__assertion_control_[[SCOPED]]

// CHECK-LABEL: moore.module private @Mid(
// CHECK: moore.instance "l" @Leaf_0(
module Mid(input logic clk, input logic [7:0] x);
  Leaf l(.clk, .x);
endmodule

// A concurrent assertion: the flag is part of its enable.
// CHECK-LABEL: moore.module @Top(
// CHECK: moore.instance "m" @Mid(
// CHECK: moore.instance "l2" @Leaf(
// CHECK: [[REF:%.+]] = moore.get_global_variable @__assertion_control_[[ALL]]
// CHECK-NEXT: [[ON:%.+]] = moore.read [[REF]]
// CHECK: [[EN:%.+]] = moore.to_builtin_int [[ON]]
// CHECK-NEXT: verif.assert {{%.+}} if [[EN]]
// CHECK: moore.procedure initial {
module Top(input logic clk, input logic [7:0] x);
  Mid m(.clk, .x);
  Leaf l2(.clk, .x);
  assert property (@(posedge clk) x != 8'd7);
  initial begin
    // The assertions of `m` and below, then the class of those also under
    // the label, then those of `l2` but its label, then all of them.
    // CHECK: [[R:%.+]] = moore.get_global_variable @__assertion_control_[[SCOPED]]
    // CHECK: [[V:%.+]] = moore.constant 0 : i1
    // CHECK: moore.blocking_assign [[R]], [[V]]
    // CHECK-NOT: moore.blocking_assign
    $assertoff(0, m);
    // CHECK: [[R:%.+]] = moore.get_global_variable @__assertion_control_[[LABEL]]
    // CHECK: [[V:%.+]] = moore.constant 1 : i1
    // CHECK: moore.blocking_assign [[R]], [[V]]
    $asserton(0, l2.a1);
    // CHECK-COUNT-3: moore.blocking_assign
    $assertkill;
  end
endmodule
