// RUN: circt-opt --llhd-lower-global-signals --split-input-file --verify-diagnostics %s | FileCheck %s

// The root declares the signal with the global's initial value; every module
// on the way to a user receives it as a reference input, appended after its
// other inputs.

// CHECK-NOT: llhd.global_signal
llhd.global_signal @Flag : i1 init {
  %true = hw.constant true
  llhd.yield %true : i1
}

// CHECK-LABEL: hw.module private @Reader(in %a : i8, in %Flag : !llhd.ref<i1>)
// CHECK-NEXT: llhd.process
// CHECK-NEXT: llhd.prb %Flag : i1
hw.module private @Reader(in %a : i8) {
  llhd.process {
    %0 = llhd.get_global_signal @Flag : <i1>
    %1 = llhd.prb %0 : i1
    llhd.halt
  }
}

// CHECK-LABEL: hw.module private @Mid(in %Flag : !llhd.ref<i1>)
// CHECK: hw.instance "r0" @Reader(a: %c0_i8: i8, Flag: %Flag: !llhd.ref<i1>) -> ()
// CHECK: hw.instance "r1" @Reader(a: %c1_i8: i8, Flag: %Flag: !llhd.ref<i1>) -> ()
hw.module private @Mid() {
  %c0_i8 = hw.constant 0 : i8
  %c1_i8 = hw.constant 1 : i8
  hw.instance "r0" @Reader(a: %c0_i8: i8) -> ()
  hw.instance "r1" @Reader(a: %c1_i8: i8) -> ()
}

// A module that uses no global keeps its ports.
// CHECK-LABEL: hw.module private @Other()
hw.module private @Other() {}

// CHECK-LABEL: hw.module @Top
// CHECK-NEXT: [[INIT:%.+]] = hw.constant true
// CHECK-NEXT: %Flag = llhd.sig [[INIT]] : <i1>
// CHECK: llhd.drv %Flag, %false after
// CHECK: hw.instance "mid" @Mid(Flag: %Flag: !llhd.ref<i1>) -> ()
// CHECK: hw.instance "other" @Other() -> ()
hw.module @Top() {
  llhd.process {
    %false = hw.constant false
    %t = llhd.constant_time <0ns, 1d>
    %0 = llhd.get_global_signal @Flag : <i1>
    llhd.drv %0, %false after %t : i1
    llhd.halt
  }
  hw.instance "mid" @Mid() -> ()
  hw.instance "other" @Other() -> ()
}

// -----

// A global without an initial value starts at zero.
llhd.global_signal @Count : i4

// CHECK-LABEL: hw.module @Top
// CHECK-NEXT: [[ZERO:%.+]] = hw.constant 0 : i4
// CHECK-NEXT: %Count = llhd.sig [[ZERO]] : <i4>
// CHECK-NEXT: llhd.prb %Count
hw.module @Top(out c : i4) {
  %0 = llhd.get_global_signal @Count : <i4>
  %1 = llhd.prb %0 : i4
  hw.output %1 : i4
}

// -----

// Users under two root modules would need one signal shared by both: the
// global is left as it is.
// expected-warning @below {{global signal not lowered: used under two root modules}}
llhd.global_signal @Shared : i1

// CHECK: llhd.get_global_signal @Shared
hw.module @A() {
  %0 = llhd.get_global_signal @Shared : <i1>
}
// CHECK: llhd.get_global_signal @Shared
hw.module @B() {
  %0 = llhd.get_global_signal @Shared : <i1>
}
