// RUN: circt-opt --sim-lower-dpi-func %s | FileCheck %s
// RUN: circt-opt --sim-lower-dpi-func --sim-lower-dpi-func %s | FileCheck %s

sim.func.dpi @foo(out arg0: i32, in %arg1: i32, return ret: i32)
// CHECK-LABEL:  func.func private @foo(!llvm.ptr, i32) -> i32
// CHECK-LABEL:  func.func @foo_wrapper(%arg0: i32) -> (i32, i32) {
// CHECK-NEXT:    %0 = llvm.mlir.constant(1 : i64) : i64
// CHECK-NEXT:    %1 = llvm.alloca %0 x i32 : (i64) -> !llvm.ptr
// CHECK-NEXT:    %2 = call @foo(%1, %arg0) : (!llvm.ptr, i32) -> i32
// CHECK-NEXT:    %3 = llvm.load %1 : !llvm.ptr -> i32
// CHECK-NEXT:    return %3, %2 : i32, i32
// CHECK-NEXT:   }

// CHECK-LABEL:  func.func @bar_wrapper(%arg0: i32) -> (i32, i32) {
// CHECK-NEXT:    %0 = llvm.mlir.constant(1 : i64) : i64
// CHECK-NEXT:    %1 = llvm.alloca %0 x i32 : (i64) -> !llvm.ptr
// CHECK-NEXT:    %2 = call @bar_c_name(%1, %arg0) : (!llvm.ptr, i32) -> i32
// CHECK-NEXT:    %3 = llvm.load %1 : !llvm.ptr -> i32
// CHECK-NEXT:    return %3, %2 : i32, i32
// CHECK-NEXT:   }
// CHECK-LABEL:  func.func @bar_c_name

sim.func.dpi @bar(out arg0: i32, in %arg1: i32, return ret: i32) attributes {verilogName="bar_c_name"}
func.func @bar_c_name(%arg0: !llvm.ptr, %arg1: i32) -> i32 {
  %0 = arith.constant 0 : i32
  func.return %0 : i32
}

// CHECK-LABEL:  func.func private @baz_c_name(!llvm.ptr, i32) -> i32
// CHECK-LABEL:  func.func @baz_wrapper(%arg0: i32) -> (i32, i32)
// CHECK:     call @baz_c_name(%1, %arg0) : (!llvm.ptr, i32) -> i32
sim.func.dpi @baz(out arg0: i32, in %arg1: i32, return ret: i32) attributes {verilogName="baz_c_name"}

sim.func.dpi @qux(in %arg0: i32, inout %state: i32)
// CHECK-LABEL:  func.func private @qux(i32, !llvm.ptr)
// CHECK-LABEL:  func.func @qux_wrapper(%arg0: i32, %arg1: i32) -> i32 {
// CHECK:         llvm.store %arg1, %{{.*}} : i32, !llvm.ptr
// CHECK:         call @qux(%arg0, %{{.*}}) : (i32, !llvm.ptr) -> ()
// CHECK:         %{{.*}} = llvm.load %{{.*}} : !llvm.ptr -> i32
// CHECK:         return %{{.*}} : i32

sim.func.dpi @open_array_rw(in %wd: !llvm.ptr, ref %rd: !llvm.ptr)
// CHECK-LABEL:  func.func private @open_array_rw(!llvm.ptr, !llvm.ptr)
// CHECK-LABEL:  func.func @open_array_rw_wrapper(%arg0: !llvm.ptr, %arg1: !llvm.ptr) {
// CHECK:         call @open_array_rw(%arg0, %arg1) : (!llvm.ptr, !llvm.ptr) -> ()
// CHECK:         return

// CHECK-LABEL: hw.module @dpi_call
hw.module @dpi_call(in %clock : !seq.clock, in %enable : i1, in %in: i32,
          out o1: i32, out o2: i32, out o3: i32, out o4: i32, out o5: i32, out o6: i32, out o7: i32) {
  // CHECK-NEXT: %0:2 = sim.func.dpi.call @foo_wrapper(%in) clock %clock : (i32) -> (i32, i32)
  // CHECK-NEXT: %1:2 = sim.func.dpi.call @bar_wrapper(%in) : (i32) -> (i32, i32)
  // CHECK-NEXT: %2:2 = sim.func.dpi.call @baz_wrapper(%in) : (i32) -> (i32, i32)
  // CHECK-NEXT: %3 = sim.func.dpi.call @qux_wrapper(%in, %in) : (i32, i32) -> i32
  // CHECK-NEXT: hw.output %0#0, %0#1, %1#0, %1#1, %2#0, %2#1, %3 : i32, i32, i32, i32, i32, i32, i32
  %0, %1 = sim.func.dpi.call @foo(%in) clock %clock : (i32) -> (i32, i32)
  %2, %3 = sim.func.dpi.call @bar(%in) : (i32) -> (i32, i32)
  %4, %5 = sim.func.dpi.call @baz(%in) : (i32) -> (i32, i32)
  %6 = sim.func.dpi.call @qux(%in, %in) : (i32, i32) -> i32

  hw.output %0, %1, %2, %3, %4, %5, %6 : i32, i32, i32, i32, i32, i32, i32
}

// Calls that already reference a `func.func` directly (without a corresponding
// `sim.func.dpi` declaration) should be left alone by the pass. This makes the
// pass idempotent.

// CHECK-LABEL: func.func private @already_lowered
func.func private @already_lowered(%arg0: i32) -> i32

// CHECK-LABEL: hw.module @already_lowered_call
hw.module @already_lowered_call(in %clock : !seq.clock, in %in: i32, out o: i32) {
  // CHECK-NEXT: sim.func.dpi.call @already_lowered(%in) clock %clock : (i32) -> i32
  %0 = sim.func.dpi.call @already_lowered(%in) clock %clock : (i32) -> i32
  hw.output %0 : i32
}

// Packed vectors that are not a C integer's width go through svBitVecVal
// arrays (IEEE 1800-2017 Annex H): 32 bits to an element.
sim.func.dpi @vec(in %frm: i3, in %row: i512, out flags: i5, out sum: i64)
// CHECK-LABEL:  func.func private @vec(!llvm.ptr, !llvm.ptr, !llvm.ptr, !llvm.ptr)
// CHECK-LABEL:  func.func @vec_wrapper(%arg0: i3, %arg1: i512) -> (i5, i64) {
// CHECK:         [[FRM:%.+]] = llvm.alloca %{{.*}} x i32
// CHECK:         [[FRMX:%.+]] = llvm.zext %arg0 : i3 to i32
// CHECK:         llvm.store [[FRMX]], [[FRM]] : i32, !llvm.ptr
// CHECK:         [[ROW:%.+]] = llvm.alloca %{{.*}} x i512
// CHECK:         llvm.store %arg1, [[ROW]] : i512, !llvm.ptr
// CHECK:         [[FLAGS:%.+]] = llvm.alloca %{{.*}} x i32
// CHECK:         [[SUM:%.+]] = llvm.alloca %{{.*}} x i64
// CHECK:         call @vec([[FRM]], [[ROW]], [[FLAGS]], [[SUM]])
// CHECK:         [[F32:%.+]] = llvm.load [[FLAGS]] : !llvm.ptr -> i32
// CHECK:         [[F5:%.+]] = llvm.trunc [[F32]] : i32 to i5
// CHECK:         [[S:%.+]] = llvm.load [[SUM]] : !llvm.ptr -> i64
// CHECK:         return [[F5]], [[S]] : i5, i64

// A 1-bit argument is zero-extended, as a C caller extends an svBit; a call
// in a procedural region is a plain call.
// CHECK-LABEL: func.func private @bits(i1 {llvm.zeroext}, i32)
// CHECK-LABEL: hw.module @procedural_call
// CHECK: llhd.combinational
// CHECK-NEXT: func.call @bits_wrapper(%en, %a) : (i1, i32) -> ()
sim.func.dpi @bits(in %en : i1, in %a : i32)
hw.module @procedural_call(in %en : i1, in %a : i32) {
  llhd.combinational {
    sim.func.dpi.call @bits(%en, %a) : (i1, i32) -> ()
    llhd.yield
  }
}

// A call of a pure function is a pure call, left a DPI call of the wrapper,
// in a procedural region as at module level.
// CHECK-LABEL: hw.module @pure_call
// CHECK: sim.func.dpi.call @dot_wrapper(%a) {pure} : (i32) -> i32
// CHECK: llhd.combinational
// CHECK-NEXT: sim.func.dpi.call @dot_wrapper(%a) {pure} : (i32) -> i32
sim.func.dpi @dot(in %a : i32, return return : i32) attributes {pure}
hw.module @pure_call(in %a : i32, out x : i32, out y : i32) {
  %0 = sim.func.dpi.call @dot(%a) : (i32) -> i32
  %1 = llhd.combinational -> i32 {
    %2 = sim.func.dpi.call @dot(%a) : (i32) -> i32
    llhd.yield %2 : i32
  }
  hw.output %0, %1 : i32, i32
}
