// RUN: circt-opt %s --arc-activity="region-size=2" | FileCheck %s
// RUN: circt-opt %s --arc-activity="region-size=2 stats=true" | FileCheck %s --check-prefix=STATS
// RUN: circt-opt %s --arc-activity="region-size=2 branchless=8" | FileCheck %s --check-prefix=BL
// RUN: echo "Basic 0 1.0" > %t.prof
// RUN: echo "Basic 2 0.1" >> %t.prof
// RUN: circt-opt %s --arc-activity="region-size=2 profile=%t.prof hot-rate=0.5" | FileCheck %s --check-prefix=PROF
// RUN: circt-opt %s --arc-activity="region-size=2 split-bits=true" | FileCheck %s
// RUN: circt-opt %s --arc-activity="region-size=2 packed=true branchless=8" | FileCheck %s --check-prefix=PACKED

// The regions of a model, each under a flag (`act$<n>`, set while clean),
// executed only once a value they read changed: an input (compared with its
// copy from the last evaluation), a state another region wrote (compared on
// the write), a value another region computed (kept in a state, compared).

func.func private @effect(%arg0: i8)
func.func private @memoized(%arg0: i8) -> i8

// CHECK-LABEL: arc.model @Basic
// With stats: a counter per region (its executions, named with its weight),
// one of the evaluations, and one per change that clears flags.
// With branchless=8, a change is applied without a branch: the value stored
// unconditionally, each flag it clears and-ed with the equality.
// With a profile, a region it found executed at least hot-rate times per
// cycle (the first; numbered as without the profile) is not gated: one flag
// fewer (without it, that region's flag is act$0's, an idle one, removed).
// PROF-LABEL: arc.model @Basic
// PROF: arc.alloc_state %arg0 {name = "act$0"}
// PROF: arc.alloc_state %arg0 {name = "act$2"}
// PROF-NOT: name = "act$3"
// BL-LABEL: arc.model @Basic
// BL: [[NOW:%.+]] = arc.state_read %in_b : <i8>
// BL: [[PREV:%.+]] = arc.state_read [[LAST:%.+]] : <i8>
// BL: [[NE:%.+]] = comb.icmp ne [[NOW]], [[PREV]] : i8
// BL: arc.state_write [[LAST]] = [[NOW]] : <i8>
// BL: [[EQ:%.+]] = comb.xor [[NE]], %true : i1
// BL: [[F:%.+]] = arc.state_read [[FLAG:%.+]] : <i1>
// BL: [[NF:%.+]] = comb.and [[F]], [[EQ]] : i1
// BL: arc.state_write [[FLAG]] = [[NF]] : <i1>
// BL-NOT: scf.if [[NE]]

// Packed: the flags are bits of `act$<n>` words; a change clears its targets'
// bits with one and-not per word (branchless: the mask and-ed with the change).
// PACKED-LABEL: arc.model @Basic
// PACKED: [[W:%.+]] = arc.alloc_state %arg0 {name = "act$0"} : (!arc.storage) -> !arc.state<i64>
// PACKED: [[NE:%.+]] = comb.icmp ne
// PACKED: [[R:%.+]] = comb.replicate [[NE]] : (i1) -> i64
// PACKED: [[M:%.+]] = comb.and %c{{.+}}, [[R]] : i64
// PACKED: [[INV:%.+]] = comb.xor [[M]], %c-1_i64 : i64
// PACKED: [[OLD:%.+]] = arc.state_read [[W]] : <i64>
// PACKED: [[NEW:%.+]] = comb.and [[OLD]], [[INV]] : i64
// PACKED: arc.state_write [[W]] = [[NEW]] : <i64>
// PACKED: [[G:%.+]] = comb.and {{%.+}}, %c{{[0-9]+}}_i64 : i64
// PACKED: [[D:%.+]] = comb.icmp eq [[G]], %c0_i64{{.*}} : i64
// PACKED: scf.if [[D]] {
// PACKED: [[S:%.+]] = arc.state_read [[W]] : <i64>
// PACKED: comb.or [[S]], %c{{[0-9]+}}_i64{{.*}} : i64
// STATS-LABEL: arc.model @Basic
// STATS-DAG: [[N0:%.+]] = arc.alloc_state %arg0 {name = "act$n0$w{{[0-9]+}}"} : (!arc.storage) -> !arc.state<i64>
// STATS-DAG: [[E:%.+]] = arc.alloc_state %arg0 {name = "act$e"} : (!arc.storage) -> !arc.state<i64>
// STATS-DAG: arc.alloc_state %arg0 {name = "act$c{{[0-9]+}}$w:r$t{{[0-9]+}}"}
// STATS-DAG: arc.alloc_state %arg0 {name = "act$c{{[0-9]+}}$in:a$t{{[0-9]+}}"}
// STATS-DAG: [[EV:%.+]] = arc.state_read [[E]] : <i64>
// STATS-DAG: [[EA:%.+]] = comb.add [[EV]], %{{.+}} : i64
// STATS-DAG: arc.state_write [[E]] = [[EA]] : <i64>
arc.model @Basic io !hw.modty<input clk : i1, input a : i8, input b : i8, output x : i8, output y : i8> {
^bb0(%arg0: !arc.storage):
  %in_clk = arc.root_input "clk", %arg0 : (!arc.storage) -> !arc.state<i1>
  %in_a = arc.root_input "a", %arg0 : (!arc.storage) -> !arc.state<i8>
  %in_b = arc.root_input "b", %arg0 : (!arc.storage) -> !arc.state<i8>
  // CHECK: [[PREV:%.+]] = arc.alloc_state %arg0 {name = "clk$prev"}
  // CHECK: [[R:%.+]] = arc.alloc_state %arg0 {name = "r"}
  // CHECK: [[MEMO:%.+]] = arc.alloc_state %arg0 {name = "memo"}
  %prev = arc.alloc_state %arg0 {name = "clk$prev"} : (!arc.storage) -> !arc.state<i1>
  %r = arc.alloc_state %arg0 {name = "r"} : (!arc.storage) -> !arc.state<i8>
  %memo = arc.alloc_state %arg0 {name = "memo"} : (!arc.storage) -> !arc.state<i8>
  %out_x = arc.root_output "x", %arg0 : (!arc.storage) -> !arc.state<i8>
  %out_y = arc.root_output "y", %arg0 : (!arc.storage) -> !arc.state<i8>
  // The flags after the model's own states (their offsets unchanged); a
  // region left with nothing to execute (here the edge's old value of `r`,
  // copied into the region that reads it) has none.
  // CHECK: [[F1:%.+]] = arc.alloc_state %arg0 {name = "act$1"}
  // CHECK: [[F2:%.+]] = arc.alloc_state %arg0 {name = "act$2"}
  // CHECK: [[F3:%.+]] = arc.alloc_state %arg0 {name = "act$3"}
  // CHECK: [[SLOTX:%.+]] = arc.alloc_state %arg0 : (!arc.storage) -> !arc.state<i8>
  // CHECK: [[SLOT:%.+]] = arc.alloc_state %arg0 : (!arc.storage) -> !arc.state<i8>
  // CHECK: [[LASTA:%.+]] = arc.alloc_state %arg0 : (!arc.storage) -> !arc.state<i8>
  // CHECK: [[LASTB:%.+]] = arc.alloc_state %arg0 : (!arc.storage) -> !arc.state<i8>
  // CHECK-NOT: arc.alloc_state

  // The inputs first: a change clears the flags of the regions reading them.
  // CHECK: [[B:%.+]] = arc.state_read %in_b
  // CHECK-NEXT: [[LB:%.+]] = arc.state_read [[LASTB]]
  // CHECK-NEXT: [[NB:%.+]] = comb.icmp ne [[B]], [[LB]]
  // CHECK-NEXT: scf.if [[NB]] {
  // CHECK-NEXT:   arc.state_write [[LASTB]] = [[B]]
  // CHECK-NEXT:   arc.state_write [[F1]] = %false
  // CHECK-NEXT:   arc.state_write [[F2]] = %false
  // CHECK-NEXT: }

  // The clock edge's condition and the previous clock: on every evaluation.
  // CHECK-NEXT: [[CLK:%.+]] = arc.state_read %in_clk
  // CHECK-NEXT: [[OLD:%.+]] = arc.state_read [[PREV]]
  // CHECK-NEXT: arc.state_write [[PREV]] = [[CLK]]
  // CHECK-NEXT: [[NE:%.+]] = comb.xor [[OLD]], [[CLK]]
  // CHECK-NEXT: [[EDGE:%.+]] = comb.and [[NE]], [[CLK]]
  %clk = arc.state_read %in_clk : <i1>
  %old = arc.state_read %prev : <i1>
  arc.state_write %prev = %clk : <i1>
  %ne = comb.xor %old, %clk : i1
  %edge = comb.and %ne, %clk : i1
  %a = arc.state_read %in_a : <i8>
  %rv = arc.state_read %r : <i8>
  %sum = comb.add %a, %rv : i8

  // The edge's body, partitioned on its own; the next value of `r` computed
  // in it (sunk), a change of `r` clearing the flags of its readers, its own
  // included. Input `a`, which only the edge reads, compared there, before
  // the first gate reads its flag. The call has an effect: executed on every
  // edge, as before.
  // CHECK-NEXT: scf.if [[EDGE]] {
  // CHECK-NEXT:   [[A:%.+]] = arc.state_read %in_a
  // CHECK-NEXT:   [[LA:%.+]] = arc.state_read [[LASTA]]
  // CHECK-NEXT:   [[NA:%.+]] = comb.icmp ne [[A]], [[LA]]
  // CHECK-NEXT:   scf.if [[NA]] {
  // CHECK-NEXT:     arc.state_write [[LASTA]] = [[A]]
  // CHECK-NEXT:     arc.state_write [[F3]] = %false
  // CHECK-NEXT:   }
  // CHECK-NEXT:   [[F:%.+]] = arc.state_read [[F3]]
  // CHECK-NEXT:   [[D:%.+]] = comb.xor [[F]], %true
  // CHECK-NEXT:   scf.if [[D]] {
  // CHECK-NEXT:     arc.state_write [[F3]] = %true
  // CHECK-NEXT:     arc.state_read %in_a
  // CHECK-NEXT:     arc.state_read [[R]]
  // CHECK-NEXT:     [[SUM:%.+]] = comb.add
  // CHECK-NEXT:     arc.state_write [[SLOT]] = [[SUM]]
  // CHECK-NEXT:     [[RO:%.+]] = arc.state_read [[R]]
  // CHECK-NEXT:     [[RC:%.+]] = comb.icmp ne [[SUM]], [[RO]]
  // CHECK-NEXT:     scf.if [[RC]] {
  // CHECK-NEXT:       arc.state_write [[R]] = [[SUM]]
  // CHECK-NEXT:       arc.state_write [[F3]] = %false
  // CHECK-NEXT:       arc.state_write [[F1]] = %false
  // CHECK-NEXT:       arc.state_write [[F2]] = %false
  // CHECK-NEXT:     }
  // CHECK-NEXT:   }
  // CHECK-NEXT:   [[S:%.+]] = arc.state_read [[SLOT]]
  // CHECK-NEXT:   func.call @effect([[S]])
  // CHECK-NEXT: }
  scf.if %edge {
    arc.state_write %r = %sum : <i8>
    func.call @effect(%sum) : (i8) -> ()
  }

  // A call under an on-change guard (arc.execute's memo): skipped with its
  // region.
  // CHECK-NEXT: [[F:%.+]] = arc.state_read [[F1]]
  // CHECK-NEXT: [[D:%.+]] = comb.xor [[F]], %true
  // CHECK-NEXT: scf.if [[D]] {
  // CHECK:        arc.state_write [[F1]] = %true
  // CHECK:        scf.if
  // CHECK-NEXT:     func.call @memoized
  // CHECK:          scf.if
  // CHECK-NEXT:       arc.state_write [[MEMO]]
  // CHECK-NEXT:       arc.state_write [[F2]] = %false
  // CHECK-NEXT:     }
  // CHECK-NEXT:   } {arc.on_change}
  // CHECK-NEXT: }
  %b = arc.state_read %in_b : <i8>
  %rv2 = arc.state_read %r : <i8>
  %m = comb.mul %b, %rv2 : i8
  %c = comb.icmp ne %m, %rv2 : i8
  scf.if %c {
    %y = func.call @memoized(%m) : (i8) -> i8
    arc.state_write %memo = %y : <i8>
  } {arc.on_change}

  // The outputs' region; the value a call with an effect reads kept in a
  // state for it.
  // CHECK-NEXT: [[F:%.+]] = arc.state_read [[F2]]
  // CHECK-NEXT: [[D:%.+]] = comb.xor [[F]], %true
  // CHECK-NEXT: scf.if [[D]] {
  // CHECK:        arc.state_write [[F2]] = %true
  // CHECK:        arc.state_write %out_y
  // CHECK:        [[X:%.+]] = comb.xor
  // CHECK-NEXT:   arc.state_write [[SLOTX]] = [[X]]
  // CHECK-NEXT:   arc.state_write %out_x = [[X]]
  // CHECK-NEXT: }
  // CHECK-NEXT: [[XS:%.+]] = arc.state_read [[SLOTX]]
  // CHECK-NEXT: func.call @effect([[XS]])
  %mv = arc.state_read %memo : <i8>
  arc.state_write %out_y = %mv : <i8>
  %x = comb.xor %m, %b : i8
  arc.state_write %out_x = %x : <i8>
  func.call @effect(%x) : (i8) -> ()
}
