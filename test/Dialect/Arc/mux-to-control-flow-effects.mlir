// RUN: circt-opt %s --arc-mux-to-control-flow=threshold=2 | FileCheck %s
// RUN: circt-opt %s --arc-mux-to-control-flow=threshold=100 | FileCheck %s --check-prefix=HIGH

// A state read moves into the branch of the mux that alone uses it when no
// write to that state lies between them; an arm cone at or above the
// threshold converts, a smaller one stays a select.

// CHECK-LABEL: func.func @Moved(
// CHECK:         [[IF:%.+]] = scf.if %arg1 -> (i8) {
// CHECK-NEXT:      arc.storage.get %arg0[0]
// CHECK-NEXT:      [[X:%.+]] = arc.state_read
// CHECK-NEXT:      [[A:%.+]] = comb.add [[X]], [[X]] : i8
// CHECK-NEXT:      [[B:%.+]] = comb.mul [[A]], [[X]] : i8
// CHECK-NEXT:      scf.yield [[B]] : i8
// CHECK-NEXT:    } else {
// CHECK-NEXT:      scf.yield %arg2 : i8
// CHECK-NEXT:    }
// CHECK:         arc.state_write {{%.+}} = [[IF]]
// HIGH-LABEL: func.func @Moved(
// HIGH-NOT:     scf.if
// HIGH:         comb.mux
func.func @Moved(%arg0: !arc.storage, %arg1: i1, %arg2: i8) {
  %s = arc.storage.get %arg0[0] : !arc.storage -> !arc.state<i8>
  %t = arc.storage.get %arg0[1] : !arc.storage -> !arc.state<i8>
  %o = arc.storage.get %arg0[2] : !arc.storage -> !arc.state<i8>
  %x = arc.state_read %s : <i8>
  arc.state_write %t = %arg2 : <i8>
  %a = comb.add %x, %x : i8
  %b = comb.mul %a, %x : i8
  %m = comb.mux %arg1, %b, %arg2 : i8
  arc.state_write %o = %m : <i8>
  return
}

// A write to the read state between the read and the mux keeps the read
// where it is; the rest of the cone still moves.

// CHECK-LABEL: func.func @Kept(
// CHECK:         [[X:%.+]] = arc.state_read
// CHECK-NEXT:    arc.state_write
// CHECK-NEXT:    scf.if %arg1 -> (i8) {
// CHECK-NEXT:      [[A:%.+]] = comb.add [[X]], [[X]] : i8
// CHECK-NEXT:      comb.mul [[A]], [[X]] : i8
func.func @Kept(%arg0: !arc.storage, %arg1: i1, %arg2: i8) {
  %s = arc.storage.get %arg0[0] : !arc.storage -> !arc.state<i8>
  %o = arc.storage.get %arg0[2] : !arc.storage -> !arc.state<i8>
  %x = arc.state_read %s : <i8>
  arc.state_write %s = %arg2 : <i8>
  %a = comb.add %x, %x : i8
  %b = comb.mul %a, %x : i8
  %m = comb.mux %arg1, %b, %arg2 : i8
  arc.state_write %o = %m : <i8>
  return
}
