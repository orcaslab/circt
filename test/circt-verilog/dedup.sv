// RUN: circt-verilog %s | FileCheck %s
// RUN: circt-verilog --dedup=false %s | FileCheck %s --check-prefix=NODEDUP
// REQUIRES: slang

// Each parameter set is elaborated into its own module. Those that only differ
// in a name used by messages, or in a bank number only printed, are merged.
module Leaf #(parameter string ID = "", parameter int BANK = 0) (
  input logic clk,
  input logic [7:0] a,
  output logic [7:0] y
);
  always_ff @(posedge clk) begin
    y <= a + 8'd1;
    if (a == 8'hff)
      $display("%s: bank %0d overflow", ID, BANK);
  end
endmodule

module Top(input logic clk, input logic [7:0] a, output logic [7:0] y0,
           output logic [7:0] y1);
  Leaf #(.ID("top.leaf0"), .BANK(0)) leaf0(.clk, .a, .y(y0));
  Leaf #(.ID("top.leaf1"), .BANK(1)) leaf1(.clk, .a, .y(y1));
endmodule

// CHECK-LABEL: hw.module private @Leaf(in %clk : i1, in %a : i8, in %dedup_const : !sim.dstring, in %dedup_const_0 : i32, out y : i8)
// CHECK:         sim.fmt.string %dedup_const : !sim.dstring
// CHECK:         sim.fmt.dec %dedup_const_0
// CHECK:         sim.proc.print
// CHECK-NOT:   hw.module private @Leaf_
// CHECK-LABEL: hw.module @Top(
// CHECK-NEXT:    [[ID0:%.+]] = sim.string.literal "top.leaf0"
// CHECK-NEXT:    [[BANK0:%.+]] = hw.constant 0 : i32
// CHECK-NEXT:    hw.instance "leaf0" @Leaf(clk: %clk: i1, a: %a: i8, dedup_const: [[ID0]]: !sim.dstring, dedup_const_0: [[BANK0]]: i32) -> (y: i8)
// CHECK-NEXT:    [[ID1:%.+]] = sim.string.literal "top.leaf1"
// CHECK-NEXT:    [[BANK1:%.+]] = hw.constant 1 : i32
// CHECK-NEXT:    hw.instance "leaf1" @Leaf(clk: %clk: i1, a: %a: i8, dedup_const: [[ID1]]: !sim.dstring, dedup_const_0: [[BANK1]]: i32) -> (y: i8)

// NODEDUP: hw.module private @Leaf(in %clk : i1, in %a : i8, out y : i8)
// NODEDUP: hw.module private @Leaf_0(in %clk : i1, in %a : i8, out y : i8)
// NODEDUP: hw.instance "leaf0" @Leaf(
// NODEDUP: hw.instance "leaf1" @Leaf_0(
