// RUN: circt-opt %s --arc-mark-memory-writes | FileCheck %s

// A model that writes a memory gets a state mem$written after its other
// states, set before each memory write, under the write's own condition.
// CHECK-LABEL: arc.model @Writes
// CHECK:       arc.alloc_memory
// CHECK-NEXT:  [[S:%.+]] = arc.alloc_state %arg0 : (!arc.storage) -> !arc.state<i1>
// CHECK-NEXT:  [[F:%.+]] = arc.alloc_state %arg0 {name = "mem$written"} : (!arc.storage) -> !arc.state<i1>
// CHECK:       scf.if
// CHECK-NEXT:    [[T:%.+]] = hw.constant true
// CHECK-NEXT:    arc.state_write [[F]] = [[T]] : <i1>
// CHECK-NEXT:    arc.memory_write
// CHECK:       [[T2:%.+]] = hw.constant true
// CHECK-NEXT:  arc.state_write [[F]] = [[T2]] : <i1>
// CHECK-NEXT:  arc.memory_write
arc.model @Writes io !hw.modty<input en : i1> {
^bb0(%arg0: !arc.storage):
  %mem = arc.alloc_memory %arg0 : (!arc.storage) -> !arc.memory<2 x i8, i1>
  %s = arc.alloc_state %arg0 : (!arc.storage) -> !arc.state<i1>
  %en = arc.state_read %s : <i1>
  %c = hw.constant 3 : i8
  %a = hw.constant false
  scf.if %en {
    arc.memory_write %mem[%a], %c : <2 x i8, i1>
  }
  arc.memory_write %mem[%en], %c : <2 x i8, i1>
}

// A model without a memory write: unchanged.
// CHECK-LABEL: arc.model @NoWrites
// CHECK-NOT:   mem$written
arc.model @NoWrites io !hw.modty<> {
^bb0(%arg0: !arc.storage):
  %mem = arc.alloc_memory %arg0 : (!arc.storage) -> !arc.memory<2 x i8, i1>
  %a = hw.constant false
  %r = arc.memory_read %mem[%a] : <2 x i8, i1>
}
