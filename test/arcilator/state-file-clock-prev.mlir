// RUN: arcilator %s --state-file=%t.json -o /dev/null && FileCheck %s < %t.json

// The previous value of the clock port, which the model compares the clock
// against to detect a rising edge, is listed in the state file. A driver can
// set it to evaluate one clock edge per call.

// CHECK-DAG: "name": "clock$prev"
// CHECK-DAG: "name": "clock"
// CHECK-DAG: "name": "q"
hw.module @Top(in %clock : !seq.clock, in %d : i8, out q : i8) {
  %r = seq.compreg %d, %clock : i8
  hw.output %r : i8
}
