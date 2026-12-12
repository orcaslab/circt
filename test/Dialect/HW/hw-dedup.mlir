// RUN: circt-opt --hw-dedup %s | FileCheck %s
// RUN: circt-opt --hw-dedup=hoist-logic-constants %s | FileCheck %s --check-prefix=LOGIC
// RUN: circt-opt --hw-dedup=hoist-debug-constants=false %s | FileCheck %s --check-prefix=EXACT

// Identical modules are merged.
// CHECK-LABEL: hw.module private @Exact(
// CHECK-NOT: hw.module private @Exact_0
hw.module private @Exact(in %a : i4, out y : i4) {
  %c1_i4 = hw.constant 1 : i4
  %0 = comb.add %a, %c1_i4 : i4
  hw.output %0 : i4
}
hw.module private @Exact_0(in %a : i4, out y : i4) {
  %c1_i4 = hw.constant 1 : i4
  %0 = comb.add %a, %c1_i4 : i4
  hw.output %0 : i4
}

// A constant that feeds logic stays, unless asked otherwise.
// CHECK-LABEL: hw.module private @Logic(in %a : i4, out y : i4)
// CHECK-LABEL: hw.module private @Logic_0(in %a : i4, out y : i4)
// LOGIC-LABEL: hw.module private @Logic(in %a : i4, in %dedup_const : i4, out y : i4)
// LOGIC-NEXT:    comb.sub %a, %dedup_const : i4
// LOGIC-NOT:   hw.module private @Logic_0
hw.module private @Logic(in %a : i4, out y : i4) {
  %c1_i4 = hw.constant 1 : i4
  %0 = comb.sub %a, %c1_i4 : i4
  hw.output %0 : i4
}
hw.module private @Logic_0(in %a : i4, out y : i4) {
  %c2_i4 = hw.constant 2 : i4
  %0 = comb.sub %a, %c2_i4 : i4
  hw.output %0 : i4
}

// A string only printed becomes a port.
// CHECK-LABEL: hw.module private @Print(in %clk : !seq.clock, in %en : i1, in %dedup_const : !sim.dstring)
// CHECK-NEXT:    [[LIT:%.+]] = sim.fmt.literal "error in "
// CHECK-NEXT:    [[STR:%.+]] = sim.fmt.string %dedup_const
// CHECK-NEXT:    [[MSG:%.+]] = sim.fmt.concat ([[LIT]], [[STR]])
// CHECK-NEXT:    sim.print [[MSG]] on %clk if %en
// CHECK-NOT:   hw.module private @Print_0
// EXACT-LABEL: hw.module private @Print(in %clk : !seq.clock, in %en : i1)
// EXACT-LABEL: hw.module private @Print_0(in %clk : !seq.clock, in %en : i1)
hw.module private @Print(in %clk : !seq.clock, in %en : i1) {
  %0 = sim.fmt.literal "error in "
  %1 = sim.string.literal "core0"
  %2 = sim.fmt.string %1 : !sim.dstring
  %3 = sim.fmt.concat (%0, %2)
  sim.print %3 on %clk if %en
}
hw.module private @Print_0(in %clk : !seq.clock, in %en : i1) {
  %0 = sim.fmt.literal "error in "
  %1 = sim.string.literal "core1"
  %2 = sim.fmt.string %1 : !sim.dstring
  %3 = sim.fmt.concat (%0, %2)
  sim.print %3 on %clk if %en
}

// A constant used by logic and, after CSE, by a print in one module, and only
// by the print in the other with another value: only the print's use becomes a
// port.
// CHECK-LABEL: hw.module private @Shared(in %clk : !seq.clock, in %a : i8, in %dedup_const : i8, out y : i8)
// CHECK-NEXT:    %c0_i8 = hw.constant 0 : i8
// CHECK-NEXT:    %true = hw.constant true
// CHECK-NEXT:    [[X:%.+]] = comb.xor %a, %c0_i8 : i8
// CHECK-NEXT:    [[F:%.+]] = sim.fmt.dec %dedup_const : i8
// CHECK-NEXT:    sim.print [[F]] on %clk if %true
// CHECK-NOT:   hw.module private @Shared_0
hw.module private @Shared(in %clk : !seq.clock, in %a : i8, out y : i8) {
  %c0_i8 = hw.constant 0 : i8
  %true = hw.constant true
  %0 = comb.xor %a, %c0_i8 : i8
  %1 = sim.fmt.dec %c0_i8 : i8
  sim.print %1 on %clk if %true
  hw.output %0 : i8
}
hw.module private @Shared_0(in %clk : !seq.clock, in %a : i8, out y : i8) {
  %c0_i8 = hw.constant 0 : i8
  %c1_i8 = hw.constant 1 : i8
  %true = hw.constant true
  %0 = comb.xor %a, %c0_i8 : i8
  %1 = sim.fmt.dec %c1_i8 : i8
  sim.print %1 on %clk if %true
  hw.output %0 : i8
}

// A constant in the condition of an assertion, or in a process that only
// prints, does not feed logic.
// CHECK-LABEL: hw.module private @Check(in %a : i4, in %dedup_const : i4, in %dedup_const_0 : !sim.fstring)
// CHECK:         comb.icmp ult %a, %dedup_const : i4
// CHECK:         llhd.process {
// CHECK:           sim.proc.print %dedup_const_0
// CHECK-NOT:   hw.module private @Check_0
hw.module private @Check(in %a : i4) {
  %c4_i4 = hw.constant 4 : i4
  %0 = comb.icmp ult %a, %c4_i4 : i4
  verif.assert %0 : i1
  %1 = sim.fmt.literal "bank 0"
  llhd.process {
    %2 = comb.icmp eq %a, %c4_i4 : i4
    cf.cond_br %2, ^bb1, ^bb2
  ^bb1:
    sim.proc.print %1
    cf.br ^bb2
  ^bb2:
    llhd.halt
  }
}
hw.module private @Check_0(in %a : i4) {
  %c5_i4 = hw.constant 5 : i4
  %0 = comb.icmp ult %a, %c5_i4 : i4
  verif.assert %0 : i1
  %1 = sim.fmt.literal "bank 1"
  llhd.process {
    %2 = comb.icmp eq %a, %c5_i4 : i4
    cf.cond_br %2, ^bb1, ^bb2
  ^bb1:
    sim.proc.print %1
    cf.br ^bb2
  ^bb2:
    llhd.halt
  }
}

// A constant that decides what a process drives feeds logic.
// CHECK-LABEL: hw.module private @Drive(
// CHECK-LABEL: hw.module private @Drive_0(
hw.module private @Drive(in %a : i4, out y : i1) {
  %c4_i4 = hw.constant 4 : i4
  %true = hw.constant true
  %false = hw.constant false
  %t = llhd.constant_time <0ns, 1d>
  %s = llhd.sig %false : <i1>
  llhd.process {
    %0 = comb.icmp eq %a, %c4_i4 : i4
    cf.cond_br %0, ^bb1, ^bb2
  ^bb1:
    llhd.drv %s, %true after %t : i1
    cf.br ^bb2
  ^bb2:
    llhd.halt
  }
  %1 = llhd.prb %s : i1
  hw.output %1 : i1
}
hw.module private @Drive_0(in %a : i4, out y : i1) {
  %c5_i4 = hw.constant 5 : i4
  %true = hw.constant true
  %false = hw.constant false
  %t = llhd.constant_time <0ns, 1d>
  %s = llhd.sig %false : <i1>
  llhd.process {
    %0 = comb.icmp eq %a, %c5_i4 : i4
    cf.cond_br %0, ^bb1, ^bb2
  ^bb1:
    llhd.drv %s, %true after %t : i1
    cf.br ^bb2
  ^bb2:
    llhd.halt
  }
  %1 = llhd.prb %s : i1
  hw.output %1 : i1
}

// A constant operand that canonicalization dropped because it was the identity
// element (`x ^ 0`) matches a constant operand of the other module.
// CHECK-LABEL: hw.module private @Hash(in %clk : !seq.clock, in %a : i4, in %b : i4, in %dedup_const : i4)
// CHECK-NEXT:    %true = hw.constant true
// CHECK-NEXT:    [[H:%.+]] = comb.xor %a, %b, %dedup_const : i4
// CHECK-NOT:   hw.module private @Hash_0
hw.module private @Hash(in %clk : !seq.clock, in %a : i4, in %b : i4) {
  %true = hw.constant true
  %0 = comb.xor %a, %b : i4
  %1 = sim.fmt.hex %0, isUpper false : i4
  sim.print %1 on %clk if %true
}
hw.module private @Hash_0(in %clk : !seq.clock, in %a : i4, in %b : i4) {
  %true = hw.constant true
  %c1_i4 = hw.constant 1 : i4
  %0 = comb.xor %a, %b, %c1_i4 : i4
  %1 = sim.fmt.hex %0, isUpper false : i4
  sim.print %1 on %clk if %true
}

// Parents of merged modules merge in turn: the child's port is debug-only, so
// the constants passed to it become ports of the parent.
// CHECK-LABEL: hw.module private @Parent(in %clk : !seq.clock, in %en : i1, in %dedup_const : !sim.dstring)
// CHECK-NEXT:    hw.instance "print" @Print(clk: %clk: !seq.clock, en: %en: i1, dedup_const: %dedup_const: !sim.dstring) -> ()
// CHECK-NOT:   hw.module private @Parent_0
hw.module private @Parent(in %clk : !seq.clock, in %en : i1) {
  hw.instance "print" @Print(clk: %clk: !seq.clock, en: %en: i1) -> ()
}
hw.module private @Parent_0(in %clk : !seq.clock, in %en : i1) {
  hw.instance "print" @Print_0(clk: %clk: !seq.clock, en: %en: i1) -> ()
}

// Modules with different port names are not merged.
// CHECK-LABEL: hw.module private @Names(in %a : i1, out y : i1)
// CHECK-LABEL: hw.module private @Names_0(in %b : i1, out y : i1)
hw.module private @Names(in %a : i1, out y : i1) {
  hw.output %a : i1
}
hw.module private @Names_0(in %b : i1, out y : i1) {
  hw.output %b : i1
}

// Public modules, modules with parameters, and modules referenced other than
// by an instance are left alone.
// CHECK-LABEL: hw.module @Public(
// CHECK-LABEL: hw.module @Public_0(
// CHECK-LABEL: hw.module private @Param<
// CHECK-LABEL: hw.module private @Param_0<
// CHECK-LABEL: hw.module private @Pinned(
// CHECK-LABEL: hw.module private @Pinned_0(
hw.module @Public(in %a : i1, out y : i1) {
  hw.output %a : i1
}
hw.module @Public_0(in %a : i1, out y : i1) {
  hw.output %a : i1
}
hw.module private @Param<W: i32>(in %a : i1, out y : i1) {
  hw.output %a : i1
}
hw.module private @Param_0<W: i32>(in %a : i1, out y : i1) {
  hw.output %a : i1
}
hw.hierpath private @path [@Top::@pinned, @Pinned::@w]
hw.module private @Pinned(in %a : i1, out y : i1) {
  %w = hw.wire %a sym @w : i1
  hw.output %w : i1
}
hw.module private @Pinned_0(in %a : i1, out y : i1) {
  %w = hw.wire %a sym @w : i1
  hw.output %w : i1
}

// Identical declarations are merged and their uses redirected.
// CHECK-LABEL: sim.func.dpi private @dpi(
// CHECK-NOT:   sim.func.dpi private @dpi_0(
sim.func.dpi private @dpi(in %a : i32, out b : i32) attributes {verilogName = "dpi_c"}
sim.func.dpi private @dpi_0(in %a : i32, out b : i32) attributes {verilogName = "dpi_c"}
// CHECK-LABEL: hw.module private @Call(
// CHECK:         sim.func.dpi.call @dpi(%a)
// CHECK-NOT:   hw.module private @Call_0
hw.module private @Call(in %clk : !seq.clock, in %a : i32, out b : i32) {
  %0 = sim.func.dpi.call @dpi(%a) clock %clk : (i32) -> i32
  hw.output %0 : i32
}
hw.module private @Call_0(in %clk : !seq.clock, in %a : i32, out b : i32) {
  %0 = sim.func.dpi.call @dpi_0(%a) clock %clk : (i32) -> i32
  hw.output %0 : i32
}

// CHECK-LABEL: hw.module @Top(
// CHECK:         hw.instance "e0" @Exact(
// CHECK-NEXT:    hw.instance "e1" @Exact(
// CHECK-NEXT:    hw.instance "l0" @Logic(
// CHECK-NEXT:    hw.instance "l1" @Logic_0(
// CHECK-NEXT:    [[P0:%.+]] = sim.string.literal "core0"
// CHECK-NEXT:    hw.instance "p0" @Print(clk: %clk: !seq.clock, en: %en: i1, dedup_const: [[P0]]: !sim.dstring) -> ()
// CHECK-NEXT:    [[P1:%.+]] = sim.string.literal "core1"
// CHECK-NEXT:    hw.instance "p1" @Print(clk: %clk: !seq.clock, en: %en: i1, dedup_const: [[P1]]: !sim.dstring) -> ()
// CHECK-NEXT:    [[S0:%.+]] = hw.constant 0 : i8
// CHECK-NEXT:    hw.instance "s0" @Shared({{.+}}, dedup_const: [[S0]]: i8)
// CHECK-NEXT:    [[S1:%.+]] = hw.constant 1 : i8
// CHECK-NEXT:    hw.instance "s1" @Shared({{.+}}, dedup_const: [[S1]]: i8)
// CHECK-NEXT:    hw.constant 4 : i4
// CHECK-NEXT:    sim.fmt.literal "bank 0"
// CHECK-NEXT:    hw.instance "c0" @Check(
// CHECK-NEXT:    hw.constant 5 : i4
// CHECK-NEXT:    sim.fmt.literal "bank 1"
// CHECK-NEXT:    hw.instance "c1" @Check(
// CHECK-NEXT:    hw.instance "d0" @Drive(
// CHECK-NEXT:    hw.instance "d1" @Drive_0(
// CHECK-NEXT:    [[H0:%.+]] = hw.constant 0 : i4
// CHECK-NEXT:    hw.instance "h0" @Hash({{.+}}, dedup_const: [[H0]]: i4)
// CHECK-NEXT:    [[H1:%.+]] = hw.constant 1 : i4
// CHECK-NEXT:    hw.instance "h1" @Hash({{.+}}, dedup_const: [[H1]]: i4)
// CHECK-NEXT:    [[Q0:%.+]] = sim.string.literal "core0"
// CHECK-NEXT:    hw.instance "q0" @Parent(clk: %clk: !seq.clock, en: %en: i1, dedup_const: [[Q0]]: !sim.dstring) -> ()
// CHECK-NEXT:    [[Q1:%.+]] = sim.string.literal "core1"
// CHECK-NEXT:    hw.instance "q1" @Parent(clk: %clk: !seq.clock, en: %en: i1, dedup_const: [[Q1]]: !sim.dstring) -> ()
// CHECK:         hw.instance "k0" @Call(
// CHECK-NEXT:    hw.instance "k1" @Call(
hw.module @Top(in %clk : !seq.clock, in %en : i1, in %a : i4, in %b : i4, in %x : i8, in %w : i32) {
  %e0.y = hw.instance "e0" @Exact(a: %a: i4) -> (y: i4)
  %e1.y = hw.instance "e1" @Exact_0(a: %a: i4) -> (y: i4)
  %l0.y = hw.instance "l0" @Logic(a: %a: i4) -> (y: i4)
  %l1.y = hw.instance "l1" @Logic_0(a: %a: i4) -> (y: i4)
  hw.instance "p0" @Print(clk: %clk: !seq.clock, en: %en: i1) -> ()
  hw.instance "p1" @Print_0(clk: %clk: !seq.clock, en: %en: i1) -> ()
  %s0.y = hw.instance "s0" @Shared(clk: %clk: !seq.clock, a: %x: i8) -> (y: i8)
  %s1.y = hw.instance "s1" @Shared_0(clk: %clk: !seq.clock, a: %x: i8) -> (y: i8)
  hw.instance "c0" @Check(a: %a: i4) -> ()
  hw.instance "c1" @Check_0(a: %a: i4) -> ()
  %d0.y = hw.instance "d0" @Drive(a: %a: i4) -> (y: i1)
  %d1.y = hw.instance "d1" @Drive_0(a: %a: i4) -> (y: i1)
  hw.instance "h0" @Hash(clk: %clk: !seq.clock, a: %a: i4, b: %b: i4) -> ()
  hw.instance "h1" @Hash_0(clk: %clk: !seq.clock, a: %a: i4, b: %b: i4) -> ()
  hw.instance "q0" @Parent(clk: %clk: !seq.clock, en: %en: i1) -> ()
  hw.instance "q1" @Parent_0(clk: %clk: !seq.clock, en: %en: i1) -> ()
  %n0.y = hw.instance "n0" @Names(a: %en: i1) -> (y: i1)
  %n1.y = hw.instance "n1" @Names_0(b: %en: i1) -> (y: i1)
  %r0.y = hw.instance "r0" @Param<W: i32 = 1>(a: %en: i1) -> (y: i1)
  %r1.y = hw.instance "r1" @Param_0<W: i32 = 1>(a: %en: i1) -> (y: i1)
  %i0.y = hw.instance "i0" @Pinned(a: %en: i1) -> (y: i1)
  %i1.y = hw.instance "pinned" sym @pinned @Pinned_0(a: %en: i1) -> (y: i1)
  %k0.b = hw.instance "k0" @Call(clk: %clk: !seq.clock, a: %w: i32) -> (b: i32)
  %k1.b = hw.instance "k1" @Call_0(clk: %clk: !seq.clock, a: %w: i32) -> (b: i32)
}
