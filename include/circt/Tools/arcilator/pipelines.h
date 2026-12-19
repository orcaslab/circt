//===- pipelines.h - Arcilator lowering pipelines -------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file declares the 'arcilator' lowering pipelines.
//
//===----------------------------------------------------------------------===//

#ifndef TOOLS_ARCILATOR_PIPELINES_H
#define TOOLS_ARCILATOR_PIPELINES_H

#include "mlir/Pass/PassManager.h"
#include "mlir/Pass/PassOptions.h"
#include "llvm/Support/CommandLine.h"

namespace circt {

// Pre-process the input such that it no longer contains any SV dialect ops
// and external modules that are relevant to the arc transformation are
// represented as intrinsic ops.
struct ArcPreprocessingOptions
    : mlir::PassPipelineOptions<ArcPreprocessingOptions> {
  Option<bool> observePorts{*this, "observe-ports",
                            llvm::cl::desc("Make all ports observable"),
                            llvm::cl::init(false)};

  Option<bool> observeWires{*this, "observe-wires",
                            llvm::cl::desc("Make all wires observable"),
                            llvm::cl::init(false)};

  Option<bool> observeNamedValues{
      *this, "observe-named-values",
      llvm::cl::desc("Make values with `sv.namehint` observable"),
      llvm::cl::init(false)};

  Option<bool> observeMemories{
      *this, "observe-memories",
      llvm::cl::desc("Make all memory contents observable"),
      llvm::cl::init(false)};

  Option<bool> asyncResetsAsSync{
      *this, "async-resets-as-sync",
      llvm::cl::desc("Treat asynchronous firreg resets as synchronous"),
      llvm::cl::init(false)};

  Option<unsigned> registerArrays{
      *this, "register-arrays",
      llvm::cl::desc("Convert groups of at least N registers written through "
                     "a decoded index to memories (0: off)"),
      llvm::cl::init(0)};
};
void populateArcPreprocessingPipeline(
    mlir::OpPassManager &pm, const ArcPreprocessingOptions &options = {});

// Restructure the input from a `hw.module` hierarchy to a collection of arcs.
struct ArcConversionOptions : mlir::PassPipelineOptions<ArcConversionOptions> {
  Option<bool> observeRegisters{*this, "observe-registers",
                                llvm::cl::desc("Make all registers observable"),
                                llvm::cl::init(false)};

  Option<bool> shouldDedup{*this, "dedup", llvm::cl::desc("Deduplicate arcs"),
                           llvm::cl::init(true)};
};
void populateArcConversionPipeline(mlir::OpPassManager &pm,
                                   const ArcConversionOptions &options = {});

// Perform arc-level optimizations that are not specific to software
// simulation.
struct ArcOptimizationOptions
    : mlir::PassPipelineOptions<ArcOptimizationOptions> {
  Option<bool> shouldDedup{*this, "dedup", llvm::cl::desc("Deduplicate arcs"),
                           llvm::cl::init(true)};

  Option<bool> shouldDetectEnables{
      *this, "detect-enables",
      llvm::cl::desc("Infer enable conditions for states to avoid computation"),
      llvm::cl::init(true)};

  Option<bool> shouldDetectResets{
      *this, "detect-resets",
      llvm::cl::desc("Infer reset conditions for states to avoid computation"),
      llvm::cl::init(false)};

  Option<bool> shouldMakeLUTs{
      *this, "lookup-tables",
      llvm::cl::desc("Optimize arcs into lookup tables"), llvm::cl::init(true)};
};
void populateArcOptimizationPipeline(
    mlir::OpPassManager &pm, const ArcOptimizationOptions &options = {});

// Lower stateful arcs into explicit state reads and writes.
struct ArcStateLoweringOptions
    : mlir::PassPipelineOptions<ArcStateLoweringOptions> {
  Option<bool> shouldInline{*this, "inline", llvm::cl::desc("Inline arcs"),
                            llvm::cl::init(true)};
  Option<bool> activity{
      *this, "activity",
      llvm::cl::desc("Evaluate only the regions whose inputs changed"),
      llvm::cl::init(false)};
  Option<unsigned> activityRegionSize{
      *this, "activity-region-size",
      llvm::cl::desc("The size (ops) an activity region aims at"),
      llvm::cl::init(48)};
  Option<unsigned> activityBranchless{
      *this, "activity-branchless",
      llvm::cl::desc("Apply a change that clears at most this many activity "
                     "flags without a branch (0: always a branch)"),
      llvm::cl::init(0)};
  Option<bool> markMemoryWrites{
      *this, "mark-memory-writes",
      llvm::cl::desc("Flag in a state (mem$written) whether an evaluation "
                     "wrote a memory"),
      llvm::cl::init(false)};
  Option<bool> activityPacked{
      *this, "activity-packed",
      llvm::cl::desc("Pack the activity flags 64 to a word"),
      llvm::cl::init(false)};
  Option<bool> activitySplitBits{
      *this, "activity-split-bits",
      llvm::cl::desc("Clear an activity region that reads only some bits of "
                     "a state only if one of them changed"),
      llvm::cl::init(false)};
  Option<std::string> activityProfile{
      *this, "activity-profile",
      llvm::cl::desc("An activity profile (lines `<model> <region> <executions "
                     "per cycle>`): the regions executed about every cycle "
                     "are not gated")};
  Option<double> activityHotRate{
      *this, "activity-hot-rate",
      llvm::cl::desc("Executions per cycle from which a profiled region is "
                     "not gated"),
      llvm::cl::init(0.9)};
  Option<bool> activityStats{
      *this, "activity-stats",
      llvm::cl::desc("Count each activity region's executions in the state"),
      llvm::cl::init(false)};
};
void populateArcStateLoweringPipeline(
    mlir::OpPassManager &pm, const ArcStateLoweringOptions &options = {});

// Allocate states.
struct ArcStateAllocationOptions
    : mlir::PassPipelineOptions<ArcStateAllocationOptions> {
  Option<unsigned> splitFuncsThreshold{
      *this, "split-funcs-threshold",
      llvm::cl::desc("Split large MLIR functions that occur above the given "
                     "size threshold"),
      llvm::cl::ValueOptional};
  Option<unsigned> muxToControlFlow{
      *this, "mux-to-control-flow",
      llvm::cl::desc("Lower muxes whose arms' own cones cost at least this "
                     "much to control flow (0: none)"),
      llvm::cl::init(0)};
  Option<bool> insertTraceTaps{
      *this, "trace-taps",
      llvm::cl::desc("Insert trace instrumentation for observed values"),
      llvm::cl::init(false)};
};
void populateArcStateAllocationPipeline(
    mlir::OpPassManager &pm, const ArcStateAllocationOptions &options = {});

// Lower the arcs and update functions to LLVM. This pipeline lowers modules to
// LLVM IR.
struct ArcToLLVMOptions : mlir::PassPipelineOptions<ArcToLLVMOptions> {
  Option<bool> noGenerateDriver{
      *this, "no-generate-driver",
      llvm::cl::desc("Don't emit a simulation driver function for each model"),
      llvm::cl::init(false)};
  Option<std::string> extraRuntimeArgs{
      *this, "extra-runtime-args",
      llvm::cl::desc(
          "Extra arguments passed to the runtime library for JIT runs"),
      llvm::cl::init("")};
  Option<std::string> traceFileName{
      *this, "trace-file", llvm::cl::desc("Output file for signal traces"),
      llvm::cl::init("")};
  Option<bool> bufferizeArrays{
      *this, "bufferize-arrays",
      llvm::cl::desc("Bufferize arrays before lowering to LLVM"),
      llvm::cl::init(true)};
};
void populateArcToLLVMPipeline(mlir::OpPassManager &pm,
                               const ArcToLLVMOptions &options = {});

} // namespace circt

#endif // TOOLS_ARCILATOR_PIPELINE_H
