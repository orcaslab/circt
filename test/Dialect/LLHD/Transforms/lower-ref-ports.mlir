// RUN: circt-opt --llhd-lower-ref-ports %s | FileCheck %s

// A reference port that is only probed becomes an input; one that is only
// driven becomes an output. Forwarding through an intermediate module is
// lowered all the way up to the module declaring the signals.

// CHECK-LABEL: hw.module private @Leaf
// CHECK-SAME: in %a : i8
// CHECK-SAME: out b : i8
// CHECK-NOT: llhd.
// CHECK: [[SUM:%.+]] = comb.add %a, %a
// CHECK: hw.output [[SUM]]
hw.module private @Leaf(in %a : !llhd.ref<i8>, in %b : !llhd.ref<i8>) {
  %0 = llhd.prb %a : i8
  %1 = comb.add %0, %0 : i8
  llhd.assign %b, %1 : i8
}

// CHECK-LABEL: hw.module private @Mid
// CHECK-SAME: in %a : i8
// CHECK-SAME: out b : i8
// CHECK: %leaf.b = hw.instance "leaf" @Leaf(a: %a: i8) -> (b: i8)
// CHECK: hw.output %leaf.b
hw.module private @Mid(in %a : !llhd.ref<i8>, in %b : !llhd.ref<i8>) {
  hw.instance "leaf" @Leaf(a: %a: !llhd.ref<i8>, b: %b: !llhd.ref<i8>) -> ()
}

// CHECK-LABEL: hw.module @Top
// CHECK: [[P:%.+]] = llhd.prb %x
// CHECK: %mid.b = hw.instance "mid" @Mid(a: [[P]]: i8) -> (b: i8)
// CHECK: llhd.assign %y, %mid.b
hw.module @Top(in %v : i8, out r : i8) {
  %c0 = hw.constant 0 : i8
  %x = llhd.sig %c0 : <i8>
  %y = llhd.sig %c0 : <i8>
  llhd.assign %x, %v : i8
  hw.instance "mid" @Mid(a: %x: !llhd.ref<i8>, b: %y: !llhd.ref<i8>) -> ()
  %r = llhd.prb %y : i8
  hw.output %r : i8
}

// A port probed and driven once becomes an input for the probed value and an
// output for the driven one. The instance probes the signal into the input and
// drives it from the output, with the drive's delay.
// CHECK-LABEL: hw.module private @ReadWrite(in %a_in : i8, out a : i8)
// CHECK-NEXT: hw.output %a_in : i8
hw.module private @ReadWrite(in %a : !llhd.ref<i8>) {
  %0 = llhd.prb %a : i8
  llhd.assign %a, %0 : i8
}
// CHECK-LABEL: hw.module @UseReadWrite
// CHECK: %x = llhd.sig
// CHECK: [[P:%.+]] = llhd.prb %x : i8
// CHECK: [[A:%.+]] = hw.instance "rw" @ReadWrite(a_in: [[P]]: i8) -> (a: i8)
// CHECK: llhd.assign %x, [[A]] : i8
hw.module @UseReadWrite() {
  %c0 = hw.constant 0 : i8
  %x = llhd.sig %c0 : <i8>
  hw.instance "rw" @ReadWrite(a: %x: !llhd.ref<i8>) -> ()
}

// An unused reference port becomes a value input.
// CHECK-LABEL: hw.module private @Unused(in %a : i8)
hw.module private @Unused(in %a : !llhd.ref<i8>) {
}
// CHECK-LABEL: hw.module @UseUnused
// CHECK: [[P:%.+]] = llhd.prb %x : i8
// CHECK: hw.instance "u" @Unused(a: [[P]]: i8) -> ()
hw.module @UseUnused() {
  %c0 = hw.constant 0 : i8
  %x = llhd.sig %c0 : <i8>
  hw.instance "u" @Unused(a: %x: !llhd.ref<i8>) -> ()
}

// A module that drives disjoint constant slices of a port (the bits it owns,
// others driving the rest) gets one output per slice; each instance drives the
// same slice of its signal.
// CHECK-LABEL: hw.module private @Slices(in %v : i2, in %w : i1, out p_0 : i2, out p_5 : i1)
// CHECK-NEXT: hw.output %v, %w : i2, i1
hw.module private @Slices(in %p : !llhd.ref<i8>, in %v : i2, in %w : i1) {
  %c0 = hw.constant 0 : i3
  %c5 = hw.constant 5 : i3
  %0 = llhd.sig.extract %p from %c0 : <i8> -> <i2>
  llhd.assign %0, %v : i2
  %1 = llhd.sig.extract %p from %c5 : <i8> -> <i1>
  llhd.assign %1, %w : i1
}
// CHECK-LABEL: hw.module @UseSlices
// CHECK: [[S0:%.+]] = llhd.sig.extract %x from {{%.+}} : <i8> -> <i2>
// CHECK: [[S5:%.+]] = llhd.sig.extract %x from {{%.+}} : <i8> -> <i1>
// CHECK: %s.p_0, %s.p_5 = hw.instance "s" @Slices(v: %v: i2, w: %w: i1) -> (p_0: i2, p_5: i1)
// CHECK: llhd.assign [[S0]], %s.p_0
// CHECK: llhd.assign [[S5]], %s.p_5
hw.module @UseSlices(in %v : i2, in %w : i1) {
  %c0 = hw.constant 0 : i8
  %x = llhd.sig %c0 : <i8>
  hw.instance "s" @Slices(p: %x: !llhd.ref<i8>, v: %v: i2, w: %w: i1) -> ()
}

// Struct fields work the same way.
// CHECK-LABEL: hw.module private @FieldSlice(in %v : i4, out p_b : i4)
hw.module private @FieldSlice(in %p : !llhd.ref<!hw.struct<a: i4, b: i4>>, in %v : i4) {
  %0 = llhd.sig.struct_extract %p["b"] : <!hw.struct<a: i4, b: i4>>
  llhd.assign %0, %v : i4
}
// CHECK-LABEL: hw.module @UseFieldSlice
// CHECK: [[B:%.+]] = llhd.sig.struct_extract %x["b"] : <!hw.struct<a: i4, b: i4>>
// CHECK: %f.p_b = hw.instance "f" @FieldSlice(v: %v: i4) -> (p_b: i4)
// CHECK: llhd.assign [[B]], %f.p_b
hw.module @UseFieldSlice(in %v : i4) {
  %c0 = hw.constant 0 : i8
  %0 = hw.bitcast %c0 : (i8) -> !hw.struct<a: i4, b: i4>
  %x = llhd.sig %0 : <!hw.struct<a: i4, b: i4>>
  hw.instance "f" @FieldSlice(p: %x: !llhd.ref<!hw.struct<a: i4, b: i4>>, v: %v: i4) -> ()
}

// Overlapping slices keep the reference port.
// CHECK-LABEL: hw.module private @OverlappingSlices(in %p : !llhd.ref<i8>
hw.module private @OverlappingSlices(in %p : !llhd.ref<i8>, in %v : i2) {
  %c0 = hw.constant 0 : i3
  %c1 = hw.constant 1 : i3
  %0 = llhd.sig.extract %p from %c0 : <i8> -> <i2>
  llhd.assign %0, %v : i2
  %1 = llhd.sig.extract %p from %c1 : <i8> -> <i2>
  llhd.assign %1, %v : i2
}
hw.module @UseOverlappingSlices(in %v : i2) {
  %c0 = hw.constant 0 : i8
  %x = llhd.sig %c0 : <i8>
  hw.instance "o" @OverlappingSlices(p: %x: !llhd.ref<i8>, v: %v: i2) -> ()
}

// A drive inside a process happens under the process's control flow; the port
// stays a reference.
// CHECK-LABEL: hw.module private @DriveInProcess(in %p : !llhd.ref<i8>
hw.module private @DriveInProcess(in %p : !llhd.ref<i8>, in %v : i8) {
  llhd.process {
    llhd.assign %p, %v : i8
    llhd.halt
  }
}
hw.module @UseDriveInProcess(in %v : i8) {
  %c0 = hw.constant 0 : i8
  %x = llhd.sig %c0 : <i8>
  hw.instance "d" @DriveInProcess(p: %x: !llhd.ref<i8>, v: %v: i8) -> ()
}

// A lowered port is no reference anymore and loses its `llhd.noalias` mark.
// CHECK-LABEL: hw.module private @NoAliasMark(in %a : i8, in %b_in : i8, out b : i8)
hw.module private @NoAliasMark(in %a : !llhd.ref<i8> {llhd.noalias}, in %b : !llhd.ref<i8> {llhd.noalias}) {
  %0 = llhd.prb %a : i8
  %1 = llhd.prb %b : i8
  %2 = comb.add %0, %1 : i8
  llhd.assign %b, %2 : i8
}
hw.module @UseNoAliasMark() {
  %c0 = hw.constant 0 : i8
  %x = llhd.sig %c0 : <i8>
  %y = llhd.sig %c0 : <i8>
  hw.instance "n" @NoAliasMark(a: %x: !llhd.ref<i8>, b: %y: !llhd.ref<i8>) -> ()
}

// Port attributes stay with their ports when the module is retyped, also when
// an output comes before the inputs.
// CHECK-LABEL: hw.module private @InterleavedPortAttrs(out o : i8 {hw.test = "o"}, in %r : i8, in %x : i8 {hw.test = "x"})
hw.module private @InterleavedPortAttrs(out o : i8 {hw.test = "o"}, in %r : !llhd.ref<i8>, in %x : i8 {hw.test = "x"}) {
  %0 = llhd.prb %r : i8
  hw.output %0 : i8
}
hw.module @UseInterleavedPortAttrs(in %v : i8, out o : i8) {
  %c0 = hw.constant 0 : i8
  %a = llhd.sig %c0 : <i8>
  %o = hw.instance "m" @InterleavedPortAttrs(r: %a: !llhd.ref<i8>, x: %v: i8) -> (o: i8)
  hw.output %o : i8
}

// An `inout` net port is lowered the same way: one only probed becomes an
// input, read from the parent's net; one assigned in slices becomes an output
// per slice, assigned to the parent's net at the instance.

// CHECK-LABEL: hw.module private @NetLeaf
// CHECK-SAME: in %bus : i8
// CHECK-SAME: out w_0 : i4
// CHECK-SAME: out w_4 : i4
// CHECK-NOT: llhd.
// CHECK: hw.output %bus,
hw.module private @NetLeaf(in %bus : !llhd.net<i8>, in %w : !llhd.net<i8>, out o : i8) {
  %c0_i3 = hw.constant 0 : i3
  %c4_i3 = hw.constant 4 : i3
  %0 = llhd.prb_net %bus : i8
  %1 = comb.extract %0 from 0 : (i8) -> i4
  %2 = comb.extract %0 from 4 : (i8) -> i4
  %w0 = llhd.net.extract %w from %c0_i3 : <i8> -> <i4>
  %w4 = llhd.net.extract %w from %c4_i3 : <i8> -> <i4>
  llhd.assign_net %w0, %2 : i4
  llhd.assign_net %w4, %1 : i4
  hw.output %0 : i8
}

// CHECK-LABEL: hw.module @NetTop
// CHECK: [[W0:%.+]] = llhd.net.extract %w from
// CHECK: [[W4:%.+]] = llhd.net.extract %w from
// CHECK: [[P:%.+]] = llhd.prb_net %bus
// CHECK: %leaf.o, %leaf.w_0, %leaf.w_4 = hw.instance "leaf" @NetLeaf(bus: [[P]]: i8) -> (o: i8, w_0: i4, w_4: i4)
// CHECK-NEXT: llhd.assign_net [[W0]], %leaf.w_0 : i4
// CHECK-NEXT: llhd.assign_net [[W4]], %leaf.w_4 : i4
hw.module @NetTop(in %v : i8, out o : i8, out r : i8) {
  %bus = llhd.net wire : <i8>
  %w = llhd.net wire : <i8>
  llhd.assign_net %bus, %v : i8
  %leaf.o = hw.instance "leaf" @NetLeaf(bus: %bus: !llhd.net<i8>, w: %w: !llhd.net<i8>) -> (o: i8)
  %r = llhd.prb_net %w : i8
  hw.output %leaf.o, %r : i8, i8
}
