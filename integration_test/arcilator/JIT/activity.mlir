// RUN: split-file %s %t
// RUN: %host_cc %t/calls.c --shared -o %t/calls.so
// RUN: arcilator %t/act.mlir --run --jit-entry=main --shared-libs=%t/calls.so | FileCheck --match-full-lines %t/act.mlir
// RUN: arcilator %t/act.mlir --run --jit-entry=main --shared-libs=%t/calls.so --activity | FileCheck --match-full-lines %t/act.mlir
// RUN: arcilator %t/act.mlir --run --jit-entry=main --shared-libs=%t/calls.so --activity --activity-region-size=1 | FileCheck --match-full-lines %t/act.mlir
// RUN: arcilator %t/act.mlir --run --jit-entry=main --shared-libs=%t/calls.so --activity --activity-region-size=2 | FileCheck --match-full-lines %t/act.mlir
// RUN: arcilator %t/act.mlir --run --jit-entry=main --shared-libs=%t/calls.so --activity --activity-region-size=2 --activity-branchless=8 | FileCheck --match-full-lines %t/act.mlir
// RUN: arcilator %t/act.mlir --run --jit-entry=main --shared-libs=%t/calls.so --activity --activity-region-size=1 --activity-branchless=1 | FileCheck --match-full-lines %t/act.mlir
// RUN: arcilator %t/act.mlir --run --jit-entry=main --shared-libs=%t/calls.so --activity --activity-region-size=1 --activity-split-bits | FileCheck --match-full-lines %t/act.mlir
// RUN: arcilator %t/act.mlir --run --jit-entry=main --shared-libs=%t/calls.so --mark-memory-writes | FileCheck --match-full-lines %t/act.mlir
// RUN: arcilator %t/act.mlir --run --jit-entry=main --shared-libs=%t/calls.so --mark-memory-writes --activity --activity-region-size=1 | FileCheck --match-full-lines %t/act.mlir
// RUN: arcilator %t/act.mlir --run --jit-entry=main --shared-libs=%t/calls.so --activity --activity-region-size=1 --activity-profile=%t/hot.txt --activity-hot-rate=0.5 | FileCheck --match-full-lines %t/act.mlir
// REQUIRES: arcilator-jit

// The activity-driven evaluation (--activity) simulates exactly as the full
// evaluation, at any region size: registers with an enable, a memory, a
// clocked call (on every enabled edge) and an unclocked one, each counting its
// calls into its result, comparisons of the outputs after the inputs change
// and after each clock edge.

//--- hot.txt
Act 0 1.0
Act 1 0.2
Act 2 0.7
Act 3 1.0
Act 5 0.9
//--- calls.c
void bump(int a, int *r) { static int n; *r = a * 16 + (++n); }
void look(int a, int *r) { static int n; *r = a + 256 * (++n); }

//--- act.mlir
// CHECK:      x = 08
// CHECK-NEXT: x = 48
// CHECK-NEXT: y = 00
// CHECK-NEXT: z = 00000031
// CHECK-NEXT: w = 00000300
// CHECK-NEXT: m = 08
// CHECK-NEXT: q = 0a
// CHECK-NEXT: x = 48
// CHECK-NEXT: x = 48
// CHECK-NEXT: y = 40
// CHECK-NEXT: z = 00000032
// CHECK-NEXT: w = 00000640
// CHECK-NEXT: m = 08
// CHECK-NEXT: q = 0a
// CHECK-NEXT: x = 48
// CHECK-NEXT: x = 48
// CHECK-NEXT: y = 40
// CHECK-NEXT: z = 00000032
// CHECK-NEXT: w = 00000940
// CHECK-NEXT: m = 48
// CHECK-NEXT: q = 0a
// CHECK-NEXT: x = 48
// CHECK-NEXT: x = 48
// CHECK-NEXT: y = 40
// CHECK-NEXT: z = 00000032
// CHECK-NEXT: w = 00000c40
// CHECK-NEXT: m = 48
// CHECK-NEXT: q = 0a
// CHECK-NEXT: x = 4e
// CHECK-NEXT: x = 4e
// CHECK-NEXT: y = 40
// CHECK-NEXT: z = 00000032
// CHECK-NEXT: w = 00000f40
// CHECK-NEXT: m = 48
// CHECK-NEXT: q = 0a
// CHECK-NEXT: x = 49
// CHECK-NEXT: x = 18
// CHECK-NEXT: y = 40
// CHECK-NEXT: z = 00000093
// CHECK-NEXT: w = 00001240
// CHECK-NEXT: m = 4e
// CHECK-NEXT: q = 00
// CHECK-NEXT: x = 18
// CHECK-NEXT: x = 89
// CHECK-NEXT: y = 11
// CHECK-NEXT: z = 00000094
// CHECK-NEXT: w = 00001511
// CHECK-NEXT: m = 4e
// CHECK-NEXT: q = 00
// CHECK-NEXT: x = 80
// CHECK-NEXT: x = 80
// CHECK-NEXT: y = 80
// CHECK-NEXT: z = 00000094
// CHECK-NEXT: w = 00001880
// CHECK-NEXT: m = 08
// CHECK-NEXT: q = 00

sim.func.dpi @bump(in %a : i32, out r : i32)
sim.func.dpi @look(in %a : i32, out r : i32)

hw.module @Act(in %clk : i1, in %en : i1, in %a : i8, in %b : i8, in %waddr : i2, in %raddr : i2, in %we : i1,
               out x : i8, out y : i8, out z : i32, out w : i32, out m : i8, out q : i8) {
  %clock = seq.to_clock %clk
  %true = hw.constant true
  %s = comb.add %a, %b : i8
  %t = comb.xor %s, %r1 : i8
  %u = comb.mul %t, %t : i8
  %v = comb.add %u, %r2 : i8
  %r1n = comb.mux %en, %v, %r1 : i8
  %r1 = seq.firreg %r1n clock %clock : i8
  %r2 = seq.firreg %r1 clock %clock : i8
  %c0 = hw.constant 0 : i24
  %a32 = comb.concat %c0, %a : i24, i8
  %r32 = comb.concat %c0, %r2 : i24, i8
  // a clocked call: every enabled edge
  %d = sim.func.dpi.call @bump(%a32) clock %clock enable %en : (i32) -> i32
  // an unclocked call: whenever its argument changes
  %e = sim.func.dpi.call @look(%r32) : (i32) -> i32
  %mem = seq.firmem 0, 1, undefined, undefined : <4 x 8>
  seq.firmem.write_port %mem[%waddr] = %t, clock %clock enable %we : <4 x 8>
  %rd = seq.firmem.read_port %mem[%raddr], clock %clock enable %true : <4 x 8>
  // a register whose readers read only some of its bits
  %ab = comb.concat %a, %b : i8, i8
  %r3 = seq.firreg %ab clock %clock : i16
  %lo = comb.extract %r3 from 0 : (i16) -> i4
  %hi = comb.extract %r3 from 12 : (i16) -> i4
  %lo2 = comb.add %lo, %lo : i4
  %hi3 = comb.mul %hi, %hi : i4
  %q = comb.concat %hi3, %lo2 : i4, i4
  hw.output %t, %r2, %d, %e, %rd, %q : i8, i8, i32, i32, i8, i8
}

func.func @cycle(%model : !arc.sim.instance<@Act>, %en : i1, %a : i8, %b : i8, %waddr : i2, %raddr : i2, %we : i1) {
  %zero = arith.constant 0 : i1
  %one = arith.constant 1 : i1
  arc.sim.set_input %model, "en" = %en : i1, !arc.sim.instance<@Act>
  arc.sim.set_input %model, "a" = %a : i8, !arc.sim.instance<@Act>
  arc.sim.set_input %model, "b" = %b : i8, !arc.sim.instance<@Act>
  arc.sim.set_input %model, "waddr" = %waddr : i2, !arc.sim.instance<@Act>
  arc.sim.set_input %model, "raddr" = %raddr : i2, !arc.sim.instance<@Act>
  arc.sim.set_input %model, "we" = %we : i1, !arc.sim.instance<@Act>
  arc.sim.step %model : !arc.sim.instance<@Act>
  %x0 = arc.sim.get_port %model, "x" : i8, !arc.sim.instance<@Act>
  arc.sim.emit "x", %x0 : i8
  arc.sim.set_input %model, "clk" = %one : i1, !arc.sim.instance<@Act>
  arc.sim.step %model : !arc.sim.instance<@Act>
  arc.sim.set_input %model, "clk" = %zero : i1, !arc.sim.instance<@Act>
  arc.sim.step %model : !arc.sim.instance<@Act>
  %x = arc.sim.get_port %model, "x" : i8, !arc.sim.instance<@Act>
  %y = arc.sim.get_port %model, "y" : i8, !arc.sim.instance<@Act>
  %z = arc.sim.get_port %model, "z" : i32, !arc.sim.instance<@Act>
  %w = arc.sim.get_port %model, "w" : i32, !arc.sim.instance<@Act>
  %m = arc.sim.get_port %model, "m" : i8, !arc.sim.instance<@Act>
  %q = arc.sim.get_port %model, "q" : i8, !arc.sim.instance<@Act>
  arc.sim.emit "x", %x : i8
  arc.sim.emit "y", %y : i8
  arc.sim.emit "z", %z : i32
  arc.sim.emit "w", %w : i32
  arc.sim.emit "m", %m : i8
  arc.sim.emit "q", %q : i8
  return
}

func.func @main() {
  %f = arith.constant 0 : i1
  %t = arith.constant 1 : i1
  %a0 = arith.constant 0 : i2
  %a1 = arith.constant 1 : i2
  %a2 = arith.constant 2 : i2
  %v0 = arith.constant 0 : i8
  %v3 = arith.constant 3 : i8
  %v5 = arith.constant 5 : i8
  %v9 = arith.constant 9 : i8
  arc.sim.instantiate @Act as %m {
    func.call @cycle(%m, %t, %v3, %v5, %a0, %a0, %t) : (!arc.sim.instance<@Act>, i1, i8, i8, i2, i2, i1) -> ()
    func.call @cycle(%m, %t, %v3, %v5, %a1, %a0, %t) : (!arc.sim.instance<@Act>, i1, i8, i8, i2, i2, i1) -> ()
    func.call @cycle(%m, %f, %v3, %v5, %a1, %a1, %f) : (!arc.sim.instance<@Act>, i1, i8, i8, i2, i2, i1) -> ()
    func.call @cycle(%m, %f, %v3, %v5, %a1, %a1, %f) : (!arc.sim.instance<@Act>, i1, i8, i8, i2, i2, i1) -> ()
    func.call @cycle(%m, %f, %v9, %v5, %a2, %a1, %t) : (!arc.sim.instance<@Act>, i1, i8, i8, i2, i2, i1) -> ()
    func.call @cycle(%m, %t, %v9, %v0, %a2, %a2, %f) : (!arc.sim.instance<@Act>, i1, i8, i8, i2, i2, i1) -> ()
    func.call @cycle(%m, %t, %v9, %v0, %a2, %a2, %f) : (!arc.sim.instance<@Act>, i1, i8, i8, i2, i2, i1) -> ()
    func.call @cycle(%m, %f, %v0, %v0, %a0, %a0, %f) : (!arc.sim.instance<@Act>, i1, i8, i8, i2, i2, i1) -> ()
  }
  return
}
