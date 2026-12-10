// RUN: circt-translate --import-verilog %s | FileCheck %s
// REQUIRES: slang

// Internal issue in Slang v3 about jump depending on uninitialised value.
// UNSUPPORTED: valgrind

// The levels count the instances below the scope: 1 is the scope itself. A
// scope may be reached through a generate block.

// CHECK: moore.global_variable @__assertion_control_0
// CHECK-NOT: moore.global_variable

// CHECK-LABEL: moore.module private @Inner(
// CHECK-NOT: moore.get_global_variable
// CHECK: moore.assert immediate
module Inner(input logic a);
  always_comb assert (a);
endmodule

// CHECK-LABEL: moore.module private @Outer(
// CHECK: moore.get_global_variable @__assertion_control_0
// CHECK: moore.assert immediate
module Outer(input logic a);
  Inner inner(.a);
  always_comb assert (a);
endmodule

// CHECK-LABEL: moore.module @Levels(
// CHECK: moore.procedure initial {
// CHECK-NEXT: moore.get_global_variable @__assertion_control_0
module Levels(input logic a);
  if (1) begin : g
    Outer outer(.a);
  end
  initial $assertoff(1, g.outer);
endmodule
