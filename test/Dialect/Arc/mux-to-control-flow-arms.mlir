// RUN: circt-opt %s --arc-mux-to-control-flow=threshold=2 | FileCheck %s

// A value the mux uses as an arm and also as its condition (or as its other
// arm) is needed outside the branch: its cone stays in front of the scf.if,
// which then uses it, and the result verifies (dominance).

// CHECK-LABEL: func.func @CondIsArm(
// CHECK:         [[A:%.+]] = comb.and %arg1, %arg2 : i1
// CHECK-NEXT:    [[C:%.+]] = comb.or %arg0, [[A]] : i1
// CHECK-NOT:     scf.if
// CHECK:         comb.mux [[C]], [[C]], %arg3 : i1
func.func @CondIsArm(%arg0: i1, %arg1: i1, %arg2: i1, %arg3: i1) -> i1 {
  %a = comb.and %arg1, %arg2 : i1
  %c = comb.or %arg0, %a : i1
  %m = comb.mux %c, %c, %arg3 : i1
  return %m : i1
}

// CHECK-LABEL: func.func @CondIsFalseArm(
// CHECK:         [[A:%.+]] = comb.and %arg1, %arg2 : i1
// CHECK-NEXT:    [[C:%.+]] = comb.or %arg0, [[A]] : i1
// CHECK-NOT:     scf.if
// CHECK:         comb.mux [[C]], %arg3, [[C]] : i1
func.func @CondIsFalseArm(%arg0: i1, %arg1: i1, %arg2: i1, %arg3: i1) -> i1 {
  %a = comb.and %arg1, %arg2 : i1
  %c = comb.or %arg0, %a : i1
  %m = comb.mux %c, %arg3, %c : i1
  return %m : i1
}

// Both arms the same value: it is computed once, before the mux.

// CHECK-LABEL: func.func @SameArms(
// CHECK:         [[A:%.+]] = comb.add %arg1, %arg2 : i8
// CHECK-NEXT:    [[B:%.+]] = comb.mul [[A]], %arg2 : i8
// CHECK-NOT:     scf.if
// CHECK:         comb.mux %arg0, [[B]], [[B]] : i8
func.func @SameArms(%arg0: i1, %arg1: i8, %arg2: i8) -> i8 {
  %a = comb.add %arg1, %arg2 : i8
  %b = comb.mul %a, %arg2 : i8
  %m = comb.mux %arg0, %b, %b : i8
  return %m : i8
}

// The condition stays in front of the scf.if; the other arm's own cone still
// moves into its branch.

// CHECK-LABEL: func.func @OtherArmMoves(
// CHECK:         [[C:%.+]] = comb.or %arg0, %arg1 : i1
// CHECK-NEXT:    scf.if [[C]] -> (i1) {
// CHECK-NEXT:      scf.yield [[C]] : i1
// CHECK-NEXT:    } else {
// CHECK-NEXT:      [[X:%.+]] = comb.xor %arg2, %arg3 : i1
// CHECK-NEXT:      [[Y:%.+]] = comb.and [[X]], %arg2 : i1
// CHECK-NEXT:      scf.yield [[Y]] : i1
// CHECK-NEXT:    }
func.func @OtherArmMoves(%arg0: i1, %arg1: i1, %arg2: i1, %arg3: i1) -> i1 {
  %c = comb.or %arg0, %arg1 : i1
  %x = comb.xor %arg2, %arg3 : i1
  %y = comb.and %x, %arg2 : i1
  %m = comb.mux %c, %c, %y : i1
  return %m : i1
}
