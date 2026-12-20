// RUN: circt-verilog %s -E --line-directives -I%S/include | FileCheck %s
// RUN: circt-verilog %s -E --line-directives -I%S/include > %t.sv
// RUN: circt-verilog %t.sv --ir-moore -g --mlir-print-debuginfo | FileCheck %s --check-prefix=LOC
// REQUIRES: slang
// UNSUPPORTED: valgrind

// The output keeps each token on its source line: a later import locates its
// ops in the sources. A multi-line macro's expansion stays on the line the
// macro is used on; an included file's tokens carry its name and lines.

`define CHECK(c, msg) \
  always @(posedge clk) begin \
    assert (c) else $error msg; \
  end

`define STATIC(c) /* a */ \
  /* b */ \
  initial if (!(c)) begin \
    $error("static"); \
  end \
  /* c */

// CHECK: `line [[@LINE+1]] "{{.*}}preprocess-line-directives.sv" 0
module M(input logic clk, input logic [7:0] a);
  // Removed comments and directives leave the lines of their tokens alone.
  `CHECK(a != 1, ("a is 1"))
  // CHECK: always @(posedge clk) begin {{ *}}assert (a != 1) else $error ("a is 1");{{ *}}end
  // (a macro whose expansion spans several lines, comments in its body)
  `STATIC(1)
  `STATIC(2)
  // CHECK: initial if (!(1)) begin {{ *}}$error("static"); {{ *}}end
  // CHECK-NEXT: initial if (!(2)) begin {{ *}}$error("static"); {{ *}}end
  `include "other.sv"
  // CHECK: `line 5 "{{.*}}other.sv" 0
  // CHECK-NEXT: localparam Z = 9001
  // CHECK: `line [[@LINE+1]] "{{.*}}preprocess-line-directives.sv" 0
  always @(posedge clk) assert (a != 2) else $error("a is 2");
endmodule

// LOC-DAG: loc("{{.*}}preprocess-line-directives.sv":26:{{[0-9]+}}
// LOC-DAG: loc("{{.*}}preprocess-line-directives.sv":29:{{[0-9]+}}
// LOC-DAG: loc("{{.*}}preprocess-line-directives.sv":30:{{[0-9]+}}
// LOC-DAG: loc("{{.*}}preprocess-line-directives.sv":37:{{[0-9]+}}
