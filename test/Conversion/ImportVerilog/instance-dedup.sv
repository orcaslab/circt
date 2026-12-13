// RUN: circt-verilog --ir-moore %s | FileCheck %s
// RUN: circt-verilog --ir-moore --import-dedup=false %s | FileCheck %s --check-prefix=OFF --implicit-check-not=dedup_const
// RUN: circt-verilog --ir-moore --dedup=false %s | FileCheck %s --check-prefix=OFF --implicit-check-not=dedup_const
// REQUIRES: slang

// Instances that only differ in parameters read by messages share one module.
// The parameters that differ become `dedup_const_*` input ports.

// Messages read the instance name and the bank number: the bodies share one
// module, which takes them as ports. UNUSED is never read and differs freely.
// CHECK-LABEL: moore.module private @Bank(in %clk : !moore.l1, in %a : !moore.l8, out y : !moore.l8, in %dedup_const_ID : !moore.string, in %dedup_const_BANK : !moore.i32)
// CHECK:         moore.procedure always_ff
// CHECK:         moore.fmt.string %dedup_const_ID
// CHECK:         moore.fmt.int decimal %dedup_const_BANK
// CHECK:         moore.trunc %dedup_const_BANK : i32 -> i4
// CHECK:         moore.builtin.display
// CHECK:         moore.procedure always
// CHECK:         moore.fmt.string %dedup_const_ID
// CHECK:         moore.builtin.severity error
// CHECK:         moore.procedure always_comb
// CHECK:         moore.fmt.int decimal %dedup_const_BANK
// CHECK:         moore.builtin.severity error
// CHECK-NOT:   moore.module private @Bank_
// OFF-LABEL:   moore.module private @Bank(in %clk : !moore.l1, in %a : !moore.l8, out y : !moore.l8)
// OFF:         moore.module private @Bank_
module Bank #(parameter string ID = "", parameter int BANK = 0,
              parameter int UNUSED = 0) (
  input logic clk, input logic [7:0] a, output logic [7:0] y);
  always_ff @(posedge clk) begin
    y <= a + 8'd1;
    if (a == 8'hff)
      $display("%s: bank %0d overflow at %h", ID, BANK, {a, 4'(BANK)});
  end
  always @(posedge clk) assert (a != 8'h55) else $error("%s: bad", ID);
  always_comb assert (a != 8'haa) else $error("bank %0d: bad", BANK);
endmodule

// A combinational process that read a string port could no longer be lowered
// as combinational logic: the name stays specialized.
// CHECK-LABEL: moore.module private @Comb(in %a : !moore.l8, out y : !moore.l8)
// CHECK-LABEL: moore.module private @Comb_{{[0-9]+}}(in %a : !moore.l8, out y : !moore.l8)
module Comb #(parameter string ID = "") (input logic [7:0] a, output logic [7:0] y);
  assign y = a;
  always_comb assert (a != 8'h55) else $error("%s: bad", ID);
endmodule

// A parameter that reaches logic stays specialized. The two instances in Peek
// only differ in the name and share one module.
// CHECK-LABEL: moore.module private @Logic(in %a : !moore.l8, out y : !moore.l8)
// CHECK:         moore.constant 1 : i32
// CHECK-LABEL: moore.module private @Logic_{{[0-9]+}}(in %a : !moore.l8, out y : !moore.l8)
// CHECK:         moore.constant 2 : i32
// CHECK:       moore.module private @[[LOGIC:Logic_[0-9]+]](in %a : !moore.l8, out y : !moore.l8, in %dedup_const_ID : !moore.string)
// CHECK:         moore.constant 0 : i32
module Logic #(parameter string ID = "", parameter int K = 0) (
  input logic [7:0] a, output logic [7:0] y);
  assign y = a + 8'(K);
  initial $display("%s %0d", ID, K);
endmodule

// So does one in a generate condition.
// CHECK-LABEL: moore.module private @Gen(in %a : !moore.l8, out y : !moore.l8)
// CHECK-LABEL: moore.module private @Gen_{{[0-9]+}}(in %a : !moore.l8, out y : !moore.l8)
module Gen #(parameter int K = 0) (input logic [7:0] a, output logic [7:0] y);
  if (K == 1) begin : g
    assign y = a;
  end else begin : g
    assign y = ~a;
  end
  initial $display("%0d", K);
endmodule

// A message in a function is not shared.
// CHECK-LABEL: moore.module private @Func(in %a : !moore.l8, out y : !moore.l8)
// CHECK-LABEL: moore.module private @Func_{{[0-9]+}}(in %a : !moore.l8, out y : !moore.l8)
module Func #(parameter string ID = "") (input logic [7:0] a, output logic [7:0] y);
  function automatic void report();
    $display("%s", ID);
  endfunction
  assign y = a;
  initial report();
endmodule

// A derived name in a formatted message, and a read in a block that is not
// generated: only the derived name becomes a port.
// CHECK-LABEL: moore.module private @Derived(in %clk : !moore.l1, in %a : !moore.l8, out y : !moore.l8, in %dedup_const_NAME : !moore.string)
// CHECK:         moore.fmt.string %dedup_const_NAME
// CHECK-NOT:   moore.module private @Derived_
module Derived #(parameter string ID = "", parameter bit DEBUG = 0) (
  input logic clk, input logic [7:0] a, output logic [7:0] y);
  localparam string NAME = {ID, ".derived"};
  assign y = a;
  always @(posedge clk) $display("%s", $sformatf("%s:%0d", NAME, a));
  if (DEBUG) begin : g_debug
    logic [7:0] tag;
    assign tag = 8'(ID.len());
  end
endmodule

// The names flow into the children's parameters: the parents share one
// module too, and forward the children's names. The bank numbers are the same
// in every Pair and are materialized inside it.
// CHECK-LABEL: moore.module private @Pair(in %clk : !moore.l1, in %a : !moore.l8, out y : !moore.l8, in %dedup_const_b0_ID : !moore.string, in %dedup_const_b1_ID : !moore.string)
// CHECK-DAG:     [[ONE:%.+]] = moore.constant 1 : i32
// CHECK-DAG:     [[ZERO:%.+]] = moore.constant 0 : i32
// CHECK:         moore.instance "b0" @Bank(clk: %clk: !moore.l1, a: %a: !moore.l8, dedup_const_ID: %dedup_const_b0_ID: !moore.string, dedup_const_BANK: [[ZERO]]: !moore.i32)
// CHECK:         moore.instance "b1" @Bank({{.*}}dedup_const_ID: %dedup_const_b1_ID: !moore.string, dedup_const_BANK: [[ONE]]: !moore.i32)
// CHECK-NOT:   moore.module private @Pair_
module Pair #(parameter string ID = "") (
  input logic clk, input logic [7:0] a, output logic [7:0] y);
  logic [7:0] t;
  Bank #(.ID($sformatf("%s.b0", ID)), .BANK(0)) b0(.clk, .a, .y(t));
  Bank #(.ID($sformatf("%s.b1", ID)), .BANK(1)) b1(.clk, .a(t), .y);
endmodule

// A parameter a hierarchical reference names is never shared.
// CHECK-LABEL: moore.module private @Peek(
// CHECK:         moore.instance "l0" @[[LOGIC]](a: %a: !moore.l8, dedup_const_ID: {{%.+}}: !moore.string)
// CHECK:         moore.instance "l1" @[[LOGIC]](a: %a: !moore.l8, dedup_const_ID: {{%.+}}: !moore.string)
// CHECK:         moore.instance "h0" @Hier() -> ()
// CHECK:         moore.instance "h1" @Hier_{{[0-9]+}}() -> ()
module Peek(input logic [7:0] a, output logic [7:0] y0, y1);
  Logic #(.ID("p0"), .K(0)) l0(.a, .y(y0));
  Logic #(.ID("p1"), .K(0)) l1(.a, .y(y1));
  Hier #(.N(1)) h0();
  Hier #(.N(2)) h1();
  wire [7:0] n = 8'(h0.N + h1.N);
endmodule
module Hier #(parameter int N = 0) ();
  initial $display("%0d", N);
endmodule

// A select of a parameter reads it like the parameter: the contents reach
// logic and stay specialized, the tag is only printed.
// CHECK-LABEL: moore.module private @Rom(in %addr : !moore.l2, out y : !moore.l4, in %dedup_const_TAG : !moore.l16)
// CHECK:         moore.extract %dedup_const_TAG from 0 : l16 -> l8
// CHECK-LABEL: moore.module private @Rom_{{[0-9]+}}(in %addr : !moore.l2, out y : !moore.l4)
module Rom #(parameter [15:0] INIT = 0, parameter [15:0] TAG = 0) (
  input logic [1:0] addr, output logic [3:0] y);
  logic [3:0] mem [4];
  initial begin
    for (int i = 0; i < 4; ++i) mem[i] = INIT[i*4 +: 4];
    $display("%h", TAG[7:0]);
  end
  assign y = mem[addr];
endmodule

// A wildcard connection may connect a parameter to a port: nothing is shared.
// CHECK-LABEL: moore.module private @Wild(in %a : !moore.l1, out y : !moore.l1)
// CHECK-LABEL: moore.module private @Wild_{{[0-9]+}}(in %a : !moore.l1, out y : !moore.l1)
module Wild #(parameter int P = 0) (input logic a, output logic y);
  Hier #(.N(3)) h(.*);
  assign y = a;
  initial $display("%0d", P);
endmodule

// The constants are materialized at the top.
// CHECK-LABEL: moore.module @Top(
// CHECK:         [[S0:%.+]] = moore.constant_string "top.p0.b0" : i72
// CHECK:         [[P0B0:%.+]] = moore.int_to_string [[S0]] : i72
// CHECK:         [[S1:%.+]] = moore.constant_string "top.p0.b1" : i72
// CHECK:         [[P0B1:%.+]] = moore.int_to_string [[S1]] : i72
// CHECK:         moore.instance "p0" @Pair({{.*}}dedup_const_b0_ID: [[P0B0]]: !moore.string, dedup_const_b1_ID: [[P0B1]]: !moore.string)
// CHECK:         moore.instance "p1" @Pair(
// CHECK:         moore.instance "b" @Bank(
// CHECK:         moore.instance "d0" @Derived(
// CHECK:         moore.instance "d1" @Derived(
// CHECK:         moore.instance "c0" @Comb(
// CHECK:         moore.instance "c1" @Comb_{{[0-9]+}}(
// CHECK:         moore.instance "r0" @Rom(addr: {{%.+}}: !moore.l2, dedup_const_TAG: {{%.+}}: !moore.l16)
// CHECK:         moore.instance "r1" @Rom(addr: {{%.+}}: !moore.l2, dedup_const_TAG: {{%.+}}: !moore.l16)
// CHECK:         moore.instance "r2" @Rom_{{[0-9]+}}(addr: {{%.+}}: !moore.l2)
module Top(input logic clk, input logic [7:0] a,
           output logic [7:0] y[12], output logic [3:0] r[3],
           output logic w[2]);
  Pair #(.ID("top.p0")) p0(.clk, .a, .y(y[0]));
  Pair #(.ID("top.p1")) p1(.clk, .a, .y(y[1]));
  Bank #(.ID("top.b"), .BANK(7), .UNUSED(3)) b(.clk, .a, .y(y[2]));
  Logic #(.ID("top.l0"), .K(1)) l0(.a, .y(y[3]));
  Logic #(.ID("top.l1"), .K(2)) l1(.a, .y(y[4]));
  Gen #(.K(1)) g0(.a, .y(y[5]));
  Gen #(.K(2)) g1(.a, .y(y[6]));
  Func #(.ID("top.f0")) f0(.a, .y(y[7]));
  Func #(.ID("top.f1")) f1(.a, .y(y[8]));
  Derived #(.ID("top.d0")) d0(.clk, .a, .y(y[9]));
  Derived #(.ID("top.d1")) d1(.clk, .a, .y(y[10]));
  Peek pk(.a, .y0(y[11]), .y1());
  Comb #(.ID("top.c0")) c0(.a, .y());
  Comb #(.ID("top.c1")) c1(.a, .y());
  Rom #(.INIT(1), .TAG(1)) r0(.addr(a[1:0]), .y(r[0]));
  Rom #(.INIT(1), .TAG(2)) r1(.addr(a[1:0]), .y(r[1]));
  Rom #(.INIT(2), .TAG(1)) r2(.addr(a[1:0]), .y(r[2]));
  Wild #(.P(1)) wd0(.a(a[0]), .y(w[0]));
  Wild #(.P(2)) wd1(.a(a[0]), .y(w[1]));
endmodule
