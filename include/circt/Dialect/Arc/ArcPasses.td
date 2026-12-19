//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef CIRCT_DIALECT_ARC_ARCPASSES_TD
#define CIRCT_DIALECT_ARC_ARCPASSES_TD

include "mlir/IR/EnumAttr.td"
include "mlir/Pass/PassBase.td"

def AddTaps : Pass<"arc-add-taps", "mlir::ModuleOp"> {
  let summary = "Add taps to ports and wires such that they remain observable";
  let dependentDialects = ["arc::ArcDialect", "seq::SeqDialect"];
  let options = [
    Option<"tapPorts", "ports", "bool", "true", "Make module ports observable">,
    Option<"tapWires", "wires", "bool", "true", "Make wires observable">,
    Option<"tapNamedValues", "named-values", "bool", "false",
           "Make values with `sv.namehint` observable">
  ];
}

def AllocateState : Pass<"arc-allocate-state", "arc::ModelOp"> {
  let summary = "Allocate and layout the global simulation state";
  let dependentDialects = ["arc::ArcDialect"];
  let options = [Option<"insertTraceTaps", "trace-taps", "bool", "false",
                        "Insert TraceTap attributes for signal tracing">,
  ];
}

def ArcCanonicalizer : Pass<"arc-canonicalizer", "mlir::ModuleOp"> {
  let summary = "Simulation centric canonicalizations";
  let dependentDialects = ["hw::HWDialect",
                           "comb::CombDialect",
                           "arc::ArcDialect"];
  let statistics = [
    Statistic<"numArcArgsRemoved", "num-arc-args-removed",
      "Number of arguments removed from DefineOps">,
  ];
}

def Dedup : Pass<"arc-dedup", "mlir::ModuleOp"> {
  let summary = "Deduplicate identical arc definitions";
  let description = [{
    This pass deduplicates identical arc definitions. If two arcs differ only by
    constants, the constants are outlined such that the arc can be deduplicated.
  }];
  let dependentDialects = ["arc::ArcDialect"];
  let statistics = [
    Statistic<"dedupPassNumArcsDeduped", "dedupPassNumArcsDeduped",
      "Number of arcs deduped">,
    Statistic<"dedupPassTotalOps", "dedupPassTotalOps",
      "Total number of ops deduped">,
  ];
}

def PrintCostModel : Pass<"arc-print-cost-model", "mlir::ModuleOp"> {
  let summary = "A dummy pass to test analysis passes";
  let dependentDialects = ["arc::ArcDialect"];
  let statistics = [
    Statistic<"moduleCost", "Operation(s)",
      "Number of operations in the module">,
    Statistic<"packingCost", "Pack operations(s)",
      "Number of scalar to vector packking in the module">,
    Statistic<"shufflingCost", "Shuffle operation(s)",
      "Number of shuffles done to set up the VectorizeOps">,
    Statistic<"vectoroizeOpsBodyCost", "VectorizeOps Body Cost",
      "Number of operations inside the body of the VectorizeOps">,
    Statistic<"allVectorizeOpsCost", "All VectorizeOps Cost",
      "Total Cost of all VectorizeOps in the module">
  ];
}

def FindInitialVectors : Pass<"arc-find-initial-vectors", "mlir::ModuleOp"> {
  let summary = "Find initial groups of vectorizable ops";
  let dependentDialects = ["arc::ArcDialect"];
  let statistics = [
    Statistic<"numOfVectorizedOps", "vectorizedOps",
      "Total number of ops that were vectorized">,
    Statistic<"numOfSavedOps", "numOfSavedOps",
      "Total number of ops saved after FindInitialVectors pass">,
    Statistic<"biggestSeedVector", "biggestSeedVector",
      "Size of the biggest seed vector">,
    Statistic<"numOfVectorsCreated", "numOfVectorsCreated",
      "Total number of VectorizeOps the pass inserted">,
  ];
}

def InferContext : Pass<"arc-infer-context", "mlir::ModuleOp"> {
  let summary = "Resolve `arc.inferred_context` operations";
  let description = [{
    Replaces every `arc.inferred_context` with the concrete context of the
    model instance it belongs to, taken from the closest enclosing provider:
    The body of an `arc.model`, the body of an `arc.sim.instantiate` or a
    function that already carries an `!arc.context` argument. A private function
    that needs a context but does not provide one gains a `!arc.context`
    argument that is threaded in at each call site.
  }];
  let dependentDialects = ["arc::ArcDialect"];
}


def InferMemories : Pass<"arc-infer-memories", "mlir::ModuleOp"> {
  let summary = "Convert `FIRRTL_Memory` instances to dedicated memory ops";
  let dependentDialects = [
    "arc::ArcDialect", "comb::CombDialect", "seq::SeqDialect"
  ];
  let options = [
    Option<"tapPorts", "tap-ports", "bool", "true",
      "Make memory ports observable">,
    Option<"tapMemories", "tap-memories", "bool", "true",
      "Make memory contents observable">,
  ];
}

def InferRegisterArrays : Pass<"arc-infer-register-arrays",
                                "mlir::ModuleOp"> {
  let summary = "Convert registers written through a decoded index to memories";
  let description = [{
    Finds groups of registers (`seq.firreg`, `seq.compreg`) in a `hw.module`
    whose next states have one structure, apart from decoders `icmp eq X, k`
    with one constant k per register (k = 0..N-1) and the register's own
    value, and that change only when an index selects them. Each group becomes
    a `seq.firmem` of N words, read with latency 0 and written with latency 1,
    with one write port per decoded signal X; ports that write the same word
    write the same value, so the registers' write priority is kept. A mux tree
    selecting the words by the bits of an index becomes a read port at that
    index; other uses read at constant addresses. Registers with a reset, a
    preset or initial value or an inner symbol are not converted.
  }];
  let dependentDialects = [
    "comb::CombDialect", "hw::HWDialect", "seq::SeqDialect"
  ];
  let options = [
    Option<"minRows", "min-rows", "unsigned", "4",
      "Fewest words a group must have to become a memory">,
    Option<"depth", "depth", "unsigned", "4",
      "Levels of shared logic outside a register's own cone compared between "
      "the words of a group">,
  ];
  let statistics = [
    Statistic<"numFields", "fields", "Register groups converted to memories">,
    Statistic<"numRegisters", "registers", "Registers converted">,
    Statistic<"numWritePorts", "write-ports", "Write ports created">,
    Statistic<"numReadTrees", "read-trees",
      "Mux trees replaced by indexed reads">,
    Statistic<"numDeclined", "declined",
      "Groups with matching structure not converted">,
  ];
}

def InlineArcs : Pass<"arc-inline" , "mlir::ModuleOp"> {
  let summary = "Inline very small arcs";
  let statistics = [
    Statistic<"numInlinedArcs", "inlined-arcs", "Arcs inlined at a use site">,
    Statistic<"numRemovedArcs", "removed-arcs",
      "Arcs removed after full inlining">,
    Statistic<"numTrivialArcs", "trivial-arcs", "Arcs with very few ops">,
    Statistic<"numSingleUseArcs", "single-use-arcs", "Arcs with a single use">,
  ];
  let options = [
    Option<"intoArcsOnly", "into-arcs-only", "bool", "false",
           "Call operations to inline">,
    Option<"maxNonTrivialOpsInBody", "max-body-ops", "unsigned", "3",
           "Max number of non-trivial ops in the region to be inlined">,
  ];
}

def InferStateProperties : Pass<"arc-infer-state-properties",
                                "mlir::ModuleOp"> {
  let summary = "Add resets and enables explicitly to the state operations";
  let dependentDialects = ["circt::hw::HWDialect", "circt::comb::CombDialect"];
  let options = [
    Option<"detectEnables", "enables", "bool", "true", "Infer enable signals">,
    Option<"detectResets", "resets", "bool", "true", "Infer reset signals">,
  ];
  let statistics = [
    Statistic<"addedEnables", "added-enables",
      "Enables added explicitly to a StateOp">,
    Statistic<"addedResets", "added-resets",
      "Resets added explicitly to a StateOp">,
    Statistic<"missedEnables", "missed-enables",
      "Detected enables that could not be added explicitly to a StateOp">,
    Statistic<"missedResets", "missed-resets",
      "Detected resets that could not be added explicitly to a StateOp">,
  ];
}

def InsertRuntime : Pass<"arc-insert-runtime", "mlir::ModuleOp"> {
  let summary = "Insert structs and function calls for the ArcRuntime library";
  let dependentDialects = ["mlir::LLVM::LLVMDialect",  "mlir::scf::SCFDialect"];
  let options = [
    Option<"extraArgs", "extra-args", "std::string", "",
     "Extra arguments passed to the runtime when creating simulation instances">,
    Option<"traceFileName", "trace-file", "std::string", "",
     "Output file name for signal trace">
  ];
}

def LatencyRetiming : Pass<"arc-latency-retiming", "mlir::ModuleOp"> {
  let summary = "Push latencies through the design";
  let dependentDialects = ["arc::ArcDialect"];

  let statistics = [
    Statistic<"numOpsRemoved", "num-ops-removed",
      "Number of zero-latency passthrough states removed">,
    Statistic<"latencyUnitsSaved", "latency-units-saved",
      "Number of latency units saved by merging them in a successor state">
  ];
}

def LowerArcsToFuncs : Pass<"arc-lower-arcs-to-funcs", "mlir::ModuleOp"> {
  let summary = "Lower arc definitions into functions";
  let dependentDialects = ["mlir::func::FuncDialect", "mlir::LLVM::LLVMDialect"];
}

def ExtractModelFunctions
    : Pass<"arc-extract-model-functions", "mlir::ModuleOp"> {
  let summary = "Extract the initial, eval, and final functions of models";
  let description = [{
    Move the bodies of the `arc.initial` and `arc.final` ops of each model into
    separate functions and register them as the model's initializer and
    finalizer. Pure operations outside of the regions are cloned into the
    functions; all other values used by the regions must be arguments of the
    model.

    Afterwards, move all remaining operations of the model body into a separate
    function and register it as the model's eval function. Only the operations
    describing the model's storage layout, such as `arc.alloc_state` and
    `arc.root_input`, remain in the model. These must not have any uses, which
    is the case after state allocation.

    All functions take the same arguments as the model.
  }];
  let dependentDialects = ["mlir::func::FuncDialect", "mlir::scf::SCFDialect"];
}

def LowerContextOpsPass : Pass<"arc-lower-context-ops"> {
  let summary = "Lower core dialect ops that operate on the model context";
  let description = [{
    Convert the ops of other dialects that require the model context, such as
    `llhd.current_time`, into their Arc counterparts. This pass produces
    `arc.inferred_context` ops that are expected to be resolved later by
    `arc-infer-context`.
  }];
  let dependentDialects = ["arc::ArcDialect", "llhd::LLHDDialect"];
}

def LowerProcessesPass : Pass<"arc-lower-processes", "mlir::ModuleOp"> {
  let summary = "Outline and instantiate LLHD processes as coroutines";
  let description = [{
    Convert each `llhd.process` op into an `arc.coroutine.define` outside of the
    module, plus an `arc.coroutine.instance` inside the module where the process
    used to be.
  }];
  let dependentDialects = [
    "arc::ArcDialect",
    "comb::CombDialect",
    "hw::HWDialect",
    "llhd::LLHDDialect",
  ];
}

def LowerCoroutinesPass : Pass<"arc-lower-coroutines", "mlir::ModuleOp"> {
  let summary = "Lower coroutines to state machine functions";
  let description = [{
    Convert each `arc.coroutine.define` into a regular function that takes an
    explicit state and program counter as its leading arguments, and that
    dispatches to its entry block or one of its resume blocks accordingly.
    Values that are live across suspension points are persisted in the
    explicit state, which is a union with one struct variant per resume block.
    Calls to coroutines become regular function calls, and all uses of the
    opaque `!arc.coroutine_state` and `!arc.coroutine_pc` types anywhere in
    the IR are replaced with the concrete union and integer types computed for
    each coroutine.
  }];
  let dependentDialects = [
    "comb::CombDialect",
    "hw::HWDialect",
    "mlir::cf::ControlFlowDialect",
    "mlir::func::FuncDialect",
    "mlir::ub::UBDialect",
  ];
}

def LowerArrays : Pass<"arc-lower-arrays", "mlir::ModuleOp"> {
  let summary = "Lower arrays to use bufferized arrayrefs";
  let dependentDialects = ["arc::ArcDialect"];
}

def GenerateDriver : Pass<"arc-generate-driver", "mlir::ModuleOp"> {
  let summary = "Generate a simulation driver function for each model";
  let description = [{
    Emit a `func.func @<model>_main` for every `arc.model` that instantiates the
    model and drives it forward in time until no more events are scheduled: it
    repeatedly advances simulation time to the next scheduled wakeup and
    evaluates the model until no further wakeup is pending. This lets a model be
    run directly through the arcilator JIT without a hand-written driver loop.
  }];
  let dependentDialects = [
    "arc::ArcDialect",
    "mlir::arith::ArithDialect",
    "mlir::func::FuncDialect",
    "mlir::scf::SCFDialect",
  ];
}

def LowerLUT : Pass<"arc-lower-lut", "arc::DefineOp"> {
  let summary = "Lowers arc.lut into a comb and hw only representation.";
  let dependentDialects = ["hw::HWDialect", "comb::CombDialect"];
}

def LowerStatePass : Pass<"arc-lower-state", "mlir::ModuleOp"> {
  let summary = "Split state into read and write ops grouped by clock tree";
  let dependentDialects = [
    "arc::ArcDialect",
    "comb::CombDialect",
    "mlir::arith::ArithDialect",
    "mlir::LLVM::LLVMDialect",
    "mlir::func::FuncDialect",
    "mlir::scf::SCFDialect",
    "seq::SeqDialect",
  ];
}

def LowerVectorizationsMode : I32EnumAttr<
  "LowerVectorizationsModeEnum", "Lowering Mode", [
    I32EnumAttrCase<"Boundary", 0, "boundary">,
    I32EnumAttrCase<"Body", 1, "body">,
    I32EnumAttrCase<"InlineBody", 2, "inline-body">,
    I32EnumAttrCase<"Full", 3>,
  ]> {
  let cppNamespace = "circt::arc";
}

def LowerVectorizations : Pass<"arc-lower-vectorizations", "mlir::ModuleOp"> {
  let summary = "lower `arc.vectorize` operations";
  let description = [{
    This pass lowers `arc.vectorize` operations. By default, the operation will
    be fully lowered (i.e., the op disappears in the IR). Alternatively, it can
    be partially lowered.

    The "mode" pass option allows to only lower the boundary, only the body, or
    only inline the body given that both the boundary and the body are already
    lowered.

    The pass supports vectorization within scalar registers and SIMD
    vectorization and prioritizes vectorization by packing the vector elements
    into a scalar value if it can fit into 64 bits.

    Example:
    ```mlir
    hw.module @example(%in0: i8, %in1: i8, %in2: i8) -> (out0: i8, out1: i8) {
      %0:2 = arc.vectorize (%in0, %in1), (%in2, %in2) :
        (i8, i8, i8, i8) -> (i8, i8) {
      ^bb0(%arg0: i8, %arg1: i8):
        %1 = comb.and %arg0, %arg1 : i8
        arc.vectorize.return %1 : i8
      }
      hw.output %0#0, %0#1 : i8, i8
    }
    ```
    This piece of IR is lowered to the following fully vectorized IR:
    ```mlir
    hw.module @example(%in0: i8, %in1: i8, %in2: i8) -> (out0: i8, out1: i8) {
      %0 = comb.concat %in0, %in1 : i8, i8
      %1 = comb.concat %in2, %in2 : i8, i8
      %2 = comb.and %0, %1 : i16
      %3 = comb.extract %2 from 0 : (i16) -> i8
      %4 = comb.extract %2 from 8 : (i16) -> i8
      hw.output %3, %4 : i8, i8
    }
    ```
  }];

  let options = [
    Option<"mode", "mode", "circt::arc::LowerVectorizationsModeEnum",
           /*default=*/"circt::arc::LowerVectorizationsModeEnum::Full",
           "Select what should be lowered.",
           [{::llvm::cl::values(
             clEnumValN(circt::arc::LowerVectorizationsModeEnum::Boundary,
             "boundary", "Lower boundary only."),
             clEnumValN(circt::arc::LowerVectorizationsModeEnum::Body,
             "body", "Lower body only."),
             clEnumValN(circt::arc::LowerVectorizationsModeEnum::InlineBody,
             "inline-body", "Inline already vectorized ops only."),
             clEnumValN(circt::arc::LowerVectorizationsModeEnum::Full,
             "full", "Perform the complete lowering.")
           )}]>,
  ];

  let dependentDialects = [
    "arc::ArcDialect", "circt::comb::CombDialect", "mlir::arith::ArithDialect",
    "mlir::vector::VectorDialect",
  ];
}

def LowerVerifSimulationsPass : Pass<"arc-lower-verif-simulations",
                                     "mlir::ModuleOp"> {
  let summary = "Lower verif.simulation ops to main functions";
  let dependentDialects = [
    "arc::ArcDialect",
    "hw::HWDialect",
    "mlir::arith::ArithDialect",
    "mlir::cf::ControlFlowDialect",
    "mlir::func::FuncDialect",
    "mlir::scf::SCFDialect",
    "seq::SeqDialect",
  ];
}

def MakeTables : Pass<"arc-make-tables", "mlir::ModuleOp"> {
  let summary = "Transform appropriate arc logic into lookup tables";
  let dependentDialects = ["arc::ArcDialect"];
}

def MarkMemoryWrites : Pass<"arc-mark-memory-writes", "mlir::ModuleOp"> {
  let summary = "Flag in a state whether a model wrote a memory";
  let description = [{
    Gives every `arc.model` that writes a memory a state named `mem$written`
    (i1), after its other states, that each executed `arc.memory_write` sets
    to 1. The model never clears it; its driver does, and so learns whether an
    evaluation wrote a memory without comparing the memory's contents.
  }];
  let dependentDialects = ["hw::HWDialect"];
}

def ActivityPass : Pass<"arc-activity", "mlir::ModuleOp"> {
  let summary = "Evaluate only the regions of a model whose inputs changed";
  let description = [{
    Partitions the logic of every `arc.model` into regions and gives each
    region a flag in the model's state: a region executes only when a value it
    reads changed since its last execution, which makes an evaluation's cost
    follow the design's activity rather than its size (essential-signal
    simulation).

    The pass runs after state lowering (`arc-lower-state`, `arc-merge-ifs`),
    on the model's body block and, recursively, on the bodies of its top-level
    `scf.if` ops without results (the clock edges), whose conditions are
    computed on every evaluation. In each block:

    - The ops are grouped into atoms (an op joins the atom of its users when
      all of them are in one atom and moving it there crosses no access to a
      state it reads or writes) and the atoms, in the order of their last op,
      into regions of about `region-size` ops (a cut chosen to minimize the
      values crossing it).
    - A region executes if its flag is clear, and sets it first. A value one
      region computes and another reads is kept in a state of its own (a
      constant, a state read that no write separates from its reader is copied
      into the reader instead).
    - A write to a state, a memory, or such a value compares the new value with
      the old one and, if it differs, clears the flags of the regions that
      read it (and of its other writers). With `branchless=N`, a change that
      clears at most N flags is applied without a branch: the value stored
      unconditionally and each flag and-ed with the equality.
    - Each input that a region reads is compared with its value at the
      previous comparison, kept in a state, and clears the flags of its readers
      if it changed: on every evaluation, or, if only the regions of one clock
      edge read it, on that edge only (between edges they do not execute).
    - A region left with nothing to execute (every value it computed copied
      into its readers) is removed with its flag.
    - An op with a side effect (a non-pure DPI call, say) is never skipped: its
      region executes on every evaluation. A side effect under an `scf.if`
      marked `arc.on_change` (a combinational process's body, which executes
      only when one of its operands changed) does not prevent skipping.

    The flags start clear (a zeroed state), so the first evaluation executes
    every region. A driver that writes a model's state other than its inputs
    (a memory, say) after its first evaluation must clear the flags (the
    states named `act$<n>`) to have that write seen.
  }];
  let dependentDialects = ["arc::ArcDialect", "comb::CombDialect",
                           "hw::HWDialect", "mlir::scf::SCFDialect"];
  let options = [
    Option<"regionSize", "region-size", "unsigned", "48",
           "The size (ops) a region aims at">,
    Option<"branchless", "branchless", "unsigned", "0",
           "A change that clears at most this many flags is applied without "
           "a branch: the value stored unconditionally, each flag and-ed with "
           "the equality (0: always a branch)">,
    Option<"profile", "profile", "std::string", "\"\"",
           "A profile of a build without it: lines `<model> <region> "
           "<executions per cycle>`; the regions executed at least hot-rate "
           "times per cycle are not gated">,
    Option<"hotRate", "hot-rate", "double", "0.9",
           "The executions per cycle from which a profiled region is not "
           "gated">,
    Option<"packed", "packed", "bool", "false",
           "Pack the flags 64 to an i64 state (act$<word>): a change clears "
           "its targets with one and-not per word they share, without a "
           "branch with `branchless`">,
    Option<"splitBits", "split-bits", "bool", "false",
           "Clear a region that reads only some bits of an integer state "
           "(through extracts) only if one of those bits changed">,
    Option<"stats", "stats", "bool", "false",
           "Count each region's executions in a state named act$n<n>$w<ops>, "
           "and each change that clears flags in one named act$c<n>$<what>">,
  ];
  let statistics = [
    Statistic<"numRegions", "regions", "Regions with a flag">,
    Statistic<"numAlways", "always", "Ops executed on every evaluation">,
    Statistic<"numSlots", "slots", "Values kept in a state between regions">,
    Statistic<"numClones", "clones", "Values copied into the region reading them">,
    Statistic<"numInputs", "inputs", "Inputs compared with their last value">,
    Statistic<"numInputsInEdge", "inputs-in-edge", "Inputs compared in a clock edge only">,
    Statistic<"numSunk", "sunk", "Ops moved into the clock edge that reads them">,
    Statistic<"numIdle", "idle", "Regions removed with nothing left to execute">,
    Statistic<"numSplit", "split", "Changes split by the bits their readers read">,
    Statistic<"numHot", "hot", "Regions not gated, executed about every cycle in the profile">,
  ];
}

def MergeIfsPass : Pass<"arc-merge-ifs"> {
  let summary = "Merge control flow structures";
  let description = [{
    This pass optimizes control flow in a few ways. It moves operations closer
    to their earliest user, if possible sinking them into blocks if all uses are
    nested in the same block. It merges adjacent `scf.if` operations with the
    same condition. And it moves operations in between two `scf.if` operations
    ahead of the first if op to allow them to be merged. The pass runs on any
    SSACFG regions nested under the operation it is applied to.

    Note that this pass assumes that `!arc.state` and `!arc.memory` values can
    never alias. That is, different values are assumed to never point to the
    same storage location in simulation memory.
  }];
  let statistics = [
    Statistic<"numOpsSunk", "sunk", "Ops sunk into blocks">,
    Statistic<"numOpsMovedToUser", "moved-to-user", "Ops moved to first user">,
    Statistic<"numIfsMerged", "ifs-merged", "Adjacent scf.if ops merged">,
    Statistic<"numOpsMovedFromBetweenIfs", "moved-from-between-ifs",
      "Ops moved from between ifs to enable merging">,
    Statistic<"numIterations", "iterations",
      "Number of iterations until no more ops were sunk/merged">,
  ];
}

def MergeTaps : Pass<"arc-merge-taps", "hw::HWModuleOp"> {
  let summary = "Merge TapOps observing the same value in the same Block.";
  let dependentDialects = ["arc::ArcDialect"];
}

def MuxToControlFlow : Pass<"arc-mux-to-control-flow", "mlir::ModuleOp"> {
  let summary = "Convert muxes with large independent fan-ins to if-statements";
  let description = [{
    A mux whose arms have cones of logic that only that arm uses (its
    fan-in, stopping at values used elsewhere) becomes an `scf.if` holding
    each arm's cone, when the costlier cone costs at least `threshold`
    (runtime cost estimate): only the taken arm's cone is computed. Smaller muxes stay selects. An op joins a cone only if moving
    it to the mux is safe: free of memory effects, a call of a function that
    is, or a state read that no write to the same state (or other side
    effect) separates from the mux.
  }];
  let dependentDialects = ["mlir::scf::SCFDialect"];
  let options = [
    Option<"threshold", "threshold", "unsigned", "100",
      "Cost of an arm's cone for the conversion">
  ];
  let statistics = [
    Statistic<"numMuxesConverted", "num-muxes-converted",
      "Number of muxes that were converted to if-statements">,
    Statistic<"numMuxesRetained", "num-muxes-retained",
      "Number of muxes that were not converted">,
  ];
}

def SimplifyVariadicOps : Pass<"arc-simplify-variadic-ops", "mlir::ModuleOp"> {
  let summary = "Convert variadic ops into distributed binary ops";
  let statistics = [
    Statistic<"numOpsSkippedMultipleBlocks", "skipped-multiple-blocks",
      "Ops skipped due to operands in different blocks">,
    Statistic<"numOpsSimplified", "simplified",
      "Ops simplified into binary ops">,
    Statistic<"numOpsCreated", "created",
      "Ops created as part of simplification">,
    Statistic<"numOpsReordered", "reordered",
      "Ops where simplification reordered operands">,
  ];
}

def SplitFuncs : Pass<"arc-split-funcs", "mlir::ModuleOp"> {
  let summary = "Split large funcs into multiple smaller funcs";
  let dependentDialects = ["mlir::func::FuncDialect"];
  let options = [
    Option<"splitBound", "split-bound", "unsigned", "20000",
      "Size threshold (in ops) above which to split funcs">
  ];
  let statistics = [
    Statistic<"numFuncsCreated", "funcs-created",
      "Number of new functions created">,
  ];
}

def SplitLoops : Pass<"arc-split-loops", "mlir::ModuleOp"> {
  let summary = "Split arcs to break zero latency loops";
  let dependentDialects = ["arc::ArcDialect"];
  let statistics = [
    Statistic<"numArcsCreated", "created", "Arcs created during the splitting">,
    Statistic<"numArcsRemoved", "removed", "Arcs removed during the splitting">,
  ];
}

def StripSV : Pass<"arc-strip-sv", "mlir::ModuleOp"> {
  let summary = "Remove SV wire, reg, and assigns";
  let dependentDialects = ["arc::ArcDialect", "comb::CombDialect",
                           "hw::HWDialect", "seq::SeqDialect"];
  let options = [
    Option<"asyncResetsAsSync", "async-resets-as-sync", "bool", "false",
      "Treat asynchronous resets as synchronous.">
  ];
}

def RemoveI0Types : Pass<"arc-remove-i0-types", "mlir::ModuleOp"> {
  let summary = "Remove i0 types completely";
  let description = [{
    i0 types are tautologous and usually exist due to array<1xT> types. i0 is
    not valid in LLVM-IR, so we transform array<1xT> -> T and ban i0 types.
  }];
  let dependentDialects = ["arc::ArcDialect", "hw::HWDialect"];
}

def ResolveXMRRef : Pass<"arc-resolve-xmr", "mlir::ModuleOp"> {
  let summary = "Resolve sv.xmr.ref into direct signal references";
  let description = [{
    This pass traverses hw.hierpath metadata to replace sv.xmr.ref operations
    with direct SSA value references, preserving observability before flattening.
  }];

  let options = [
    Option<"lowerBlackBoxInternalToZero", "lower-blackbox-internal-to-zero",
           "bool", "false",
           "Lower unresolved references to internal blackbox symbols to constant zero.">
  ];

  let dependentDialects = [
    "circt::sv::SVDialect",
    "circt::hw::HWDialect"
  ];
}

def OutlineArcsPass : Pass<"arc-outline", "mlir::ModuleOp"> {
  let summary = "Outline side-effect-free ops into arcs";
  let description = [{
    Outline all side-effect-free operations in `hw.module`s into separate
    `arc.define`s and replace the original operations with `arc.call`s to the
    outlined arcs.

    The pass colors operations according to which operands on side-effecting
    operations they contribute to, and uses this color to group the operations
    into the largest arcs possible while not introducing additional cycles.
  }];
  let dependentDialects = ["circt::arc::ArcDialect", "circt::hw::HWDialect"];
  let statistics = [
    Statistic<"numUpdates", "color-updates", "Total op color updates">,
    Statistic<"numFixups", "color-fixups", "Lattice-based op color fixups">,
    Statistic<
      "numVacuousUpdates", "vacuous-updates",
      "Updates that did not change an op's color"
    >,
    Statistic<"numArcs", "arcs-created", "Number of arcs created">,
    Statistic<
      "numForwardRefs", "forward-refs",
      "Cyclical forward references within arcs"
    >,
    Statistic<
      "numClonedConstants", "consts-cloned",
      "Constants cloned into arcs"
    >,
  ];
}

#endif // CIRCT_DIALECT_ARC_ARCPASSES_TD
