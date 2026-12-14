// RUN: circt-opt %s --seq-reg-of-vec-to-mem | FileCheck %s

// CHECK-LABEL: hw.module private @complex_mem
hw.module private @complex_mem(in %CLK : i1, in %D : i46, in %ADR : i13, in %WE : i1, in %ME : i1, out Q : i46) {
    %true = hw.constant true
    %c0_i46 = hw.constant 0 : i46
    %0 = comb.xor %WE, %true : i1
    %1 = comb.and %ME, %0 : i1
    %2 = hw.array_get %mem_core[%ADR] : !hw.array<8192xi46>, i13
    %3 = comb.xor %1, %true : i1
    %4 = comb.mux %3, %c0_i46, %2 : i46
    %5 = seq.to_clock %CLK
    %6 = comb.mux %1, %4, %Q_int : i46
    %Q_int = seq.firreg %6 clock %5 : i46
    // NOTE: The transformation cannot identify the memory read enable signal.
    %7 = comb.and %ME, %WE : i1
    %8 = hw.array_inject %mem_core[%ADR], %D : !hw.array<8192xi46>, i13
    %9 = comb.mux %7, %8, %mem_core : !hw.array<8192xi46>
    %mem_core = seq.firreg %9 clock %5 : !hw.array<8192xi46>
    hw.output %Q_int : i46
}

// CHECK: %[[clock:.+]] = seq.to_clock %CLK
// CHECK: %[[V6:.+]] = comb.and %ME, %WE : i1
// CHECK: %mem_core = seq.firmem 0, 1, undefined, undefined : <8192 x 46, mask 1>
// CHECK: %[[READ:.+]] = seq.firmem.read_port %mem_core[%ADR], clock %[[clock]] enable %true
// CHECK: seq.firmem.write_port %mem_core[%ADR] = %D, clock %[[clock]] enable %[[V6]]
// CHECK-NOT: seq.firreg %{{.*}} : !hw.array<8192xi46>
// CHECK-NOT: hw.array_get
// CHECK-NOT: hw.array_inject

// Simple test case
// CHECK-LABEL: hw.module @simple_mem
hw.module @simple_mem(in %clk : i1, in %addr : i2, in %data : i8, in %we : i1, out out : i8) {
    %clock = seq.to_clock %clk
    %true = hw.constant true
    %read = hw.array_get %mem[%addr] : !hw.array<4xi8>, i2
    %write = hw.array_inject %mem[%addr], %data : !hw.array<4xi8>, i2
    %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
    %mem = seq.firreg %next clock %clock : !hw.array<4xi8>
    hw.output %read : i8
}

// CHECK: %[[clock:.+]] = seq.to_clock %clk
// CHECK: %mem = seq.firmem 0, 1, undefined, undefined : <4 x 8, mask 1>
// CHECK: %[[READ:.+]] = seq.firmem.read_port %mem[%addr], clock %[[clock]] enable %true
// CHECK: seq.firmem.write_port %mem[%addr] = %data, clock %[[clock]] enable %we
// CHECK: hw.output %[[READ]] : i8
// CHECK-NOT: seq.firreg %{{.*}} : !hw.array<8192xi46>
// CHECK-NOT: hw.array_get
// CHECK-NOT: hw.array_inject


hw.module @single_el_mem(in %clk : i1, in %addr : i0, in %data : i8, in %we : i1) {
    %clock = seq.to_clock %clk
    %read = hw.array_get %msingel[%addr] : !hw.array<1xi8>, i0
    %write = hw.array_inject %msingel[%addr], %data : !hw.array<1xi8>, i0
    %next = comb.mux %we, %write, %msingel : !hw.array<1xi8>
    %msingel = seq.firreg %next clock %clock : !hw.array<1xi8>
}

// CHECK: %[[clock:.+]] = seq.to_clock %clk
// CHECK: %msingel = seq.firmem 0, 1, undefined, undefined : <1 x 8, mask 1>
// CHECK: %[[TRUE:.+]] = hw.constant true
// CHECK: %[[FALSE:.+]] = hw.constant false
// CHECK: %[[READ:.+]] = seq.firmem.read_port %msingel[%[[FALSE]]], clock %[[clock]] enable %[[TRUE]]
// CHECK: %[[FALSE:.+]] = hw.constant false
// CHECK: seq.firmem.write_port %msingel[%[[FALSE]]] = %data, clock %[[clock]] enable %we
// CHECK-NOT: seq.firreg %{{.*}} : !hw.array<8192xi46>
// CHECK-NOT: hw.array_get
// CHECK-NOT: hw.array_inject

// Test that transformation is skipped when mux has multiple uses
// CHECK-LABEL: hw.module @shared_mux_test(
hw.module @shared_mux_test(in %clk: i1, in %addr: i2, in %data: i8, in %we: i1, out other_out: !hw.array<4xi8>) {
  %clock = seq.to_clock %clk
  %write = hw.array_inject %mem[%addr], %data : !hw.array<4xi8>, i2
  %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
  // CHECK: %mem = seq.firreg %{{.*}} clock %{{.*}} : !hw.array<4xi8>
  %mem = seq.firreg %next clock %clock : !hw.array<4xi8>
  
  // Mux result used elsewhere - should prevent transformation
  hw.output %next : !hw.array<4xi8>
}

// Test that transformation is skipped when register has multiple uses
// CHECK-LABEL: hw.module @shared_reg_test(
hw.module @shared_reg_test(in %clk: i1, in %addr: i2, in %data: i8, in %we: i1, out reg_out: !hw.array<4xi8>, out read_out: i8) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%addr] : !hw.array<4xi8>, i2
  %write = hw.array_inject %mem[%addr], %data : !hw.array<4xi8>, i2
  %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
  // CHECK: %mem = seq.firreg %{{.*}} clock %{{.*}} : !hw.array<4xi8>
  %mem = seq.firreg %next clock %clock : !hw.array<4xi8>
  
  // Register used elsewhere - should prevent transformation
  hw.output %mem, %read : !hw.array<4xi8>, i8
}
// The memory keeps the SV attributes its register was declared with.
// CHECK-LABEL: hw.module @mem_attributes
// CHECK: seq.firmem 0, 1, undefined, undefined {sv.attributes = [#sv.attribute<"ram_style" = "\22block\22">]} : <4 x 8, mask 1>
hw.module @mem_attributes(in %clk : i1, in %addr : i2, in %data : i8, in %we : i1, out out : i8) {
    %clock = seq.to_clock %clk
    %read = hw.array_get %mem[%addr] : !hw.array<4xi8>, i2
    %write = hw.array_inject %mem[%addr], %data : !hw.array<4xi8>, i2
    %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
    %mem = seq.firreg %next clock %clock {sv.attributes = [#sv.attribute<"ram_style" = "\22block\22">]} : !hw.array<4xi8>
    hw.output %read : i8
}

// Registered read data that is also written back: the write takes the data
// from the read port that replaces the register.
// CHECK-LABEL: hw.module @data_reg_write_data
// CHECK: %mem = seq.firmem 1, 1, old, undefined : <4 x 8, mask 1>
// CHECK: [[RDATA:%.+]] = seq.firmem.read_port %mem[%raddr], clock %{{.+}} enable %re
// CHECK: seq.firmem.write_port %mem[%waddr] = [[RDATA]], clock %{{.+}} enable %we
// CHECK-NOT: seq.firreg
// CHECK: hw.output [[RDATA]] : i8
hw.module @data_reg_write_data(in %clk : i1, in %raddr : i2, in %waddr : i2, in %re : i1, in %we : i1, out out : i8) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%raddr] : !hw.array<4xi8>, i2
  %hold = comb.mux %re, %read, %rdata_r : i8
  %rdata_r = seq.firreg %hold clock %clock : i8
  %write = hw.array_inject %mem[%waddr], %rdata_r : !hw.array<4xi8>, i2
  %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
  %mem = seq.firreg %next clock %clock : !hw.array<4xi8>
  hw.output %rdata_r : i8
}

// Column writes, one of them of a slice of the registered read data.
// CHECK-LABEL: hw.module @data_reg_column_write
// CHECK: %mem = seq.firmem 1, 1, old, undefined : <4 x 16, mask 2>
// CHECK: [[RDATA:%.+]] = seq.firmem.read_port %mem[%raddr], clock %{{.+}} enable %re
// CHECK-DAG: [[LO:%.+]] = comb.extract [[RDATA]] from 0 : (i16) -> i8
// CHECK-DAG: [[HI:%.+]] = comb.extract %wdata from 8 : (i16) -> i8
// CHECK-DAG: [[DATA:%.+]] = comb.concat [[HI]], [[LO]] : i8, i8
// CHECK-DAG: [[MASK:%.+]] = comb.concat %we1, %we0 : i1, i1
// CHECK: seq.firmem.write_port %mem[%waddr] = [[DATA]], clock %{{.+}} enable %{{.+}} mask [[MASK]]
// CHECK-NOT: seq.firreg
// CHECK: hw.output [[RDATA]] : i16
hw.module @data_reg_column_write(in %clk : i1, in %raddr : i2, in %waddr : i2, in %re : i1, in %we0 : i1, in %we1 : i1, in %wdata : i16, out out : i16) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%raddr] : !hw.array<4xi16>, i2
  %hold = comb.mux %re, %read, %rdata_r : i16
  %rdata_r = seq.firreg %hold clock %clock : i16
  // Column 0 from the read data.
  %old0 = hw.array_get %mem[%waddr] : !hw.array<4xi16>, i2
  %keep0 = comb.extract %old0 from 8 : (i16) -> i8
  %new0 = comb.extract %rdata_r from 0 : (i16) -> i8
  %elem0 = comb.concat %keep0, %new0 : i8, i8
  %write0 = hw.array_inject %mem[%waddr], %elem0 : !hw.array<4xi16>, i2
  %v0 = comb.mux %we0, %write0, %mem : !hw.array<4xi16>
  // Column 1 from the write data.
  %old1 = hw.array_get %v0[%waddr] : !hw.array<4xi16>, i2
  %keep1 = comb.extract %old1 from 0 : (i16) -> i8
  %new1 = comb.extract %wdata from 8 : (i16) -> i8
  %elem1 = comb.concat %new1, %keep1 : i8, i8
  %write1 = hw.array_inject %v0[%waddr], %elem1 : !hw.array<4xi16>, i2
  %next = comb.mux %we1, %write1, %v0 : !hw.array<4xi16>
  %mem = seq.firreg %next clock %clock : !hw.array<4xi16>
  hw.output %rdata_r : i16
}

// The registered read data enables the write.
// CHECK-LABEL: hw.module @data_reg_write_enable
// CHECK: %mem = seq.firmem 1, 1, old, undefined : <4 x 1, mask 1>
// CHECK: [[RDATA:%.+]] = seq.firmem.read_port %mem[%raddr], clock %{{.+}} enable %re
// CHECK: seq.firmem.write_port %mem[%waddr] = %wdata, clock %{{.+}} enable [[RDATA]]
// CHECK-NOT: seq.firreg
// CHECK: hw.output [[RDATA]] : i1
hw.module @data_reg_write_enable(in %clk : i1, in %raddr : i2, in %waddr : i2, in %re : i1, in %wdata : i1, out out : i1) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%raddr] : !hw.array<4xi1>, i2
  %hold = comb.mux %re, %read, %rdata_r : i1
  %rdata_r = seq.firreg %hold clock %clock : i1
  %write = hw.array_inject %mem[%waddr], %wdata : !hw.array<4xi1>, i2
  %next = comb.mux %rdata_r, %write, %mem : !hw.array<4xi1>
  %mem = seq.firreg %next clock %clock : !hw.array<4xi1>
  hw.output %rdata_r : i1
}

// A version of the array observed outside the write chain keeps the register.
// CHECK-LABEL: hw.module @version_observed
// CHECK-NOT: seq.firmem
// CHECK: %mem = seq.firreg
// CHECK: hw.output
hw.module @version_observed(in %clk : i1, in %addr : i2, in %data : i8, in %we : i1, out out : i8, out next : !hw.array<4xi8>) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%addr] : !hw.array<4xi8>, i2
  %write = hw.array_inject %mem[%addr], %data : !hw.array<4xi8>, i2
  %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
  %mem = seq.firreg %next clock %clock : !hw.array<4xi8>
  hw.output %read, %next : i8, !hw.array<4xi8>
}

// The element a write starts from observed outside the write chain keeps the
// register.
// CHECK-LABEL: hw.module @element_observed
// CHECK-NOT: seq.firmem
// CHECK: %mem = seq.firreg
// CHECK: hw.output
hw.module @element_observed(in %clk : i1, in %raddr : i2, in %waddr : i2, in %data : i8, in %we : i1, out out : i8, out low : i4) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%raddr] : !hw.array<4xi8>, i2
  %old = hw.array_get %mem[%waddr] : !hw.array<4xi8>, i2
  %keep = comb.extract %old from 0 : (i8) -> i4
  %new = comb.extract %data from 4 : (i8) -> i4
  %elem = comb.concat %new, %keep : i4, i4
  %write = hw.array_inject %mem[%waddr], %elem : !hw.array<4xi8>, i2
  %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
  %mem = seq.firreg %next clock %clock : !hw.array<4xi8>
  hw.output %read, %keep : i8, i4
}

// A register array whose elements are all preset to one value is a memory
// whose words all start out with it.
// CHECK-LABEL: hw.module @preset_uniform
// CHECK: %mem = seq.firmem 0, 1, undefined, undefined {preset = 5 : i8} : <4 x 8, mask 1>
// CHECK-NOT: seq.firreg
hw.module @preset_uniform(in %clk : i1, in %raddr : i2, in %waddr : i2, in %data : i8, in %we : i1, out out : i8) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%raddr] : !hw.array<4xi8>, i2
  %write = hw.array_inject %mem[%waddr], %data : !hw.array<4xi8>, i2
  %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
  %mem = seq.firreg %next clock %clock preset 84215045 : !hw.array<4xi8>
  hw.output %read : i8
}

// Elements preset to different values keep the register, which holds them.
// CHECK-LABEL: hw.module @preset_mixed
// CHECK-NOT: seq.firmem
// CHECK: %mem = seq.firreg {{%.+}} clock {{%.+}} preset 258 : !hw.array<4xi8>
hw.module @preset_mixed(in %clk : i1, in %raddr : i2, in %waddr : i2, in %data : i8, in %we : i1, out out : i8) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%raddr] : !hw.array<4xi8>, i2
  %write = hw.array_inject %mem[%waddr], %data : !hw.array<4xi8>, i2
  %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
  %mem = seq.firreg %next clock %clock preset 258 : !hw.array<4xi8>
  hw.output %read : i8
}

// A register array loaded from a file is a memory loaded from it. One loaded
// from its last element down is addressed in reverse, so that the file loads
// the memory from its first word up.
// CHECK-LABEL: hw.module @file_init
// CHECK: %mem = seq.firmem 0, 1, undefined, undefined {init = #seq.firmem.init<"init.hex", false, true>} : <4 x 8, mask 1>
// CHECK: seq.firmem.read_port %mem[%raddr]
// CHECK: seq.firmem.write_port %mem[%waddr]
// CHECK: %rev = seq.firmem 0, 1, undefined, undefined {init = #seq.firmem.init<"init.bin", true, true>} : <4 x 8, mask 1>
// CHECK: [[C3:%.+]] = hw.constant -1 : i2
// CHECK: [[RADDR:%.+]] = comb.sub bin [[C3]], %raddr : i2
// CHECK: seq.firmem.read_port %rev[[[RADDR]]]
// CHECK: [[C3_2:%.+]] = hw.constant -1 : i2
// CHECK: [[WADDR:%.+]] = comb.sub bin [[C3_2]], %waddr : i2
// CHECK: seq.firmem.write_port %rev[[[WADDR]]]
// CHECK-NOT: seq.firreg
// CHECK-NOT: seq.firmem_init
hw.module @file_init(in %clk : i1, in %raddr : i2, in %waddr : i2, in %data : i8, in %we : i1, out out : i8, out rev : i8) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%raddr] : !hw.array<4xi8>, i2
  %write = hw.array_inject %mem[%waddr], %data : !hw.array<4xi8>, i2
  %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
  %mem = seq.firreg %next clock %clock {seq.firmem_init = #seq.firmem.init<"init.hex", false, true>} : !hw.array<4xi8>
  %read2 = hw.array_get %rev[%raddr] : !hw.array<4xi8>, i2
  %write2 = hw.array_inject %rev[%waddr], %data : !hw.array<4xi8>, i2
  %next2 = comb.mux %we, %write2, %rev : !hw.array<4xi8>
  %rev = seq.firreg %next2 clock %clock {seq.firmem_init = #seq.firmem.init<"init.bin", true, true>, seq.firmem_init_reversed} : !hw.array<4xi8>
  hw.output %read, %read2 : i8, i8
}

// A read in a process (an assertion's message) whose address is computed in
// the process: the address is computed again next to the read port.
// CHECK-LABEL: hw.module @read_in_process
// CHECK: %mem = seq.firmem
// CHECK: [[ADDR:%.+]] = comb.xor %cidx, %c1_i4 : i4
// CHECK: [[DATA:%.+]] = seq.firmem.read_port %mem[[[ADDR]]]
// CHECK: llhd.process
// CHECK: sim.fmt.hex [[DATA]]
// CHECK-NOT: seq.firreg
hw.module @read_in_process(in %clk : !seq.clock, in %we : i1, in %waddr : i4, in %wdata : i8, in %raddr : i4, in %cidx : i4, out rdata : i8) {
  %c1_i4 = hw.constant 1 : i4
  %write = hw.array_inject %mem[%waddr], %wdata : !hw.array<16xi8>, i4
  %next = comb.mux %we, %write, %mem : !hw.array<16xi8>
  %mem = seq.firreg %next clock %clk : !hw.array<16xi8>
  %read = hw.array_get %mem[%raddr] : !hw.array<16xi8>, i4
  llhd.process {
    %idx = comb.xor %cidx, %c1_i4 : i4
    %v = hw.array_get %mem[%idx] : !hw.array<16xi8>, i4
    %f = sim.fmt.hex %v, isUpper false specifierWidth 0 : i8
    sim.proc.print %f
    llhd.halt
  }
  hw.output %read : i8
}

// A read in a process whose address depends on the process's own state stays
// a register array.
// CHECK-LABEL: hw.module @read_in_process_block_arg
// CHECK: seq.firreg
// CHECK-NOT: seq.firmem
hw.module @read_in_process_block_arg(in %clk : !seq.clock, in %we : i1, in %waddr : i4, in %wdata : i8, in %raddr : i4, in %cidx : i4, out rdata : i8) {
  %write = hw.array_inject %mem[%waddr], %wdata : !hw.array<16xi8>, i4
  %next = comb.mux %we, %write, %mem : !hw.array<16xi8>
  %mem = seq.firreg %next clock %clk : !hw.array<16xi8>
  %read = hw.array_get %mem[%raddr] : !hw.array<16xi8>, i4
  llhd.process {
    cf.br ^bb1(%cidx : i4)
  ^bb1(%idx: i4):
    %v = hw.array_get %mem[%idx] : !hw.array<16xi8>, i4
    %f = sim.fmt.hex %v, isUpper false specifierWidth 0 : i8
    sim.proc.print %f
    llhd.halt
  }
  hw.output %read : i8
}

// Column write enables applied inside the element: the element is read, each
// column merged in under its enable, and the result written back.
// CHECK-LABEL: hw.module @element_column_merge
// CHECK: %mem = seq.firmem 1, 1, old, undefined : <4 x 16, mask 2>
// CHECK: [[RDATA:%.+]] = seq.firmem.read_port %mem[%addr], clock %{{.+}} enable %re
// CHECK-DAG: [[M0:%.+]] = comb.and %we, %en0 : i1
// CHECK-DAG: [[M1:%.+]] = comb.and %we, %en1 : i1
// CHECK-DAG: [[EN:%.+]] = comb.or [[M0]], [[M1]] : i1
// CHECK-DAG: [[LO:%.+]] = comb.extract %wdata from 0 : (i16) -> i8
// CHECK-DAG: [[HI:%.+]] = comb.extract %wdata from 8 : (i16) -> i8
// CHECK-DAG: [[DATA:%.+]] = comb.concat [[HI]], [[LO]] : i8, i8
// CHECK-DAG: [[MASK:%.+]] = comb.concat [[M1]], [[M0]] : i1, i1
// CHECK: seq.firmem.write_port %mem[%addr] = [[DATA]], clock %{{.+}} enable [[EN]] mask [[MASK]]
// CHECK-NOT: seq.firreg
// CHECK: hw.output [[RDATA]] : i16
hw.module @element_column_merge(in %clk : i1, in %addr : i2, in %re : i1, in %we : i1, in %en0 : i1, in %en1 : i1, in %wdata : i16, out out : i16) {
  %clock = seq.to_clock %clk
  %c0_i8 = hw.constant 0 : i8
  %c-256_i16 = hw.constant -256 : i16
  %old = hw.array_get %mem[%addr] : !hw.array<4xi16>, i2
  %hold = comb.mux %re, %old, %rdata_r : i16
  %rdata_r = seq.firreg %hold clock %clock : i16
  // Column 0, masked in.
  %lo = comb.extract %wdata from 0 : (i16) -> i8
  %lo16 = comb.concat %c0_i8, %lo : i8, i8
  %keep0 = comb.and %old, %c-256_i16 : i16
  %merged0 = comb.or %keep0, %lo16 : i16
  %e0 = comb.mux %en0, %merged0, %old : i16
  // Column 1, spliced in.
  %hi = comb.extract %wdata from 8 : (i16) -> i8
  %keep1 = comb.extract %e0 from 0 : (i16) -> i8
  %merged1 = comb.concat %hi, %keep1 : i8, i8
  %e1 = comb.mux %en1, %merged1, %e0 : i16
  %write = hw.array_inject %mem[%addr], %e1 : !hw.array<4xi16>, i2
  %next = comb.mux %we, %write, %mem : !hw.array<4xi16>
  %mem = seq.firreg %next clock %clock : !hw.array<4xi16>
  hw.output %rdata_r : i16
}

// A column enable that reads the array is not a write enable.
// CHECK-LABEL: hw.module @element_column_enable_reads_array
// CHECK: seq.firreg {{.+}} : !hw.array<4xi16>
// CHECK-NOT: seq.firmem
hw.module @element_column_enable_reads_array(in %clk : i1, in %addr : i2, in %wdata : i16, out out : i16) {
  %clock = seq.to_clock %clk
  %old = hw.array_get %mem[%addr] : !hw.array<4xi16>, i2
  %bit = comb.extract %old from 15 : (i16) -> i1
  %e = comb.mux %bit, %wdata, %old : i16
  %next = hw.array_inject %mem[%addr], %e : !hw.array<4xi16>, i2
  %mem = seq.firreg %next clock %clock : !hw.array<4xi16>
  hw.output %old : i16
}

// An element assembled from two versions of itself moves bits between them.
// CHECK-LABEL: hw.module @element_two_versions
// CHECK: seq.firreg {{.+}} : !hw.array<4xi16>
// CHECK-NOT: seq.firmem
hw.module @element_two_versions(in %clk : i1, in %addr : i2, in %en : i1, in %wdata : i16, out out : i16) {
  %clock = seq.to_clock %clk
  %old = hw.array_get %mem[%addr] : !hw.array<4xi16>, i2
  %e0 = comb.mux %en, %wdata, %old : i16
  %a = comb.extract %old from 8 : (i16) -> i8
  %b = comb.extract %e0 from 0 : (i16) -> i8
  %e1 = comb.concat %a, %b : i8, i8
  %next = hw.array_inject %mem[%addr], %e1 : !hw.array<4xi16>, i2
  %mem = seq.firreg %next clock %clock : !hw.array<4xi16>
  hw.output %old : i16
}


// Active-low write enable where canonicalizer folded `mux(~web, write, mem)`
// into `mux(web, mem, write)`.
// CHECK-LABEL: hw.module @active_low_we_mem
hw.module @active_low_we_mem(in %clk : i1, in %addr : i2, in %data : i8, in %web : i1, out out : i8) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%addr] : !hw.array<4xi8>, i2
  %write = hw.array_inject %mem[%addr], %data : !hw.array<4xi8>, i2
  %next = comb.mux %web, %mem, %write : !hw.array<4xi8>
  %mem = seq.firreg %next clock %clock : !hw.array<4xi8>
  hw.output %read : i8
}

// CHECK: %[[CLOCK:.+]] = seq.to_clock %clk
// CHECK: %mem = seq.firmem 0, 1, undefined, undefined : <4 x 8, mask 1>
// CHECK: %[[TRUE:.+]] = hw.constant true
// CHECK: %[[READ:.+]] = seq.firmem.read_port %mem[%addr], clock %[[CLOCK]] enable %[[TRUE]]
// CHECK: %[[TRUE2:.+]] = hw.constant true
// CHECK: %[[WE:.+]] = comb.xor %web, %[[TRUE2]] : i1
// CHECK: seq.firmem.write_port %mem[%addr] = %data, clock %[[CLOCK]] enable %[[WE]]
// CHECK: hw.output %[[READ]] : i8
// CHECK-NOT: seq.firreg
// CHECK-NOT: hw.array_get
// CHECK-NOT: hw.array_inject

// Active-low write enable combined with a registered read output: the output
// register becomes the memory's read latency (old data on a collision).
// CHECK-LABEL: hw.module @active_low_we_reg_read_mem
hw.module @active_low_we_reg_read_mem(in %clk : i1, in %addr : i2, in %data : i8, in %web : i1, out out : i8) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%addr] : !hw.array<4xi8>, i2
  %read_reg = seq.firreg %read clock %clock : i8
  %write = hw.array_inject %mem[%addr], %data : !hw.array<4xi8>, i2
  %next = comb.mux %web, %mem, %write : !hw.array<4xi8>
  %mem = seq.firreg %next clock %clock : !hw.array<4xi8>
  hw.output %read_reg : i8
}

// CHECK: %[[CLOCK:.+]] = seq.to_clock %clk
// CHECK: %mem = seq.firmem 1, 1, old, undefined : <4 x 8, mask 1>
// CHECK: %[[TRUE:.+]] = hw.constant true
// CHECK: %[[READ:.+]] = seq.firmem.read_port %mem[%addr], clock %[[CLOCK]] enable %[[TRUE]]
// CHECK: %[[TRUE2:.+]] = hw.constant true
// CHECK: %[[WE:.+]] = comb.xor %web, %[[TRUE2]] : i1
// CHECK: seq.firmem.write_port %mem[%addr] = %data, clock %[[CLOCK]] enable %[[WE]]
// CHECK: hw.output %[[READ]] : i8
// CHECK-NOT: seq.firreg
// CHECK-NOT: hw.array_get
// CHECK-NOT: hw.array_inject

// Soundness guard: skip transformation when array_inject has multiple uses.
// CHECK-LABEL: hw.module @shared_array_inject_test
hw.module @shared_array_inject_test(in %clk : i1, in %addr : i2, in %data : i8, in %we : i1, out out_arr : !hw.array<4xi8>, out out_read : i8) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%addr] : !hw.array<4xi8>, i2
  %write = hw.array_inject %mem[%addr], %data : !hw.array<4xi8>, i2
  %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
  // CHECK: %mem = seq.firreg
  // CHECK-NOT: seq.firmem
  %mem = seq.firreg %next clock %clock : !hw.array<4xi8>
  hw.output %write, %read : !hw.array<4xi8>, i8
}

// Soundness guard: skip when reg.getNext() is driven by a different mux than
// the mux reading %mem.
// CHECK-LABEL: hw.module @mismatched_mux_test
hw.module @mismatched_mux_test(in %clk : i1, in %addr : i2, in %data : i8, in %we : i1, in %other : !hw.array<4xi8>, out out_arr : !hw.array<4xi8>, out out_read : i8) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%addr] : !hw.array<4xi8>, i2
  %write = hw.array_inject %mem[%addr], %data : !hw.array<4xi8>, i2
  %other_mux = comb.mux %we, %mem, %other : !hw.array<4xi8>
  %next = comb.mux %we, %write, %other : !hw.array<4xi8>
  // CHECK: %mem = seq.firreg
  // CHECK-NOT: seq.firmem
  %mem = seq.firreg %next clock %clock : !hw.array<4xi8>
  hw.output %other_mux, %read : !hw.array<4xi8>, i8
}

// Soundness guard: a firreg that uses array_get as its reset value (not next)
// must not have its next operand clobbered.
// CHECK-LABEL: hw.module @output_reg_reset_from_read_test
hw.module @output_reg_reset_from_read_test(in %clk : i1, in %rst : i1, in %addr : i2, in %data : i8, in %we : i1, in %d : i8, out out : i8) {
  %clock = seq.to_clock %clk
  %read = hw.array_get %mem[%addr] : !hw.array<4xi8>, i2
  // CHECK: %[[OUT_REG:.+]] = seq.firreg %d clock %{{.+}} reset sync %rst, %[[READ:.+]] : i8
  // CHECK: %mem = seq.firmem
  // CHECK: %[[READ]] = seq.firmem.read_port %mem[%addr]
  %out_reg = seq.firreg %d clock %clock reset sync %rst, %read : i8
  %write = hw.array_inject %mem[%addr], %data : !hw.array<4xi8>, i2
  %next = comb.mux %we, %write, %mem : !hw.array<4xi8>
  %mem = seq.firreg %next clock %clock : !hw.array<4xi8>
  hw.output %out_reg : i8
}