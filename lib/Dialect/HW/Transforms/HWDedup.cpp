//===- HWDedup.cpp - Deduplicate structurally equivalent modules ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass merges private `hw.module`s that are structurally equivalent. A
// frontend that elaborates each parameter set into its own module produces many
// of them: parameters that only appear in messages (instance ID strings, a bank
// number in a trace) make otherwise identical modules distinct. Modules that
// only differ in constants used by debug operations are merged by routing those
// constants through new input ports.
//
// Constants are compared at their uses, by value, rather than as operations, so
// that where a constant is defined, and whether CSE made two uses share it, do
// not matter. A constant operand that canonicalization dropped because it was
// the identity element of its operation (`x ^ 0`) matches the identity.
//
// The modules are processed bottom-up, one level of the instance hierarchy at a
// time, so that a parent sees its children's final, merged form; a child's new
// port that only feeds debug operations makes the constants its parents pass to
// it hoistable in turn. At each level:
//
// 1. The candidates are hashed twice in one walk: a loose hash that ignores the
//    value of every constant, and an exact hash. Modules are bucketed by the
//    loose hash and type.
// 2. In each bucket, the exact duplicates are merged into one module. The
//    modules left are compared against a representative, whose uses of
//    constants are classified by a logic analysis: a use is debug-only if it
//    only feeds prints, assertions or simulation control, directly or through
//    pure operations, processes that contain nothing else, or debug-only ports
//    of instances. Modules that match are merged; each constant use that
//    differs becomes a port of the representative and every instance passes
//    its module's value. After a few rounds, the modules left are bucketed by a
//    hash that knows which constants are hoistable, so the work stays linear.
//
// Hashing, comparison, and the scan for symbol uses run in parallel; the result
// does not depend on the number of threads.
//
//===----------------------------------------------------------------------===//

#include "circt/Dialect/Comb/CombOps.h"
#include "circt/Dialect/HW/HWAttributes.h"
#include "circt/Dialect/HW/HWOps.h"
#include "circt/Dialect/HW/HWPasses.h"
#include "circt/Dialect/Sim/SimOps.h"
#include "circt/Dialect/Verif/VerifOps.h"
#include "circt/Support/InstanceGraphInterface.h"
#include "circt/Support/Namespace.h"
#include "mlir/IR/AttrTypeSubElements.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/Threading.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/PointerUnion.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/Support/Debug.h"
#include <functional>
#include <map>
#include <mutex>

#define DEBUG_TYPE "hw-dedup"

namespace circt {
namespace hw {
#define GEN_PASS_DEF_HWDEDUP
#include "circt/Dialect/HW/Passes.h.inc"
} // namespace hw
} // namespace circt

using namespace circt;
using namespace hw;
using namespace mlir;

//===----------------------------------------------------------------------===//
// Debug Operations
//===----------------------------------------------------------------------===//

/// Operations that only observe the design: prints, assertions, and the
/// simulation control that goes with them. Their operands do not feed logic.
static bool isDebugSink(Operation *op) {
  return isa<sim::PrintFormattedOp, sim::PrintFormattedProcOp, sim::TerminateOp,
             sim::ClockedTerminateOp, sim::PauseOp, sim::ClockedPauseOp,
             verif::AssertOp, verif::AssumeOp, verif::CoverOp,
             verif::ClockedAssertOp, verif::ClockedAssumeOp,
             verif::ClockedCoverOp, verif::PrintOp>(op);
}

/// Whether an operation without regions is known to have no effects other than
/// reads. Its results are then a function of its operands (and of the state it
/// reads), so its operands feed logic only if its results do.
static bool isReadOnly(Operation *op) {
  if (auto memOp = dyn_cast<MemoryEffectOpInterface>(op)) {
    SmallVector<MemoryEffects::EffectInstance, 2> effects;
    memOp.getEffects(effects);
    return llvm::all_of(effects, [](auto &effect) {
      return isa<MemoryEffects::Read>(effect.getEffect());
    });
  }
  return op->hasTrait<OpTrait::HasRecursiveMemoryEffects>();
}

/// Whether an operation's own declared effects, ignoring its regions, are known
/// to be reads at most. Operations with regions and no effect interface are
/// containers that run their body.
static bool hasNoWriteEffects(Operation *op) {
  auto memOp = dyn_cast<MemoryEffectOpInterface>(op);
  if (!memOp)
    return true;
  SmallVector<MemoryEffects::EffectInstance, 2> effects;
  memOp.getEffects(effects);
  return llvm::all_of(effects, [](auto &effect) {
    return isa<MemoryEffects::Read>(effect.getEffect());
  });
}

namespace {
/// The values of a module that feed hardware logic. Everything else only feeds
/// debug operations, directly or through pure operations, processes that
/// contain nothing but such operations, and debug-only ports of instances.
struct LogicAnalysis {
  /// Returns the debug-only input ports of a module, or null if unknown.
  using PortsFn = std::function<const BitVector *(StringAttr)>;
  LogicAnalysis(PortsFn getDebugPorts) : getDebugPortsOf(getDebugPorts) {}

  /// Compute the values of `module` that feed logic.
  void run(HWModuleOp module);

  /// Whether a value feeds logic.
  bool isLogic(Value value) const { return logic.contains(value); }

  /// The input ports of the module that only feed debug operations.
  BitVector getDebugPorts(HWModuleOp module) const;

  /// Whether a use of a value only feeds debug operations.
  bool isDebugUse(OpOperand &use) const;

private:
  bool isDebugOnlyRegionOp(Operation *op);
  bool hasOnlyDebugEffects(Operation *op);
  void visitBlock(Block &block);
  void markLogic(Value value) {
    if (logic.insert(value).second)
      worklist.push_back(value);
  }
  void markLogic(ValueRange values) {
    for (auto value : values)
      markLogic(value);
  }

  PortsFn getDebugPortsOf;
  /// The debug-only ports of the module of each instance visited.
  DenseMap<Operation *, const BitVector *> instancePorts;
  DenseSet<Value> logic;
  SmallVector<Value> worklist;
  DenseMap<Operation *, bool> debugOnlyCache;
};
} // namespace

/// Whether an operation, including the operations nested in its regions, can
/// only affect debug output: it is a debug sink, a terminator, or has no write
/// effects.
bool LogicAnalysis::hasOnlyDebugEffects(Operation *op) {
  if (isDebugSink(op))
    return true;
  if (op->getNumRegions() == 0) {
    if (op->hasTrait<OpTrait::IsTerminator>())
      return hasNoWriteEffects(op);
    return isReadOnly(op);
  }
  auto [it, inserted] = debugOnlyCache.try_emplace(op, false);
  if (!inserted)
    return it->second;
  bool result = hasNoWriteEffects(op);
  for (auto &region : op->getRegions()) {
    for (auto &block : region) {
      for (auto &nested : block) {
        if (!(result = hasOnlyDebugEffects(&nested)))
          break;
      }
      if (!result)
        break;
    }
    if (!result)
      break;
  }
  debugOnlyCache[op] = result;
  return result;
}

/// A region operation without results whose body only affects debug output,
/// such as a process that prints a message. Nothing it uses feeds logic.
bool LogicAnalysis::isDebugOnlyRegionOp(Operation *op) {
  return op->getNumResults() == 0 && hasOnlyDebugEffects(op);
}

void LogicAnalysis::visitBlock(Block &block) {
  for (auto &op : block) {
    if (isDebugSink(&op))
      continue;

    if (op.getNumRegions() != 0) {
      if (isDebugOnlyRegionOp(&op))
        continue;
      markLogic(op.getOperands());
      for (auto &region : op.getRegions())
        for (auto &nested : region)
          visitBlock(nested);
      continue;
    }

    // An instance's operand feeds logic unless the port is known to only feed
    // debug operations in the instantiated module.
    if (auto instOp = dyn_cast<InstanceOp>(&op)) {
      auto *ports = getDebugPortsOf(instOp.getModuleNameAttr().getAttr());
      instancePorts.insert({instOp, ports});
      for (auto [idx, operand] : llvm::enumerate(instOp.getInputs()))
        if (!ports || idx >= ports->size() || !ports->test(idx))
          markLogic(operand);
      continue;
    }

    // Terminators outside of debug-only regions decide control flow and yield
    // values.
    if (op.hasTrait<OpTrait::IsTerminator>()) {
      markLogic(op.getOperands());
      continue;
    }

    // Operations that only read feed logic if their results do; anything else
    // is a root of the logic.
    if (!isReadOnly(&op))
      markLogic(op.getOperands());
  }
}

void LogicAnalysis::run(HWModuleOp module) {
  logic.clear();
  worklist.clear();
  debugOnlyCache.clear();
  instancePorts.clear();
  visitBlock(*module.getBodyBlock());
  while (!worklist.empty()) {
    auto value = worklist.pop_back_val();
    auto *op = value.getDefiningOp();
    if (!op || op->getNumRegions() != 0 || isa<InstanceOp>(op) ||
        isDebugSink(op) || op->hasTrait<OpTrait::IsTerminator>())
      continue;
    if (isReadOnly(op))
      markLogic(op->getOperands());
  }
}

/// Only reads the results of `run`, so that it may be queried in parallel.
/// Every region operation without results is classified by `run`, and every
/// instance outside of debug-only regions is visited.
bool LogicAnalysis::isDebugUse(OpOperand &use) const {
  auto *owner = use.getOwner();
  for (auto *op = owner; !isa<HWModuleOp>(op); op = op->getParentOp())
    if (op->getNumRegions() != 0 && op->getNumResults() == 0 &&
        debugOnlyCache.lookup(op))
      return true;
  if (isDebugSink(owner))
    return true;
  if (isa<InstanceOp>(owner)) {
    auto *ports = instancePorts.lookup(owner);
    unsigned idx = use.getOperandNumber();
    return ports && idx < ports->size() && ports->test(idx);
  }
  if (owner->getNumRegions() != 0 || owner->hasTrait<OpTrait::IsTerminator>() ||
      !isReadOnly(owner))
    return false;
  return llvm::none_of(owner->getResults(),
                       [&](auto result) { return isLogic(result); });
}

BitVector LogicAnalysis::getDebugPorts(HWModuleOp module) const {
  auto *body = module.getBodyBlock();
  BitVector ports(body->getNumArguments());
  for (auto arg : body->getArguments())
    if (!isLogic(arg))
      ports.set(arg.getArgNumber());
  return ports;
}

//===----------------------------------------------------------------------===//
// Structural Hashing and Equivalence
//===----------------------------------------------------------------------===//

/// A constant that is compared by value at each of its uses rather than as an
/// operation: modules are equivalent regardless of where their constants are
/// defined and of which uses share one, as long as every use sees the same
/// value, or a value that may be hoisted into a port.
static bool isFreeConstant(Operation *op) {
  return op && op->hasTrait<OpTrait::ConstantLike>() &&
         op->getNumOperands() == 0 && op->getNumResults() == 1 &&
         op->getNumRegions() == 0;
}

/// Whether two free constants have the same value.
static bool sameConstant(Operation *a, Operation *b) {
  return a->getName() == b->getName() &&
         a->getResult(0).getType() == b->getResult(0).getType() &&
         a->getDiscardableAttrDictionary() ==
             b->getDiscardableAttrDictionary() &&
         a->getName().compareOpProperties(a->getPropertiesStorage(),
                                          b->getPropertiesStorage());
}

/// The identity element of a variadic operation that drops operands equal to
/// it: `x ^ 0` folds to `x`, `x & ~0` to `x`. Two modules that only differ in a
/// constant operand of such an operation may differ in its presence once one of
/// them was folded; its absence is then the identity.
static std::optional<APInt> getIdentity(Operation *op) {
  if (!isa<comb::AddOp, comb::MulOp, comb::AndOp, comb::OrOp, comb::XorOp>(
          op) ||
      op->getNumOperands() == 0)
    return std::nullopt;
  auto type = dyn_cast<IntegerType>(op->getResult(0).getType());
  if (!type)
    return std::nullopt;
  unsigned width = type.getWidth();
  if (isa<comb::AndOp>(op))
    return APInt::getAllOnes(width);
  if (isa<comb::MulOp>(op))
    return APInt(width, 1);
  return APInt::getZero(width);
}

namespace {
/// A place in a module that receives a hoisted constant: a use of a constant,
/// or the missing constant operand of an operation with an identity element.
using Slot = llvm::PointerUnion<OpOperand *, Operation *>;

/// Decides which uses of constants may be hoisted into ports.
struct HoistPolicy {
  bool debugConstants;
  bool logicConstants;

  bool isHoistable(OpOperand &use, LogicAnalysis &analysis) const {
    if (!debugConstants && !logicConstants)
      return false;
    // A port of the module must be visible at the use.
    for (auto *op = use.getOwner()->getParentOp(); !isa<HWModuleOp>(op);
         op = op->getParentOp())
      if (op->hasTrait<OpTrait::IsIsolatedFromAbove>())
        return false;
    if (analysis.isDebugUse(use))
      return debugConstants;
    return logicConstants;
  }

  /// Whether the constant operands of an operation with an identity element
  /// may be hoisted, present or not. All its operands are used alike.
  bool hasOptionalConstants(Operation *op, LogicAnalysis &analysis) const {
    return getIdentity(op) && isHoistable(op->getOpOperand(0), analysis);
  }
};

/// Two hashes of a module's body, computed in one walk. The exact hash covers
/// everything that the equivalence check compares, the values of constants
/// included. The loose hash ignores the value of the constants at the uses a
/// predicate selects, and the constant operands of operations with an identity
/// element that a second predicate selects, present or not. Values and blocks
/// are identified by their position; free constants are hashed at their uses.
struct StructuralHasher {
  using UsePredicate = llvm::function_ref<bool(OpOperand &)>;
  using OpPredicate = llvm::function_ref<bool(Operation *)>;

  std::pair<llvm::hash_code, llvm::hash_code> hash(HWModuleOp module,
                                                   UsePredicate looseConstant,
                                                   OpPredicate looseOptional) {
    isLooseConstant = looseConstant;
    hasLooseOptional = looseOptional;
    valueIds.clear();
    blockIds.clear();
    number(module.getBody());
    Codes codes;
    codes.add(module.getModuleType().getImpl());
    hashRegion(module.getBody(), codes);
    return {codes.loose, codes.exact};
  }

private:
  struct Codes {
    llvm::hash_code loose = 0, exact = 0;
    template <typename T>
    void add(const T &value) {
      loose = llvm::hash_combine(loose, value);
      exact = llvm::hash_combine(exact, value);
    }
  };

  void number(Region &region) {
    for (auto &block : region) {
      blockIds.insert({&block, blockIds.size()});
      for (auto arg : block.getArguments())
        valueIds.insert({arg, valueIds.size()});
      for (auto &op : block) {
        if (isFreeConstant(&op))
          continue;
        for (auto result : op.getResults())
          valueIds.insert({result, valueIds.size()});
        for (auto &nested : op.getRegions())
          number(nested);
      }
    }
  }

  void hashRegion(Region &region, Codes &codes) {
    codes.add(region.getBlocks().size());
    for (auto &block : region) {
      for (auto type : block.getArgumentTypes())
        codes.add(type.getAsOpaquePointer());
      for (auto &op : block)
        if (!isFreeConstant(&op))
          hashOp(op, codes);
    }
  }

  void hashOp(Operation &op, Codes &codes) {
    codes.add(op.getName().getAsOpaquePointer());
    codes.add(op.getDiscardableAttrDictionary().getAsOpaquePointer());
    codes.add(op.hashProperties());
    for (auto type : op.getResultTypes())
      codes.add(type.getAsOpaquePointer());
    bool looseOptional = hasLooseOptional(&op);
    for (auto &operand : op.getOpOperands()) {
      auto *def = operand.get().getDefiningOp();
      if (!isFreeConstant(def)) {
        codes.add(valueIds.lookup(operand.get()));
        continue;
      }
      auto kind =
          llvm::hash_combine(def->getName().getAsOpaquePointer(),
                             operand.get().getType().getAsOpaquePointer());
      auto value = llvm::hash_combine(
          def->getDiscardableAttrDictionary().getAsOpaquePointer(),
          def->hashProperties());
      codes.exact = llvm::hash_combine(codes.exact, kind, value);
      if (looseOptional)
        continue;
      codes.loose = llvm::hash_combine(codes.loose, kind);
      if (!isLooseConstant(operand))
        codes.loose = llvm::hash_combine(codes.loose, value);
    }
    for (auto *successor : op.getSuccessors())
      codes.add(blockIds.lookup(successor));
    codes.add(op.getNumRegions());
    for (auto &region : op.getRegions())
      hashRegion(region, codes);
  }

  UsePredicate isLooseConstant;
  OpPredicate hasLooseOptional;
  DenseMap<Value, unsigned> valueIds;
  DenseMap<Block *, unsigned> blockIds;
};

/// Checks whether two modules are equivalent: the same ports, and the same
/// operations in the same order, connected the same way. Free constants are
/// compared at each use; at a hoistable use of the first module the second may
/// use a different constant, and the pair is recorded as a divergence.
struct StructuralEquivalence {
  using IdentityFn = std::function<Operation *(Operation *)>;
  StructuralEquivalence(const HoistPolicy &policy, IdentityFn getIdentityConst)
      : policy(policy), getIdentityConst(getIdentityConst) {}

  bool check(HWModuleOp a, HWModuleOp b, LogicAnalysis &analysisA) {
    valueMap.clear();
    blockMap.clear();
    opMap.clear();
    divergences.clear();
    if (a.getModuleType() != b.getModuleType() || !sameModuleAttrs(a, b))
      return false;
    return mapRegion(a.getBody(), b.getBody()) &&
           checkRegion(a.getBody(), analysisA);
  }

  /// The slots of the first module whose constant differs in the second, with
  /// the constant used there.
  SmallVector<std::pair<Slot, Operation *>> divergences;

private:
  /// Compare the attributes of the modules, other than their name and the
  /// locations of their ports.
  static bool sameModuleAttrs(HWModuleOp a, HWModuleOp b) {
    auto isIgnored = [&](NamedAttribute attr) {
      return attr.getName() == a.getSymNameAttrName() ||
             attr.getName() == a.getResultLocsAttrName();
    };
    auto attrsA = llvm::make_filter_range(
        a->getAttrs(), [&](auto attr) { return !isIgnored(attr); });
    auto attrsB = llvm::make_filter_range(
        b->getAttrs(), [&](auto attr) { return !isIgnored(attr); });
    return llvm::equal(attrsA, attrsB);
  }

  /// Advance to the next operation that is not a free constant.
  static Block::iterator skipConstants(Block::iterator it,
                                       Block::iterator end) {
    while (it != end && isFreeConstant(&*it))
      ++it;
    return it;
  }

  /// Walk both regions in lockstep, compare the operations, and map the values
  /// and blocks of the first to those of the second.
  bool mapRegion(Region &a, Region &b) {
    if (a.getBlocks().size() != b.getBlocks().size())
      return false;
    for (auto [blockA, blockB] : llvm::zip(a, b)) {
      if (blockA.getNumArguments() != blockB.getNumArguments())
        return false;
      blockMap.insert({&blockA, &blockB});
      for (auto [argA, argB] :
           llvm::zip(blockA.getArguments(), blockB.getArguments())) {
        if (argA.getType() != argB.getType())
          return false;
        valueMap.insert({argA, argB});
      }
      auto itA = skipConstants(blockA.begin(), blockA.end());
      auto itB = skipConstants(blockB.begin(), blockB.end());
      while (itA != blockA.end() && itB != blockB.end()) {
        if (!mapOp(*itA, *itB))
          return false;
        itA = skipConstants(std::next(itA), blockA.end());
        itB = skipConstants(std::next(itB), blockB.end());
      }
      if (itA != blockA.end() || itB != blockB.end())
        return false;
    }
    return true;
  }

  bool mapOp(Operation &a, Operation &b) {
    if (a.getName() != b.getName() ||
        (a.getNumOperands() != b.getNumOperands() && !getIdentity(&a)) ||
        a.getNumResults() != b.getNumResults() ||
        a.getNumRegions() != b.getNumRegions() ||
        a.getNumSuccessors() != b.getNumSuccessors() ||
        a.getDiscardableAttrDictionary() != b.getDiscardableAttrDictionary() ||
        !a.getName().compareOpProperties(a.getPropertiesStorage(),
                                         b.getPropertiesStorage()))
      return false;
    opMap.insert({&a, &b});
    for (auto [resultA, resultB] : llvm::zip(a.getResults(), b.getResults())) {
      if (resultA.getType() != resultB.getType())
        return false;
      valueMap.insert({resultA, resultB});
    }
    for (auto [regionA, regionB] : llvm::zip(a.getRegions(), b.getRegions()))
      if (!mapRegion(regionA, regionB))
        return false;
    return true;
  }

  /// Check that the operands and successors of the first region map to those
  /// of the second, once all values have been mapped.
  bool checkRegion(Region &a, LogicAnalysis &analysisA) {
    for (auto &block : a) {
      for (auto &op : block) {
        if (isFreeConstant(&op))
          continue;
        auto *opB = opMap.lookup(&op);
        if (!checkOperands(op, *opB, analysisA))
          return false;
        for (auto [succA, succB] :
             llvm::zip(op.getSuccessors(), opB->getSuccessors()))
          if (blockMap.lookup(succA) != succB)
            return false;
        for (auto &region : op.getRegions())
          if (!checkRegion(region, analysisA))
            return false;
      }
    }
    return true;
  }

  bool checkOperands(Operation &a, Operation &b, LogicAnalysis &analysisA) {
    if (!policy.hasOptionalConstants(&a, analysisA)) {
      if (a.getNumOperands() != b.getNumOperands())
        return false;
      for (auto [operandA, operandB] :
           llvm::zip(a.getOpOperands(), b.getOpOperands()))
        if (!checkOperand(operandA, operandB, analysisA))
          return false;
      return true;
    }
    // Compare the other operands in order, and the constants (at most one on
    // each side, as canonicalization merges them) by value, a missing one
    // standing for the identity element.
    SmallVector<OpOperand *> fixedA, fixedB, constsA, constsB;
    for (auto &operand : a.getOpOperands())
      (isFreeConstant(operand.get().getDefiningOp()) ? constsA : fixedA)
          .push_back(&operand);
    for (auto &operand : b.getOpOperands())
      (isFreeConstant(operand.get().getDefiningOp()) ? constsB : fixedB)
          .push_back(&operand);
    if (fixedA.size() != fixedB.size() || constsA.size() > 1 ||
        constsB.size() > 1)
      return false;
    for (auto [operandA, operandB] : llvm::zip(fixedA, fixedB))
      if (valueMap.lookup(operandA->get()) != operandB->get())
        return false;
    if (constsA.empty() && constsB.empty())
      return true;
    if (!constsA.empty() && !constsB.empty())
      return checkOperand(*constsA[0], *constsB[0], analysisA);
    auto *constB = constsB.empty() ? getIdentityConst(&b)
                                   : constsB[0]->get().getDefiningOp();
    if (!constsA.empty()) {
      auto *constA = constsA[0]->get().getDefiningOp();
      if (constA->getName() != constB->getName() ||
          constsA[0]->get().getType() != constB->getResult(0).getType())
        return false;
      if (!sameConstant(constA, constB))
        divergences.push_back({constsA[0], constB});
      return true;
    }
    auto *identity = getIdentityConst(&a);
    if (identity->getName() != constB->getName() ||
        identity->getResult(0).getType() != constB->getResult(0).getType())
      return false;
    if (!sameConstant(identity, constB))
      divergences.push_back({&a, constB});
    return true;
  }

  bool checkOperand(OpOperand &a, OpOperand &b, LogicAnalysis &analysisA) {
    auto *defA = a.get().getDefiningOp();
    auto *defB = b.get().getDefiningOp();
    bool constA = isFreeConstant(defA), constB = isFreeConstant(defB);
    if (!constA && !constB)
      return valueMap.lookup(a.get()) == b.get();
    if (!constA || !constB || defA->getName() != defB->getName() ||
        a.get().getType() != b.get().getType())
      return false;
    if (sameConstant(defA, defB))
      return true;
    if (!policy.isHoistable(a, analysisA))
      return false;
    divergences.push_back({&a, defB});
    return true;
  }

  const HoistPolicy &policy;
  IdentityFn getIdentityConst;
  DenseMap<Operation *, Operation *> opMap;
  DenseMap<Value, Value> valueMap;
  DenseMap<Block *, Block *> blockMap;
};
} // namespace

//===----------------------------------------------------------------------===//
// Pass Implementation
//===----------------------------------------------------------------------===//

namespace {
/// The symbol uses and instances found in a part of the IR, collected apart
/// from other parts so that modules can be scanned in parallel.
struct SymbolUseCollector {
  SymbolUseCollector(
      const DenseMap<StringAttr, FlatSymbolRefAttr> &replacedDecls)
      : replacedDecls(replacedDecls) {}

  void collect(Operation *op);

  /// The symbols referenced other than by instances.
  SmallVector<StringAttr> roots;
  /// The operations that reference a replaced declaration.
  SmallVector<Operation *> declUsers;
  /// The instances.
  SmallVector<InstanceOp> instances;

private:
  void scanAttr(Attribute attr, SmallVectorImpl<StringAttr> &found);

  const DenseMap<StringAttr, FlatSymbolRefAttr> &replacedDecls;
  /// The symbols referenced by each aggregate attribute scanned.
  DenseMap<Attribute, SmallVector<StringAttr, 1>> memo;
};
} // namespace

/// Append the root names of the symbol references nested in an attribute.
void SymbolUseCollector::scanAttr(Attribute attr,
                                  SmallVectorImpl<StringAttr> &found) {
  if (!attr ||
      isa<IntegerAttr, FloatAttr, StringAttr, TypeAttr, UnitAttr, LocationAttr>(
          attr))
    return;
  if (auto ref = dyn_cast<SymbolRefAttr>(attr)) {
    found.push_back(ref.getRootReference());
    return;
  }
  if (auto dict = dyn_cast<DictionaryAttr>(attr); dict && dict.empty())
    return;
  auto it = memo.find(attr);
  if (it == memo.end()) {
    SmallVector<StringAttr, 1> nested;
    attr.walk(
        [&](SymbolRefAttr ref) { nested.push_back(ref.getRootReference()); });
    it = memo.insert({attr, std::move(nested)}).first;
  }
  found.append(it->second.begin(), it->second.end());
}

/// Record an instance, or the symbols an operation references. A module
/// referenced by anything other than an instance is left alone; an operation
/// that references a duplicate declaration is redirected to the declaration
/// kept. The inherent attributes are read one by one, without building a
/// dictionary of them.
void SymbolUseCollector::collect(Operation *op) {
  if (auto instOp = dyn_cast<InstanceOp>(op)) {
    instances.push_back(instOp);
    return;
  }
  SmallVector<StringAttr, 4> found;
  if (auto info = op->getRegisteredInfo()) {
    for (auto name : info->getAttributeNames())
      scanAttr(op->getInherentAttr(name).value_or(Attribute()), found);
    scanAttr(op->getDiscardableAttrDictionary(), found);
  } else {
    scanAttr(op->getAttrDictionary(), found);
  }
  if (found.empty())
    return;
  if (llvm::any_of(found,
                   [&](auto root) { return replacedDecls.contains(root); }))
    declUsers.push_back(op);
  roots.append(found.begin(), found.end());
}

namespace {
struct HWDedupPass : public circt::hw::impl::HWDedupBase<HWDedupPass> {
  using Base::Base;
  void runOnOperation() override;

private:
  void dedupDeclarations();
  bool isCandidate(HWModuleOp module) const;
  void removeUnusedDedupPorts(ArrayRef<HWModuleOp> modules);
  void processLevel(ArrayRef<HWModuleOp> modules);
  void mergeGroup(ArrayRef<HWModuleOp> group, bool hoist,
                  SmallVectorImpl<HWModuleOp> &reps, bool rebucketed = false);
  LogicAnalysis &analyze(HWModuleOp module);
  void merge(HWModuleOp rep, ArrayRef<HWModuleOp> others,
             ArrayRef<DenseMap<Slot, Operation *>> divergences,
             LogicAnalysis &analysis);

  /// The modules by name.
  DenseMap<StringAttr, Operation *> modules;
  /// The instances of each module.
  DenseMap<Operation *, SmallVector<InstanceOp, 1>> instances;
  /// Modules referenced by something other than an instance.
  DenseSet<StringAttr> pinned;
  /// Duplicate declarations, mapped to the equivalent declaration kept.
  DenseMap<StringAttr, FlatSymbolRefAttr> replacedDecls;
  /// Merged modules, unlinked, to be destroyed at the end of the pass.
  SmallVector<Operation *> erasedModules;
  /// Guards the identity constants, created during parallel comparisons.
  std::shared_ptr<std::mutex> identityMutex = std::make_shared<std::mutex>();
  /// The input ports of each processed module that only feed debug operations.
  DenseMap<StringAttr, std::shared_ptr<BitVector>> debugPorts;
  /// The logic analyses of the modules merged into, in the current level.
  DenseMap<Operation *, std::shared_ptr<LogicAnalysis>> analyses;
  const BitVector *getDebugPorts(StringAttr moduleName);
  std::shared_ptr<LogicAnalysis> makeAnalysis() {
    return std::make_shared<LogicAnalysis>(
        [this](StringAttr name) { return getDebugPorts(name); });
  }
  /// Detached constants holding the identity element of operations, by type,
  /// cloned where a module that had folded them passes them to a port.
  DenseMap<std::pair<Type, Attribute>, Operation *> identityConsts;
  Operation *getIdentityConst(Operation *op);
};

/// The debug-only input ports of a module, computed on first use. A module's
/// ports are only requested once its level of the hierarchy is processed.
const BitVector *HWDedupPass::getDebugPorts(StringAttr moduleName) {
  if (auto it = debugPorts.find(moduleName); it != debugPorts.end())
    return it->second.get();
  auto module = dyn_cast_or_null<HWModuleOp>(modules.lookup(moduleName));
  if (!module)
    return nullptr;
  auto analysis = makeAnalysis();
  analysis->run(module);
  auto ports = std::make_shared<BitVector>(analysis->getDebugPorts(module));
  auto *result = ports.get();
  debugPorts[moduleName] = std::move(ports);
  return result;
}

Operation *HWDedupPass::getIdentityConst(Operation *op) {
  std::lock_guard<std::mutex> lock(*identityMutex);
  auto type = op->getResult(0).getType();
  auto value = IntegerAttr::get(type, *getIdentity(op));
  auto &constOp = identityConsts[{type, value}];
  if (!constOp) {
    OpBuilder builder(&getContext());
    constOp = hw::ConstantOp::create(builder, op->getLoc(), value);
  }
  return constOp;
}
} // namespace

/// Merge identical private declarations: symbol operations other than modules
/// that have no body, such as the DPI function declarations a frontend emits
/// once per module it elaborates. Two declarations are identical if they only
/// differ in their name.
void HWDedupPass::dedupDeclarations() {
  auto symNameAttr = StringAttr::get(&getContext(), "sym_name");
  DenseMap<std::pair<OperationName, DictionaryAttr>, StringAttr> kept;
  for (auto &op : *getOperation().getBody()) {
    auto symbol = dyn_cast<SymbolOpInterface>(&op);
    if (!symbol || !symbol.isPrivate() || isa<HWModuleLike>(op) ||
        op.getNumOperands() != 0 || op.getNumResults() != 0 ||
        llvm::any_of(op.getRegions(),
                     [](auto &region) { return !region.empty(); }))
      continue;
    SmallVector<NamedAttribute> attrs;
    for (auto attr : op.getAttrs())
      if (attr.getName() != symNameAttr)
        attrs.push_back(attr);
    auto key =
        std::make_pair(op.getName(), DictionaryAttr::get(&getContext(), attrs));
    auto [it, inserted] = kept.try_emplace(key, symbol.getNameAttr());
    if (!inserted)
      replacedDecls.insert(
          {symbol.getNameAttr(), FlatSymbolRefAttr::get(it->second)});
  }
}

bool HWDedupPass::isCandidate(HWModuleOp module) const {
  return module.isPrivate() && module.getParameters().empty() &&
         !pinned.contains(module.getSymNameAttr());
}

void HWDedupPass::runOnOperation() {
  modules.clear();
  instances.clear();
  pinned.clear();
  replacedDecls.clear();
  debugPorts.clear();
  erasedModules.clear();

  dedupDeclarations();

  // Collect the modules, their instances, and every other symbol use. A module
  // referenced by anything other than an instance is left alone.
  // Modules are scanned in parallel.
  SmallVector<HWModuleOp> hwModules;
  SymbolUseCollector topLevel(replacedDecls);
  for (auto &op : *getOperation().getBody()) {
    if (auto module = dyn_cast<HWModuleLike>(op))
      modules.insert({module.getModuleNameAttr(), module});
    if (auto module = dyn_cast<HWModuleOp>(op)) {
      hwModules.push_back(module);
      continue;
    }
    if (isa<HWModuleLike>(op))
      continue;
    op.walk([&](Operation *nested) { topLevel.collect(nested); });
  }
  std::vector<std::unique_ptr<SymbolUseCollector>> collectors(hwModules.size());
  mlir::parallelFor(&getContext(), 0, hwModules.size(), [&](size_t idx) {
    auto collector = std::make_unique<SymbolUseCollector>(replacedDecls);
    hwModules[idx].walk([&](Operation *op) { collector->collect(op); });
    collectors[idx] = std::move(collector);
  });
  SmallVector<Operation *> declUsers(topLevel.declUsers);
  pinned.insert(topLevel.roots.begin(), topLevel.roots.end());
  DenseMap<Operation *, SmallVector<Operation *>> children;
  for (auto [module, collector] : llvm::zip(hwModules, collectors)) {
    pinned.insert(collector->roots.begin(), collector->roots.end());
    declUsers.append(collector->declUsers);
    auto &moduleChildren = children[module];
    for (auto instOp : collector->instances) {
      auto *target = modules.lookup(instOp.getModuleNameAttr().getAttr());
      if (!target)
        continue;
      instances[target].push_back(instOp);
      moduleChildren.push_back(target);
    }
  }
  collectors.clear();

  // Redirect the uses of duplicate declarations and remove them.
  if (!replacedDecls.empty()) {
    AttrTypeReplacer replacer;
    replacer.addReplacement(
        [&](SymbolRefAttr ref) -> std::optional<SymbolRefAttr> {
          auto it = replacedDecls.find(ref.getRootReference());
          if (it == replacedDecls.end())
            return std::nullopt;
          return SymbolRefAttr::get(it->second.getAttr(),
                                    ref.getNestedReferences());
        });
    for (auto *op : declUsers)
      replacer.replaceElementsIn(op);
    for (auto &op : llvm::make_early_inc_range(*getOperation().getBody()))
      if (auto symbol = dyn_cast<SymbolOpInterface>(&op))
        if (replacedDecls.contains(symbol.getNameAttr()))
          op.erase();
    numDeclsMerged += replacedDecls.size();
  }

  // Order the modules by their height in the instance hierarchy: modules that
  // instantiate no other module first. Bail out on recursive instantiation.
  DenseMap<Operation *, unsigned> heights;
  SmallVector<std::pair<Operation *, unsigned>> stack;
  DenseSet<Operation *> onStack;
  unsigned maxHeight = 0;
  for (auto module : hwModules) {
    if (heights.contains(module))
      continue;
    stack.push_back({module, 0});
    onStack.insert(module);
    while (!stack.empty()) {
      auto &[op, childIdx] = stack.back();
      auto &opChildren = children[op];
      if (childIdx < opChildren.size()) {
        auto *child = opChildren[childIdx++];
        if (heights.contains(child))
          continue;
        if (!isa<HWModuleOp>(child)) {
          heights[child] = 0;
          continue;
        }
        if (!onStack.insert(child).second) {
          LLVM_DEBUG(llvm::dbgs() << "Recursive instantiation; skipping\n");
          return markAllAnalysesPreserved();
        }
        stack.push_back({child, 0});
        continue;
      }
      unsigned height = 0;
      for (auto *child : opChildren)
        if (isa<HWModuleOp>(child))
          height = std::max(height, heights.lookup(child) + 1);
      heights[op] = height;
      maxHeight = std::max(maxHeight, height);
      onStack.erase(op);
      stack.pop_back();
    }
  }
  children.clear();

  SmallVector<SmallVector<HWModuleOp>> levels(maxHeight + 1);
  for (auto module : hwModules)
    levels[heights.lookup(module)].push_back(module);

  for (auto &level : levels) {
    removeUnusedDedupPorts(level);
    processLevel(level);
    analyses.clear();
  }

  for (auto &entry : identityConsts)
    entry.second->destroy();
  identityConsts.clear();

  // Destroy the merged modules. They are unlinked and share no values, so this
  // can run in parallel.
  mlir::parallelForEach(&getContext(), erasedModules,
                        [](Operation *op) { op->destroy(); });
  erasedModules.clear();

  if (numModulesMerged == 0 && numPortsRemoved == 0 && replacedDecls.empty())
    markAllAnalysesPreserved();
}

/// Remove the `dedup_const*` input ports of the candidates of a level that
/// nothing reads: ports added for constants that only prints and assertions
/// read, by this pass or by a frontend that merged modules before it
/// (ImportVerilog), whose prints were since removed or folded away. The
/// operands the instances passed are erased with them if nothing else uses
/// them, so that the ports of the parents they came from are left unused in
/// turn when their level is processed.
void HWDedupPass::removeUnusedDedupPorts(ArrayRef<HWModuleOp> levelModules) {
  for (auto module : levelModules) {
    if (!isCandidate(module))
      continue;
    auto *body = module.getBodyBlock();
    SmallVector<unsigned> unused;
    BitVector unusedSet(module.getNumInputPorts());
    for (unsigned idx = 0, e = module.getNumInputPorts(); idx < e; ++idx) {
      if (module.getInputName(idx).starts_with("dedup_const") &&
          body->getArgument(idx).use_empty()) {
        unused.push_back(idx);
        unusedSet.set(idx);
      }
    }
    if (unused.empty())
      continue;
    module.erasePorts(unused, {});
    body->eraseArguments(unusedSet);
    numPortsRemoved += unused.size();

    for (auto instOp : instances.lookup(module)) {
      SmallVector<Value> operands;
      SmallVector<Attribute> argNames;
      SmallSetVector<Operation *, 4> dropped;
      for (auto [idx, data] : llvm::enumerate(
               llvm::zip(instOp.getInputs(), instOp.getArgNames()))) {
        auto [operand, argName] = data;
        if (!unusedSet.test(idx)) {
          operands.push_back(operand);
          argNames.push_back(argName);
        } else if (auto *def = operand.getDefiningOp()) {
          dropped.insert(def);
        }
      }
      instOp.getInputsMutable().assign(operands);
      instOp.setArgNamesAttr(ArrayAttr::get(&getContext(), argNames));
      // The operands' computations, if nothing else uses them.
      while (!dropped.empty()) {
        auto *def = dropped.pop_back_val();
        if (!isOpTriviallyDead(def))
          continue;
        for (auto operand : def->getOperands())
          if (auto *operandDef = operand.getDefiningOp())
            dropped.insert(operandDef);
        def->erase();
      }
    }
  }
}

void HWDedupPass::processLevel(ArrayRef<HWModuleOp> levelModules) {
  // Only modules that share their type with another candidate can merge.
  DenseMap<Type, unsigned> typeCounts;
  for (auto module : levelModules)
    if (isCandidate(module))
      ++typeCounts[module.getModuleType()];

  // Bucket the candidates by a hash that ignores all constant values, and
  // within a bucket by their exact hash. Neither needs the logic analysis.
  SmallVector<HWModuleOp> candidates;
  for (auto module : levelModules)
    if (isCandidate(module) && typeCounts.lookup(module.getModuleType()) > 1)
      candidates.push_back(module);
  SmallVector<std::pair<llvm::hash_code, llvm::hash_code>> hashes(
      candidates.size());
  mlir::parallelFor(&getContext(), 0, candidates.size(), [&](size_t idx) {
    StructuralHasher hasher;
    hashes[idx] = hasher.hash(
        candidates[idx], [](OpOperand &) { return true; },
        [](Operation *op) { return getIdentity(op).has_value(); });
  });
  llvm::MapVector<std::pair<llvm::hash_code, Type>,
                  llvm::MapVector<llvm::hash_code, SmallVector<HWModuleOp, 1>>>
      buckets;
  for (auto [module, hash] : llvm::zip(candidates, hashes))
    buckets[{hash.first, module.getModuleType()}][hash.second].push_back(
        module);

  // Merge the exact duplicates first, then the modules left in each bucket,
  // which may differ in constants.
  for (auto &[key, exactGroups] : buckets) {
    SmallVector<HWModuleOp> reps;
    for (auto &[exact, group] : exactGroups)
      mergeGroup(group, /*hoist=*/false, reps);
    if (reps.size() > 1) {
      SmallVector<HWModuleOp> left;
      mergeGroup(reps, /*hoist=*/true, left);
    }
  }
}

/// The logic analysis of a module that is merged into, which also records its
/// debug-only ports.
LogicAnalysis &HWDedupPass::analyze(HWModuleOp module) {
  auto &analysis = analyses[module];
  if (!analysis) {
    analysis = makeAnalysis();
    analysis->run(module);
    auto &ports = debugPorts[module.getSymNameAttr()];
    if (!ports)
      ports = std::make_shared<BitVector>(analysis->getDebugPorts(module));
  }
  return *analysis;
}

/// Merge the modules of a group that are equivalent: each module left is
/// compared against the first one left, and merged into it if they match. With
/// `hoist`, modules that differ in hoistable constants match. The modules that
/// remain distinct are appended to `reps`.
///
/// A group whose modules differ in constants that feed logic would take one
/// round per distinct module; after a few rounds the modules left are bucketed
/// by a hash that knows which constants are hoistable, which takes their logic
/// analysis, so that the work stays linear.
void HWDedupPass::mergeGroup(ArrayRef<HWModuleOp> group, bool hoist,
                             SmallVectorImpl<HWModuleOp> &reps,
                             bool rebucketed) {
  constexpr unsigned maxRounds = 4;
  HoistPolicy policy{hoist && hoistDebugConstants,
                     hoist && hoistLogicConstants};
  bool mayHoist = policy.debugConstants || policy.logicConstants;
  auto identityFn = [&](Operation *op) { return getIdentityConst(op); };
  LogicAnalysis noAnalysis([](StringAttr) { return nullptr; });

  SmallVector<HWModuleOp> remaining(group.begin(), group.end());
  for (unsigned round = 0; remaining.size() > 1; ++round) {
    if (mayHoist && !rebucketed && round == maxRounds) {
      StructuralHasher hasher;
      llvm::MapVector<llvm::hash_code, SmallVector<HWModuleOp>> subBuckets;
      for (auto module : remaining) {
        auto &analysis = analyze(module);
        auto loose = hasher
                         .hash(
                             module,
                             [&](OpOperand &use) {
                               return policy.isHoistable(use, analysis);
                             },
                             [&](Operation *op) {
                               return policy.hasOptionalConstants(op, analysis);
                             })
                         .first;
        subBuckets[loose].push_back(module);
      }
      for (auto &[loose, subBucket] : subBuckets)
        mergeGroup(subBucket, hoist, reps, /*rebucketed=*/true);
      return;
    }

    auto rep = remaining.front();
    auto &analysis = mayHoist ? analyze(rep) : noAnalysis;
    // The comparisons only read the IR and the analysis of `rep`, which is
    // complete; they run in parallel.
    auto others = ArrayRef(remaining).drop_front();
    SmallVector<std::optional<DenseMap<Slot, Operation *>>> results(
        others.size());
    mlir::parallelFor(&getContext(), 0, others.size(), [&](size_t idx) {
      StructuralEquivalence equiv(policy, identityFn);
      if (!equiv.check(rep, others[idx], analysis))
        return;
      auto &map = results[idx].emplace();
      for (auto [slot, otherConst] : equiv.divergences)
        map.insert({slot, otherConst});
    });
    SmallVector<HWModuleOp> merged;
    SmallVector<DenseMap<Slot, Operation *>> divergences;
    SmallVector<HWModuleOp> unmatched;
    for (auto [other, result] : llvm::zip(others, results)) {
      if (!result) {
        unmatched.push_back(other);
        continue;
      }
      merged.push_back(other);
      divergences.push_back(std::move(*result));
    }
    if (!merged.empty())
      merge(rep, merged, divergences, analysis);
    reps.push_back(rep);
    remaining = std::move(unmatched);
  }
  reps.append(remaining.begin(), remaining.end());
}

/// Merge `others` into `rep`. The uses of constants in `rep` whose value
/// differs in one of the others are routed to new input ports, one per distinct
/// combination of values, and every instance passes its module's values.
void HWDedupPass::merge(HWModuleOp rep, ArrayRef<HWModuleOp> others,
                        ArrayRef<DenseMap<Slot, Operation *>> divergences,
                        LogicAnalysis &analysis) {
  // Group the divergent uses by the values they see in each module, in the
  // order they appear in `rep`.
  struct PortGroup {
    SmallVector<Slot> slots;
    Operation *repConst;
    SmallVector<Operation *> otherConsts;
  };
  SmallVector<PortGroup> groups;
  if (llvm::any_of(divergences, [](auto &map) { return !map.empty(); })) {
    auto constKey = [](Operation *op) -> const void * {
      return op->getAttrDictionary().getAsOpaquePointer();
    };
    std::map<SmallVector<const void *>, unsigned> groupIds;
    DenseSet<Slot> allSlots;
    for (auto &map : divergences)
      for (auto &entry : map)
        allSlots.insert(entry.first);
    auto addSlot = [&](Slot slot) {
      if (!allSlots.contains(slot))
        return;
      auto *use = dyn_cast<OpOperand *>(slot);
      auto *repConst = use ? use->get().getDefiningOp()
                           : getIdentityConst(cast<Operation *>(slot));
      SmallVector<const void *> key;
      key.push_back(repConst->getName().getAsOpaquePointer());
      key.push_back(repConst->getResult(0).getType().getAsOpaquePointer());
      key.push_back(constKey(repConst));
      SmallVector<Operation *> otherConsts;
      for (auto &map : divergences) {
        auto *otherConst = map.lookup(slot);
        if (!otherConst)
          otherConst = repConst;
        otherConsts.push_back(otherConst);
        key.push_back(constKey(otherConst));
      }
      auto [it, inserted] = groupIds.try_emplace(key, groups.size());
      if (inserted)
        groups.push_back({{}, repConst, std::move(otherConsts)});
      groups[it->second].slots.push_back(slot);
    };
    rep.walk([&](Operation *op) {
      for (auto &use : op->getOpOperands())
        addSlot(&use);
      addSlot(op);
    });
  }

  LLVM_DEBUG({
    llvm::dbgs() << "Merging into " << rep.getModuleName() << " ("
                 << groups.size() << " new ports):";
    for (auto other : others)
      llvm::dbgs() << " " << other.getModuleName();
    llvm::dbgs() << "\n";
  });

  // Add a port for each group of uses.
  auto *context = &getContext();
  auto *body = rep.getBodyBlock();
  unsigned firstArg = body->getNumArguments();
  SmallVector<Attribute> argNames(rep.getInputNames());
  if (!groups.empty()) {
    Namespace ns;
    for (auto port : rep.getModuleType().getPorts())
      ns.add(port.name.getValue());
    // The new inputs follow the last input port.
    SmallVector<ModulePort> ports(rep.getModuleType().getPorts());
    unsigned insertAt = 0;
    for (auto [idx, port] : llvm::enumerate(ports))
      if (port.dir != ModulePort::Direction::Output)
        insertAt = idx + 1;
    SmallVector<ModulePort> newPorts;
    auto &repDebugPorts = *debugPorts[rep.getSymNameAttr()];
    for (auto &group : groups) {
      auto type = group.repConst->getResult(0).getType();
      auto name = StringAttr::get(context, ns.newName("dedup_const"));
      newPorts.push_back({name, type, ModulePort::Direction::Input});
      argNames.push_back(name);
      body->addArgument(type, group.repConst->getLoc());
      repDebugPorts.push_back(llvm::all_of(group.slots, [&](Slot slot) {
        auto *use = dyn_cast<OpOperand *>(slot);
        return analysis.isDebugUse(
            use ? *use : cast<Operation *>(slot)->getOpOperand(0));
      }));
    }
    ports.insert(ports.begin() + insertAt, newPorts.begin(), newPorts.end());
    rep.setModuleType(ModuleType::get(context, ports));
    auto portAttrs = rep.getPerPortAttrsAttr();
    if (portAttrs && !portAttrs.empty()) {
      SmallVector<Attribute> newPortAttrs(portAttrs.begin(), portAttrs.end());
      newPortAttrs.insert(newPortAttrs.begin() + insertAt, groups.size(),
                          DictionaryAttr::get(context));
      rep.setPerPortAttrsAttr(ArrayAttr::get(context, newPortAttrs));
    }
    numPortsAdded += groups.size();
  }
  auto argNamesAttr = ArrayAttr::get(context, argNames);
  auto repName = FlatSymbolRefAttr::get(rep.getSymNameAttr());

  // Rewrite the instances: each passes its module's value for every new port.
  // `otherIdx` selects the merged module, or `rep` if it is -1.
  auto rewriteInstance = [&](InstanceOp instOp, int otherIdx) {
    if (!groups.empty()) {
      OpBuilder builder(instOp);
      SmallVector<Value> operands(instOp.getInputs());
      for (auto &group : groups) {
        auto *source =
            otherIdx < 0 ? group.repConst : group.otherConsts[otherIdx];
        operands.push_back(builder.clone(*source)->getResult(0));
      }
      instOp->setOperands(operands);
      instOp.setArgNamesAttr(argNamesAttr);
    }
    instOp.setModuleNameAttr(repName);
  };
  for (auto instOp : instances[rep])
    rewriteInstance(instOp, -1);
  for (auto [otherIdx, other] : llvm::enumerate(others)) {
    HWModuleOp otherModule = other;
    SmallVector<InstanceOp, 1> otherInstances;
    if (auto it = instances.find(otherModule); it != instances.end()) {
      otherInstances = std::move(it->second);
      instances.erase(it);
    }
    for (auto instOp : otherInstances)
      rewriteInstance(instOp, otherIdx);
    auto &repInstances = instances[rep];
    repInstances.append(otherInstances.begin(), otherInstances.end());
    debugPorts.erase(otherModule.getSymNameAttr());
    modules.erase(otherModule.getSymNameAttr());
    analyses.erase(otherModule);
    otherModule->remove();
    erasedModules.push_back(otherModule);
    ++numModulesMerged;
  }

  // Route the uses to the new ports, and remove the constants left unused.
  SmallPtrSet<Operation *, 8> touched;
  for (auto [idx, group] : llvm::enumerate(groups)) {
    auto arg = body->getArgument(firstArg + idx);
    for (auto slot : group.slots) {
      if (auto *use = dyn_cast<OpOperand *>(slot)) {
        touched.insert(use->get().getDefiningOp());
        use->set(arg);
      } else {
        auto *op = cast<Operation *>(slot);
        op->insertOperands(op->getNumOperands(), arg);
      }
    }
  }
  for (auto *op : touched)
    if (op->use_empty())
      op->erase();
}
