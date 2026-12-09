// RUN: circt-opt %s -canonicalize | FileCheck %s

// CHECK-LABEL: hw.module @EmptyProcess(
hw.module @EmptyProcess() {
  llhd.process {
    llhd.halt
  }
  llhd.combinational {
    llhd.yield
  }
  // CHECK-NEXT: hw.output
}

// CHECK-LABEL: hw.module @DontRemoveEmptyProcessWithResults(
hw.module @DontRemoveEmptyProcessWithResults(in %a: i42, out z: i42) {
  // CHECK-NEXT: llhd.process -> i42 {
  // CHECK-NEXT:   llhd.halt
  // CHECK-NEXT: }
  // CHECK-NEXT: hw.output
  %0 = llhd.process -> i42 {
    llhd.halt %a : i42
  }
  hw.output %0 : i42
}

// CHECK-LABEL: hw.module @InlineCombinational(
hw.module @InlineCombinational(in %a: i42, in %b: i42, in %c: i8917, out u: i42, out v: i9001) {
  // CHECK-NEXT: [[TMP1:%.+]] = comb.xor %a, %b
  // CHECK-NEXT: [[TMP2:%.+]] = comb.concat %a, %b, %c
  // CHECK-NEXT: hw.output [[TMP1]], [[TMP2]]
  %0, %1 = llhd.combinational -> i42, i9001 {
    %2 = comb.xor %a, %b : i42
    %3 = comb.concat %a, %b, %c : i42, i42, i8917
    llhd.yield %2, %3 : i42, i9001
  }
  hw.output %0, %1 : i42, i9001
}

// CHECK-LABEL: hw.module @IgnoreMultiBlockHalt
hw.module @IgnoreMultiBlockHalt(in %a : i1, in %b : i1, out v1 : i1, out v2 : i1) {
  // CHECK: llhd.halt %a, %a
  %0:2 = llhd.process -> i1, i1 {
  ^bb0:
    cf.br ^bb1
  ^bb1:
    cf.cond_br %b, ^bb1, ^bb2
  ^bb2:
    %true = hw.constant true
    llhd.halt %a, %a : i1, i1
  }
  hw.output %0#0, %0#1 : i1, i1
}

// CHECK-LABEL: hw.module @DeduplicateHaltOperands0
hw.module @DeduplicateHaltOperands0(in %a : i1, in %b : i1,
                                    out v1 : i1, out v2 : i1, out v3 : i1, out v4 : i1) {
  // CHECK:      %0:2 = llhd.process -> i1, i1 {
  // CHECK-NEXT:   llhd.halt %a, %b : i1, i1
  // CHECK-NEXT: }
  // CHECK-NEXT: hw.output %0#0, %0#1, %0#0, %0#1
  %false = hw.constant false
  %0:6 = llhd.process -> i1, i1, i1, i1, i1, i1 {
    %true = hw.constant true
    llhd.halt %false, %a, %b, %a, %true, %b : i1, i1, i1, i1, i1, i1
  }
  hw.output %0#1, %0#2, %0#3, %0#5 : i1, i1, i1, i1
}

// CHECK-LABEL: hw.module @CanonProcessHalt0
hw.module @CanonProcessHalt0(out v1 : i1, out v2 : i1) {
  // CHECK-NOT: llhd.halt
  // CHECK: hw.output %false, %true
  %false = hw.constant false
  %0:2 = llhd.process -> i1, i1 {
    %true = hw.constant true
    llhd.halt %false, %true : i1, i1
  }
  hw.output %0#0, %0#1 : i1, i1
}

// CHECK-LABEL: hw.module @CanonProcessHalt1
hw.module @CanonProcessHalt1(in %a : i1, in %b : i1,
                             out v1 : i1, out v2 : i1, out v3 : i1, out v4 : i1) {
  // CHECK:      %0:2 = llhd.process -> i1, i1 {
  // CHECK-NEXT:   llhd.halt %a, %b : i1, i1
  // CHECK-NEXT: }
  // CHECK-NEXT: hw.output %0#1, %false, %0#0, %true
  %0:4 = llhd.process -> i1, i1, i1, i1 {
    %false = hw.constant false
    %true = hw.constant true
    llhd.halt %false, %a, %true, %b : i1, i1, i1, i1
  }
  hw.output %0#3, %0#0, %0#1, %0#2 : i1, i1, i1, i1
}

func.func private @effect(i42) -> i42

// A result that every yield gives the same value, defined outside or a
// constant, is that value, even where side effects keep the region.
// CHECK-LABEL: hw.module @ForwardUniformCombinationalYields(
hw.module @ForwardUniformCombinationalYields(in %a: i42, in %b: i1, out z: i42, out en: i1, out c: i42) {
  // CHECK-NEXT: [[TRUE:%.+]] = hw.constant true
  // CHECK-NEXT: [[R:%.+]]:3 = llhd.combinational -> i42, i1, i42 {
  // CHECK: hw.output [[R]]#0, [[TRUE]], %a
  %0:3 = llhd.combinational -> i42, i1, i42 {
    %true = hw.constant true
    %1 = func.call @effect(%a) : (i42) -> i42
    cf.cond_br %b, ^bb1, ^bb2
  ^bb1:
    llhd.yield %1, %true, %a : i42, i1, i42
  ^bb2:
    llhd.yield %a, %true, %a : i42, i1, i42
  }
  hw.output %0#0, %0#1, %0#2 : i42, i1, i42
}

// An array assigned element by element reads its previous value, the op's own
// result; when every element is overwritten on every path, no bit of that read
// reaches a result and it is replaced by zero (no combinational loop).
// CHECK-LABEL: hw.module @DeadSelfRead(
hw.module @DeadSelfRead(in %a: i8, in %b: i1, out z: !hw.array<2xi8>) {
  // CHECK-NEXT: [[ZERO:%.+]] = hw.constant 0 : i8
  // CHECK-NEXT: [[R:%.+]] = llhd.combinational
  // CHECK: comb.concat [[ZERO]], %{{.+}} : i8, i8
  // CHECK: comb.concat [[ZERO]], %a : i8, i8
  // CHECK-NOT: [[R]]
  // CHECK: hw.output [[R]]
  %old = hw.bitcast %0 : (!hw.array<2xi8>) -> i16
  %0 = llhd.combinational -> !hw.array<2xi8> {
    %x = func.call @effect8(%a) : (i8) -> i8
    %hi = comb.extract %old from 8 : (i16) -> i8
    %v0 = comb.concat %hi, %x : i8, i8
    %arr0 = hw.bitcast %v0 : (i16) -> !hw.array<2xi8>
    cf.cond_br %b, ^bb1, ^bb2(%arr0 : !hw.array<2xi8>)
  ^bb1:
    %v1 = comb.concat %hi, %a : i8, i8
    %arr1 = hw.bitcast %v1 : (i16) -> !hw.array<2xi8>
    cf.br ^bb2(%arr1 : !hw.array<2xi8>)
  ^bb2(%arr: !hw.array<2xi8>):
    %i = hw.bitcast %arr : (!hw.array<2xi8>) -> i16
    %lo = comb.extract %i from 0 : (i16) -> i8
    %v2 = comb.concat %x, %lo : i8, i8
    %r = hw.bitcast %v2 : (i16) -> !hw.array<2xi8>
    llhd.yield %r : !hw.array<2xi8>
  }
  hw.output %0 : !hw.array<2xi8>
}

// The high element is kept on one path: the read is live.
// CHECK-LABEL: hw.module @LiveSelfRead(
hw.module @LiveSelfRead(in %a: i8, in %b: i1, out z: !hw.array<2xi8>) {
  // CHECK-NEXT: [[OLD:%.+]] = hw.bitcast [[R:%.+]] :
  // CHECK-NEXT: [[R]] = llhd.combinational
  // CHECK: comb.extract [[OLD]] from 8
  %old = hw.bitcast %0 : (!hw.array<2xi8>) -> i16
  %0 = llhd.combinational -> !hw.array<2xi8> {
    %x = func.call @effect8(%a) : (i8) -> i8
    %hi = comb.extract %old from 8 : (i16) -> i8
    %v0 = comb.concat %hi, %x : i8, i8
    %arr0 = hw.bitcast %v0 : (i16) -> !hw.array<2xi8>
    cf.cond_br %b, ^bb1, ^bb2(%arr0 : !hw.array<2xi8>)
  ^bb1:
    %v1 = comb.concat %x, %a : i8, i8
    %arr1 = hw.bitcast %v1 : (i16) -> !hw.array<2xi8>
    cf.br ^bb2(%arr1 : !hw.array<2xi8>)
  ^bb2(%arr: !hw.array<2xi8>):
    llhd.yield %arr : !hw.array<2xi8>
  }
  hw.output %0 : !hw.array<2xi8>
}

// A read that decides a branch or reaches a side effect is live.
// CHECK-LABEL: hw.module @SelfReadIntoCondition(
hw.module @SelfReadIntoCondition(in %a: i8, out z: i8) {
  // CHECK-NEXT: [[OLD:%.+]] = comb.extract
  // CHECK: cf.cond_br [[OLD]]
  %old = comb.extract %0 from 0 : (i8) -> i1
  %0 = llhd.combinational -> i8 {
    %x = func.call @effect8(%a) : (i8) -> i8
    cf.cond_br %old, ^bb1, ^bb2
  ^bb1:
    llhd.yield %x : i8
  ^bb2:
    llhd.yield %a : i8
  }
  hw.output %0 : i8
}

// CHECK-LABEL: hw.module @SelfReadIntoEffect(
hw.module @SelfReadIntoEffect(in %a: i8, out z: i8) {
  // CHECK-NEXT: [[R:%.+]] = llhd.combinational
  // CHECK-NEXT: [[X:%.+]] = comb.xor [[R]], %a
  // CHECK-NEXT: func.call @effect8([[X]])
  %0 = llhd.combinational -> i8 {
    %y = comb.xor %0, %a : i8
    %x = func.call @effect8(%y) : (i8) -> i8
    llhd.yield %x : i8
  }
  hw.output %0 : i8
}

func.func private @effect8(%arg0: i8) -> i8
