// RUN: circt-opt %s --lower-arc-to-llvm | FileCheck %s

// The read-only globals of @ArrayRefConstTable and @ArrayRefConstNarrow (below).
// CHECK-DAG: llvm.mlir.global internal unnamed_addr constant @[[TAB:_arrayref_const[_0-9]*]]("\05\00\04\03\02\01") {addr_space = 0 : i32, alignment = 4 : i64}
// CHECK-DAG: llvm.mlir.global internal unnamed_addr constant @[[TAB4:_arrayref_const[_0-9]*]]("\01\02\03\04") {addr_space = 0 : i32, alignment = 4 : i64}

// CHECK-LABEL: @Types
// CHECK-SAME: %arg0: !llvm.ptr {llvm.dereferenceable = 8 : i64}
// CHECK-SAME: -> !llvm.ptr
func.func @Types(%arg0: !arc.arrayref<2xi32>) -> !arc.arrayref<2xi32> {
  return %arg0 : !arc.arrayref<2xi32>
}

// CHECK-LABEL: @StorageGet
func.func @StorageGet(%arg0: !arc.storage) -> !arc.state<!arc.arrayref<2xi32>> {
  %0 = arc.storage.get %arg0[4] : !arc.storage -> !arc.state<!arc.arrayref<2xi32>>
  return %0 : !arc.state<!arc.arrayref<2xi32>>
}

// CHECK-LABEL: @StateRead
// CHECK-NEXT: return %arg0
func.func @StateRead(%arg0: !arc.state<!arc.arrayref<2xi32>>) -> !arc.arrayref<2xi32> {
  %0 = arc.state_read %arg0 : <!arc.arrayref<2xi32>>
  return %0 : !arc.arrayref<2xi32>
}

// CHECK-LABEL: @StateWrite
// CHECK-NEXT: %[[C:.*]] = llvm.mlir.constant(8 : i64)
// CHECK-NEXT: "llvm.intr.memcpy"(%arg0, %arg1, %[[C]])
func.func @StateWrite(%arg0: !arc.state<!arc.arrayref<2xi32>>, %arg1: !arc.arrayref<2xi32>) {
  arc.state_write %arg0 = %arg1 : <!arc.arrayref<2xi32>>
  return
}

// CHECK-LABEL: @Mux
// CHECK-NEXT: %[[R:.*]] = llvm.select %arg2, %arg0, %arg1 : i1, !llvm.ptr
// CHECK-NEXT: return %[[R]]
func.func @Mux(%arg0: !arc.arrayref<2xi32>, %arg1: !arc.arrayref<2xi32>, %arg2: i1) -> !arc.arrayref<2xi32> {
  %0 = arith.select %arg2, %arg0, %arg1 : !arc.arrayref<2xi32>
  return %0 : !arc.arrayref<2xi32>
}

// CHECK-LABEL: @ArrayRefCreate
// CHECK: %[[C4:.*]] = llvm.mlir.constant(4 : i64)
// CHECK: %[[GEP0:.*]] = llvm.getelementptr %arg0[%[[C4]]]
// CHECK: llvm.store %arg1, %[[GEP0]]
// CHECK: %[[C0:.*]] = llvm.mlir.constant(0 : i64)
// CHECK: %[[GEP1:.*]] = llvm.getelementptr %arg0[%[[C0]]]
// CHECK: llvm.store %arg2, %[[GEP1]]
// CHECK: return %arg0
func.func @ArrayRefCreate(%arg0: !arc.arrayref<2xi32>, %arg1: i32, %arg2: i32) -> !arc.arrayref<2xi32> {
  %1 = arc.arrayref.create %arg0 = %arg1, %arg2 : !arc.arrayref<2xi32>
  return %1 : !arc.arrayref<2xi32>
}

// CHECK-LABEL: @ArrayRefAlloc
// CHECK-NEXT: %[[C8:.*]] = llvm.mlir.constant(8 : i64)
// CHECK-NEXT: %[[A:.*]] = llvm.alloca %[[C8]] x i8 {alignment = 4 : i64}
// CHECK-NEXT: return %[[A]]
func.func @ArrayRefAlloc() -> !arc.arrayref<2xi32> {
  %0 = arc.arrayref.alloc : !arc.arrayref<2xi32>
  return %0 : !arc.arrayref<2xi32>
}

// CHECK-LABEL: @ArrayRefInit
// CHECK-NEXT: %[[C8:.*]] = llvm.mlir.constant(8 : i64)
// CHECK-NEXT: %[[A:.*]] = llvm.alloca %[[C8]] x i8 {alignment = 4 : i64}
// CHECK-NEXT: %[[C4:.*]] = llvm.mlir.constant(4 : i64)
// CHECK-NEXT: %[[GEP0:.*]] = llvm.getelementptr %[[A]][%[[C4]]]
// CHECK-NEXT: %[[V123:.*]] = llvm.mlir.constant(123 : i32)
// CHECK-NEXT: llvm.store %[[V123]], %[[GEP0]]
// CHECK-NEXT: %[[C0:.*]] = llvm.mlir.constant(0 : i64)
// CHECK-NEXT: %[[GEP1:.*]] = llvm.getelementptr %[[A]][%[[C0]]]
// CHECK-NEXT: %[[V456:.*]] = llvm.mlir.constant(456 : i32)
// CHECK-NEXT: llvm.store %[[V456]], %[[GEP1]]
// CHECK-NEXT: return %[[A]]
func.func @ArrayRefInit() -> !arc.arrayref<2xi32> {
  %0 = arc.arrayref.alloc init([123 : i32, 456 : i32]) : !arc.arrayref<2xi32>
  return %0 : !arc.arrayref<2xi32>
}

// CHECK-LABEL: @ArrayRefInitZero
// CHECK-NEXT: %[[C8:.*]] = llvm.mlir.constant(8 : i64)
// CHECK-NEXT: %[[A:.*]] = llvm.alloca %[[C8]] x i8 {alignment = 4 : i64}
// CHECK-NEXT: %[[ZERO:.*]] = llvm.mlir.constant(0 : i8)
// CHECK-NEXT: "llvm.intr.memset"(%[[A]], %[[ZERO]], %[[C8]])
// CHECK-NEXT: return %[[A]]
func.func @ArrayRefInitZero() -> !arc.arrayref<2xi32> {
  %0 = arc.arrayref.alloc init([0 : i32, 0 : i32]) : !arc.arrayref<2xi32>
  return %0 : !arc.arrayref<2xi32>
}

// CHECK-LABEL: @ArrayRefGet
// CHECK-NEXT: %[[STRIDE:.*]] = llvm.mlir.constant(4 : i64)
// CHECK-NEXT: %[[OFF:.*]] = llvm.mul %arg1, %[[STRIDE]]
// CHECK-NEXT: %[[TOTAL:.*]] = llvm.mlir.constant(12 : i64)
// CHECK-NEXT: %[[CLAMPED:.*]] = llvm.intr.umin(%[[OFF]], %[[TOTAL]])
// CHECK-NEXT: %[[ADDR:.*]] = llvm.getelementptr %arg0[%[[CLAMPED]]]
// CHECK-NEXT: %[[VAL:.*]] = llvm.load %[[ADDR]]
// CHECK-NEXT: return %[[VAL]]
func.func @ArrayRefGet(%arg0: !arc.arrayref<4xi32>, %idx: index) -> i32 {
  %0 = arc.arrayref.get %arg0[%idx] : !arc.arrayref<4xi32> -> i32
  return %0 : i32
}

// CHECK-LABEL: @ArrayRefInject
// CHECK-NEXT: %[[STRIDE:.*]] = llvm.mlir.constant(4 : i64)
// CHECK-NEXT: %[[OFF:.*]] = llvm.mul %arg1, %[[STRIDE]]
// CHECK-NEXT: %[[TOTAL:.*]] = llvm.mlir.constant(16 : i64)
// CHECK-NEXT: %[[INBOUNDS:.*]] = llvm.icmp "ult" %[[OFF]], %[[TOTAL]]
// CHECK-NEXT: llvm.cond_br %[[INBOUNDS]], ^[[BB1:.*]], ^[[BB2:.*]]
// CHECK-NEXT: ^[[BB1]]:
// CHECK-NEXT: %[[ADDR:.*]] = llvm.getelementptr %arg0[%[[OFF]]]
// CHECK-NEXT: llvm.store %arg2, %[[ADDR]]
// CHECK-NEXT: llvm.br ^[[BB2]]
// CHECK-NEXT: ^[[BB2]]:
// CHECK-NEXT: return %arg0
func.func @ArrayRefInject(%arg0: !arc.arrayref<4xi32>, %idx: index, %val: i32) -> !arc.arrayref<4xi32> {
  %0 = arc.arrayref.inject %arg0[%idx], %val : !arc.arrayref<4xi32>, i32 -> !arc.arrayref<4xi32>
  return %0 : !arc.arrayref<4xi32>
}

// CHECK-LABEL: @ArrayRefSlice
// CHECK-NEXT: %[[MAX:.*]] = llvm.mlir.constant(2 : i64)
// CHECK-NEXT: %[[CLAMPED:.*]] = llvm.intr.umin(%arg1, %[[MAX]])
// CHECK-NEXT: %[[STRIDE:.*]] = llvm.mlir.constant(4 : i64)
// CHECK-NEXT: %[[OFF:.*]] = llvm.mul %[[CLAMPED]], %[[STRIDE]]
// CHECK-NEXT: %[[ADDR:.*]] = llvm.getelementptr %arg0[%[[OFF]]]
// CHECK-NEXT: return %[[ADDR]]
func.func @ArrayRefSlice(%arg0: !arc.arrayref<4xi32>, %lowIdx: index) -> !arc.arrayref<2xi32> {
  %0 = arc.arrayref.slice %arg0[%lowIdx] : (!arc.arrayref<4xi32>) -> !arc.arrayref<2xi32>
  return %0 : !arc.arrayref<2xi32>
}

// CHECK-LABEL: @ArrayRefCopy
// CHECK-NEXT: %[[C8:.*]] = llvm.mlir.constant(8 : i64)
// CHECK-NEXT: "llvm.intr.memmove"(%arg0, %arg1, %[[C8]])
// CHECK-NEXT: return %arg0
func.func @ArrayRefCopy(%arg0: !arc.arrayref<2xi32>, %arg1: !arc.arrayref<2xi32>) -> !arc.arrayref<2xi32> {
  %0 = arc.arrayref.copy %arg0 = %arg1 : !arc.arrayref<2xi32>
  return %0 : !arc.arrayref<2xi32>
}

// CHECK-LABEL: @ArrayRefToArray
// CHECK-NEXT: %[[UNDEF:.*]] = llvm.mlir.poison : !llvm.array<2 x i32>
// CHECK-NEXT: %[[GEP0:.*]] = llvm.getelementptr %arg0[0] : (!llvm.ptr) -> !llvm.ptr, i8
// CHECK-NEXT: %[[LOAD0:.*]] = llvm.load %[[GEP0]] : !llvm.ptr -> i32
// CHECK-NEXT: %[[INS0:.*]] = llvm.insertvalue %[[LOAD0]], %[[UNDEF]][0] : !llvm.array<2 x i32>
// CHECK-NEXT: %[[GEP1:.*]] = llvm.getelementptr %arg0[4] : (!llvm.ptr) -> !llvm.ptr, i8
// CHECK-NEXT: %[[LOAD1:.*]] = llvm.load %[[GEP1]] : !llvm.ptr -> i32
// CHECK-NEXT: %[[INS1:.*]] = llvm.insertvalue %[[LOAD1]], %[[INS0]][1] : !llvm.array<2 x i32>
// CHECK-NEXT: return %[[INS1]]
func.func @ArrayRefToArray(%arg0: !arc.arrayref<2xi32>) -> !hw.array<2xi32> {
  %0 = arc.arrayref.to_array %arg0 : (!arc.arrayref<2xi32>) -> !hw.array<2xi32>
  return %0 : !hw.array<2xi32>
}

// CHECK-LABEL: @ArrayRefFromArray
// CHECK-NEXT: %[[GEP0:.*]] = llvm.getelementptr %arg0[0] : (!llvm.ptr) -> !llvm.ptr, i8
// CHECK-NEXT: %[[VAL0:.*]] = llvm.extractvalue %arg1[0] : !llvm.array<2 x i32>
// CHECK-NEXT: llvm.store %[[VAL0]], %[[GEP0]] : i32, !llvm.ptr
// CHECK-NEXT: %[[GEP1:.*]] = llvm.getelementptr %arg0[4] : (!llvm.ptr) -> !llvm.ptr, i8
// CHECK-NEXT: %[[VAL1:.*]] = llvm.extractvalue %arg1[1] : !llvm.array<2 x i32>
// CHECK-NEXT: llvm.store %[[VAL1]], %[[GEP1]] : i32, !llvm.ptr
// CHECK-NEXT: return %arg0
func.func @ArrayRefFromArray(%arg0: !arc.arrayref<2xi32>, %arg1: !hw.array<2xi32>) -> !arc.arrayref<2xi32> {
  %0 = arc.arrayref.from_array %arg0 = %arg1 : <2xi32>, !hw.array<2xi32>
  return %0 : !arc.arrayref<2xi32>
}

// CHECK-LABEL: @ArrayRefInitZeroStruct
// CHECK-NEXT: %[[C4:.*]] = llvm.mlir.constant(4 : i64)
// CHECK-NEXT: %[[A:.*]] = llvm.alloca %[[C4]] x i8 {alignment = 4 : i64}
// CHECK-NEXT: %[[ZERO:.*]] = llvm.mlir.constant(0 : i8)
// CHECK-NEXT: "llvm.intr.memset"(%[[A]], %[[ZERO]], %[[C4]])
// CHECK-NEXT: return %[[A]]
func.func @ArrayRefInitZeroStruct() -> !arc.arrayref<2x!hw.struct<foo: i1, bar: i8>> {
  %0 = arc.arrayref.alloc init([[false, 0 : i8], [false, 0 : i8]]) : !arc.arrayref<2x!hw.struct<foo: i1, bar: i8>>
  return %0 : !arc.arrayref<2x!hw.struct<foo: i1, bar: i8>>
}

// CHECK-LABEL: @ArrayRefInitZeroArray
// CHECK-NEXT: %[[C8:.*]] = llvm.mlir.constant(8 : i64)
// CHECK-NEXT: %[[A:.*]] = llvm.alloca %[[C8]] x i8 {alignment = 4 : i64}
// CHECK-NEXT: %[[ZERO:.*]] = llvm.mlir.constant(0 : i8)
// CHECK-NEXT: "llvm.intr.memset"(%[[A]], %[[ZERO]], %[[C8]])
// CHECK-NEXT: return %[[A]]
func.func @ArrayRefInitZeroArray() -> !arc.arrayref<2x!hw.array<1xi32>> {
  %0 = arc.arrayref.alloc init([[0 : i32], [0 : i32]]) : !arc.arrayref<2x!hw.array<1xi32>>
  return %0 : !arc.arrayref<2x!hw.array<1xi32>>
}


// An initialized array that is only read (a lookup table) is a read-only
// global, not a stack buffer initialized on every call; the same contents
// share one global. Element i of the attribute (the most significant first)
// is at element index N-1-i, each element little endian in its stride.
// CHECK-LABEL: @ArrayRefConstTable
// CHECK-NOT: llvm.alloca
// CHECK: llvm.mlir.addressof @[[TAB]]
// CHECK-NOT: llvm.alloca
// CHECK: llvm.mlir.addressof @[[TAB]]
// CHECK-NOT: llvm.store
// CHECK: return
func.func @ArrayRefConstTable(%idx: index) -> (i16, i16) {
  %0 = arc.arrayref.alloc init([258 : i16, 772 : i16, 5 : i16]) : !arc.arrayref<3xi16>
  %1 = arc.arrayref.get %0[%idx] : !arc.arrayref<3xi16> -> i16
  %2 = arc.arrayref.alloc init([258 : i16, 772 : i16, 5 : i16]) : !arc.arrayref<3xi16>
  %3 = arc.arrayref.slice %2[%idx] : (!arc.arrayref<3xi16>) -> !arc.arrayref<2xi16>
  %c0 = arith.constant 0 : index
  %4 = arc.arrayref.get %3[%c0] : !arc.arrayref<2xi16> -> i16
  return %1, %4 : i16, i16
}

// Elements narrower than a byte take a byte each.
// CHECK-LABEL: @ArrayRefConstNarrow
// CHECK: llvm.mlir.addressof @[[TAB4]]
func.func @ArrayRefConstNarrow(%idx: index) -> i4 {
  %0 = arc.arrayref.alloc init([4 : i4, 3 : i4, 2 : i4, 1 : i4]) : !arc.arrayref<4xi4>
  %1 = arc.arrayref.get %0[%idx] : !arc.arrayref<4xi4> -> i4
  return %1 : i4
}

// Written (inject in place), or escaping (returned, or the destination of a
// copy): a stack buffer as before.
// CHECK-LABEL: @ArrayRefInitWritten
// CHECK: llvm.alloca
// CHECK: llvm.alloca
func.func @ArrayRefInitWritten(%idx: index, %v: i32, %dst: !arc.arrayref<2xi32>) -> i32 {
  %0 = arc.arrayref.alloc init([1 : i32, 2 : i32]) : !arc.arrayref<2xi32>
  %1 = arc.arrayref.inject %0[%idx], %v : !arc.arrayref<2xi32>, i32 -> !arc.arrayref<2xi32>
  %2 = arc.arrayref.get %1[%idx] : !arc.arrayref<2xi32> -> i32
  %3 = arc.arrayref.alloc init([3 : i32, 4 : i32]) : !arc.arrayref<2xi32>
  %4 = arc.arrayref.copy %3 = %dst : !arc.arrayref<2xi32>
  return %2 : i32
}
