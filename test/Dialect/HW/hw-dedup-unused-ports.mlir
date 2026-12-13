// RUN: circt-opt --hw-dedup %s | FileCheck %s

// The `dedup_const*` inputs nothing reads are removed, with the operands the
// instances passed; a parent's input left unused in turn goes too. Inputs with
// other names, inputs that are read, and the inputs of public modules stay.

// CHECK-LABEL: hw.module private @Leaf(in %a : i4, in %dedup_const_BANK : i32, in %keep : i8, out y : i4)
hw.module private @Leaf(in %a : i4, in %dedup_const_ID : !sim.dstring, in %dedup_const_BANK : i32, in %keep : i8, out y : i4) {
  %0 = comb.extract %dedup_const_BANK from 0 : (i32) -> i4
  %1 = comb.add %a, %0 : i4
  hw.output %1 : i4
}

// CHECK-LABEL: hw.module private @Mid(in %a : i4, out y : i4)
// CHECK-NEXT:    %c3_i32 = hw.constant 3 : i32
// CHECK-NEXT:    %c0_i8 = hw.constant 0 : i8
// CHECK-NEXT:    %leaf.y = hw.instance "leaf" @Leaf(a: %a: i4, dedup_const_BANK: %c3_i32: i32, keep: %c0_i8: i8) -> (y: i4)
// CHECK-NEXT:    hw.output %leaf.y : i4
hw.module private @Mid(in %a : i4, in %dedup_const_leaf_ID : !sim.dstring, out y : i4) {
  %c3_i32 = hw.constant 3 : i32
  %c0_i8 = hw.constant 0 : i8
  %leaf.y = hw.instance "leaf" @Leaf(a: %a: i4, dedup_const_ID: %dedup_const_leaf_ID: !sim.dstring, dedup_const_BANK: %c3_i32: i32, keep: %c0_i8: i8) -> (y: i4)
  hw.output %leaf.y : i4
}

// CHECK-LABEL: hw.module @Top(in %a : i4, in %dedup_const_X : i1, out y0 : i4, out y1 : i4)
// CHECK-NOT:     sim.string.literal
// CHECK:         hw.instance "m0" @Mid(a: %a: i4) -> (y: i4)
// CHECK-NEXT:    hw.instance "m1" @Mid(a: %a: i4) -> (y: i4)
hw.module @Top(in %a : i4, in %dedup_const_X : i1, out y0 : i4, out y1 : i4) {
  %0 = sim.string.literal "top.m0.leaf"
  %m0.y = hw.instance "m0" @Mid(a: %a: i4, dedup_const_leaf_ID: %0: !sim.dstring) -> (y: i4)
  %1 = sim.string.literal "top.m1.leaf"
  %m1.y = hw.instance "m1" @Mid(a: %a: i4, dedup_const_leaf_ID: %1: !sim.dstring) -> (y: i4)
  hw.output %m0.y, %m1.y : i4, i4
}
