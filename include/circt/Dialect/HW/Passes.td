//===-- Passes.td - HW pass definition file ----------------*- tablegen -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file defines the passes that work on the HW dialect.
//
//===----------------------------------------------------------------------===//

#ifndef CIRCT_DIALECT_HW_PASSES_TD
#define CIRCT_DIALECT_HW_PASSES_TD

include "mlir/Pass/PassBase.td"

def PrintInstanceGraph : Pass<"hw-print-instance-graph", "mlir::ModuleOp"> {
  let summary = "Print a DOT graph of the module hierarchy.";
}

def PrintHWModuleGraph : Pass<"hw-print-module-graph", "mlir::ModuleOp"> {
  let summary = "Print a DOT graph of the HWModule's within a top-level module.";
  let options = [
    Option<"verboseEdges", "verbose-edges", "bool", "false",
      "Print information on SSA edges (types, operand #, ...)">,
  ];
}

def IMDeadCodeElim : Pass<"hw-imdce", "mlir::ModuleOp"> {
  let summary = "Intermodule dead code elimination";
  let description = [{
    This pass performs inter-module liveness analysis and deletes dead code
    aggressively. A value is considered as alive if it is connected to a port
    of public modules or a value with a symbol. We first populate alive values
    into a set, and then propagate the liveness by looking at their dataflow.
  }];
  let statistics = [Statistic<"numErasedOps", "num-erased-ops",
                              "Number of operations erased">,
                    Statistic<"numErasedModules", "num-erased-modules",
                              "Number of modules erased">,
                    Statistic<"numRemovedPorts", "num-removed-ports",
                              "Number of ports erased">,
  ];
  let options = [Option<
                     "printLiveness", "print-liveness", "bool", "false",
                     "Print liveness analysis results before transformations.">,
  ];
}

def FlattenIO : Pass<"hw-flatten-io", "mlir::ModuleOp"> {
  let summary = "Flattens hw::Structure typed in- and output ports.";
  let options = [
    Option<"recursive", "recursive", "bool", "true",
      "Recursively flatten nested structs.">,
    Option<"flattenExtern", "flatten-extern", "bool", "false",
      "Flatten the extern modules also.">,
    Option<"joinChar", "join-char", "char", "'.'",
      "Use a custom character to construct the flattened names.">,
  ];
}

def FlattenModules : Pass<"hw-flatten-modules", "mlir::ModuleOp"> {
  let summary = "Eagerly inline private modules";
  let description = [{
    This pass eagerly inlines private HW modules into their instantiation sites.
    This is necessary for verification purposes, as model checking backends do not
    require or support the use of module hierarchy. For simulation, module hierarchies
    degenerate into a purely cosmetic construct, at which point it is beneficial
    to fully flatten the module hierarchy to simplify further analysis and
    optimization of state transfer arcs.

    By default, all private modules are inlined. The pass supports heuristics to
    control which modules are inlined based on their characteristics, and
    `hw-inline-marked` inlines the private modules another pass marked with
    the `hw.inline` attribute, whatever they contain.
  }];
  let options = [
    Option<"inlineEmpty", "hw-inline-empty", "bool", "true",
           "Inline modules that are empty (only contain hw.output)">,
    Option<"inlineNoOutputs", "hw-inline-no-outputs", "bool", "true",
           "Inline modules that have no output ports">,
    Option<"inlineSingleUse", "hw-inline-single-use", "bool", "true",
           "Inline modules that have only one use">,
    Option<"inlineSmall", "hw-inline-small", "bool", "true",
           "Inline modules that are small (fewer than smallThreshold operations)">,
    Option<"smallThreshold", "hw-small-threshold", "unsigned", "8",
           "Maximum number of operations for a module to be considered small">,
    Option<"inlineWithState", "hw-inline-with-state", "bool", "false",
           "Allow inlining of modules that contain state (seq.firreg operations)">,
    Option<"inlinePublic", "hw-inline-public", "bool", "false",
           "Inline public modules as well as private ones">,
    Option<"inlineAll", "hw-inline-all", "bool", "true",
           "Inline all private modules regardless of heuristics (default behavior)">,
    Option<"inlineMarked", "hw-inline-marked", "bool", "false",
           "Inline private modules marked with the `hw.inline` attribute">
  ];
}

def HWSpecialize : Pass<"hw-specialize", "mlir::ModuleOp"> {
  let summary = "Specializes instances of parametric hw.modules";
  let description = [{
    Any `hw.instance` operation instantiating a parametric `hw.module` will
    trigger a specialization procedure which resolves all parametric types and
    values within the module based on the set of provided parameters to the
    `hw.instance` operation. This specialized module is created as a new
    `hw.module` and the referring `hw.instance` operation is rewritten to
    instantiate the newly specialized module.
  }];
}

def VerifyInnerRefNamespace : Pass<"hw-verify-irn"> {
  let summary = "Verify InnerRefNamespaceLike operations, if not self-verifying.";
}

def HWAggregatePortsToInt : Pass<"hw-aggregate-ports-to-int",
                                  "mlir::ModuleOp"> {
  let summary = "Give array and struct ports integer types of the same bits";
  let description = [{
    Each port of a module or external module whose type is an array or a
    struct takes an integer type of the same bits instead: a module bitcasts
    its inputs to their former types and its outputs from them, and each
    instance bitcasts its operands and results likewise. With
    `hw-aggregate-to-comb`, this leaves a design no packed array or struct,
    as a Verilog-2005 emitter needs.
  }];
}

def HWAggregateToComb : Pass<"hw-aggregate-to-comb", "hw::HWModuleOp"> {
  let summary = "Lower aggregate operations to comb operations";
  let description = [{
    This pass lowers aggregate *operations* to comb operations within modules.
    Note that this pass does not lower ports. Ports lowering is handled
    by FlattenIO.

    This pass will change the behavior of out-of-bounds access of arrays,
    specifically the last element of the array is used as a value for
    out-of-bounds access.
  }];
  let dependentDialects = ["comb::CombDialect"];
}

def HWVectorization : Pass<"hw-vectorization", "hw::HWModuleOp"> {
  let summary = "Vectorizes bit-level operations in HW dialect";
  let description = [{
   This pass performs structural vectorization of hardware modules,
    merging scalar bit-level assignments into vectorized operations.
  }];
  let dependentDialects = ["circt::comb::CombDialect", "circt::hw::HWDialect"];
}

def HWParameterizeConstantPorts : Pass<"hw-parameterize-constant-ports",
                                       "mlir::ModuleOp"> {
  let summary = "Parametize constant ports on private modules";
  let description = [{
    This pass converts input ports on private modules into parameters when all
    instances pass constant values (or parameter values) to those ports.

    By converting constant ports to parameters, synthesis pipelines can
    recognize these values as compile-time constants through local analysis
    alone, without requiring inter-module analysis. This enables more precise
    timing information and better optimization of each instance independently,
    since the constant values are immediately visible at the module interface.
  }];
}

def HWDedup : Pass<"hw-dedup", "mlir::ModuleOp"> {
  let summary = "Deduplicate structurally equivalent modules";
  let description = [{
    This pass merges private `hw.module`s that are structurally equivalent and
    replaces the instances of the duplicates with instances of the module that
    is kept. A frontend that elaborates every parameter set into its own module
    produces many such duplicates: a parameter that only names an instance in
    its messages (an instance ID string, a bank number printed in a trace)
    makes otherwise identical modules distinct.

    Modules are hashed, bucketed by hash and type, and compared op by op, in
    order. Constants are compared at their uses, by value, so that where they
    are defined and which uses CSE made share one do not matter. Modules that
    differ only in hoistable uses of constants are merged too: each such use
    is routed to a new input port of the module that is kept, and every
    instance passes its own value. A constant operand that canonicalization
    dropped because it was the identity element of its operation (`x ^ 0`,
    `x & ~0`) matches the identity. The modules are visited bottom-up through
    the instance hierarchy, so that the parents of merged modules, which now
    instantiate the same module with different constant operands, can merge in
    turn.

    A use of a constant is hoistable if it only feeds, transitively, debug
    operations: prints, assertions and simulation control (`sim.print`,
    `sim.proc.print`, `verif.assert`, `sim.terminate`, ...), processes that
    contain nothing but such operations, and input ports of other modules that
    are debug-only in this sense. A constant that feeds hardware logic stays
    specialized, since turning it into a port would hide it from optimization;
    `hoist-logic-constants` hoists those as well. Hoisting preserves the
    semantics either way: the classification only decides what is worth
    merging.

    Identical private declarations, symbol operations without a body other
    than modules (such as `sim.func.dpi` declarations emitted once per
    elaborated module), are merged first, and their uses redirected.

    The input ports named `dedup_const*` that nothing reads are removed from
    the candidates, with the operands their instances passed: ports added
    for constants only prints and assertions read, by this pass or by a
    frontend that merged modules before it (ImportVerilog), whose prints were
    since removed or folded away.

    Public modules, modules with parameters, and modules referenced by any
    symbol or inner symbol reference other than an `hw.instance` are left
    untouched. The cost is linear in the size of the IR; hashing and
    comparison run in parallel.
  }];
  let options = [
    Option<"hoistDebugConstants", "hoist-debug-constants", "bool", "true",
           "Merge modules that differ in constants only used by debug "
           "operations, by turning those constants into input ports">,
    Option<"hoistLogicConstants", "hoist-logic-constants", "bool", "false",
           "Also merge modules that differ in constants that feed hardware "
           "logic, by turning those constants into input ports">,
  ];
  let statistics = [
    Statistic<"numModulesMerged", "num-modules-merged",
              "Number of modules merged into an equivalent module">,
    Statistic<"numPortsAdded", "num-ports-added",
              "Number of input ports added for hoisted constants">,
    Statistic<"numDeclsMerged", "num-decls-merged",
              "Number of declarations merged into an identical declaration">,
    Statistic<"numPortsRemoved", "num-ports-removed",
              "Number of unused `dedup_const*` input ports removed">,
  ];
}

def HWBypassInnerSymbols : Pass<"hw-bypass-inner-symbols", "hw::HWModuleOp"> {
  let summary = "Pass through values through inner symbols";
  let description = [{
    This pass moves inner symbols from ports to wires, then bypasses wire
    operations with inner symbols by replacing uses with their inputs while
    keeping the wire to preserve the symbol. This enables optimizations to
    cross symbol boundaries while maintaining symbol references.

    Warning: This transformation assumes that values associated with inner
    symbols are not mutated through inner symbols (e.g. force). This assumption
    may not hold in simulation, but is safe in synthesis. This pass treats
    inner symbols differently from the optimization-blocking semantics that
    other parts of CIRCT use, so it is opt-in and should only be used when
    the above assumptions hold.
  }];

  let statistics = [
    Statistic<"numPortsMoved", "num-ports-moved",
              "Number of inner symbols moved from ports to wires">
  ];
}

def HWConvertBitcasts : Pass<"hw-convert-bitcasts", "mlir::ModuleOp"> {
  let summary = "Convert hw.bitcast operations to bit extracts and concats";
  let description = [{
    This passes attempts to convert `hw.bitcast` operations on HW aggregates to
    functionally identical sequences of explicit aggregate and bit-access
    operations. It currently supports `!hw.array` and `!hw.struct` types.
  }];
  let options = [
    Option<"allowPartialConversion", "allow-partial-conversion", "bool",
           "false", "Ignore bitcasts involving unsupported types">
  ];
  let dependentDialects = ["comb::CombDialect"];
}

def HWExpandArrayWrites : Pass<"hw-expand-array-writes", "hw::HWModuleOp"> {
  let summary = "Expand conditional writes into arrays into per-element selects";
  let description = [{
    A conditional write of one element at a dynamic index, `if (c) x[i] = v`,
    arrives as a mux between the written array and the original one:
    `mux(c, inject(x, i, v), x)`. This pass rewrites it as an array of
    per-element selects, `create(mux(c & i == k, v, x[k]) for each k)`, which
    is what the statement means element by element; a mux of whole arrays
    costs a second level of selection per element in synthesis.

    It is not a canonicalization: a memory's write port has the same form,
    and memory detection (`seq-reg-of-vec-to-mem`) must see it first. Run it
    once memories are detected. Arrays of more than `max-elements` elements
    are left alone, as is a write whose result is used elsewhere too.
  }];
  let options = [
    Option<"maxElements", "max-elements", "unsigned", "64",
           "Leave arrays of more elements alone">,
  ];
  let dependentDialects = ["comb::CombDialect"];
}

#endif // CIRCT_DIALECT_HW_PASSES_TD
