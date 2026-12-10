// RUN: circt-verilog --ir-hw %s | FileCheck %s
// RUN: circt-verilog --ir-hw %s | arcilator --emit-mlir | FileCheck %s --check-prefix=ARC
// REQUIRES: slang

// The flag of the assertion control tasks, a global variable, becomes a signal
// of the root module (llhd-lower-global-signals), then a register: off from the
// start (`initial`), set and cleared at the clock. The module with the
// assertion receives it as an input. Arcilator lowers it as any register.

// CHECK-LABEL: hw.module private @Leaf(in %clk : i1, in %x : i8, in %__assertion_control_0 : i1)
// CHECK: cf.cond_br %__assertion_control_0
// CHECK: sim.proc.print
module Leaf(input logic clk, input logic [7:0] x);
  always_ff @(posedge clk) a1: assert (x != 8'd5) else $error("five");
endmodule

// CHECK-LABEL: hw.module @Top(
// CHECK: hw.instance "l" @Leaf(clk: {{%.+}}: i1, x: %x: i8, __assertion_control_0: %__assertion_control_0: i1)
// CHECK: %__assertion_control_0 = seq.firreg {{%.+}} clock %clk preset 0 : i1
// CHECK-NOT: llhd.global_signal

// ARC-DAG: llvm.func @Top_eval(
// ARC-DAG: llvm.mlir.global internal constant @_arc_str_{{[0-9]+}}("Error: five\00")
module Top(input logic clk, input logic rst, input logic [7:0] x);
  Leaf l(.clk, .x);
  initial $assertoff;
  always @(posedge clk)
    if (rst) $assertoff;
    else $asserton;
endmodule
