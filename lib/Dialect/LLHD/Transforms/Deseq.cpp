//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "DeseqUtils.h"
#include "circt/Dialect/Comb/CombOps.h"
#include "circt/Dialect/HW/HWOps.h"
#include "circt/Dialect/HW/HWTypeInterfaces.h"
#include "circt/Dialect/HW/InnerSymbolNamespace.h"
#include "circt/Dialect/LLHD/LLHDOps.h"
#include "circt/Dialect/LLHD/LLHDPasses.h"
#include "circt/Dialect/SV/SVAttributes.h"
#include "circt/Dialect/Seq/SeqOps.h"
#include "circt/Dialect/Sim/SimOps.h"
#include "mlir/Analysis/Liveness.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlowOps.h"
#include "mlir/IR/Dominance.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/Matchers.h"
#include "mlir/Transforms/RegionUtils.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/GenericIteratedDominanceFrontier.h"

// Provide a `llhd-deseq` debug option for some high-level observability, and
// `llhd-deseq-verbose` for additional prints that trace out concrete values
// propagated across the IR.
#define DEBUG_TYPE "llhd-deseq"
#define VERBOSE_DEBUG(...) DEBUG_WITH_TYPE(DEBUG_TYPE "-verbose", __VA_ARGS__)

namespace circt {
namespace llhd {
#define GEN_PASS_DEF_DESEQPASS
#include "circt/Dialect/LLHD/LLHDPasses.h.inc"
} // namespace llhd
} // namespace circt

using namespace mlir;
using namespace circt;
using namespace llhd;
using namespace deseq;
using llvm::SmallSetVector;

namespace {

/// Trace a block argument back through the CFG to find a unique defining value.
/// If all predecessor branches pass the same value for this argument, return
/// that value. Otherwise return the original block argument.
static Value canonicalizeBlockArg(BlockArgument arg,
                                  SmallPtrSetImpl<Block *> &visited) {
  Block *block = arg.getOwner();
  if (!visited.insert(block).second)
    return arg; // Cycle detected, bail out.

  Value candidate;
  for (auto *pred : block->getPredecessors()) {
    auto *term = pred->getTerminator();
    Value passedValue;

    // Handle branch operations.
    if (auto br = dyn_cast<cf::BranchOp>(term)) {
      if (br.getDest() == block)
        passedValue = br.getDestOperands()[arg.getArgNumber()];
    } else if (auto condBr = dyn_cast<cf::CondBranchOp>(term)) {
      if (condBr.getTrueDest() == block)
        passedValue = condBr.getTrueDestOperands()[arg.getArgNumber()];
      else if (condBr.getFalseDest() == block)
        passedValue = condBr.getFalseDestOperands()[arg.getArgNumber()];
    } else if (auto wait = dyn_cast<WaitOp>(term)) {
      if (wait.getDest() == block)
        passedValue = wait.getDestOperands()[arg.getArgNumber()];
    } else {
      // Unknown terminator, can't trace.
      return arg;
    }

    if (!passedValue)
      return arg;

    // Recursively trace if this is also a block argument.
    if (auto passedArg = dyn_cast<BlockArgument>(passedValue))
      passedValue = canonicalizeBlockArg(passedArg, visited);

    // Check if all predecessors pass the same value.
    if (!candidate)
      candidate = passedValue;
    else if (candidate != passedValue)
      return arg; // Different values from different preds.
  }

  return candidate ? candidate : arg;
}

/// The bits of a constant integer or aggregate value, as an integer attribute
/// of its width, or null if the value is not a constant.
static IntegerAttr getConstantBits(Value value) {
  Attribute attr;
  if (!matchPattern(value, m_Constant(&attr)))
    return {};
  if (auto intAttr = dyn_cast<IntegerAttr>(attr))
    return intAttr;
  APInt bits;
  auto fields = dyn_cast<ArrayAttr>(attr);
  if (!fields ||
      failed(hw::aggregateAttrToAPInt(value.getType(), fields, bits)))
    return {};
  return IntegerAttr::get(
      IntegerType::get(value.getContext(), bits.getBitWidth()), bits);
}

/// The bits a signal's constant initializer gives to `ref`, the signal itself
/// or a projection of it with constant positions (a struct field, an array
/// element, a bit range), or null. Struct fields lie first field highest, array
/// elements element 0 lowest, as hw aggregates are laid out in bits.
static IntegerAttr getInitBits(Value ref) {
  if (auto sigOp = ref.getDefiningOp<llhd::SignalOp>())
    return sigOp.getInit() ? getConstantBits(sigOp.getInit()) : IntegerAttr();
  uint64_t offset = 0;
  // A projection: find the root's bits, then this part's offset in them.
  Value cur = ref;
  while (!cur.getDefiningOp<llhd::SignalOp>()) {
    auto *op = cur.getDefiningOp();
    if (!op)
      return {};
    if (auto get = dyn_cast<llhd::SigArrayGetOp>(op)) {
      IntegerAttr index;
      if (!matchPattern(get.getIndex(), m_Constant(&index)))
        return {};
      auto elemWidth = hw::getBitWidth(get.getResult().getType().getNestedType());
      if (elemWidth < 0)
        return {};
      offset += index.getValue().getZExtValue() * elemWidth;
      cur = get.getInput();
    } else if (auto ext = dyn_cast<llhd::SigStructExtractOp>(op)) {
      auto structTy = hw::type_dyn_cast<hw::StructType>(ext.getInput().getType().getNestedType());
      if (!structTy)
        return {}; // a union's members overlap
      uint64_t below = 0;
      bool after = false;
      for (auto field : structTy.getElements()) {
        if (after)
          below += hw::getBitWidth(field.type);
        if (field.name == ext.getFieldAttr())
          after = true;
      }
      offset += below;
      cur = ext.getInput();
    } else if (auto ext = dyn_cast<llhd::SigExtractOp>(op)) {
      IntegerAttr low;
      if (!matchPattern(ext.getLowBit(), m_Constant(&low)))
        return {};
      offset += low.getValue().getZExtValue();
      cur = ext.getInput();
    } else {
      return {};
    }
  }
  auto rootBits = getInitBits(cur);
  auto width = hw::getBitWidth(cast<llhd::RefType>(ref.getType()).getNestedType());
  if (!rootBits || width <= 0 || offset + width > rootBits.getValue().getBitWidth())
    return {};
  APInt part = rootBits.getValue().lshr(offset).trunc(width);
  return IntegerAttr::get(IntegerType::get(ref.getContext(), width), part);
}

/// Convert a value into a (base, fieldID, bitID, bitWidth) key.
///
/// - `fieldID == 0` denotes the whole value.
/// - `fieldID != 0` denotes a stable subfield of `base`.
/// - `bitID != 0` denotes an additional bit/slice projection within the
///   selected subfield (e.g., `comb.extract` from an array element).
/// - `bitWidth != 0` denotes the width (in bits) of the final extracted slice.
///
/// This is used to unify equivalent projections across different SSA values in
/// the process CFG (e.g., past/present clock bits extracted from an observed
/// bus).
static ValueField getValueField(Value value) {
  if (!value)
    return {};

  // Struct field.
  if (auto se = value.getDefiningOp<hw::StructExtractOp>()) {
    Value base = se.getInput();
    if (auto arg = dyn_cast<BlockArgument>(base)) {
      SmallPtrSet<Block *, 4> visited;
      base = canonicalizeBlockArg(arg, visited);
    }
    auto baseVF = getValueField(base);

    auto structType =
        hw::type_dyn_cast<hw::StructType>(se.getInput().getType());
    if (!structType)
      return {value, 0, value};

    uint64_t idx = se.getFieldIndex();
    uint64_t childID = hw::FieldIdImpl::getFieldID(structType, idx);
    return {baseVF.value, baseVF.fieldID + childID, value};
  }

  // Array element with constant index.
  if (auto ae = value.getDefiningOp<hw::ArrayGetOp>()) {
    Value base = ae.getInput();
    Value index = ae.getIndex();

    // Fold `array_get (array_slice ...)` into an access of the original array
    // if both indices are constant.
    std::optional<uint64_t> idx;
    if (auto cst = index.getDefiningOp<hw::ConstantOp>())
      idx = cst.getValue().getZExtValue();

    if (auto slice = base.getDefiningOp<hw::ArraySliceOp>()) {
      if (auto sliceIdx = slice.getLowIndex().getDefiningOp<hw::ConstantOp>())
        if (auto getIdx = index.getDefiningOp<hw::ConstantOp>()) {
          idx = sliceIdx.getValue().getZExtValue() +
                getIdx.getValue().getZExtValue();
          base = slice.getInput();
        }
    }

    if (!idx)
      return {value, 0, value};

    if (auto arg = dyn_cast<BlockArgument>(base)) {
      SmallPtrSet<Block *, 4> visited;
      base = canonicalizeBlockArg(arg, visited);
    }
    auto baseVF = getValueField(base);

    if (auto arrayType = dyn_cast<hw::ArrayType>(base.getType())) {
      uint64_t childID = hw::FieldIdImpl::getFieldID(arrayType, *idx);
      return {baseVF.value, baseVF.fieldID + childID, value};
    }
    if (auto arrayType = dyn_cast<hw::UnpackedArrayType>(base.getType())) {
      uint64_t childID = hw::FieldIdImpl::getFieldID(arrayType, *idx);
      return {baseVF.value, baseVF.fieldID + childID, value};
    }

    return {value, 0, value};
  }

  // Bit slice with static low bit: use lowBit+1 to distinguish from whole.
  if (auto ext = value.getDefiningOp<comb::ExtractOp>()) {
    Value base = ext.getInput();
    if (auto arg = dyn_cast<BlockArgument>(base)) {
      SmallPtrSet<Block *, 4> visited;
      base = canonicalizeBlockArg(arg, visited);
    }
    auto baseVF = getValueField(base);
    uint64_t lowBit = static_cast<uint64_t>(ext.getLowBit());
    auto intType = dyn_cast<IntegerType>(ext.getType());
    if (!intType)
      return {value, 0, value};
    uint64_t bitWidth = intType.getWidth();

    // Integer root: accumulate the low bit into the root `fieldID`.
    if (baseVF.value.getType().isSignlessInteger()) {
      uint64_t fieldID = baseVF.fieldID ? baseVF.fieldID + lowBit : lowBit + 1;
      return {baseVF.value, fieldID, value, 0, bitWidth};
    }

    // Non-integer root: interpret extracts as bit/slice projections within a
    // selected aggregate field.
    if (baseVF.fieldID == 0)
      return {value, 0, value};
    uint64_t bitID = baseVF.bitID ? baseVF.bitID + lowBit : lowBit + 1;
    return {baseVF.value, baseVF.fieldID, value, bitID, bitWidth};
  }

  // Fallback: whole value.
  return {value, 0, value};
}

/// The work horse promoting processes into concrete registers.
struct Deseq {
  Deseq(ProcessOp process) : process(process) {}
  LogicalResult deseq();

  bool analyzeProcess();
  Value tracePastValue(Value pastValue);

  TruthTable computeBoolean(Value value);
  ValueTable computeValue(Value value);
  TruthTable computeBoolean(ValueField value);
  TruthTable computeBoolean(OpResult value);
  ValueTable computeValue(OpResult value);
  TruthTable computeBoolean(BlockArgument value);
  ValueTable computeValue(BlockArgument arg);
  TruthTable computeBlockCondition(Block *block);
  TruthTable computeSuccessorCondition(BlockOperand &operand);
  TruthTable computeSuccessorBoolean(BlockOperand &operand, unsigned argIdx);
  ValueTable computeSuccessorValue(BlockOperand &operand, unsigned argIdx);

  bool matchDrives();
  bool matchDrive(DriveInfo &drive);
  bool matchDPICalls();
  bool matchDriveClock(DriveInfo &drive,
                       ArrayRef<std::pair<DNFTerm, ValueEntry>> valueTable);
  bool
  matchDriveClockAndReset(DriveInfo &drive,
                          ArrayRef<std::pair<DNFTerm, ValueEntry>> valueTable);

  Value materializeProjection(OpBuilder &builder, Location loc, Value value,
                              SmallDenseMap<Value, Value, 8> &cache);

  LogicalResult implementRegisters();
  LogicalResult implementRegister(DriveInfo &drive);

  Value specializeValue(Value value, FixedValues fixedValues);
  ValueRange specializeProcess(FixedValues fixedValues);

  /// The process we are desequentializing.
  ProcessOp process;
  /// The single wait op of the process.
  WaitOp wait;
  /// The boolean values observed by the wait. These trigger the process and
  /// may cause the described register to update its value.
  SmallSetVector<ValueField, 2> triggers;
  /// The values carried from the past into the present as destination operands
  /// of the wait op. These values are guaranteed to also be contained in
  /// `triggers`.
  SmallVector<Value, 2> pastValues;
  /// The conditional drive operations fed by this process.
  SmallVector<DriveInfo> driveInfos;
  /// Specializations of the process for different trigger values.
  SmallDenseMap<FixedValues, ValueRange, 2> specializedProcesses;
  /// A cache of `seq.to_clock` ops.
  SmallDenseMap<Value, Value, 1> materializedClockCasts;
  /// A cache of `seq.clock_inv` ops.
  SmallDenseMap<Value, Value, 1> materializedClockInverters;
  /// A cache of `comb.xor` ops used as inverters.
  SmallDenseMap<Value, Value, 1> materializedInverters;
  /// A map of operations that have been checked to be valid reset values.
  DenseMap<Operation *, bool> staticOps;
  /// The DPI calls in the process (`always @(posedge clk) if (en) f(a, q);`).
  /// A call is made at the clock edge, and the registers it feeds hold its
  /// results: such a call becomes a clocked `sim.func.dpi.call`, whose results
  /// are those registers (see `matchDPICalls`).
  SmallVector<sim::DPICallOp> dpiCalls;
  /// The `$time` reads of the process. A register samples the time of its
  /// clock edge: each read moves out of the process once it is lowered.
  SmallVector<CurrentTimeOp> timeReads;
  /// The clocked call that replaces each DPI call of the process.
  DenseMap<Operation *, sim::DPICallOp> clockedCalls;
  /// The drives whose registers hold a DPI call's result: the call, the result.
  DenseMap<Operation *, std::pair<sim::DPICallOp, unsigned>> dpiDrives;

  /// The boolean expression computed for an `i1` value in the IR.
  DenseMap<ValueField, TruthTable> booleanLattice;
  /// The value table computed for an SSA value in the IR. This essentially
  /// lists what values an SSA value assumes under certain conditions.
  DenseMap<Value, ValueTable> valueLattice;
  /// The condition under which control flow reaches a block. The block
  /// immediately following the wait op has this set to true; any further
  /// conditional branches will refine the condition of successor blocks.
  DenseMap<Block *, TruthTable> blockConditionLattice;
  /// The condition under which control flows along a terminator's block operand
  /// to its destination.
  DenseMap<BlockOperand *, TruthTable> successorConditionLattice;
  /// The boolean expression passed from a terminator to its destination as a
  /// destination block operand.
  DenseMap<std::pair<BlockOperand *, unsigned>, TruthTable>
      successorBooleanLattice;
  /// The value table passed from a terminator to its destination as a
  /// destination block operand.
  DenseMap<std::pair<BlockOperand *, unsigned>, ValueTable>
      successorValueLattice;

private:
  // Utilities to create boolean truth tables. These make working with truth
  // tables easier, since the calling code doesn't have to care about how
  // triggers and unknown value markers are packed into truth table columns.
  TruthTable getPoisonBoolean() const { return TruthTable::getPoison(); }
  TruthTable getUnknownBoolean() const {
    return TruthTable::getTerm(triggers.size() * 2 + 1, 0);
  }
  TruthTable getConstBoolean(bool value) const {
    return TruthTable::getConst(triggers.size() * 2 + 1, value);
  }
  TruthTable getPastTrigger(unsigned triggerIndex) const {
    return TruthTable::getTerm(triggers.size() * 2 + 1, triggerIndex * 2 + 1);
  }
  TruthTable getPresentTrigger(unsigned triggerIndex) const {
    return TruthTable::getTerm(triggers.size() * 2 + 1, triggerIndex * 2 + 2);
  }

  // Utilities to create value tables. These make working with value tables
  // easier, since the calling code doesn't have to care about how the truth
  // tables and value tables are constructed.
  ValueTable getUnknownValue() const {
    return ValueTable(getConstBoolean(true), ValueEntry::getUnknown());
  }
  ValueTable getPoisonValue() const {
    return ValueTable(getConstBoolean(true), ValueEntry::getPoison());
  }
  ValueTable getKnownValue(Value value) const {
    return ValueTable(getConstBoolean(true), value);
  }
};
} // namespace

/// Try to lower the process to a set of registers.
LogicalResult Deseq::deseq() {
  // Check whether the process meets the basic criteria for being replaced by a
  // register. This includes having only a single `llhd.wait` op and feeding
  // only particular kinds of `llhd.drv` and `llhd.assign` ops.
  if (!analyzeProcess())
    return success();
  LLVM_DEBUG({
    llvm::dbgs() << "Desequentializing " << process.getLoc() << "\n";
    llvm::dbgs() << "- Feeds " << driveInfos.size() << " conditional drives\n";
    llvm::dbgs() << "- " << triggers.size() << " potential triggers:\n";
    for (auto [index, trigger] : llvm::enumerate(triggers)) {
      llvm::dbgs() << "  - ";
      trigger.getProjected().printAsOperand(llvm::dbgs(), OpPrintingFlags());
      llvm::dbgs() << ": past " << getPastTrigger(index);
      llvm::dbgs() << ", present " << getPresentTrigger(index);
      llvm::dbgs() << "\n";
    }
  });

  // For each drive fed by this process determine the exact triggers that cause
  // them to drive a new value, and ensure that the behavior can be represented
  // by a register.
  if (!matchDrives())
    return success();
  if (!matchDPICalls())
    return success();

  // The process reads the time only after a clock edge: the register samples
  // the time at that edge, which is the time read outside the process.
  if (!timeReads.empty()) {
    // The blocks that run before the first wait (at time zero).
    SmallPtrSet<Block *, 8> beforeWait;
    SmallVector<Block *> worklist{&process.getBody().front()};
    while (!worklist.empty()) {
      auto *block = worklist.pop_back_val();
      if (!beforeWait.insert(block).second || block == wait->getBlock())
        continue;
      llvm::append_range(worklist, block->getSuccessors());
    }
    for (auto time : timeReads) {
      if (beforeWait.contains(time->getBlock())) {
        LLVM_DEBUG(llvm::dbgs() << "- Aborting: time read before the wait\n");
        return success();
      }
    }
  }
  for (auto time : timeReads)
    time->moveBefore(process);

  // Make the drives unconditional and capture the conditional behavior as
  // register operations.
  if (failed(implementRegisters()))
    return failure();

  // At this point the process has been replaced with specialized versions of it
  // for the different triggers and can be removed.
  process.erase();
  return success();
}

//===----------------------------------------------------------------------===//
// Process Analysis
//===----------------------------------------------------------------------===//

/// Determine whether we can desequentialize the current process. Also gather
/// the wait and drive ops that are relevant.
bool Deseq::analyzeProcess() {
  // We can only desequentialize processes with no side-effecting ops besides
  // the `WaitOp` or `HaltOp` terminators.
  for (auto &block : process.getBody()) {
    for (auto &op : block) {
      if (isa<WaitOp, HaltOp>(op))
        continue;
      // A `$time` read after the wait reads the time of the trigger.
      if (auto time = dyn_cast<CurrentTimeOp>(op)) {
        timeReads.push_back(time);
        continue;
      }
      // A DPI call is checked once the registers are known (`matchDPICalls`).
      if (auto call = dyn_cast<sim::DPICallOp>(op);
          call && !call.getClock() && !call.getEnable() &&
          call->getNumResults() != 0) {
        dpiCalls.push_back(call);
        continue;
      }
      if (!isMemoryEffectFree(&op)) {
        LLVM_DEBUG({
          llvm::dbgs() << "Skipping " << process.getLoc()
                       << ": contains side-effecting op ";
          op.print(llvm::dbgs(), OpPrintingFlags().skipRegions());
          llvm::dbgs() << "\n";
        });
        return false;
      }
    }
  }

  // Find the single wait op.
  for (auto &block : process.getBody()) {
    if (auto candidate = dyn_cast<WaitOp>(block.getTerminator())) {
      if (wait) {
        LLVM_DEBUG(llvm::dbgs() << "Skipping " << process.getLoc()
                                << ": has multiple waits\n");
        return false;
      }
      wait = candidate;
    }
  }
  if (!wait) {
    LLVM_DEBUG(llvm::dbgs()
               << "Skipping " << process.getLoc() << ": has no wait\n");
    return false;
  }

  // Ensure that all process results lead to conditional drive operations.
  SmallPtrSet<Operation *, 8> seenDrives;
  for (auto &use : process->getUses()) {
    auto driveOp = dyn_cast<DriveLikeOp>(use.getOwner());
    if (!driveOp) {
      LLVM_DEBUG(llvm::dbgs()
                 << "Skipping " << process.getLoc() << ": feeds non-drive "
                 << use.getOwner()->getLoc() << "\n");
      return false;
    }
    // We can only deal with conditional drives.
    if (!driveOp.getEnable()) {
      LLVM_DEBUG(llvm::dbgs()
                 << "Skipping " << process.getLoc()
                 << ": feeds unconditional drive " << driveOp << "\n");
      return false;
    }

    // We can only deal with the process result being used as drive value or
    // condition.
    if (&use != &driveOp.getValueMutable()[0] &&
        !llvm::is_contained(
            llvm::make_pointer_range(driveOp.getEnableMutable()), &use)) {
      LLVM_DEBUG(llvm::dbgs()
                 << "Skipping " << process.getLoc()
                 << ": feeds drive operand that is neither value nor enable: "
                 << driveOp << "\n");
      return false;
    }

    if (!seenDrives.insert(driveOp).second)
      continue;

    driveInfos.push_back(DriveInfo(driveOp));
  }

  // Collect triggers from observed values. We support either:
  // 1. Direct i1 observed values (traditional case)
  // 2. Non-i1 observed values where dest operands are i1 projections (e.g.,
  //    comb.extract) - in this case the projections become the triggers
  bool hasNonI1Observed = false;
  for (auto value : wait.getObserved()) {
    if (!value.getType().isSignlessInteger(1))
      hasNonI1Observed = true;
  }

  if (!hasNonI1Observed) {
    // Traditional case: observed values are i1, use them directly as triggers.
    for (auto value : wait.getObserved())
      triggers.insert(getValueField(value));
  } else {
    // Projected clock case: find i1 dest operands that are projections of
    // observed values. These become our triggers.
    for (auto operand : wait.getDestOperands()) {
      if (!operand.getType().isSignlessInteger(1))
        continue;
      auto vf = getValueField(operand);
      // Check if this is a projection (fieldID != 0) of an observed value.
      if (vf.fieldID != 0 && llvm::is_contained(wait.getObserved(), vf.value)) {
        triggers.insert(vf);
      }
    }
  }

  // We only support 1 or 2 observed values, since we map to registers with a
  // clock and an optional async reset.
  if (triggers.empty() || triggers.size() > 2) {
    LLVM_DEBUG(llvm::dbgs() << "Skipping " << process.getLoc() << ": observes "
                            << triggers.size() << " values\n");
    return false;
  }

  // Seed the drive value analysis with the triggers.
  for (auto [index, trigger] : llvm::enumerate(triggers))
    booleanLattice.insert({trigger, getPresentTrigger(index)});

  // Process the wait op destination operands, i.e. the values passed from the
  // past into the present. For projected clocks, the dest operand itself may be
  // a trigger; otherwise trace back to find the observed value it came from.
  for (auto [operand, blockArg] :
       llvm::zip(wait.getDestOperands(), wait.getDest()->getArguments())) {
    // Check if this dest operand is directly a trigger (projected clock case).
    auto operandVF = getValueField(operand);
    const auto *it = llvm::find(triggers, operandVF);
    if (it != triggers.end()) {
      unsigned index = std::distance(triggers.begin(), it);
      pastValues.push_back(it->getProjected());
      booleanLattice.insert({getValueField(blockArg), getPastTrigger(index)});
      continue;
    }
    // Non-i1 dest operands are only allowed if they are observed values
    // (for projected clocks, the bus is passed through but not used as
    // trigger).
    if (!operand.getType().isSignlessInteger(1)) {
      if (llvm::is_contained(wait.getObserved(), operand))
        continue; // Observed bus passed through - OK for projected clocks.
      LLVM_DEBUG(llvm::dbgs() << "Skipping " << process.getLoc()
                              << ": uses non-i1 past value\n");
      return false;
    }
    // Traditional case: trace back to find the observed value.
    auto trigger = tracePastValue(operand);
    if (!trigger)
      return false;
    pastValues.push_back(trigger);
    unsigned index = std::distance(
        triggers.begin(), llvm::find(triggers, getValueField(trigger)));
    booleanLattice.insert({getValueField(blockArg), getPastTrigger(index)});
  }

  return true;
}

/// Trace a value passed from the past into the present as a destination operand
/// of the wait op back to a single observed value. Returns a null value if the
/// value does not trace back to a single, unique observed value.
Value Deseq::tracePastValue(Value pastValue) {
  // Use a worklist to look through branches and a few common IR patterns to
  // find the concrete value used as a destination operand.
  SmallVector<Value> worklist;
  SmallPtrSet<Value, 8> seen;
  worklist.push_back(pastValue);
  seen.insert(pastValue);

  SmallPtrSet<Block *, 2> predSeen;
  SmallSetVector<BlockOperand *, 4> predWorklist;
  SmallPtrSet<Value, 2> distinctValues;
  while (!worklist.empty()) {
    auto value = worklist.pop_back_val();
    auto arg = dyn_cast<BlockArgument>(value);

    // If this is one of the observed values, we're done. Otherwise trace
    // block arguments backwards to their predecessors.
    if (const auto *it = llvm::find(triggers, getValueField(value));
        it != triggers.end()) {
      distinctValues.insert(it->getProjected());
      continue;
    }
    if (!arg) {
      distinctValues.insert(value);
      continue;
    }

    // Collect the predecessor block operands to process.
    predSeen.clear();
    predWorklist.clear();
    for (auto *predecessor : arg.getOwner()->getPredecessors())
      if (predSeen.insert(predecessor).second)
        for (auto &operand : predecessor->getTerminator()->getBlockOperands())
          if (operand.get() == arg.getOwner())
            predWorklist.insert(&operand);

    // Handle the predecessors. This essentially is a loop over all block
    // arguments in terminator ops that branch to arg's block.
    unsigned argIdx = arg.getArgNumber();
    for (auto *blockOperand : predWorklist) {
      auto *op = blockOperand->getOwner();
      if (auto branchOp = dyn_cast<cf::BranchOp>(op)) {
        // Handle unconditional branches.
        auto operand = branchOp.getDestOperands()[argIdx];
        if (seen.insert(operand).second)
          worklist.push_back(operand);
      } else if (auto condBranchOp = dyn_cast<cf::CondBranchOp>(op)) {
        // Handle conditional branches.
        unsigned destIdx = blockOperand->getOperandNumber();
        auto operand = destIdx == 0
                           ? condBranchOp.getTrueDestOperands()[argIdx]
                           : condBranchOp.getFalseDestOperands()[argIdx];

        // Undo the `cond_br a, bb(a), bb(a)` to `cond_br a, bb(1), bb(0)`
        // canonicalization.
        if ((matchPattern(operand, m_One()) && destIdx == 0) ||
            (matchPattern(operand, m_Zero()) && destIdx == 1))
          operand = condBranchOp.getCondition();

        if (seen.insert(operand).second)
          worklist.push_back(operand);
      } else {
        LLVM_DEBUG(llvm::dbgs() << "Skipping " << process.getLoc()
                                << ": unsupported terminator " << op->getName()
                                << " while tracing past value\n");
        return Value{};
      }
    }
  }

  // Ensure that we have one distinct value being passed from the past into
  // the present, and that the value is observed.
  if (distinctValues.size() != 1) {
    LLVM_DEBUG(
        llvm::dbgs()
        << "Skipping " << process.getLoc()
        << ": multiple past values passed for the same block argument\n");
    return Value{};
  }
  auto distinctValue = *distinctValues.begin();
  if (!triggers.contains(getValueField(distinctValue))) {
    LLVM_DEBUG(llvm::dbgs() << "Skipping " << process.getLoc()
                            << ": unobserved past value\n");
    return Value{};
  }
  return distinctValue;
}

//===----------------------------------------------------------------------===//
// Data Flow Analysis
//===----------------------------------------------------------------------===//

/// Convert a boolean SSA value into a truth table. If the value depends on any
/// of the process' triggers, that dependency is captured explicitly by the
/// truth table. Any other SSA values that factor into the value are represented
/// as an opaque term.
TruthTable Deseq::computeBoolean(Value value) {
  return computeBoolean(getValueField(value));
}

TruthTable Deseq::computeBoolean(ValueField vf) {
  if (!vf)
    return getUnknownBoolean();

  // Check the lattice first - this is important for projected clocks where
  // multiple extractions from the same base/offset are equivalent.
  if (auto it = booleanLattice.find(vf); it != booleanLattice.end())
    return it->second;

  if (vf.fieldID != 0) {
    // A projected field is boolean only if we can see the projection; otherwise
    // we don't try to reason about it. Treat unknown projections as unknown.
    if (vf.getProjected().getType().isSignlessInteger(1))
      return computeBoolean(
          ValueField{vf.getProjected(), 0, vf.getProjected()});
    return getUnknownBoolean();
  }

  Value value = vf.value;
  assert(value.getType().isSignlessInteger(1));

  // If this value is a result of the process we're analyzing, jump to the
  // corresponding yield operand of the wait op.
  if (value.getDefiningOp() == process)
    return computeBoolean(
        wait.getYieldOperands()[cast<OpResult>(value).getResultNumber()]);

  // Insert an unknown value to break recursions. This will be overwritten by a
  // concrete value later.
  booleanLattice[vf] = getUnknownBoolean();

  // Actually compute the value.
  TruthTable result =
      TypeSwitch<Value, TruthTable>(value).Case<OpResult, BlockArgument>(
          [&](auto value) { return computeBoolean(value); });

  // Memoize the result.
  VERBOSE_DEBUG({
    llvm::dbgs() << "- Boolean ";
    value.printAsOperand(llvm::dbgs(), OpPrintingFlags());
    llvm::dbgs() << ": " << result << "\n";
  });
  booleanLattice[vf] = result;
  return result;
}

/// Determine the different concrete values an SSA value may assume depending on
/// how control flow reaches the given value. This is used to determine the list
/// of different values that are driven onto a signal under various conditions.
ValueTable Deseq::computeValue(Value value) {
  auto vf = getValueField(value);

  // For now, treat projections as distinct but known values identified by the
  // projected SSA value.
  if (vf.fieldID != 0)
    return getKnownValue(vf.getProjected());

  value = vf.value;

  // If this value is a result of the process we're analyzing, jump to the
  // corresponding yield operand of the wait op.
  if (value.getDefiningOp() == process)
    return computeValue(
        wait.getYieldOperands()[cast<OpResult>(value).getResultNumber()]);

  // Check if we have already computed this value. Otherwise insert an unknown
  // value to break recursions. This will be overwritten by a concrete value
  // later.
  if (auto it = valueLattice.find(value); it != valueLattice.end())
    return it->second;
  valueLattice[value] = getUnknownValue();

  // Actually compute the value.
  ValueTable result =
      TypeSwitch<Value, ValueTable>(value).Case<OpResult, BlockArgument>(
          [&](auto value) { return computeValue(value); });

  // Memoize the result.
  VERBOSE_DEBUG({
    llvm::dbgs() << "- Value ";
    value.printAsOperand(llvm::dbgs(), OpPrintingFlags());
    llvm::dbgs() << ": " << result << "\n";
  });
  valueLattice[value] = result;
  return result;
}

/// Convert a boolean op result to a truth table.
TruthTable Deseq::computeBoolean(OpResult value) {
  assert(value.getType().isSignlessInteger(1));
  auto *op = value.getOwner();

  // Handle constants.
  if (auto constOp = dyn_cast<hw::ConstantOp>(op))
    return getConstBoolean(constOp.getValue().isOne());

  // Handle `comb.or`.
  if (auto orOp = dyn_cast<comb::OrOp>(op)) {
    auto result = getConstBoolean(false);
    for (auto operand : orOp.getInputs()) {
      result |= computeBoolean(operand);
      if (result.isTrue())
        break;
    }
    return result;
  }

  // Handle `comb.and`.
  if (auto andOp = dyn_cast<comb::AndOp>(op)) {
    auto result = getConstBoolean(true);
    for (auto operand : andOp.getInputs()) {
      result &= computeBoolean(operand);
      if (result.isFalse())
        break;
    }
    return result;
  }

  // Handle `comb.xor`.
  if (auto xorOp = dyn_cast<comb::XorOp>(op)) {
    auto result = getConstBoolean(false);
    for (auto operand : xorOp.getInputs())
      result ^= computeBoolean(operand);
    return result;
  }

  // Otherwise check if the operation depends on any of the triggers. If it
  // does, create a poison value since we don't really know how the trigger
  // affects this boolean. If it doesn't, create an unknown value.
  if (llvm::any_of(op->getOperands(), [&](auto operand) {
        // TODO: This should probably also check non-i1 values to see if they
        // depend on the triggers. Maybe once we merge boolean and value tables?
        if (!operand.getType().isSignlessInteger(1))
          return false;
        auto result = computeBoolean(operand);
        return result.isPoison() || (result != getUnknownBoolean() &&
                                     !result.isTrue() && !result.isFalse());
      }))
    return getPoisonBoolean();
  return getUnknownBoolean();
}

/// Determine the different values an op result may assume depending how control
/// flow reaches the op.
ValueTable Deseq::computeValue(OpResult value) {
  auto *op = value.getOwner();

  // Handle `comb.mux` and `arith.select`.
  if (isa<comb::MuxOp, arith::SelectOp>(op)) {
    auto condition = computeBoolean(op->getOperand(0));
    auto trueValue = computeValue(op->getOperand(1));
    auto falseValue = computeValue(op->getOperand(2));
    trueValue.addCondition(condition);
    falseValue.addCondition(~condition);
    trueValue.merge(std::move(falseValue));
    return trueValue;
  }

  // TODO: Reject values that depend on the triggers.
  return getKnownValue(value);
}

/// Convert a block argument to a truth table.
TruthTable Deseq::computeBoolean(BlockArgument arg) {
  auto *block = arg.getOwner();

  // If this isn't a block in the process, simply return an unknown value.
  if (block->getParentOp() != process)
    return getUnknownBoolean();

  // Otherwise iterate over all predecessors and compute the boolean values
  // being passed to this block argument by each.
  auto result = getConstBoolean(false);
  SmallPtrSet<Block *, 4> seen;
  for (auto *predecessor : block->getPredecessors()) {
    if (!seen.insert(predecessor).second)
      continue;
    for (auto &operand : predecessor->getTerminator()->getBlockOperands()) {
      if (operand.get() != block)
        continue;
      auto value = computeSuccessorBoolean(operand, arg.getArgNumber());
      if (value.isFalse())
        continue;
      auto condition = computeSuccessorCondition(operand);
      result |= value & condition;
      if (result.isTrue())
        break;
    }
    if (result.isTrue())
      break;
  }
  return result;
}

/// Determine the different values a block argument may assume depending how
/// control flow reaches the block.
ValueTable Deseq::computeValue(BlockArgument arg) {
  auto *block = arg.getOwner();

  // If this isn't a block in the process, simply return the value itself.
  if (block->getParentOp() != process)
    return getKnownValue(arg);

  // Otherwise iterate over all predecessors and compute the boolean values
  // being passed to this block argument by each.
  auto result = ValueTable();
  SmallPtrSet<Block *, 4> seen;
  for (auto *predecessor : block->getPredecessors()) {
    if (!seen.insert(predecessor).second)
      continue;
    for (auto &operand : predecessor->getTerminator()->getBlockOperands()) {
      if (operand.get() != block)
        continue;
      auto condition = computeSuccessorCondition(operand);
      if (condition.isFalse())
        continue;
      auto value = computeSuccessorValue(operand, arg.getArgNumber());
      value.addCondition(condition);
      result.merge(value);
    }
  }
  return result;
}

/// Compute the boolean condition under which control flow reaches a block, as a
/// truth table.
TruthTable Deseq::computeBlockCondition(Block *block) {
  // Return a memoized result if one exists. Otherwise insert a default result
  // as recursion breaker.
  if (auto it = blockConditionLattice.find(block);
      it != blockConditionLattice.end())
    return it->second;
  blockConditionLattice[block] = getConstBoolean(false);

  // Actually compute the block condition by combining all incoming control flow
  // conditions.
  auto result = getConstBoolean(false);
  SmallPtrSet<Block *, 4> seen;
  for (auto *predecessor : block->getPredecessors()) {
    if (!seen.insert(predecessor).second)
      continue;
    for (auto &operand : predecessor->getTerminator()->getBlockOperands()) {
      if (operand.get() != block)
        continue;
      result |= computeSuccessorCondition(operand);
      if (result.isTrue())
        break;
    }
    if (result.isTrue())
      break;
  }

  // Memoize the result.
  VERBOSE_DEBUG({
    llvm::dbgs() << "- Block condition ";
    block->printAsOperand(llvm::dbgs());
    llvm::dbgs() << ": " << result << "\n";
  });
  blockConditionLattice[block] = result;
  return result;
}

/// Compute the condition under which control transfers along a terminator's
/// block operand to the destination block.
TruthTable Deseq::computeSuccessorCondition(BlockOperand &blockOperand) {
  // The wait operation of the process is the origin point of the analysis. We
  // want to know under which conditions drives happen once the wait resumes.
  // Therefore the branch from the wait to its destination block is expected to
  // happen.
  auto *op = blockOperand.getOwner();
  if (op == wait)
    return getConstBoolean(true);

  // Return a memoized result if one exists. Otherwise insert a default result
  // as recursion breaker.
  if (auto it = successorConditionLattice.find(&blockOperand);
      it != successorConditionLattice.end())
    return it->second;
  successorConditionLattice[&blockOperand] = getConstBoolean(false);

  // Actually compute the condition under which control flows along the given
  // block operand.
  auto destIdx = blockOperand.getOperandNumber();
  auto blockCondition = computeBlockCondition(op->getBlock());
  auto result = getUnknownBoolean();
  if (auto branchOp = dyn_cast<cf::BranchOp>(op)) {
    result = blockCondition;
  } else if (auto condBranchOp = dyn_cast<cf::CondBranchOp>(op)) {
    auto branchCondition = computeBoolean(condBranchOp.getCondition());
    if (destIdx == 0)
      result = blockCondition & branchCondition;
    else
      result = blockCondition & ~branchCondition;
  } else {
    result = getPoisonBoolean();
  }

  // Memoize the result.
  VERBOSE_DEBUG({
    llvm::dbgs() << "- Successor condition ";
    op->getBlock()->printAsOperand(llvm::dbgs());
    llvm::dbgs() << "#succ" << destIdx << " -> ";
    blockOperand.get()->printAsOperand(llvm::dbgs());
    llvm::dbgs() << " = " << result << "\n";
  });
  successorConditionLattice[&blockOperand] = result;
  return result;
}

/// Compute the boolean value of a destination operand when control transfers
/// along a terminator's block operand to the destination block.
TruthTable Deseq::computeSuccessorBoolean(BlockOperand &blockOperand,
                                          unsigned argIdx) {
  // Return a memoized result if one exists. Otherwise insert a default result
  // as recursion breaker.
  if (auto it = successorBooleanLattice.find({&blockOperand, argIdx});
      it != successorBooleanLattice.end())
    return it->second;
  successorBooleanLattice[{&blockOperand, argIdx}] = getUnknownBoolean();

  // Actually compute the boolean destination operand for the given destination
  // block.
  auto *op = blockOperand.getOwner();
  auto destIdx = blockOperand.getOperandNumber();
  auto result = getUnknownBoolean();
  if (auto branchOp = dyn_cast<cf::BranchOp>(op)) {
    result = computeBoolean(branchOp.getDestOperands()[argIdx]);
  } else if (auto condBranchOp = dyn_cast<cf::CondBranchOp>(op)) {
    if (destIdx == 0)
      result = computeBoolean(condBranchOp.getTrueDestOperands()[argIdx]);
    else
      result = computeBoolean(condBranchOp.getFalseDestOperands()[argIdx]);
  } else {
    result = getPoisonBoolean();
  }

  // Memoize the result.
  VERBOSE_DEBUG({
    llvm::dbgs() << "- Successor boolean ";
    op->getBlock()->printAsOperand(llvm::dbgs());
    llvm::dbgs() << "#succ" << destIdx << " -> ";
    blockOperand.get()->printAsOperand(llvm::dbgs());
    llvm::dbgs() << "#arg" << argIdx << " = " << result << "\n";
  });
  successorBooleanLattice[{&blockOperand, argIdx}] = result;
  return result;
}

/// Determine the different values a destination operand may assume when control
/// transfers along a terminator's block operand to the destination block,
/// depending on how control flow reaches the terminator.
ValueTable Deseq::computeSuccessorValue(BlockOperand &blockOperand,
                                        unsigned argIdx) {
  // Return a memoized result if one exists. Otherwise insert a default result
  // as recursion breaker.
  if (auto it = successorValueLattice.find({&blockOperand, argIdx});
      it != successorValueLattice.end())
    return it->second;
  successorValueLattice[{&blockOperand, argIdx}] = getUnknownValue();

  // Actually compute the boolean destination operand for the given destination
  // block.
  auto *op = blockOperand.getOwner();
  auto destIdx = blockOperand.getOperandNumber();
  auto result = getUnknownValue();
  if (auto branchOp = dyn_cast<cf::BranchOp>(op)) {
    result = computeValue(branchOp.getDestOperands()[argIdx]);
  } else if (auto condBranchOp = dyn_cast<cf::CondBranchOp>(op)) {
    if (destIdx == 0)
      result = computeValue(condBranchOp.getTrueDestOperands()[argIdx]);
    else
      result = computeValue(condBranchOp.getFalseDestOperands()[argIdx]);
  } else {
    result = getPoisonValue();
  }

  // Memoize the result.
  VERBOSE_DEBUG({
    llvm::dbgs() << "- Successor value ";
    op->getBlock()->printAsOperand(llvm::dbgs());
    llvm::dbgs() << "#succ" << destIdx << " -> ";
    blockOperand.get()->printAsOperand(llvm::dbgs());
    llvm::dbgs() << "#arg" << argIdx << " = " << result << "\n";
  });
  successorValueLattice[{&blockOperand, argIdx}] = result;
  return result;
}

//===----------------------------------------------------------------------===//
// Drive-to-Register Matching
//===----------------------------------------------------------------------===//

/// Match the drives fed by the process against concrete implementable register
/// behaviors. Returns false if any of the drives cannot be implemented as a
/// register.
bool Deseq::matchDrives() {
  for (auto &drive : driveInfos)
    if (!matchDrive(drive))
      return false;
  return true;
}

/// Check that every DPI call of the process can be made a clocked call: the
/// call is made exactly when the registers it feeds take a new value, and those
/// registers take its results as they are. Its block then branches straight to
/// the wait, passing the results as the values the wait yields for those
/// registers' drives, and `true` as their enables; the results go nowhere else;
/// and its inputs can be computed outside the process. (Each register has a
/// single clocked entry in its value table, so it is enabled only on a path
/// through the call's block, which defines the value it takes.)
bool Deseq::matchDPICalls() {
  // Whether a value can be recomputed outside the process.
  SmallPtrSet<Operation *, 8> outsideOk;
  std::function<bool(Value, unsigned)> isAvailableOutside = [&](Value value,
                                                                unsigned depth) {
    if (value.getParentRegion()->isProperAncestor(&process.getBody()))
      return true;
    auto *op = value.getDefiningOp();
    if (!op || depth > 16 || op->getNumRegions() != 0 ||
        !isMemoryEffectFree(op))
      return false;
    if (outsideOk.contains(op))
      return true;
    for (auto operand : op->getOperands())
      if (!isAvailableOutside(operand, depth + 1))
        return false;
    outsideOk.insert(op);
    return true;
  };

  for (auto call : dpiCalls) {
    auto fail = [&](const Twine &why) {
      LLVM_DEBUG(llvm::dbgs() << "- Aborting: DPI call " << call << ": " << why
                              << "\n");
      return false;
    };
    auto branch = dyn_cast<cf::BranchOp>(call->getBlock()->getTerminator());
    if (!branch || branch.getDest() != wait->getBlock())
      return fail("its block does not branch to the wait");
    for (auto input : call.getInputs())
      if (!isAvailableOutside(input, 0))
        return fail("an input is computed in the process");

    // Each result is passed to the wait's block, which yields it as is.
    for (auto result : call.getResults()) {
      for (auto &use : result.getUses()) {
        if (use.getOwner() != branch)
          return fail("a result is used in the process");
        auto arg = wait->getBlock()->getArgument(use.getOperandNumber());
        if (!llvm::all_of(arg.getUsers(),
                          [&](Operation *user) { return user == wait; }))
          return fail("a result is used in the process");
      }
    }

    // The registers it feeds: their drive's value is the result on the call's
    // path, its enable `true` on that path and `false` on every other path to
    // the wait. A register so fed takes a new value exactly when the call is
    // made, and takes its result. It has no reset.
    auto yieldedArg = [&](Value processResult) -> BlockArgument {
      auto result = dyn_cast<OpResult>(processResult);
      if (!result || result.getOwner() != process)
        return {};
      auto yielded = wait.getYieldOperands()[result.getResultNumber()];
      auto arg = dyn_cast<BlockArgument>(yielded);
      if (!arg || arg.getOwner() != wait->getBlock())
        return {};
      return arg;
    };
    unsigned fed = 0;
    for (auto &drive : driveInfos) {
      auto valueArg = yieldedArg(drive.op.getValue());
      if (!valueArg)
        continue;
      auto value = dyn_cast<OpResult>(
          branch.getDestOperands()[valueArg.getArgNumber()]);
      if (!value || value.getOwner() != call)
        continue;
      if (drive.reset)
        return fail("a register it feeds has a reset");
      auto enableArg = yieldedArg(drive.op.getEnable());
      if (!enableArg)
        return fail("a register it feeds has an enable computed elsewhere");
      for (auto &use : wait->getBlock()->getUses()) {
        auto pred = dyn_cast<BranchOpInterface>(use.getOwner());
        if (!pred)
          return fail("the wait is reached from an unknown terminator");
        auto operands = pred.getSuccessorOperands(use.getOperandNumber());
        auto enable = operands[enableArg.getArgNumber()];
        if (pred == branch ? !matchPattern(enable, m_One())
                           : !matchPattern(enable, m_Zero()))
          return fail("a register it feeds is enabled on another path");
      }
      dpiDrives[drive.op] = {call, value.getResultNumber()};
      ++fed;
    }
    if (fed == 0)
      return fail("it feeds no register");
  }
  return true;
}

/// For a given drive op, determine if its drive condition and driven value as
/// determined by the data flow analysis is implementable by a register op. The
/// results are stored in the clock and reset info of the given `DriveInfo`.
/// Returns false if the drive cannot be implemented as a register.
bool Deseq::matchDrive(DriveInfo &drive) {
  LLVM_DEBUG(llvm::dbgs() << "- Analyzing " << drive.op << "\n");

  // Determine under which condition the drive is enabled.
  auto condition = computeBoolean(drive.op.getEnable());
  if (condition.isPoison()) {
    LLVM_DEBUG(llvm::dbgs()
               << "- Aborting: poison condition on " << drive.op << "\n");
    return false;
  }

  // Determine which value is driven under which conditions.
  auto initialValueTable = computeValue(drive.op.getValue());
  initialValueTable.addCondition(condition);
  LLVM_DEBUG({
    llvm::dbgs() << "  - Condition: " << condition << "\n";
    llvm::dbgs() << "  - Value: " << initialValueTable << "\n";
  });

  // Convert the value table from having DNF conditions to having DNFTerm
  // conditions. This effectively spreads OR operations in the conditions across
  // multiple table entries.
  SmallVector<std::pair<DNFTerm, ValueEntry>> valueTable;
  for (auto &[condition, value] : initialValueTable.entries) {
    auto dnf = condition.canonicalize();
    if (dnf.isPoison() || value.isPoison()) {
      LLVM_DEBUG(llvm::dbgs()
                 << "- Aborting: poison in " << initialValueTable << "\n");
      return false;
    }
    for (auto &orTerm : dnf.orTerms)
      valueTable.push_back({orTerm, value});
  }

  // At this point we should have at most three entries in the value table,
  // corresponding to the reset, clock, and clock under reset. Everything else
  // we have no chance of representing as a register op.
  if (valueTable.size() > 3) {
    LLVM_DEBUG(llvm::dbgs() << "- Aborting: value table has "
                            << valueTable.size() << " distinct conditions\n");
    return false;
  }

  // If we have two triggers, one of them must be the reset.
  if (triggers.size() == 2)
    return matchDriveClockAndReset(drive, valueTable);

  // Otherwise we only have a single trigger, which is the clock.
  assert(triggers.size() == 1);
  return matchDriveClock(drive, valueTable);
}

/// Assuming there is one trigger, detect the clock scheme represented by a
/// value table and store the results in `drive.clock`.
bool Deseq::matchDriveClock(
    DriveInfo &drive, ArrayRef<std::pair<DNFTerm, ValueEntry>> valueTable) {
  // We need exactly one entry in the value table to represent a register
  // without reset.
  if (valueTable.size() != 1) {
    LLVM_DEBUG(llvm::dbgs() << "- Aborting: single trigger value table has "
                            << valueTable.size() << " entries\n");
    return false;
  }

  // Try the posedge and negedge variants of clocking.
  for (unsigned variant = 0; variant < (1 << 1); ++variant) {
    bool negClock = (variant >> 0) & 1;

    // Assemble the conditions in the value table corresponding to a clock edge
    // with and without an additional enable condition. The enable condition is
    // represented as an additional unknown AND term. The bit patterns here
    // follow from how we assign indices to past and present triggers, and how
    // the DNF's even bits represent positive terms and odd bits represent
    // inverted terms.
    uint32_t clockEdge = (negClock ? 0b1001 : 0b0110) << 2;
    auto clockWithoutEnable = DNFTerm{clockEdge};
    auto clockWithEnable = DNFTerm{clockEdge | 0b01};

    // Check if the single value table entry matches this clock.
    if (valueTable[0].first == clockWithEnable)
      drive.clock.enable = drive.op.getEnable();
    else if (valueTable[0].first != clockWithoutEnable)
      continue;

    // Populate the clock info and return.
    drive.clock.clock = triggers[0].getProjected();
    drive.clock.risingEdge = !negClock;
    drive.clock.value = drive.op.getValue();
    if (!valueTable[0].second.isUnknown())
      drive.clock.value = valueTable[0].second.value;

    LLVM_DEBUG({
      llvm::dbgs() << "  - Matched " << (negClock ? "neg" : "pos")
                   << "edge clock ";
      drive.clock.clock.printAsOperand(llvm::dbgs(), OpPrintingFlags());
      llvm::dbgs() << " -> " << valueTable[0].second;
      if (drive.clock.enable)
        llvm::dbgs() << " (with enable)";
      llvm::dbgs() << "\n";
    });
    return true;
  }

  // If we arrive here, none of the patterns we tried matched.
  LLVM_DEBUG(llvm::dbgs() << "- Aborting: unknown clock scheme\n");
  return false;
}

/// Assuming there are two triggers, detect the clock and reset scheme
/// represented by a value table and store the results in `drive.reset` and
/// `drive.clock`.
bool Deseq::matchDriveClockAndReset(
    DriveInfo &drive, ArrayRef<std::pair<DNFTerm, ValueEntry>> valueTable) {
  // We need two or three entries in the value table to represent a register
  // with reset. A table with two entries means that the clock edge while reset
  // is inactive has no drive, which is a hold.
  if (valueTable.size() != 2 && valueTable.size() != 3) {
    LLVM_DEBUG(llvm::dbgs() << "- Aborting: two trigger value table has "
                            << valueTable.size() << " entries\n");
    return false;
  }

  // Resets take precedence over the clock, which shows up as `/rst` and
  // `/clk&rst` entries in the value table. We simply try all variants until we
  // find the one that fits.
  for (unsigned variant = 0; variant < (1 << 3); ++variant) {
    bool negClock = (variant >> 0) & 1;
    bool negReset = (variant >> 1) & 1;
    unsigned clockIdx = (variant >> 2) & 1;
    unsigned resetIdx = 1 - clockIdx;

    // Assemble the conditions in the value table corresponding to a clock edge
    // and reset edge, alongside the reset being active and inactive. The bit
    // patterns here follow from how we assign indices to past and present
    // triggers, and how the DNF's even bits represent positive terms and odd
    // bits represent inverted terms.
    uint32_t clockEdge = (negClock ? 0b1001 : 0b0110) << (clockIdx * 4 + 2);
    uint32_t resetEdge = (negReset ? 0b1001 : 0b0110) << (resetIdx * 4 + 2);
    uint32_t resetOn = (negReset ? 0b1000 : 0b0100) << (resetIdx * 4 + 2);
    uint32_t resetOff = (negReset ? 0b0100 : 0b1000) << (resetIdx * 4 + 2);

    // Combine the above bit masks into conditions for the reset edge, clock
    // edge with reset active, and clock edge with reset inactive and optional
    // enable condition.
    auto reset = DNFTerm{resetEdge};
    auto clockWhileReset = DNFTerm{clockEdge | resetOn};
    auto clockWithoutEnable = DNFTerm{clockEdge | resetOff};
    auto clockWithEnable = DNFTerm{clockEdge | resetOff | 0b01};

    // Find the entries corresponding to the above conditions.
    const auto *resetIt = llvm::find_if(
        valueTable, [&](auto &pair) { return pair.first == reset; });
    if (resetIt == valueTable.end())
      continue;

    const auto *clockWhileResetIt = llvm::find_if(
        valueTable, [&](auto &pair) { return pair.first == clockWhileReset; });
    if (clockWhileResetIt == valueTable.end())
      continue;

    const auto *clockIt = llvm::find_if(valueTable, [&](auto &pair) {
      return pair.first == clockWithoutEnable || pair.first == clockWithEnable;
    });
    bool clockHolds = clockIt == valueTable.end();
    if (clockHolds && valueTable.size() != 2)
      continue;

    // Ensure that `/rst` and `/clk&rst` set the register to the same reset
    // value. Otherwise the reset doesn't have clear precedence over the
    // clock, and we can't turn this drive into a register.
    if (clockWhileResetIt->second != resetIt->second ||
        resetIt->second.isUnknown()) {
      LLVM_DEBUG(llvm::dbgs() << "- Aborting: inconsistent reset value\n");
      return false;
    }

    // Populate the reset and clock info, and return.
    drive.reset.reset = triggers[resetIdx].getProjected();
    drive.reset.value = resetIt->second.value;
    drive.reset.activeHigh = !negReset;

    drive.clock.clock = triggers[clockIdx].getProjected();
    drive.clock.risingEdge = !negClock;
    drive.clock.value = drive.op.getValue();
    if (clockHolds) {
      drive.clock.enable = drive.op.getEnable();
    } else {
      if (clockIt->first == clockWithEnable)
        drive.clock.enable = drive.op.getEnable();
      if (!clockIt->second.isUnknown())
        drive.clock.value = clockIt->second.value;
    }

    LLVM_DEBUG({
      llvm::dbgs() << "  - Matched " << (negClock ? "neg" : "pos")
                   << "edge clock ";
      drive.clock.clock.printAsOperand(llvm::dbgs(), OpPrintingFlags());
      if (clockHolds)
        llvm::dbgs() << " -> hold";
      else
        llvm::dbgs() << " -> " << clockIt->second;
      if (drive.clock.enable)
        llvm::dbgs() << " (with enable)";
      llvm::dbgs() << "\n";
      llvm::dbgs() << "  - Matched active-" << (negReset ? "low" : "high")
                   << " reset ";
      drive.reset.reset.printAsOperand(llvm::dbgs(), OpPrintingFlags());
      llvm::dbgs() << " -> " << resetIt->second << "\n";
    });
    return true;
  }

  // If we arrive here, none of the patterns we tried matched.
  LLVM_DEBUG(llvm::dbgs() << "- Aborting: unknown reset scheme\n");
  return false;
}

//===----------------------------------------------------------------------===//
// Register Implementation
//===----------------------------------------------------------------------===//

Value Deseq::materializeProjection(OpBuilder &builder, Location loc,
                                   Value value,
                                   SmallDenseMap<Value, Value, 8> &cache) {
  if (!value)
    return value;

  // Only values defined within this process need rematerialization.
  auto isInThisProcess = [&](Value v) {
    if (auto arg = dyn_cast<BlockArgument>(v)) {
      Operation *parentOp = arg.getOwner()->getParentOp();
      if (!parentOp)
        return false;
      return parentOp == process.getOperation() ||
             parentOp->getParentOfType<ProcessOp>() == process;
    }
    if (auto *defOp = v.getDefiningOp())
      return defOp->getParentOfType<ProcessOp>() == process;
    return false;
  };
  if (!isInThisProcess(value))
    return value;

  if (auto it = cache.find(value); it != cache.end())
    return it->second;

  // If we encounter a block argument, trace it back to a unique defining
  // value.
  if (auto arg = dyn_cast<BlockArgument>(value)) {
    SmallPtrSet<Block *, 4> visited;
    Value canon = canonicalizeBlockArg(arg, visited);
    if (canon == value)
      return value;
    auto remat = materializeProjection(builder, loc, canon, cache);
    cache.insert({value, remat});
    return remat;
  }

  auto *defOp = value.getDefiningOp();
  if (!defOp)
    return value;

  // Rematerialize common pure projection ops.
  if (auto ext = dyn_cast<comb::ExtractOp>(defOp)) {
    Value input = materializeProjection(builder, loc, ext.getInput(), cache);
    Value remat = comb::ExtractOp::create(builder, loc, ext.getType(), input,
                                          ext.getLowBit());
    cache.insert({value, remat});
    return remat;
  }
  if (auto get = dyn_cast<hw::ArrayGetOp>(defOp)) {
    Value input = materializeProjection(builder, loc, get.getInput(), cache);
    Value index = materializeProjection(builder, loc, get.getIndex(), cache);
    Value remat = hw::ArrayGetOp::create(builder, loc, input, index);
    cache.insert({value, remat});
    return remat;
  }
  if (auto slice = dyn_cast<hw::ArraySliceOp>(defOp)) {
    Value input = materializeProjection(builder, loc, slice.getInput(), cache);
    Value lowIndex =
        materializeProjection(builder, loc, slice.getLowIndex(), cache);
    Value remat = hw::ArraySliceOp::create(builder, loc, slice.getType(), input,
                                           lowIndex);
    cache.insert({value, remat});
    return remat;
  }
  if (auto se = dyn_cast<hw::StructExtractOp>(defOp)) {
    Value input = materializeProjection(builder, loc, se.getInput(), cache);
    Value remat =
        hw::StructExtractOp::create(builder, loc, input, se.getFieldNameAttr());
    cache.insert({value, remat});
    return remat;
  }
  if (auto cst = dyn_cast<hw::ConstantOp>(defOp)) {
    Value remat = hw::ConstantOp::create(
        builder, loc, cst.getResult().getType(), cst.getValueAttr());
    cache.insert({value, remat});
    return remat;
  }
  if (auto cst = dyn_cast<arith::ConstantOp>(defOp)) {
    auto *cloned = builder.clone(*defOp);
    Value remat = cloned->getResult(cast<OpResult>(value).getResultNumber());
    cache.insert({value, remat});
    return remat;
  }

  // Unknown op: leave as-is.
  return value;
}

/// Attempt to find and set an preset (initializer) value for the newly created
/// register. This needs to be a constant value that is either used to
/// initialize the signal itself, or is unconditionally driven to the signal
/// at the same time the register op begins driving the signal. If such an
/// initial drive is found, the constant drive operation(s) are erased.
/// Returns failure if mutiple conflicting initial drivers are found, or if
/// a non-constant value would be inferred from a signal initializer.
static LogicalResult inferRegisterPreset(seq::FirRegOp regOp,
                                         DriveInfo &drive) {
  auto sigOp = drive.op.getSignal().getDefiningOp<SignalOp>();
  SmallVector<std::pair<DriveLikeOp, IntegerAttr>> constantDrives;

  // Check if a drive happens at the same time as the register drive. Immediate
  // drives are concurrent with each other, and delayed drives are concurrent if
  // they have the same delay.
  TimeAttr driveTimeAttr;
  if (drive.op.getTime())
    matchPattern(drive.op.getTime(), m_Constant(&driveTimeAttr));
  auto isConcurrent = [&](DriveLikeOp otherDrive) -> bool {
    if (otherDrive.getTime() == drive.op.getTime())
      return true;
    TimeAttr timeCst;
    return driveTimeAttr && otherDrive.getTime() &&
           matchPattern(otherDrive.getTime(), m_Constant(&timeCst)) &&
           timeCst == driveTimeAttr;
  };

  // Find other unconditional concurrent constant drivers on the signal.
  for (auto &use : drive.op.getSignal().getUses()) {
    auto driveUser = dyn_cast<DriveLikeOp>(use.getOwner());
    if (!driveUser || driveUser == drive.op ||
        use != driveUser.getSignalMutable()[0])
      continue;

    bool isSameBlock = driveUser->getBlock() == drive.op->getBlock();
    bool isUnconditional = !driveUser.getEnable();
    if (!(isSameBlock && isUnconditional && isConcurrent(driveUser)))
      continue;

    IntegerAttr driveCst;
    if (matchPattern(driveUser.getValue(), m_Constant(&driveCst)))
      constantDrives.push_back({driveUser, driveCst});
  }

  IntegerAttr preset;
  // Initial drives take precedence over signal initializers as they occur
  // later and thus overwrite the initializer.
  if (!constantDrives.empty()) {
    // One or more initial drivers found. Ensure they drive the same constant.
    bool isConflicted = !llvm::all_equal(llvm::map_range(
        constantDrives, [](auto drivePair) { return drivePair.second; }));
    if (isConflicted)
      return drive.op->emitError(
          "inferred register has conflicting initial drivers.");
    preset = constantDrives.front().second;
    // `driveInfos` only contains conditional drives, so erasing unconditional
    // drives on-the-fly should be safe.
    for (auto [initDriveOp, _] : constantDrives)
      initDriveOp->erase();
  } else if (sigOp && sigOp.getInit()) {
    // An integer register preset can only represent a constant initializer.
    // Keep dynamic scalar initializers from silently becoming unconstrained
    // register state.
    if (!matchPattern(sigOp.getInit(), m_Constant(&preset)))
      return sigOp->emitError("cannot lower a nonconstant signal initializer "
                              "to a register preset");
  } else if (!sigOp) {
    // A part of a signal (a field, an element, a bit range): its share of the
    // signal's constant initializer.
    preset = getInitBits(drive.op.getSignal());
  }

  if (preset)
    regOp.setPresetAttr(preset);
  return success();
}

/// Make all drives unconditional and implement the conditional behavior with
/// register ops.
LogicalResult Deseq::implementRegisters() {
  bool anyFailed = false;
  for (auto &drive : driveInfos)
    anyFailed |= failed(implementRegister(drive));
  return llvm::success(!anyFailed);
}

/// Implement the conditional behavior of a drive with a `seq.firreg` op and
/// make the drive unconditional. This function pulls the analyzed clock and
/// reset from the given `DriveInfo` and creates the necessary ops outside the
/// process represent the behavior as a register. It also calls
/// `specializeValue` and `specializeProcess` to convert the sequential
/// `llhd.process` into a purely combinational `llhd.combinational` that is
/// simplified by assuming that the clock edge occurs.
LogicalResult Deseq::implementRegister(DriveInfo &drive) {
  OpBuilder builder(drive.op);
  auto loc = drive.op.getLoc();

  // Projected clocks and resets compute the trigger value inside the process,
  // but the produced register ops must consume the trigger outside.
  SmallDenseMap<Value, Value, 8> rematerialized;

  // Materialize the clock as a `!seq.clock` value.
  Value clockValue =
      materializeProjection(builder, loc, drive.clock.clock, rematerialized);

  auto &clockCast = materializedClockCasts[clockValue];
  if (!clockCast)
    clockCast = seq::ToClockOp::create(builder, loc, clockValue);
  auto clock = clockCast;
  if (!drive.clock.risingEdge) {
    auto &clockInv = materializedClockInverters[clock];
    if (!clockInv)
      clockInv = seq::ClockInverterOp::create(builder, loc, clock);
    clock = clockInv;
  }

  // Handle the optional reset.
  Value reset;
  Value resetValue;

  if (drive.reset) {
    reset =
        materializeProjection(builder, loc, drive.reset.reset, rematerialized);
    resetValue = drive.reset.value;

    // Materialize the reset as an `i1` value. Insert an inverter for negedge
    // resets.
    if (!drive.reset.activeHigh) {
      auto &inv = materializedInverters[reset];
      if (!inv) {
        auto one = hw::ConstantOp::create(builder, loc, builder.getI1Type(), 1);
        inv = comb::XorOp::create(builder, loc, reset, one);
      }
      reset = inv;
    }

    // Specialize the process for the reset trigger. If the reset value is
    // trivially available outside the process, use it directly. If it is a
    // constant, move the constant outside the process.
    if (!resetValue.getParentRegion()->isProperAncestor(&process.getBody())) {
      if (auto *defOp = resetValue.getDefiningOp();
          defOp && defOp->hasTrait<OpTrait::ConstantLike>())
        defOp->moveBefore(process);
      else
        resetValue = specializeValue(
            drive.op.getValue(),
            FixedValues{{drive.clock.clock, !drive.clock.risingEdge,
                         !drive.clock.risingEdge},
                        {drive.reset.reset, !drive.reset.activeHigh,
                         drive.reset.activeHigh}});
    }
  }

  // Determine the enable condition. If we have determined that the register
  // is trivially enabled, don't add an enable. If the enable condition is a
  // simple boolean value available outside the process, use it directly.
  Value enable = drive.clock.enable;
  if (enable && !enable.getParentRegion()->isProperAncestor(&process.getBody()))
    enable = drive.op.getEnable();

  // A register holding a DPI call's result is that call's result, the call
  // made at the clock edge: a clocked call (see `matchDPICalls`).
  if (auto it = dpiDrives.find(drive.op); it != dpiDrives.end()) {
    auto [call, resultNumber] = it->second;
    {
      auto &clocked = clockedCalls[call];
      if (!clocked) {
        Value callEnable = enable;
        if (callEnable)
          callEnable = specializeValue(
              callEnable, FixedValues{{drive.clock.clock,
                                       !drive.clock.risingEdge,
                                       drive.clock.risingEdge}});
        // The inputs, recomputed outside the process.
        IRMapping hoisted;
        std::function<Value(Value)> hoist = [&](Value value) -> Value {
          if (value.getParentRegion()->isProperAncestor(&process.getBody()))
            return value;
          if (auto mapped = hoisted.lookupOrNull(value))
            return mapped;
          auto *op = value.getDefiningOp();
          for (auto operand : op->getOperands())
            hoist(operand);
          auto *clone = builder.clone(*op, hoisted);
          return clone->getResult(cast<OpResult>(value).getResultNumber());
        };
        SmallVector<Value> inputs;
        for (auto input : call.getInputs())
          inputs.push_back(hoist(input));
        clocked = sim::DPICallOp::create(builder, call.getLoc(),
                                         call.getResultTypes(),
                                         call.getCalleeAttr(), clock,
                                         callEnable, inputs);
      }
      drive.op.getValueMutable().assign(clocked.getResult(resultNumber));
      drive.op.getEnableMutable().clear();
      TimeAttr attr;
      if (drive.op.getTime() &&
          matchPattern(drive.op.getTime(), m_Constant(&attr)) &&
          attr.getTime() == 0 && attr.getDelta() == 1) {
        auto assignOp =
            AssignOp::create(builder, drive.op.getLoc(), drive.op.getSignal(),
                             drive.op.getValue(), Value{});
        drive.op.erase();
        drive.op = assignOp;
      }
      return success();
    }
  }

  // Determine the value. If the value is trivially available outside the
  // process, use it directly. If it is a constant, move the constant outside
  // the process.
  Value value = drive.clock.value;
  if (!value.getParentRegion()->isProperAncestor(&process.getBody())) {
    if (auto *defOp = value.getDefiningOp();
        defOp && defOp->hasTrait<OpTrait::ConstantLike>())
      defOp->moveBefore(process);
    else
      value = drive.op.getValue();
  }

  // Specialize the process for the clock trigger, which will produce the
  // enable and the value for regular clock edges.
  FixedValues fixedValues;
  fixedValues.push_back(
      {drive.clock.clock, !drive.clock.risingEdge, drive.clock.risingEdge});
  if (drive.reset)
    fixedValues.push_back(
        {drive.reset.reset, !drive.reset.activeHigh, !drive.reset.activeHigh});

  value = specializeValue(value, fixedValues);
  if (enable)
    enable = specializeValue(enable, fixedValues);

  // Try to guess a name for the register.
  // An aggregate register (an array or struct the process drives as a whole)
  // takes its preset from the signal's constant initializer here, as its bits;
  // an integer register's preset is inferred by `inferRegisterPreset` below,
  // which also considers constant drives concurrent with the register's.
  StringAttr name;
  IntegerAttr preset;
  if (auto sigOp = drive.op.getSignal().getDefiningOp<llhd::SignalOp>())
    name = sigOp.getNameAttr();
  if (!isa<IntegerType>(cast<llhd::RefType>(drive.op.getSignal().getType()).getNestedType()))
    preset = getInitBits(drive.op.getSignal());

  // The register holds the signal, or a part of it the process drives (one
  // `always` block per bit of a vector): it is named after the signal and
  // carries the signal's synthesis attributes.
  Value root = drive.op.getSignal();
  while (auto *op = root.getDefiningOp()) {
    if (!isa<SigExtractOp, SigArrayGetOp, SigArraySliceOp, SigStructExtractOp>(
            op))
      break;
    root = op->getOperand(0);
  }
  auto rootOp = root.getDefiningOp<llhd::SignalOp>();
  if (!name && rootOp)
    name = rootOp.getNameAttr();
  if (!name)
    name = builder.getStringAttr("");

  // A register the design asks to keep (`(* keep *)`, `dont_touch`, ...), such
  // as one of several copies that bound a fanout, gets an inner symbol, so
  // that it is neither merged with its copies nor removed.
  ArrayAttr svAttrs = rootOp ? sv::getSVAttributes(rootOp) : ArrayAttr{};
  hw::InnerSymAttr innerSym;
  if (svAttrs &&
      llvm::any_of(
          svAttrs.getAsRange<sv::SVAttributeAttr>(),
          [](sv::SVAttributeAttr attr) {
            auto attrName = attr.getName().getValue().lower();
            if (attrName != "keep" && attrName != "dont_touch" &&
                attrName != "preserve" && attrName != "syn_keep" &&
                attrName != "syn_preserve")
              return false;
            if (!attr.getExpression())
              return true;
            auto value =
                attr.getExpression().getValue().trim().trim('"').lower();
            return value != "false" && value != "no" && value != "0";
          })) {
    hw::InnerSymbolNamespace ns(process->getParentOfType<hw::HWModuleOp>());
    innerSym = hw::InnerSymAttr::get(builder.getStringAttr(
        ns.newName(name.getValue().empty() ? "reg" : name.getValue())));
  }

  // Create the register op.
  auto reg =
      seq::FirRegOp::create(builder, loc, value, clock, name, innerSym, preset,
                            reset, resetValue, /*isAsync=*/reset != Value{});
  if (svAttrs && !svAttrs.empty())
    sv::setSVAttributes(reg, svAttrs);

  // If the register has an enable, insert a self-mux in front of the register.
  // Set the `bin` flag on the mux specifically to make up for a subtle
  // difference between a `if (en) q <= d` enable on a register, and a `q <= en
  // ? d : q` enable.
  if (enable) {
    OpBuilder::InsertionGuard guard(builder);
    builder.setInsertionPoint(reg);
    reg.getNextMutable().assign(comb::MuxOp::create(
        builder, loc, enable, reg.getNext(), reg.getResult(), true));
  }

  // Make the original `llhd.drv` drive the register value unconditionally.
  drive.op.getValueMutable().assign(reg);
  drive.op.getEnableMutable().clear();

  // If the original `llhd.drv` had a delta delay, turn it into an immediate
  // `llhd.assign` since the delay behavior is now captured by the register op.
  TimeAttr attr;
  if (drive.op.getTime() &&
      matchPattern(drive.op.getTime(), m_Constant(&attr)) &&
      attr.getTime() == 0 && attr.getDelta() == 1) {
    auto assignOp =
        AssignOp::create(builder, drive.op.getLoc(), drive.op.getSignal(),
                         drive.op.getValue(), Value{});
    drive.op.erase();
    drive.op = assignOp;
  }

  // Attempt to merge an initial value into the register op
  if (isa<IntegerType>(reg.getType()))
    if (failed(inferRegisterPreset(reg, drive)))
      return failure();

  return success();
}

//===----------------------------------------------------------------------===//
// Process Specialization
//===----------------------------------------------------------------------===//

/// Specialize a value by assuming the values listed in `fixedValues` are at a
/// constant value in the past and the present. The function is guaranteed to
/// replace results of the process with results of a new combinational op. All
/// other behavior is purely an optimization; the function may not make use of
/// the assignments in `fixedValues` at all.
Value Deseq::specializeValue(Value value, FixedValues fixedValues) {
  auto result = dyn_cast<OpResult>(value);
  if (!result || result.getOwner() != process)
    return value;
  return specializeProcess(fixedValues)[result.getResultNumber()];
}

/// Specialize the current process by assuming the values listed in
/// `fixedValues` are at a constant value in the past and the present. This
/// function creates a new combinational op with a simplified version of the
/// process where all uses of the values listed in `fixedValues` are replaced
/// with their constant counterpart. Since the clock-dependent behavior of the
/// process has been absorbed into a register, the process can be replaced with
/// a combinational representation that computes the drive value and drive
/// condition under the assumption that the clock edge occurs.
ValueRange Deseq::specializeProcess(FixedValues fixedValues) {
  if (auto it = specializedProcesses.find(fixedValues);
      it != specializedProcesses.end())
    return it->second;

  LLVM_DEBUG({
    llvm::dbgs() << "- Specializing process for:\n";
    for (auto fixedValue : fixedValues) {
      llvm::dbgs() << "  - ";
      fixedValue.value.printAsOperand(llvm::dbgs(), OpPrintingFlags());
      llvm::dbgs() << ": " << fixedValue.past << " -> " << fixedValue.present
                   << "\n";
    }
  });

  // Create an `llhd.combinational` op with this process specialized to compute
  // the result for the given fixed values. The triggers will be absorbed into
  // the register operation that consumes the result of this specialized
  // process, such that we can make the process purely combinational.
  OpBuilder builder(process);
  auto executeOp = CombinationalOp::create(builder, process.getLoc(),
                                           process.getResultTypes());

  IRMapping mapping;
  SmallVector<std::pair<Block *, Block *>> worklist;

  auto scheduleBlock = [&](Block *block) {
    if (auto *newBlock = mapping.lookupOrNull(block))
      return newBlock;
    auto *newBlock = &executeOp.getRegion().emplaceBlock();
    for (auto arg : block->getArguments()) {
      auto newArg = newBlock->addArgument(arg.getType(), arg.getLoc());
      mapping.map(arg, newArg);
    }
    mapping.map(block, newBlock);
    worklist.push_back({block, newBlock});
    return newBlock;
  };

  // Initialize the mapping with constants for the fixed values.
  auto &entryBlock = executeOp.getRegion().emplaceBlock();
  builder.setInsertionPointToStart(&entryBlock);
  auto i1 = builder.getI1Type();
  auto trueValue = hw::ConstantOp::create(builder, process.getLoc(), i1, 1);
  auto falseValue = hw::ConstantOp::create(builder, process.getLoc(), i1, 0);

  SmallDenseMap<Value, std::pair<Value, Value>, 2> materializedFixedValues;
  for (auto fixedValue : fixedValues) {
    auto present = fixedValue.present ? trueValue : falseValue;
    auto past = fixedValue.past ? trueValue : falseValue;
    materializedFixedValues.insert({fixedValue.value, {past, present}});
    mapping.map(fixedValue.value, present);
  }

  // Compute the truth table that is true for the given fixed values, and false
  // otherwise. We will use that table to quickly evaluate booleans later.
  auto fixedTable = getConstBoolean(true);
  for (auto [index, trigger] : llvm::enumerate(triggers)) {
    for (auto fixedValue : fixedValues) {
      if (getValueField(fixedValue.value) != trigger)
        continue;
      auto past = getPastTrigger(index);
      fixedTable &= fixedValue.past ? past : ~past;
      auto present = getPresentTrigger(index);
      fixedTable &= fixedValue.present ? present : ~present;
      break;
    }
  }

  // Clone operations over.
  auto cloneBlocks = [&](bool stopAtWait) {
    SmallVector<Value> foldedResults;
    while (!worklist.empty()) {
      auto [oldBlock, newBlock] = worklist.pop_back_val();
      builder.setInsertionPointToEnd(newBlock);
      for (auto &oldOp : *oldBlock) {
        // Convert `llhd.wait` into `llhd.yield`.
        if (auto waitOp = dyn_cast<WaitOp>(oldOp)) {
          if (stopAtWait)
            continue;
          SmallVector<Value> operands;
          for (auto operand : waitOp.getYieldOperands())
            operands.push_back(mapping.lookupOrDefault(operand));
          YieldOp::create(builder, waitOp.getLoc(), operands);
          continue;
        }

        // Convert `cf.cond_br` ops into `cf.br` if the condition is constant.
        if (auto condBranchOp = dyn_cast<cf::CondBranchOp>(oldOp)) {
          SmallVector<Value> operands;
          auto condition = mapping.lookupOrDefault(condBranchOp.getCondition());
          if (matchPattern(condition, m_NonZero())) {
            for (auto operand : condBranchOp.getTrueDestOperands())
              operands.push_back(mapping.lookupOrDefault(operand));
            cf::BranchOp::create(builder, condBranchOp.getLoc(),
                                 scheduleBlock(condBranchOp.getTrueDest()),
                                 operands);
            continue;
          }
          if (matchPattern(condition, m_Zero())) {
            for (auto operand : condBranchOp.getFalseOperands())
              operands.push_back(mapping.lookupOrDefault(operand));
            cf::BranchOp::create(builder, condBranchOp.getLoc(),
                                 scheduleBlock(condBranchOp.getFalseDest()),
                                 operands);
            continue;
          }
        }

        // If our initial data flow analysis has produced a concrete boolean
        // value for an `i1`-valued op, see if it evaluates to a constant true
        // or false with the given fixed values.
        if (oldOp.getNumResults() == 1 &&
            oldOp.getResult(0).getType().isSignlessInteger(1)) {
          if (auto it = booleanLattice.find(getValueField(oldOp.getResult(0)));
              it != booleanLattice.end()) {
            if ((it->second & fixedTable).isFalse()) {
              mapping.map(oldOp.getResult(0), falseValue);
              continue;
            }
            if ((it->second & fixedTable) == fixedTable) {
              mapping.map(oldOp.getResult(0), trueValue);
              continue;
            }
          }
        }

        // A DPI call is made at the clock edge by its clocked call; what it
        // returns here feeds only the registers that call replaces.
        if (auto call = dyn_cast<sim::DPICallOp>(oldOp);
            call && llvm::is_contained(dpiCalls, call)) {
          for (auto result : call.getResults()) {
            auto width = hw::getBitWidth(result.getType());
            Value zero = hw::ConstantOp::create(
                builder, call.getLoc(),
                builder.getIntegerType(std::max<int64_t>(width, 0)), 0);
            if (zero.getType() != result.getType())
              zero = hw::BitcastOp::create(builder, call.getLoc(),
                                           result.getType(), zero);
            mapping.map(result, zero);
          }
          continue;
        }

        // Otherwise clone the operation.
        for (auto &blockOperand : oldOp.getBlockOperands())
          scheduleBlock(blockOperand.get());
        auto *clonedOp = builder.clone(oldOp, mapping);

        // And immediately try to fold the cloned operation since the fixed
        // values introduce a lot of constants into the IR.
        if (succeeded(builder.tryFold(clonedOp, foldedResults)) &&
            !foldedResults.empty()) {
          for (auto [oldResult, foldedResult] :
               llvm::zip(oldOp.getResults(), foldedResults))
            mapping.map(oldResult, foldedResult);
          clonedOp->erase();
        }
        foldedResults.clear();
      }
    }
  };

  // Start at the entry block of the original process and clone all ops until
  // we hit the wait.
  worklist.push_back({&process.getBody().front(), &entryBlock});
  cloneBlocks(true);
  builder.setInsertionPointToEnd(mapping.lookup(wait->getBlock()));

  // Remove all blocks from the IR mapping. Some blocks may be reachable from
  // the entry block and the wait op, in which case we want to create
  // duplicates of those blocks.
  for (auto &block : process.getBody())
    mapping.erase(&block);

  // If the wait op is not the only predecessor of its destination block,
  // create a branch op to the block. Otherwise inline the destination block
  // into the entry block, which allows the specialization to fold more
  // constants.
  if (wait.getDest()->hasOneUse()) {
    // Map the block arguments of the block after the wait op to the constant
    // fixed values.
    for (auto [arg, pastValue] :
         llvm::zip(wait.getDest()->getArguments(), pastValues))
      mapping.map(arg, materializedFixedValues.lookup(pastValue).first);

    // Schedule the block after the wait for cloning into the entry block.
    mapping.map(wait.getDest(), builder.getBlock());
    worklist.push_back({wait.getDest(), builder.getBlock()});
  } else {
    // Schedule the block after the wait for cloning.
    auto *dest = scheduleBlock(wait.getDest());

    // From the entry block, branch to the block after the wait with the
    // appropriate past values as block arguments.
    SmallVector<Value> destOperands;
    assert(pastValues.size() == wait.getDestOperands().size());
    for (auto pastValue : pastValues)
      destOperands.push_back(materializedFixedValues.lookup(pastValue).first);
    cf::BranchOp::create(builder, wait.getLoc(), dest, destOperands);
  }

  // Clone everything after the wait operation.
  cloneBlocks(false);

  // Don't leave unused constants behind.
  if (isOpTriviallyDead(trueValue))
    trueValue.erase();
  if (isOpTriviallyDead(falseValue))
    falseValue.erase();

  specializedProcesses.insert({fixedValues, executeOp.getResults()});
  return executeOp.getResults();
}

//===----------------------------------------------------------------------===//
// Pass Infrastructure
//===----------------------------------------------------------------------===//

namespace {
struct DeseqPass : public llhd::impl::DeseqPassBase<DeseqPass> {
  void runOnOperation() override;
};
} // namespace

void DeseqPass::runOnOperation() {
  SmallVector<ProcessOp> processes(getOperation().getOps<ProcessOp>());
  for (auto process : processes)
    if (failed(Deseq(process).deseq())) {
      signalPassFailure();
      return;
    }
}
