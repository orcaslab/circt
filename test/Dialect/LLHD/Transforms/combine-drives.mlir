// RUN: circt-opt --llhd-combine-drives %s | FileCheck %s

// Basic aggregation of drives through multiple layers of aggregates.
// CHECK-LABEL: @Basic
hw.module @Basic(in %u0: i42, in %u1: i42, in %u2: i42, in %u3: i20, in %u4: i22) {
  %c0_i2 = hw.constant 0 : i2
  %c1_i2 = hw.constant 1 : i2
  %false = hw.constant false
  %true = hw.constant true
  %c0_i6 = hw.constant 0 : i6
  %c20_i6 = hw.constant 20 : i6
  %0 = builtin.unrealized_conversion_cast to !hw.struct<a: !hw.array<3xi42>, b: i42>
  // CHECK: %s = llhd.sig
  // CHECK-NEXT: [[STRUCT:%.+]] = hw.struct_create ([[A:%.+]], [[B:%.+]])
  // CHECK-NEXT: llhd.assign %s, [[STRUCT]]
  %s = llhd.sig %0 : <!hw.struct<a: !hw.array<3xi42>, b: i42>>
  // CHECK-NEXT: [[A]] = hw.array_create %u2, %u1, %u0
  %a = llhd.sig.struct_extract %s["a"] : <!hw.struct<a: !hw.array<3xi42>, b: i42>>
  %a12 = llhd.sig.array_slice %a at %c1_i2 : <!hw.array<3xi42>> -> <!hw.array<2xi42>>
  %a0 = llhd.sig.array_get %a[%c0_i2] : <!hw.array<3xi42>>
  %a1 = llhd.sig.array_get %a12[%false] : <!hw.array<2xi42>>
  %a2 = llhd.sig.array_get %a12[%true] : <!hw.array<2xi42>>
  llhd.assign %a0, %u0 : i42  // s.a[0] = u0
  llhd.assign %a1, %u1 : i42  // s.a[2:1][0] = u1
  llhd.assign %a2, %u2 : i42  // s.a[2:1][1] = u2
  // CHECK-NEXT: [[B]] = comb.concat %u4, %u3
  %bX = llhd.sig.struct_extract %s["b"] : <!hw.struct<a: !hw.array<3xi42>, b: i42>>
  %bY = llhd.sig.struct_extract %s["b"] : <!hw.struct<a: !hw.array<3xi42>, b: i42>>
  %b0 = llhd.sig.extract %bX from %c0_i6 : <i42> -> <i20>
  %b1 = llhd.sig.extract %bY from %c20_i6 : <i42> -> <i22>
  llhd.assign %b0, %u3 : i20  // s.b[19:0] = u3
  llhd.assign %b1, %u4 : i22  // s.b[41:20] = u4
}

// CHECK-LABEL: @DriveParameters
hw.module @DriveParameters(in %u: i21, in %v: i21, in %e: i1) {
  %c0_i42 = hw.constant 0 : i42
  %c0_i6 = hw.constant 0 : i6
  %c21_i6 = hw.constant 21 : i6
  // CHECK: [[T1:%.+]] = llhd.constant_time <0ns, 1d>
  %1 = llhd.constant_time <0ns, 1d>
  // CHECK-NEXT: %a = llhd.sig
  %a = llhd.sig %c0_i42 : <i42>
  // CHECK-NEXT: [[TMP:%.+]] = comb.concat %v, %u
  // CHECK-NEXT: llhd.assign %a, [[TMP]] :
  // CHECK-NEXT: [[TMP:%.+]] = comb.concat %u, %v
  // CHECK-NEXT: llhd.assign %a, [[TMP]] if %e :
  // CHECK-NEXT: [[TMP:%.+]] = comb.concat %u, %u
  // CHECK-NEXT: llhd.drv %a, [[TMP]] after [[T1]] :
  // CHECK-NEXT: [[TMP:%.+]] = comb.concat %v, %v
  // CHECK-NEXT: llhd.drv %a, [[TMP]] after [[T1]] if %e :
  %a0 = llhd.sig.extract %a from %c0_i6 : <i42> -> <i21>
  %a1 = llhd.sig.extract %a from %c21_i6 : <i42> -> <i21>
  llhd.assign %a0, %u : i21
  llhd.assign %a1, %v : i21
  llhd.assign %a0, %v if %e : i21
  llhd.assign %a1, %u if %e : i21
  llhd.drv %a0, %u after %1 : i21
  llhd.drv %a1, %u after %1 : i21
  llhd.drv %a0, %v after %1 if %e : i21
  llhd.drv %a1, %v after %1 if %e : i21
}

// CHECK-LABEL: @DrivesToBlockArgSignals
hw.module @DrivesToBlockArgSignals(in %a: !llhd.ref<i42>, in %u: i20, in %v: i22) {
  // CHECK-DAG: [[TMP:%.+]] = comb.concat %v, %u
  // CHECK-DAG: llhd.assign %a, [[TMP]]
  %c0_i6 = hw.constant 0 : i6
  %c20_i6 = hw.constant 20 : i6
  %1 = llhd.sig.extract %a from %c0_i6 : <i42> -> <i20>
  %2 = llhd.sig.extract %a from %c20_i6 : <i42> -> <i22>
  llhd.assign %1, %u : i20
  llhd.assign %2, %v : i22
}

// CHECK-LABEL: @DrivesToOpaqueSignals
hw.module @DrivesToOpaqueSignals(in %u: i20, in %v: i22) {
  // CHECK-DAG: [[A:%.+]] = builtin.unrealized_conversion_cast
  // CHECK-DAG: [[TMP:%.+]] = comb.concat %v, %u
  // CHECK-DAG: llhd.assign [[A]], [[TMP]]
  %c0_i6 = hw.constant 0 : i6
  %c20_i6 = hw.constant 20 : i6
  %a = builtin.unrealized_conversion_cast to !llhd.ref<i42>
  %1 = llhd.sig.extract %a from %c0_i6 : <i42> -> <i20>
  %2 = llhd.sig.extract %a from %c20_i6 : <i42> -> <i22>
  llhd.assign %1, %u : i20
  llhd.assign %2, %v : i22
}

// CHECK-LABEL: @SkipDynamicExtract
hw.module @SkipDynamicExtract(in %u: i6, in %v: i8) {
  %1 = builtin.unrealized_conversion_cast to i42
  %a = llhd.sig %1 : <i42>
  // CHECK: [[TMP:%.+]] = llhd.sig.extract %a from %u
  // CHECK: llhd.assign [[TMP]], %v
  %2 = llhd.sig.extract %a from %u : <i42> -> <i8>
  llhd.assign %2, %v : i8
}

// CHECK-LABEL: @SkipDynamicArraySlice
hw.module @SkipDynamicArraySlice(in %u: i6, in %v: !hw.array<8xi42>) {
  %1 = builtin.unrealized_conversion_cast to !hw.array<42xi42>
  %a = llhd.sig %1 : <!hw.array<42xi42>>
  // CHECK: [[TMP:%.+]] = llhd.sig.array_slice %a at %u
  // CHECK: llhd.assign [[TMP]], %v
  %2 = llhd.sig.array_slice %a at %u : <!hw.array<42xi42>> -> <!hw.array<8xi42>>
  llhd.assign %2, %v : !hw.array<8xi42>
}

// CHECK-LABEL: @SkipDynamicArrayGet
hw.module @SkipDynamicArrayGet(in %u: i6, in %v: i42) {
  %1 = builtin.unrealized_conversion_cast to !hw.array<42xi42>
  %a = llhd.sig %1 : <!hw.array<42xi42>>
  // CHECK: [[TMP:%.+]] = llhd.sig.array_get %a[%u]
  // CHECK: llhd.assign [[TMP]], %v
  %2 = llhd.sig.array_get %a[%u] : <!hw.array<42xi42>>
  llhd.assign %2, %v : i42
}

// CHECK-LABEL: @SkipIfGapsPresentAndDefaultValueUnknown
hw.module @SkipIfGapsPresentAndDefaultValueUnknown(in %a: !llhd.ref<i42>, in %u: i11, in %v: i30) {
  %c0_i6 = hw.constant 0 : i6
  %c12_i6 = hw.constant 12 : i6
  // Bit 11 is not covered.
  // CHECK: [[TMP1:%.+]] = llhd.sig.extract %a from %c0_i6
  // CHECK: [[TMP2:%.+]] = llhd.sig.extract %a from %c12_i6
  // CHECK: llhd.assign [[TMP1]], %u
  // CHECK: llhd.assign [[TMP2]], %v
  %2 = llhd.sig.extract %a from %c0_i6 : <i42> -> <i11>
  %3 = llhd.sig.extract %a from %c12_i6 : <i42> -> <i30>
  llhd.assign %2, %u : i11
  llhd.assign %3, %v : i30
}

// CHECK-LABEL: @SkipIfOverlapsPresent
hw.module @SkipIfOverlapsPresent(in %u: i13, in %v: i30) {
  %c0_i6 = hw.constant 0 : i6
  %c12_i6 = hw.constant 12 : i6
  %1 = builtin.unrealized_conversion_cast to i42
  %a = llhd.sig %1 : <i42>
  // Bit 12 is covered twice.
  // CHECK: [[TMP1:%.+]] = llhd.sig.extract %a from %c0_i6
  // CHECK: [[TMP2:%.+]] = llhd.sig.extract %a from %c12_i6
  // CHECK: llhd.assign [[TMP1]], %u
  // CHECK: llhd.assign [[TMP2]], %v
  %2 = llhd.sig.extract %a from %c0_i6 : <i42> -> <i13>
  %3 = llhd.sig.extract %a from %c12_i6 : <i42> -> <i30>
  llhd.assign %2, %u : i13
  llhd.assign %3, %v : i30
}

// CHECK-LABEL: @RegressionOverlappingDrives
hw.module @RegressionOverlappingDrives(in %u: i153, in %v: i5) {
  %c42_i8 = hw.constant 42 : i8
  %a = llhd.sig %u : <i153>
  // CHECK: llhd.assign %a, %u
  llhd.assign %a, %u : i153
  // CHECK: [[TMP:%.+]] = llhd.sig.extract
  // CHECK: llhd.assign [[TMP]], %v
  %1 = llhd.sig.extract %a from %c42_i8 : <i153> -> <i5>
  llhd.assign %1, %v : i5
}

// CHECK-LABEL: @IgnoreNestedSignalUsers
hw.module @IgnoreNestedSignalUsers(in %u: i20, in %v: i22) {
  %c0_i6 = hw.constant 0 : i6
  %c20_i6 = hw.constant 20 : i6
  %1 = builtin.unrealized_conversion_cast to i42

  %a = llhd.sig %1 : <i42>
  // CHECK: [[TMP1:%.+]] = llhd.sig.extract %a from %c0_i6
  // CHECK: [[TMP2:%.+]] = llhd.sig.extract %a from %c20_i6
  %2 = llhd.sig.extract %a from %c0_i6 : <i42> -> <i20>
  %3 = llhd.sig.extract %a from %c20_i6 : <i42> -> <i22>
  // CHECK: llhd.assign [[TMP1]], %u
  llhd.assign %2, %u : i20
  llhd.process {
    // CHECK: llhd.assign [[TMP2]], %v
    llhd.assign %3, %v : i22
    llhd.halt
  }

  %b = llhd.sig %1 : <i42>
  // CHECK: [[TMP1:%.+]] = llhd.sig.extract %b from %c0_i6
  %4 = llhd.sig.extract %b from %c0_i6 : <i42> -> <i20>
  // CHECK: llhd.assign [[TMP1]], %u
  llhd.assign %4, %u : i20
  llhd.process {
    // CHECK: [[TMP2:%.+]] = llhd.sig.extract %b from %c20_i6
    %5 = llhd.sig.extract %b from %c20_i6 : <i42> -> <i22>
    // CHECK: llhd.assign [[TMP2]], %v
    llhd.assign %5, %v : i22
    llhd.halt
  }
}

// Driving a single array element still requires an aggregate to be created.
// CHECK-LABEL: @RegressionSingleElementArray
hw.module @RegressionSingleElementArray(in %u: i1) {
  %c0_i0 = hw.constant 0 : i0
  %0 = builtin.unrealized_conversion_cast to !hw.array<1xi1>
  // CHECK: %a = llhd.sig
  // CHECK-NEXT: [[TMP:%.+]] = hw.array_create %u
  // CHECK-NEXT: llhd.assign %a, [[TMP]] :
  %a = llhd.sig %0 : <!hw.array<1xi1>>
  %2 = llhd.sig.array_get %a[%c0_i0] : <!hw.array<1xi1>>
  llhd.assign %2, %u : i1
}

// Driving a single struct field still requires an aggregate to be created.
// CHECK-LABEL: @RegressionSingleFieldStruct
hw.module @RegressionSingleFieldStruct(in %u: i1) {
  %c0_i0 = hw.constant 0 : i0
  %0 = builtin.unrealized_conversion_cast to !hw.struct<x: i1>
  // CHECK: %a = llhd.sig
  // CHECK-NEXT: [[TMP:%.+]] = hw.struct_create (%u)
  // CHECK-NEXT: llhd.assign %a, [[TMP]] :
  %a = llhd.sig %0 : <!hw.struct<x: i1>>
  %2 = llhd.sig.struct_extract %a["x"] : <!hw.struct<x: i1>>
  llhd.assign %2, %u : i1
}

// Partially driven signals with no unknown uses and a known default value use
// the default value to fill in gaps.
// CHECK-LABEL: @FillIntegerGaps
hw.module @FillIntegerGaps(in %u: i42) {
  %c0_i7 = hw.constant 0 : i7
  %c0_i126 = hw.constant 0 : i126
  // CHECK: %a = llhd.sig %c0_i126 :
  // CHECK-NEXT: [[TMP:%.+]] = comb.concat [[DEFAULT:%.+]], %u
  // CHECK-NEXT: llhd.assign %a, [[TMP]] :
  // CHECK-NEXT: [[DEFAULT]] = comb.extract %c0_i126 from 42 : (i126) -> i84
  %a = llhd.sig %c0_i126 : <i126>
  %1 = llhd.sig.extract %a from %c0_i7 : <i126> -> <i42>
  llhd.assign %1, %u : i42
}

// Partially driven signals with no unknown uses and a known default value use
// the default value to fill in gaps.
// CHECK-LABEL: @FillStructGaps
hw.module @FillStructGaps(in %u: i42) {
  %c0_i7 = hw.constant 0 : i7
  %c0_i126 = hw.constant 0 : i126
  %0 = hw.bitcast %c0_i126 : (i126) -> !hw.struct<a: i42, b: i41, c: i43>
  // CHECK: %x = llhd.sig [[INIT:%.+]] :
  // CHECK-NEXT: [[TMP:%.+]] = hw.struct_create (%u, [[DEFAULT_B:%.+]], [[DEFAULT_C:%.+]])
  // CHECK-NEXT: llhd.assign %x, [[TMP]] :
  // CHECK-NEXT: [[DEFAULT_B]] = hw.struct_extract [[INIT]]["b"]
  // CHECK-NEXT: [[DEFAULT_C]] = hw.struct_extract [[INIT]]["c"]
  %x = llhd.sig %0 : <!hw.struct<a: i42, b: i41, c: i43>>
  %2 = llhd.sig.struct_extract %x["a"] : <!hw.struct<a: i42, b: i41, c: i43>>
  llhd.assign %2, %u : i42
}

// Partially driven signals with no unknown uses and a known default value use
// the default value to fill in gaps.
// CHECK-LABEL: @FillArrayGaps
hw.module @FillArrayGaps(in %u: i42) {
  %c0_i2 = hw.constant 0 : i2
  %c0_i126 = hw.constant 0 : i126
  %0 = hw.bitcast %c0_i126 : (i126) -> !hw.array<3xi42>
  // CHECK: %a = llhd.sig [[INIT:%.+]] :
  // CHECK-NEXT: [[TMP1:%.+]] = hw.array_create %u
  // CHECK-NEXT: [[TMP2:%.+]] = hw.array_concat [[DEFAULT:%.+]], [[TMP1]]
  // CHECK-NEXT: llhd.assign %a, [[TMP2]] :
  // CHECK-NEXT: %c1_i2 = hw.constant 1 : i2
  // CHECK-NEXT: [[DEFAULT]] = hw.array_slice [[INIT]][%c1_i2]
  %a = llhd.sig %0 : <!hw.array<3xi42>>
  %2 = llhd.sig.array_get %a[%c0_i2] : <!hw.array<3xi42>>
  llhd.assign %2, %u : i42
}

// Partially driven fields of an aggregate signal take the missing bits from
// the root signal's initial value (e.g. bit-interleaved generate assigns).
// CHECK-LABEL: @FillNestedGaps
hw.module @FillNestedGaps(in %u: i1, in %v: i8) {
  %c0_i1 = hw.constant 0 : i1
  %c1_i1 = hw.constant 1 : i1
  %c0_i3 = hw.constant 0 : i3
  %c2_i3 = hw.constant 2 : i3
  %0 = hw.aggregate_constant [0 : i8, 0 : i8] : !hw.array<2xi8>
  // CHECK: %a = llhd.sig [[INIT:%.+]] :
  // CHECK: llhd.assign %a, {{%.+}}
  // CHECK-NOT: llhd.{{drv|assign}}
  // CHECK: hw.array_get [[INIT]]
  %a = llhd.sig %0 : <!hw.array<2xi8>>
  %2 = llhd.sig.array_get %a[%c1_i1] : <!hw.array<2xi8>>
  llhd.assign %2, %v : i8
  %3 = llhd.sig.array_get %a[%c0_i1] : <!hw.array<2xi8>>
  %4 = llhd.sig.extract %3 from %c0_i3 : <i8> -> <i1>
  llhd.assign %4, %u : i1
  %5 = llhd.sig.extract %3 from %c2_i3 : <i8> -> <i1>
  llhd.assign %5, %u : i1
}

// A nested field cannot be filled from the initial value if an ancestor is
// also driven directly.
// CHECK-LABEL: @SkipNestedGapsOnParentDrive
hw.module @SkipNestedGapsOnParentDrive(in %u: i1, in %w: !hw.array<2xi8>, in %en: i1) {
  %c0_i1 = hw.constant 0 : i1
  %c0_i3 = hw.constant 0 : i3
  %0 = hw.aggregate_constant [0 : i8, 0 : i8] : !hw.array<2xi8>
  // CHECK: %a = llhd.sig
  // CHECK: llhd.assign %a, %w if %en
  // CHECK: llhd.assign {{%.+}}, %u
  %a = llhd.sig %0 : <!hw.array<2xi8>>
  llhd.assign %a, %w if %en : !hw.array<2xi8>
  %3 = llhd.sig.array_get %a[%c0_i1] : <!hw.array<2xi8>>
  %4 = llhd.sig.extract %3 from %c0_i3 : <i8> -> <i1>
  llhd.assign %4, %u : i1
}

// Nor if another use of the root signal may drive the nested field: a
// dynamically indexed element, a projection in a process, or an op that takes
// the signal itself.
// CHECK-LABEL: @SkipNestedGapsOnDynamicSibling
hw.module @SkipNestedGapsOnDynamicSibling(in %u: i4, in %w: i8, in %i: i1) {
  %c0_i1 = hw.constant 0 : i1
  %c0_i3 = hw.constant 0 : i3
  %0 = hw.aggregate_constant [0 : i8, 0 : i8] : !hw.array<2xi8>
  // CHECK: %a = llhd.sig
  // CHECK: [[E0:%.+]] = llhd.sig.array_get %a[%false]
  // CHECK: [[LO:%.+]] = llhd.sig.extract [[E0]] from %c0_i3
  // CHECK: llhd.assign [[LO]], %u
  // CHECK: [[ED:%.+]] = llhd.sig.array_get %a[%i]
  // CHECK: llhd.assign [[ED]], %w
  // CHECK-NOT: llhd.{{drv|assign}}
  %a = llhd.sig %0 : <!hw.array<2xi8>>
  %e0 = llhd.sig.array_get %a[%c0_i1] : <!hw.array<2xi8>>
  %lo = llhd.sig.extract %e0 from %c0_i3 : <i8> -> <i4>
  llhd.assign %lo, %u : i4
  %ed = llhd.sig.array_get %a[%i] : <!hw.array<2xi8>>
  llhd.assign %ed, %w : i8
}

// CHECK-LABEL: @SkipNestedGapsOnProcessDrive
hw.module @SkipNestedGapsOnProcessDrive(in %u: i4, in %w: i8) {
  %c0_i1 = hw.constant 0 : i1
  %c0_i3 = hw.constant 0 : i3
  %0 = hw.aggregate_constant [0 : i8, 0 : i8] : !hw.array<2xi8>
  // CHECK: %a = llhd.sig
  // CHECK: [[E0:%.+]] = llhd.sig.array_get %a[%false]
  // CHECK: [[LO:%.+]] = llhd.sig.extract [[E0]] from %c0_i3
  // CHECK: llhd.assign [[LO]], %u
  // CHECK: llhd.process
  // CHECK: llhd.assign {{%.+}}, %w
  // CHECK-NOT: llhd.{{drv|assign}}
  %a = llhd.sig %0 : <!hw.array<2xi8>>
  %e0 = llhd.sig.array_get %a[%c0_i1] : <!hw.array<2xi8>>
  %lo = llhd.sig.extract %e0 from %c0_i3 : <i8> -> <i4>
  llhd.assign %lo, %u : i4
  llhd.process {
    %p = llhd.sig.array_get %a[%c0_i1] : <!hw.array<2xi8>>
    llhd.assign %p, %w : i8
    llhd.halt
  }
}

func.func private @useSigArray(%arg0: !llhd.ref<!hw.array<2xi8>>)

// CHECK-LABEL: @SkipNestedGapsOnOpaqueUse
hw.module @SkipNestedGapsOnOpaqueUse(in %u: i4) {
  %c0_i1 = hw.constant 0 : i1
  %c0_i3 = hw.constant 0 : i3
  %0 = hw.aggregate_constant [0 : i8, 0 : i8] : !hw.array<2xi8>
  // CHECK: %a = llhd.sig
  // CHECK: [[E0:%.+]] = llhd.sig.array_get %a[%false]
  // CHECK: [[LO:%.+]] = llhd.sig.extract [[E0]] from %c0_i3
  // CHECK: llhd.assign [[LO]], %u
  // CHECK-NOT: llhd.{{drv|assign}}
  %a = llhd.sig %0 : <!hw.array<2xi8>>
  %e0 = llhd.sig.array_get %a[%c0_i1] : <!hw.array<2xi8>>
  %lo = llhd.sig.extract %e0 from %c0_i3 : <i8> -> <i4>
  llhd.assign %lo, %u : i4
  func.call @useSigArray(%a) : (!llhd.ref<!hw.array<2xi8>>) -> ()
}

// Don't use default value to fill gaps if there are unknown signal uses. These
// might drive a signal value that would conflict with the additional default
// value drive.
// CHECK-LABEL: @SkipGapsOnUnknownUse
hw.module @SkipGapsOnUnknownUse(in %u: i42) {
  %c0_i7 = hw.constant 0 : i7
  %c42_i7 = hw.constant 42 : i7
  %c0_i126 = hw.constant 0 : i126
  %a = llhd.sig %c0_i126 : <i126>
  // CHECK: [[TMP1:%.+]] = llhd.sig.extract %a from %c0_i7
  // CHECK: [[TMP2:%.+]] = llhd.sig.extract %a from %c42_i7
  // CHECK: llhd.assign [[TMP1]], %u
  // CHECK: func.call @useSigI42([[TMP2]])
  %1 = llhd.sig.extract %a from %c0_i7 : <i126> -> <i42>
  %2 = llhd.sig.extract %a from %c42_i7 : <i126> -> <i42>
  llhd.assign %1, %u : i42
  func.call @useSigI42(%2) : (!llhd.ref<i42>) -> ()
}

// CHECK-LABEL: @Unions
hw.module @Unions(in %u : i42, in %v : i1337) {
  %c0_i1337 = hw.constant 0 : i1337
  %0 = hw.bitcast %c0_i1337 : (i1337) -> !hw.union<x: i42, y: i1337>
  // CHECK: %a = llhd.sig
  // CHECK-NEXT: [[A:%.+]] = hw.union_create "x", %u
  // CHECK-NEXT: llhd.assign %a, [[A]]
  %a = llhd.sig %0 : <!hw.union<x: i42, y: i1337>>
  %2 = llhd.sig.struct_extract %a["x"] : <!hw.union<x: i42, y: i1337>>
  llhd.assign %2, %u : i42
  // CHECK: %b = llhd.sig
  // CHECK-NEXT: [[B:%.+]] = hw.union_create "y", %v
  // CHECK-NEXT: llhd.assign %b, [[B]]
  %b = llhd.sig %0 : <!hw.union<x: i42, y: i1337>>
  %3 = llhd.sig.struct_extract %b["y"] : <!hw.union<x: i42, y: i1337>>
  llhd.assign %3, %v : i1337
}

// CHECK-LABEL: @UnionDefault
hw.module @UnionDefault(in %v: i1337) {
  %c0_i1337 = hw.constant 0 : i1337
  %0 = hw.bitcast %c0_i1337 : (i1337) -> !hw.union<x: i42, y: i1337>
  %1 = hw.struct_create (%0, %c0_i1337) : !hw.struct<u: !hw.union<x: i42, y: i1337>, v: i1337>
  // CHECK: %a = llhd.sig [[INIT:%.+]] :
  // CHECK-NEXT: [[TMP:%.+]] = hw.struct_create ([[DEFAULT:%.+]], %v)
  // CHECK-NEXT: llhd.assign %a, [[TMP]]
  // CHECK-NEXT: [[DEFAULT]] = hw.struct_extract [[INIT]]["u"]
  %a = llhd.sig %1 : <!hw.struct<u: !hw.union<x: i42, y: i1337>, v: i1337>>
  %3 = llhd.sig.struct_extract %a["v"] : <!hw.struct<u: !hw.union<x: i42, y: i1337>, v: i1337>>
  llhd.assign %3, %v : i1337
}

// A drive of an entire union-typed field is used as the field's value; it is
// not a drive of the union's first variant.
// CHECK-LABEL: @UnionWholeDrive
hw.module @UnionWholeDrive(in %u : !hw.union<x: i42, y: i42>, in %v : i1337) {
  %c0_i1379 = hw.constant 0 : i1379
  %0 = hw.bitcast %c0_i1379 : (i1379) -> !hw.struct<u: !hw.union<x: i42, y: i42>, v: i1337>
  // CHECK: %a = llhd.sig
  // CHECK-NEXT: [[TMP:%.+]] = hw.struct_create (%u, %v)
  // CHECK-NEXT: llhd.assign %a, [[TMP]]
  // CHECK-NOT: hw.union_create
  %a = llhd.sig %0 : <!hw.struct<u: !hw.union<x: i42, y: i42>, v: i1337>>
  %2 = llhd.sig.struct_extract %a["u"] : <!hw.struct<u: !hw.union<x: i42, y: i42>, v: i1337>>
  %3 = llhd.sig.struct_extract %a["v"] : <!hw.struct<u: !hw.union<x: i42, y: i42>, v: i1337>>
  llhd.assign %2, %u : !hw.union<x: i42, y: i42>
  llhd.assign %3, %v : i1337
}

// CHECK-LABEL: @UnionConflict
hw.module @UnionConflict(in %u : i42, in %v : i1337) {
  %c0_i1337 = hw.constant 0 : i1337
  %0 = hw.bitcast %c0_i1337 : (i1337) -> !hw.union<x: i42, y: i1337>
  %a = llhd.sig %0 : <!hw.union<x: i42, y: i1337>>
  // Union covered twice via different variants.
  // CHECK: [[TMP1:%.+]] = llhd.sig.struct_extract %a["x"]
  // CHECK: [[TMP2:%.+]] = llhd.sig.struct_extract %a["y"]
  // CHECK: llhd.assign [[TMP1]], %u
  // CHECK: llhd.assign [[TMP2]], %v
  %2 = llhd.sig.struct_extract %a["x"] : <!hw.union<x: i42, y: i1337>>
  %3 = llhd.sig.struct_extract %a["y"] : <!hw.union<x: i42, y: i1337>>
  llhd.assign %2, %u : i42
  llhd.assign %3, %v : i1337
}

// A single whole-signal drive to a union (with a field projection so
// `CombineDrives` traces the signal) needs no `hw.union_create` wrapping and
// must be preserved as-is.
// CHECK-LABEL: @UnionSingleWholeDrive
hw.module @UnionSingleWholeDrive(in %u : !hw.union<x: i42, y: i1337>, out o : i42) {
  %c0_i1337 = hw.constant 0 : i1337
  %0 = hw.bitcast %c0_i1337 : (i1337) -> !hw.union<x: i42, y: i1337>
  // CHECK: %a = llhd.sig
  // CHECK-NEXT: llhd.assign %a, %u : !hw.union<x: i42, y: i1337>
  // CHECK-NEXT: %[[X_REF:.+]] = llhd.sig.struct_extract %a["x"]
  // CHECK-NEXT: %[[X_VAL:.+]] = llhd.prb %[[X_REF]] : i42
  // CHECK-NEXT: hw.output %[[X_VAL]] : i42
  %a = llhd.sig %0 : <!hw.union<x: i42, y: i1337>>
  llhd.assign %a, %u : !hw.union<x: i42, y: i1337>
  %1 = llhd.sig.struct_extract %a["x"] : <!hw.union<x: i42, y: i1337>>
  %2 = llhd.prb %1 : i42
  hw.output %2 : i42
}

// Whole-union drives to array elements must populate `completeDrives` on each
// union subsignal so the enclosing array signal can combine them.
// CHECK-LABEL: @UnionArrayElementWholeDrives
hw.module @UnionArrayElementWholeDrives(in %u0 : !hw.union<x: i42, y: i1337>, in %u1 : !hw.union<x: i42, y: i1337>) {
  %false = hw.constant false
  %true = hw.constant true
  %c0_i1337 = hw.constant 0 : i1337
  %u_zero = hw.bitcast %c0_i1337 : (i1337) -> !hw.union<x: i42, y: i1337>
  %arr_zero = hw.array_create %u_zero, %u_zero : !hw.union<x: i42, y: i1337>
  // CHECK: %arr = llhd.sig
  // CHECK-NEXT: %[[AGG:.+]] = hw.array_create %u1, %u0 : !hw.union<x: i42, y: i1337>
  // CHECK-NEXT: llhd.assign %arr, %[[AGG]] : !hw.array<2xunion<x: i42, y: i1337>>
  %arr = llhd.sig %arr_zero : <!hw.array<2x!hw.union<x: i42, y: i1337>>>
  %e0 = llhd.sig.array_get %arr[%false] : <!hw.array<2x!hw.union<x: i42, y: i1337>>>
  %e1 = llhd.sig.array_get %arr[%true] : <!hw.array<2x!hw.union<x: i42, y: i1337>>>
  llhd.assign %e0, %u0 : !hw.union<x: i42, y: i1337>
  llhd.assign %e1, %u1 : !hw.union<x: i42, y: i1337>
}

func.func private @useSigI42(%arg0: !llhd.ref<i42>)

// A signal without an initial value may hold any value where it is never
// driven: the gap of the nested field `b.y` is filled with zero.
// CHECK-LABEL: @GapWithoutInit
hw.module @GapWithoutInit(in %u: i4, in %v: i2) {
  // CHECK: llhd.sig
  %s = llhd.sig : <!hw.struct<a: i4, b: !hw.struct<x: i2, y: i3>>>
  %a = llhd.sig.struct_extract %s["a"] : <!hw.struct<a: i4, b: !hw.struct<x: i2, y: i3>>>
  %b = llhd.sig.struct_extract %s["b"] : <!hw.struct<a: i4, b: !hw.struct<x: i2, y: i3>>>
  %x = llhd.sig.struct_extract %b["x"] : <!hw.struct<x: i2, y: i3>>
  // CHECK-DAG: [[ZERO:%.+]] = hw.constant 0 : i9
  // CHECK-DAG: [[INIT:%.+]] = hw.bitcast [[ZERO]] : (i9) -> !hw.struct<a: i4, b: !hw.struct<x: i2, y: i3>>
  // CHECK-DAG: [[INITB:%.+]] = hw.struct_extract [[INIT]]["b"]
  // CHECK-DAG: [[Y:%.+]] = hw.struct_extract [[INITB]]["y"]
  // CHECK-DAG: [[B:%.+]] = hw.struct_create (%v, [[Y]])
  // CHECK-DAG: [[S:%.+]] = hw.struct_create (%u, [[B]])
  // CHECK-DAG: llhd.assign %s, [[S]]
  llhd.assign %a, %u : i4
  llhd.assign %x, %v : i2
}

// A drive of the whole signal does not keep the drives of its parts from being
// combined: an `initial` block assigning each element of an array that a
// register also drives as a whole becomes one aggregate drive beside it.
// CHECK-LABEL: @WholeAndParts
// CHECK: [[V:%.+]] = hw.array_create %c2_i8, %c1_i8 : i8
// CHECK: llhd.assign %a, [[V]] : !hw.array<2xi8>
// CHECK: llhd.assign %a, %d : !hw.array<2xi8>
// CHECK-NOT: llhd.sig.array_get
hw.module @WholeAndParts(in %d : !hw.array<2xi8>) {
  %c0_i8 = hw.constant 0 : i8
  %c1_i8 = hw.constant 1 : i8
  %c2_i8 = hw.constant 2 : i8
  %false = hw.constant false
  %true = hw.constant true
  %init = hw.aggregate_constant [0 : i8, 0 : i8] : !hw.array<2xi8>
  %a = llhd.sig %init : <!hw.array<2xi8>>
  %e0 = llhd.sig.array_get %a[%false] : <!hw.array<2xi8>>
  %e1 = llhd.sig.array_get %a[%true] : <!hw.array<2xi8>>
  llhd.assign %e0, %c1_i8 : i8
  llhd.assign %e1, %c2_i8 : i8
  llhd.assign %a, %d : !hw.array<2xi8>
}

// Assignments to the elements and bit slices of a net combine into one
// assignment of the whole net, like drives of a signal.
// CHECK-LABEL: @NetElements
hw.module @NetElements(in %u0: i8, in %u1: i8, in %u2: i4, in %u3: i4, in %e: i1, out q: !hw.array<2xi8>, out p: i8) {
  %false = hw.constant false
  %true = hw.constant true
  %c0_i3 = hw.constant 0 : i3
  %c4_i3 = hw.constant 4 : i3
  // CHECK: %r = llhd.net wire
  // CHECK-NEXT: [[ARR:%.+]] = hw.array_create %u1, %u0
  // CHECK-NEXT: llhd.assign_net %r, [[ARR]] : !hw.array<2xi8>
  %r = llhd.net wire : <!hw.array<2xi8>>
  %r0 = llhd.net.array_get %r[%false] : <!hw.array<2xi8>>
  %r1 = llhd.net.array_get %r[%true] : <!hw.array<2xi8>>
  llhd.assign_net %r0, %u0 : i8
  llhd.assign_net %r1, %u1 : i8
  // CHECK: %w = llhd.net wire
  // CHECK-NEXT: [[CAT:%.+]] = comb.concat %u3, %u2
  // CHECK-NEXT: llhd.assign_net %w, [[CAT]] if %e : i8
  %w = llhd.net wire : <i8>
  %w0 = llhd.net.extract %w from %c0_i3 : <i8> -> <i4>
  %w1 = llhd.net.extract %w from %c4_i3 : <i8> -> <i4>
  llhd.assign_net %w0, %u2 if %e : i4
  llhd.assign_net %w1, %u3 if %e : i4
  // CHECK-NOT: llhd.net.array_get
  // CHECK-NOT: llhd.net.extract
  %q = llhd.prb_net %r : !hw.array<2xi8>
  %p = llhd.prb_net %w : i8
  hw.output %q, %p : !hw.array<2xi8>, i8
}

// The undriven elements of a net hold what its kind gives an undriven net:
// high impedance, zero in two-valued logic.
// CHECK-LABEL: @NetPartlyDriven
hw.module @NetPartlyDriven(in %u0: i8, out q: !hw.array<2xi8>) {
  %false = hw.constant false
  // CHECK: %r = llhd.net wire
  // CHECK-NEXT: [[R0:%.+]] = hw.array_create %u0
  // CHECK-NEXT: [[ARR:%.+]] = hw.array_concat [[R1:%.+]], [[R0]]
  // CHECK-NEXT: llhd.assign_net %r, [[ARR]] : !hw.array<2xi8>
  // CHECK: [[ZERO:%.+]] = hw.aggregate_constant [0 : i8, 0 : i8]
  // CHECK: [[R1]] = hw.array_slice [[ZERO]][%true]
  // CHECK-NOT: llhd.net.array_get
  %r = llhd.net wire : <!hw.array<2xi8>>
  %r0 = llhd.net.array_get %r[%false] : <!hw.array<2xi8>>
  llhd.assign_net %r0, %u0 : i8
  %q = llhd.prb_net %r : !hw.array<2xi8>
  hw.output %q : !hw.array<2xi8>
}
