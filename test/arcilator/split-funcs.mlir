// RUN: arcilator %s --split-funcs-threshold=3 | FileCheck %s
// RUN: arcilator %s | FileCheck %s --check-prefix=NOSPLIT

// --split-funcs-threshold splits the model's eval function (the option was
// ignored: the pipeline tested whether its copy of the option had been given
// on the command line, which a copy never is). A part that returns an array
// beside a scalar takes its sret buffer by the array's index among the array
// results (LowerArrays).

// CHECK: define {{.*}} @Top_eval_split_func0(
// CHECK: define void @Top_eval(
// NOSPLIT-NOT: _split_func
// NOSPLIT: define void @Top_eval(
// NOSPLIT-NOT: _split_func

hw.module @Top(in %clock : !seq.clock, in %a : i8, in %b : i8, in %i : i1, out o : i8, out p : !hw.array<2xi8>) {
  %0 = comb.add %a, %b : i8
  %1 = comb.mul %0, %a : i8
  %2 = comb.xor %1, %b : i8
  %arr = hw.array_create %2, %1 : i8
  %r = seq.compreg %arr, %clock : !hw.array<2xi8>
  %3 = hw.array_get %r[%i] : !hw.array<2xi8>, i1
  %4 = comb.add %3, %2 : i8
  %5 = comb.mul %4, %3 : i8
  %6 = comb.sub %5, %1 : i8
  hw.output %6, %r : i8, !hw.array<2xi8>
}
