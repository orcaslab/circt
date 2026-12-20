// RUN: circt-opt --llhd-lower-processes %s | FileCheck %s

func.func private @dummy()

// CHECK-LABEL: @Trivial(
hw.module @Trivial() {
  // CHECK:      llhd.combinational {
  // CHECK-NEXT:   cf.br ^bb1
  // CHECK-NEXT: ^bb1:
  // CHECK-NEXT:   llhd.yield
  // CHECK-NEXT: }
  llhd.process {
    cf.br ^bb1
  ^bb1:
    llhd.wait ^bb1
  }
}

// CHECK-LABEL: @BlockArgs(
hw.module @BlockArgs(in %a: i42, in %b: i42) {
  // CHECK:      llhd.combinational {
  // CHECK-NEXT:   cf.br ^bb1
  // CHECK-NEXT: ^bb1:
  // CHECK-NEXT:   cf.br ^bb2
  // CHECK-NEXT: ^bb2:
  // CHECK-NEXT:   llhd.yield
  // CHECK-NEXT: }
  llhd.process {
    cf.br ^bb1
  ^bb1:
    cf.br ^bb4(%a : i42)
  ^bb2:
    cf.br ^bb3
  ^bb3:
    cf.br ^bb4(%a : i42)
  ^bb4(%0: i42):
    llhd.wait (%a : i42), ^bb2
  }
}

// CHECK-LABEL: @SupportYieldOperands(
hw.module @SupportYieldOperands(in %a: i42) {
  // CHECK:      llhd.combinational -> i42 {
  // CHECK-NEXT:   cf.br ^bb1
  // CHECK-NEXT: ^bb1:
  // CHECK-NEXT:   llhd.yield %a : i42
  // CHECK-NEXT: }
  llhd.process -> i42 {
    cf.br ^bb1
  ^bb1:
    llhd.wait yield (%a : i42), (%a : i42), ^bb1
  }
}

// CHECK-LABEL: @SupportSeparateProbesOfSameValue(
hw.module @SupportSeparateProbesOfSameValue() {
  %c0_i42 = hw.constant 0 : i42
  %a = llhd.sig %c0_i42 : <i42>
  %0 = llhd.prb %a : i42
  %1 = llhd.prb %a : i42
  // CHECK: llhd.combinational
  llhd.process -> i42 {
    cf.br ^bb1
  ^bb1:
    llhd.wait yield (%0 : i42), (%1 : i42), ^bb1
  }
}

// CHECK-LABEL: @SupportObservedArrays(
hw.module @SupportObservedArrays(in %a: i42, in %b: i42) {
  // CHECK: llhd.combinational
  %0 = hw.array_create %a, %b : i42
  llhd.process {
    cf.br ^bb1
  ^bb1:
    comb.add %a, %b : i42
    llhd.wait (%0 : !hw.array<2xi42>), ^bb1
  }
}

// CHECK-LABEL: @SupportObservedStructs(
hw.module @SupportObservedStructs(in %a: i42, in %b: i42) {
  // CHECK: llhd.combinational
  %0 = hw.struct_create (%a, %b) : !hw.struct<a: i42, b: i42>
  llhd.process {
    cf.br ^bb1
  ^bb1:
    comb.add %a, %b : i42
    llhd.wait (%0 : !hw.struct<a: i42, b: i42>), ^bb1
  }
}

// CHECK-LABEL: @SupportObservedConcats(
hw.module @SupportObservedConcats(in %a: i42, in %b: i42) {
  // CHECK: llhd.combinational
  %0 = comb.concat %a, %b : i42, i42
  llhd.process {
    cf.br ^bb1
  ^bb1:
    comb.add %a, %b : i42
    llhd.wait (%0 : i84), ^bb1
  }
}

// CHECK-LABEL: @SupportObservedBitcasts(
hw.module @SupportObservedBitcasts(in %a: i42, in %b: i42) {
  // CHECK: llhd.combinational
  %0 = hw.bitcast %a : (i42) -> !hw.array<2xi21>
  %1 = hw.bitcast %b : (i42) -> !hw.array<3xi14>
  llhd.process {
    cf.br ^bb1
  ^bb1:
    comb.add %a, %b : i42
    llhd.wait (%0, %1 : !hw.array<2xi21>, !hw.array<3xi14>), ^bb1
  }
}

// CHECK-LABEL: @CommonPattern1(
hw.module @CommonPattern1(in %a: i42, in %b: i42, in %c: i1) {
  // CHECK:      llhd.combinational -> i42 {
  // CHECK-NEXT:   cf.br ^bb1
  // CHECK-NEXT: ^bb1:
  // CHECK-NEXT:   cf.cond_br %c, ^bb2(%a : i42), ^bb2(%b : i42)
  // CHECK-NEXT: ^bb2([[ARG:%.+]]: i42):
  // CHECK-NEXT:   llhd.yield [[ARG]] : i42
  // CHECK-NEXT: }
  %0 = llhd.process -> i42 {
    cf.br ^bb2(%a, %b : i42, i42)
  ^bb1:
    cf.br ^bb2(%a, %b : i42, i42)
  ^bb2(%1: i42, %2: i42):
    cf.cond_br %c, ^bb3(%1 : i42), ^bb3(%2 : i42)
  ^bb3(%3: i42):
    llhd.wait yield (%3 : i42), (%a, %b, %c, %0 : i42, i42, i1, i42), ^bb1
  }
}

// CHECK-LABEL: @SkipIfMultipleWaits(
hw.module @SkipIfMultipleWaits() {
  // CHECK: llhd.process
  llhd.process {
    cf.br ^bb1
  ^bb1:
    llhd.wait ^bb2
  ^bb2:
    llhd.wait ^bb1
  }
}

// CHECK-LABEL: @SkipIfNoWaits(
hw.module @SkipIfNoWaits() {
  // CHECK: llhd.process
  llhd.process {
    cf.br ^bb1
  ^bb1:
    llhd.halt
  }
}

// CHECK-LABEL: @SkipIfProcessCanHalt(
hw.module @SkipIfProcessCanHalt(in %a: i1) {
  // CHECK: llhd.process
  llhd.process {
    cf.br ^bb1
  ^bb1:
    cf.cond_br %a, ^bb2, ^bb3
  ^bb2:
    llhd.wait (%a : i1), ^bb1
  ^bb3:
    llhd.halt
  }
}

// CHECK-LABEL: @SkipIfWaitHasDestinationOperands(
hw.module @SkipIfWaitHasDestinationOperands(in %a: i42) {
  // CHECK: llhd.process
  llhd.process {
    cf.br ^bb1
  ^bb1:
    llhd.wait ^bb2(%a : i42)
  ^bb2(%0: i42):
    cf.br ^bb1
  }
}

// CHECK-LABEL: @SkipIfEntryAndWaitConvergeInWrongSpot(
hw.module @SkipIfEntryAndWaitConvergeInWrongSpot(in %a: i42) {
  // CHECK: llhd.process
  llhd.process {
    cf.br ^bb2  // skip logic after wait
  ^bb1:
    %0 = comb.add %a, %a : i42
    cf.br ^bb2
  ^bb2:
    llhd.wait ^bb1
  }
}

// CHECK-LABEL: @SkipIfEntryAndWaitConvergeWithDifferentBlockArgs(
hw.module @SkipIfEntryAndWaitConvergeWithDifferentBlockArgs(in %a: i42, in %b: i42) {
  // CHECK: llhd.process
  llhd.process {
    cf.br ^bb2(%a : i42)
  ^bb1:
    cf.br ^bb2(%b : i42)
  ^bb2(%0: i42):
    llhd.wait ^bb1
  }
}

// CHECK-LABEL: @SkipIfValueUnobserved(
hw.module @SkipIfValueUnobserved(in %a: i42) {
  // CHECK: llhd.process
  llhd.process {
    cf.br ^bb1
  ^bb1:
    %0 = comb.add %a, %a : i42
    llhd.wait ^bb1
  }
}

// CHECK-LABEL: @AllowEntryAndWaitToConvergeWithEquivalentBlockArgs(
hw.module @AllowEntryAndWaitToConvergeWithEquivalentBlockArgs(in %a : i42) {
  // CHECK:      llhd.combinational -> i42 {
  // CHECK-NEXT:   [[ADD:%.+]] = comb.add %a, %a : i42
  // CHECK-NEXT:   cf.br ^bb1
  // CHECK-NEXT: ^bb1:
  // CHECK-NEXT:   llhd.yield [[ADD]] : i42
  // CHECK-NEXT: }
  %0 = llhd.process -> i42 {
    %1 = comb.add %a, %a : i42
    cf.br ^bb2(%1 : i42)
  ^bb1:
    %2 = comb.add %a, %a : i42
    cf.br ^bb2(%2 : i42)
  ^bb2(%3: i42):
    llhd.wait yield (%3 : i42), (%a : i42), ^bb1
  }
}

// The wait op branches straight to the block the entry block branches to, and
// the walk from there must not continue past it (Vortex VX_cta_dispatch's
// `always @(*)` that ORs into its own variables, once Mem2Reg has forwarded
// them into block arguments).
// CHECK-LABEL: @AllowWaitToBranchToEntryMergePoint(
hw.module @AllowWaitToBranchToEntryMergePoint(in %a : i42) {
  // CHECK:      llhd.combinational -> i42 {
  // CHECK-NEXT:   cf.br ^bb1
  // CHECK-NEXT: ^bb1:
  // CHECK-NEXT:   cf.br ^bb2
  // CHECK-NEXT: ^bb2:
  // CHECK-NEXT:   [[ADD:%.+]] = comb.add %a, %a : i42
  // CHECK-NEXT:   llhd.yield [[ADD]] : i42
  // CHECK-NEXT: }
  %0 = llhd.process -> i42 {
    cf.br ^bb1
  ^bb1:
    cf.br ^bb2(%a : i42)
  ^bb2(%1: i42):
    %2 = comb.add %1, %a : i42
    llhd.wait yield (%2 : i42), (%a : i42), ^bb1
  }
}

// CHECK-LABEL: @SkipIfEntryAndWaitConvergeWithSideEffectingOps(
hw.module @SkipIfEntryAndWaitConvergeWithSideEffectingOps(in %a : i42) {
  // CHECK: llhd.process
  %0 = llhd.process -> i42 {
    func.call @dummy() : () -> ()
    cf.br ^bb2
  ^bb1:
    func.call @dummy() : () -> ()
    cf.br ^bb2
  ^bb2:
    llhd.wait yield (%a : i42), (%a : i42), ^bb1
  }
}

hw.module @DelayedWaitsAreNotCombinational(in %v0: i1, in %v1: i1, in %v2: i1) {
  %0 = llhd.constant_time <1ns, 0d>
  %false = hw.constant false
  %a = llhd.sig %false : <i1>

  // CHECK: llhd.process
  llhd.process {
    cf.br ^bb1
  ^bb1:
    // CHECK: llhd.drv
    llhd.drv %a, %false after %0 : i1
    // CHECK-NEXT: llhd.wait delay
    llhd.wait delay %0, ^bb1
  }

  // CHECK: llhd.process
  llhd.process {
    cf.br ^bb1
  ^bb1:
    // CHECK: call @dummy
    func.call @dummy() : () -> ()
    // CHECK-NEXT: llhd.wait delay
    llhd.wait delay %0, ^bb1
  }
}

// A constant-index field of a signal the process waits on is observed: any
// change of the field is a change of the signal.
// CHECK-LABEL: @ObservedFieldOfObservedSignal
hw.module @ObservedFieldOfObservedSignal(in %u: !hw.array<2xi42>, in %a: i42, out z: i42) {
  %false = hw.constant false
  %x = llhd.sig %u : <!hw.array<2xi42>>
  %0 = llhd.prb %x : !hw.array<2xi42>
  %x0 = llhd.sig.array_get %x[%false] : <!hw.array<2xi42>>
  %1 = llhd.prb %x0 : i42
  // CHECK-NOT: llhd.process
  // CHECK: llhd.combinational -> i42
  %2 = llhd.process -> i42 {
    cf.br ^bb1
  ^bb1:
    %3 = comb.add %1, %a : i42
    llhd.wait yield (%3 : i42), (%0, %a : !hw.array<2xi42>, i42), ^bb1
  }
  hw.output %2 : i42
}

// A dynamic-index field is not: the index may change while the signal does
// not.
// CHECK-LABEL: @DynamicFieldOfObservedSignal
hw.module @DynamicFieldOfObservedSignal(in %u: !hw.array<2xi42>, in %i: i1, in %a: i42, out z: i42) {
  %x = llhd.sig %u : <!hw.array<2xi42>>
  %0 = llhd.prb %x : !hw.array<2xi42>
  %xi = llhd.sig.array_get %x[%i] : <!hw.array<2xi42>>
  %1 = llhd.prb %xi : i42
  // CHECK: llhd.process
  %2 = llhd.process -> i42 {
    cf.br ^bb1
  ^bb1:
    %3 = comb.add %1, %a : i42
    llhd.wait yield (%3 : i42), (%0, %a : !hw.array<2xi42>, i42), ^bb1
  }
  hw.output %2 : i42
}

// A value whose parts the process waits on cover all of it is observed: any
// change of the value is a change of a part.
// CHECK-LABEL: @ObservedPartsCoverValue
hw.module @ObservedPartsCoverValue(in %c: i1, in %a: i32, in %b: i32, out z: i3) {
  %0 = comb.mux %c, %a, %b : i32
  %lo = comb.extract %0 from 0 : (i32) -> i16
  %hi = comb.extract %0 from 16 : (i32) -> i16
  // CHECK-NOT: llhd.process
  // CHECK: llhd.combinational -> i3
  %1 = llhd.process -> i3 {
    cf.br ^bb1
  ^bb1:
    %2 = comb.extract %0 from 13 : (i32) -> i3
    llhd.wait yield (%2 : i3), (%lo, %hi : i16, i16), ^bb1
  }
  hw.output %1 : i3
}

// The same with an array's elements and a struct's fields.
// CHECK-LABEL: @ObservedElementsAndFieldsCoverValue
hw.module @ObservedElementsAndFieldsCoverValue(in %c: i1, in %a: !hw.array<2xi8>, in %b: !hw.array<2xi8>, in %s: !hw.struct<x: i8, y: i4>, in %t: !hw.struct<x: i8, y: i4>, out z: !hw.array<2xi8>, out w: !hw.struct<x: i8, y: i4>) {
  %false = hw.constant false
  %true = hw.constant true
  %0 = comb.mux %c, %a, %b : !hw.array<2xi8>
  %e0 = hw.array_get %0[%false] : !hw.array<2xi8>, i1
  %e1 = hw.array_get %0[%true] : !hw.array<2xi8>, i1
  %1 = comb.mux %c, %s, %t : !hw.struct<x: i8, y: i4>
  %fx = hw.struct_extract %1["x"] : !hw.struct<x: i8, y: i4>
  %fy = hw.struct_extract %1["y"] : !hw.struct<x: i8, y: i4>
  // CHECK-NOT: llhd.process
  // CHECK: llhd.combinational -> !hw.array<2xi8>, !hw.struct<x: i8, y: i4>
  %2:2 = llhd.process -> !hw.array<2xi8>, !hw.struct<x: i8, y: i4> {
    cf.br ^bb1
  ^bb1:
    llhd.wait yield (%0, %1 : !hw.array<2xi8>, !hw.struct<x: i8, y: i4>), (%e0, %e1, %fx, %fy : i8, i8, i8, i4), ^bb1
  }
  hw.output %2#0, %2#1 : !hw.array<2xi8>, !hw.struct<x: i8, y: i4>
}

// Parts that leave a bit unobserved do not: the process stays.
// CHECK-LABEL: @ObservedPartsLeaveABit
hw.module @ObservedPartsLeaveABit(in %c: i1, in %a: i32, in %b: i32, out z: i3) {
  %0 = comb.mux %c, %a, %b : i32
  %lo = comb.extract %0 from 0 : (i32) -> i16
  %hi = comb.extract %0 from 17 : (i32) -> i15
  // CHECK: llhd.process
  %1 = llhd.process -> i3 {
    cf.br ^bb1
  ^bb1:
    %2 = comb.extract %0 from 13 : (i32) -> i3
    llhd.wait yield (%2 : i3), (%lo, %hi : i16, i15), ^bb1
  }
  hw.output %1 : i3
}
