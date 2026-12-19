// RUN: circt-opt %s --arc-infer-register-arrays --cse --canonicalize | FileCheck %s
// RUN: arcilator %s --register-arrays=4 --until-after=preproc | FileCheck %s --check-prefix=ARC

// Four words written by one port at index %idx and read through a mux tree.
// CHECK-LABEL: hw.module @OnePort
// CHECK-NEXT:    %r0 = seq.firmem 0, 1, undefined, port_order {register_names = ["r0", "r1", "r2", "r3"]} : <4 x 8>
// CHECK-NEXT:    seq.firmem.write_port %r0[%idx] = %data, clock %clk enable %en : <4 x 8>
// CHECK-NEXT:    [[RD:%.+]] = seq.firmem.read_port %r0[%ridx], clock %clk : <4 x 8>
// CHECK-NEXT:    hw.output [[RD]]
// The arcilator pipeline lowers the memory as any other.
// ARC-LABEL:     hw.module @OnePort
// ARC:           arc.memory <4 x i8, i2>
// ARC-NOT:       seq.compreg
// ARC-LABEL:     hw.module @TwoPorts
hw.module @OnePort(in %clk: !seq.clock, in %en: i1, in %idx: i2, in %data: i8, in %ridx: i2, out o: i8) {
  %c0 = hw.constant 0 : i2
  %c1 = hw.constant 1 : i2
  %c-2 = hw.constant -2 : i2
  %c-1 = hw.constant -1 : i2
  %s0 = comb.icmp eq %idx, %c0 : i2
  %s1 = comb.icmp eq %idx, %c1 : i2
  %s2 = comb.icmp eq %idx, %c-2 : i2
  %s3 = comb.icmp eq %idx, %c-1 : i2
  %w0 = comb.and %en, %s0 : i1
  %w1 = comb.and %en, %s1 : i1
  %w2 = comb.and %en, %s2 : i1
  %w3 = comb.and %en, %s3 : i1
  %n0 = comb.mux %w0, %data, %r0 : i8
  %n1 = comb.mux %w1, %data, %r1 : i8
  %n2 = comb.mux %w2, %data, %r2 : i8
  %n3 = comb.mux %w3, %data, %r3 : i8
  %r0 = seq.firreg %n0 clock %clk : i8
  %r1 = seq.firreg %n1 clock %clk : i8
  %r2 = seq.firreg %n2 clock %clk : i8
  %r3 = seq.firreg %n3 clock %clk : i8
  %b0 = comb.extract %ridx from 0 : (i2) -> i1
  %b1 = comb.extract %ridx from 1 : (i2) -> i1
  %m0 = comb.mux %b0, %r1, %r0 : i8
  %m1 = comb.mux %b0, %r3, %r2 : i8
  %m = comb.mux %b1, %m1, %m0 : i8
  hw.output %m : i8
}

// Two ports with priority (port b over port a): each port's data covers a
// write by the other port to the same word.
// CHECK-LABEL: hw.module @TwoPorts
// CHECK:         %r0 = seq.firmem 0, 1, undefined, port_order
// CHECK:         seq.firmem.write_port %r0[%ia] = {{%.+}}, clock %clk enable {{%.+}} : <4 x 8>
// CHECK:         seq.firmem.write_port %r0[%ib] = {{%.+}}, clock %clk enable {{%.+}} : <4 x 8>
// CHECK-NOT:     seq.firreg
hw.module @TwoPorts(in %clk: !seq.clock, in %ea: i1, in %ia: i2, in %da: i8, in %eb: i1, in %ib: i2, in %db: i8, out o0: i8, out o3: i8) {
  %c0 = hw.constant 0 : i2
  %c1 = hw.constant 1 : i2
  %c-2 = hw.constant -2 : i2
  %c-1 = hw.constant -1 : i2
  %a0 = comb.icmp eq %ia, %c0 : i2
  %a1 = comb.icmp eq %ia, %c1 : i2
  %a2 = comb.icmp eq %ia, %c-2 : i2
  %a3 = comb.icmp eq %ia, %c-1 : i2
  %b0 = comb.icmp eq %ib, %c0 : i2
  %b1 = comb.icmp eq %ib, %c1 : i2
  %b2 = comb.icmp eq %ib, %c-2 : i2
  %b3 = comb.icmp eq %ib, %c-1 : i2
  %wa0 = comb.and %ea, %a0 : i1
  %wa1 = comb.and %ea, %a1 : i1
  %wa2 = comb.and %ea, %a2 : i1
  %wa3 = comb.and %ea, %a3 : i1
  %wb0 = comb.and %eb, %b0 : i1
  %wb1 = comb.and %eb, %b1 : i1
  %wb2 = comb.and %eb, %b2 : i1
  %wb3 = comb.and %eb, %b3 : i1
  %x0 = comb.mux %wa0, %da, %r0 : i8
  %x1 = comb.mux %wa1, %da, %r1 : i8
  %x2 = comb.mux %wa2, %da, %r2 : i8
  %x3 = comb.mux %wa3, %da, %r3 : i8
  %n0 = comb.mux %wb0, %db, %x0 : i8
  %n1 = comb.mux %wb1, %db, %x1 : i8
  %n2 = comb.mux %wb2, %db, %x2 : i8
  %n3 = comb.mux %wb3, %db, %x3 : i8
  %r0 = seq.firreg %n0 clock %clk : i8
  %r1 = seq.firreg %n1 clock %clk : i8
  %r2 = seq.firreg %n2 clock %clk : i8
  %r3 = seq.firreg %n3 clock %clk : i8
  hw.output %r0, %r3 : i8, i8
}

// Single-bit set/clear forms: or(and(set, sel), r) and and(not(and(clr, sel)), ...).
// CHECK-LABEL: hw.module @SetClear
// CHECK:         seq.firmem 0, 1, undefined, port_order {{.+}} : <4 x 1>
// CHECK-COUNT-2: seq.firmem.write_port
// CHECK-NOT:     seq.firreg
hw.module @SetClear(in %clk: !seq.clock, in %set: i1, in %si: i2, in %clr: i1, in %ci: i2, out o: i1) {
  %true = hw.constant true
  %c0 = hw.constant 0 : i2
  %c1 = hw.constant 1 : i2
  %c-2 = hw.constant -2 : i2
  %c-1 = hw.constant -1 : i2
  %s0 = comb.icmp eq %si, %c0 : i2
  %s1 = comb.icmp eq %si, %c1 : i2
  %s2 = comb.icmp eq %si, %c-2 : i2
  %s3 = comb.icmp eq %si, %c-1 : i2
  %k0 = comb.icmp eq %ci, %c0 : i2
  %k1 = comb.icmp eq %ci, %c1 : i2
  %k2 = comb.icmp eq %ci, %c-2 : i2
  %k3 = comb.icmp eq %ci, %c-1 : i2
  %t0 = comb.and %set, %s0 : i1
  %t1 = comb.and %set, %s1 : i1
  %t2 = comb.and %set, %s2 : i1
  %t3 = comb.and %set, %s3 : i1
  %o0 = comb.or %t0, %r0 : i1
  %o1 = comb.or %t1, %r1 : i1
  %o2 = comb.or %t2, %r2 : i1
  %o3 = comb.or %t3, %r3 : i1
  %u0 = comb.and %clr, %k0 : i1
  %u1 = comb.and %clr, %k1 : i1
  %u2 = comb.and %clr, %k2 : i1
  %u3 = comb.and %clr, %k3 : i1
  %v0 = comb.xor %u0, %true : i1
  %v1 = comb.xor %u1, %true : i1
  %v2 = comb.xor %u2, %true : i1
  %v3 = comb.xor %u3, %true : i1
  %n0 = comb.and %v0, %o0 : i1
  %n1 = comb.and %v1, %o1 : i1
  %n2 = comb.and %v2, %o2 : i1
  %n3 = comb.and %v3, %o3 : i1
  %r0 = seq.firreg %n0 clock %clk : i1
  %r1 = seq.firreg %n1 clock %clk : i1
  %r2 = seq.firreg %n2 clock %clk : i1
  %r3 = seq.firreg %n3 clock %clk : i1
  %x = comb.xor %r0, %r1, %r2, %r3 : i1
  hw.output %x : i1
}

// Five words read through a mux tree padded with word 0 (indices 5-7 read
// word 0): the read clamps its address, and the write port is disabled for
// indices 5-7.
// CHECK-LABEL: hw.module @Padded
// CHECK-DAG:     [[MEM:%.+]] = seq.firmem 0, 1, undefined, port_order {{.+}} : <5 x 8>
// CHECK-DAG:     [[WLT:%.+]] = comb.icmp bin ult %idx, %c-3_i3
// CHECK-DAG:     [[WEN:%.+]] = comb.and bin %en, [[WLT]]
// CHECK-DAG:     seq.firmem.write_port [[MEM]][%idx] = %data, clock %clk enable [[WEN]]
// CHECK-DAG:     [[LT:%.+]] = comb.icmp bin ult %ridx, %c-3_i3
// CHECK-DAG:     [[A:%.+]] = comb.mux bin [[LT]], %ridx, %c0_i3
// CHECK-DAG:     [[RD:%.+]] = seq.firmem.read_port [[MEM]][[[A]]], clock %clk
// CHECK-DAG:     hw.output [[RD]]
hw.module @Padded(in %clk: !seq.clock, in %en: i1, in %idx: i3, in %data: i8, in %ridx: i3, out o: i8) {
  %c0 = hw.constant 0 : i3
  %c1 = hw.constant 1 : i3
  %c2 = hw.constant 2 : i3
  %c3 = hw.constant 3 : i3
  %c4 = hw.constant -4 : i3
  %s0 = comb.icmp eq %idx, %c0 : i3
  %s1 = comb.icmp eq %idx, %c1 : i3
  %s2 = comb.icmp eq %idx, %c2 : i3
  %s3 = comb.icmp eq %idx, %c3 : i3
  %s4 = comb.icmp eq %idx, %c4 : i3
  %w0 = comb.and %en, %s0 : i1
  %w1 = comb.and %en, %s1 : i1
  %w2 = comb.and %en, %s2 : i1
  %w3 = comb.and %en, %s3 : i1
  %w4 = comb.and %en, %s4 : i1
  %n0 = comb.mux %w0, %data, %r0 : i8
  %n1 = comb.mux %w1, %data, %r1 : i8
  %n2 = comb.mux %w2, %data, %r2 : i8
  %n3 = comb.mux %w3, %data, %r3 : i8
  %n4 = comb.mux %w4, %data, %r4 : i8
  %r0 = seq.firreg %n0 clock %clk : i8
  %r1 = seq.firreg %n1 clock %clk : i8
  %r2 = seq.firreg %n2 clock %clk : i8
  %r3 = seq.firreg %n3 clock %clk : i8
  %r4 = seq.firreg %n4 clock %clk : i8
  %b0 = comb.extract %ridx from 0 : (i3) -> i1
  %b1 = comb.extract %ridx from 1 : (i3) -> i1
  %b2 = comb.extract %ridx from 2 : (i3) -> i1
  %m01 = comb.mux %b0, %r1, %r0 : i8
  %m23 = comb.mux %b0, %r3, %r2 : i8
  %lo = comb.mux %b1, %m23, %m01 : i8
  %m45 = comb.mux %b0, %r0, %r4 : i8
  %hi = comb.mux %b1, %r0, %m45 : i8
  %m = comb.mux %b2, %hi, %lo : i8
  hw.output %m : i8
}

// Words that also change without a select (a per-word clear on %flush) stay
// registers.
// CHECK-LABEL: hw.module @PerWordUpdate
// CHECK-NOT:     seq.firmem
// CHECK-COUNT-4: seq.firreg
hw.module @PerWordUpdate(in %clk: !seq.clock, in %en: i1, in %idx: i2, in %flush: i1, out o: i1) {
  %true = hw.constant true
  %c0 = hw.constant 0 : i2
  %c1 = hw.constant 1 : i2
  %c-2 = hw.constant -2 : i2
  %c-1 = hw.constant -1 : i2
  %nf = comb.xor %flush, %true : i1
  %s0 = comb.icmp eq %idx, %c0 : i2
  %s1 = comb.icmp eq %idx, %c1 : i2
  %s2 = comb.icmp eq %idx, %c-2 : i2
  %s3 = comb.icmp eq %idx, %c-1 : i2
  %t0 = comb.and %en, %s0 : i1
  %t1 = comb.and %en, %s1 : i1
  %t2 = comb.and %en, %s2 : i1
  %t3 = comb.and %en, %s3 : i1
  %o0 = comb.or %t0, %r0 : i1
  %o1 = comb.or %t1, %r1 : i1
  %o2 = comb.or %t2, %r2 : i1
  %o3 = comb.or %t3, %r3 : i1
  %n0 = comb.and %nf, %o0 : i1
  %n1 = comb.and %nf, %o1 : i1
  %n2 = comb.and %nf, %o2 : i1
  %n3 = comb.and %nf, %o3 : i1
  %r0 = seq.firreg %n0 clock %clk : i1
  %r1 = seq.firreg %n1 clock %clk : i1
  %r2 = seq.firreg %n2 clock %clk : i1
  %r3 = seq.firreg %n3 clock %clk : i1
  %x = comb.xor %r0, %r1, %r2, %r3 : i1
  hw.output %x : i1
}

// A register with a reset is left alone, which leaves too few words.
// CHECK-LABEL: hw.module @Reset
// CHECK-NOT:     seq.firmem
hw.module @Reset(in %clk: !seq.clock, in %rst: i1, in %en: i1, in %idx: i2, in %data: i8, out o: i8) {
  %z = hw.constant 0 : i8
  %c0 = hw.constant 0 : i2
  %c1 = hw.constant 1 : i2
  %c-2 = hw.constant -2 : i2
  %c-1 = hw.constant -1 : i2
  %s0 = comb.icmp eq %idx, %c0 : i2
  %s1 = comb.icmp eq %idx, %c1 : i2
  %s2 = comb.icmp eq %idx, %c-2 : i2
  %s3 = comb.icmp eq %idx, %c-1 : i2
  %w0 = comb.and %en, %s0 : i1
  %w1 = comb.and %en, %s1 : i1
  %w2 = comb.and %en, %s2 : i1
  %w3 = comb.and %en, %s3 : i1
  %n0 = comb.mux %w0, %data, %r0 : i8
  %n1 = comb.mux %w1, %data, %r1 : i8
  %n2 = comb.mux %w2, %data, %r2 : i8
  %n3 = comb.mux %w3, %data, %r3 : i8
  %r0 = seq.firreg %n0 clock %clk reset sync %rst, %z : i8
  %r1 = seq.firreg %n1 clock %clk : i8
  %r2 = seq.firreg %n2 clock %clk : i8
  %r3 = seq.firreg %n3 clock %clk : i8
  %x = comb.xor %r0, %r1, %r2, %r3 : i8
  hw.output %x : i8
}
