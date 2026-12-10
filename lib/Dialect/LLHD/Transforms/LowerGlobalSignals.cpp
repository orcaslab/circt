//===- LowerGlobalSignals.cpp - Turn global signals into root signals -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A global signal is state of the whole design: any module can probe or drive
// it through `llhd.get_global_signal`. In a hierarchy of modules, that is a
// signal of the root module that every module on the way to a user receives as
// a reference port. This pass makes it one: the root declares the signal with
// the global's initial value and passes it down to the users as a new
// `!llhd.ref` input of each module in between. The global is then an ordinary
// signal, which LowerRefPorts turns into value ports and Sig2Reg promotes.
//
//===----------------------------------------------------------------------===//

#include "circt/Dialect/HW/HWInstanceGraph.h"
#include "circt/Dialect/HW/HWOps.h"
#include "circt/Dialect/HW/HWTypes.h"
#include "circt/Dialect/LLHD/LLHDOps.h"
#include "circt/Dialect/LLHD/LLHDPasses.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/IRMapping.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SetVector.h"

#define DEBUG_TYPE "llhd-lower-global-signals"

namespace circt {
namespace llhd {
#define GEN_PASS_DEF_LOWERGLOBALSIGNALSPASS
#include "circt/Dialect/LLHD/LLHDPasses.h.inc"
} // namespace llhd
} // namespace circt

using namespace mlir;
using namespace circt;
using namespace llhd;

namespace {
struct LowerGlobalSignalsPass
    : public llhd::impl::LowerGlobalSignalsPassBase<LowerGlobalSignalsPass> {
  void runOnOperation() override;
};

/// What the pass knows of one global signal.
struct GlobalInfo {
  GlobalSignalOp op;
  SmallVector<GetGlobalSignalOp> uses;
  /// The modules that use the global or instantiate one that does.
  SetVector<hw::HWModuleOp> modules;
  /// The one module of `modules` that no other module instantiates.
  hw::HWModuleOp root;
};
} // namespace

/// The instances of `node`'s module in other modules (not the graph's links
/// from its entry node to the public modules).
static SmallVector<igraph::InstanceRecord *>
getInstantiations(igraph::InstanceGraphNode *node) {
  SmallVector<igraph::InstanceRecord *> records;
  for (auto *record : node->uses())
    if (record->getInstance())
      records.push_back(record);
  return records;
}

/// Find the modules on the way from the root to the users of `info`'s global.
/// Fails if a user is outside of an `hw.module`, if a module on the way is
/// instantiated by something other than an `hw.module`, or if the users are
/// under more than one root.
static LogicalResult collectModules(GlobalInfo &info,
                                    hw::InstanceGraph &graph) {
  SmallVector<hw::HWModuleOp> worklist;
  for (auto use : info.uses) {
    auto module = use->getParentOfType<hw::HWModuleOp>();
    if (!module)
      return use.emitWarning("global signal not lowered: used outside of a "
                             "module");
    if (info.modules.insert(module))
      worklist.push_back(module);
  }
  while (!worklist.empty()) {
    auto module = worklist.pop_back_val();
    bool instantiated = false;
    for (auto *record : getInstantiations(graph.lookup(module))) {
      instantiated = true;
      auto parent = dyn_cast<hw::HWModuleOp>(
          record->getParent()->getModule().getOperation());
      if (!parent)
        return info.op.emitWarning("global signal not lowered: ")
               << module.getModuleNameAttr()
               << " is instantiated outside of a module";
      if (info.modules.insert(parent))
        worklist.push_back(parent);
    }
    if (instantiated)
      continue;
    if (info.root && info.root != module)
      return info.op.emitWarning("global signal not lowered: used under two "
                                 "root modules, ")
             << info.root.getModuleNameAttr() << " and "
             << module.getModuleNameAttr();
    info.root = module;
  }
  return success();
}

/// Create the global's initial value at the builder's insertion point: the
/// operations of its init region, or zero if it has none.
static Value createInitialValue(GlobalSignalOp global, OpBuilder &builder) {
  auto loc = global.getLoc();
  if (auto *block = global.getInitBlock()) {
    IRMapping mapping;
    for (auto &op : block->without_terminator())
      builder.clone(op, mapping);
    return mapping.lookupOrDefault(
        cast<YieldOp>(block->getTerminator()).getOperand(0));
  }
  auto width = hw::getBitWidth(global.getType());
  if (width <= 0)
    return {};
  Value zero = hw::ConstantOp::create(builder, loc, APInt(width, 0));
  if (zero.getType() != global.getType())
    zero = hw::BitcastOp::create(builder, loc, global.getType(), zero);
  return zero;
}

void LowerGlobalSignalsPass::runOnOperation() {
  SmallVector<GlobalInfo> globals;
  DenseMap<StringAttr, unsigned> globalIndex;
  for (auto global : getOperation().getOps<GlobalSignalOp>()) {
    globalIndex[global.getSymNameAttr()] = globals.size();
    globals.push_back({global, {}, {}, {}});
  }
  if (globals.empty())
    return markAllAnalysesPreserved();

  getOperation().walk([&](GetGlobalSignalOp use) {
    auto it = globalIndex.find(use.getGlobalNameAttr().getAttr());
    if (it != globalIndex.end())
      globals[it->second].uses.push_back(use);
  });

  auto &graph = getAnalysis<hw::InstanceGraph>();
  SmallVector<GlobalInfo *> lowered;
  for (auto &info : globals)
    if (!info.uses.empty() && succeeded(collectModules(info, graph)))
      lowered.push_back(&info);
  if (lowered.empty())
    return markAllAnalysesPreserved();

  // The value of each lowered global in each module on its way: the signal in
  // the root, a new reference input in the others. The inputs of a module are
  // appended in the order of the globals, which its instances follow.
  DenseMap<std::pair<Operation *, GlobalInfo *>, Value> values;
  llvm::MapVector<hw::HWModuleOp, SmallVector<GlobalInfo *>> newInputs;
  for (auto *info : lowered) {
    auto global = info->op;
    OpBuilder builder(info->root.getBodyBlock(),
                      info->root.getBodyBlock()->begin());
    auto init = createInitialValue(global, builder);
    if (!init) {
      global.emitWarning("global signal not lowered: no initial value for ")
          << global.getType();
      continue;
    }
    auto signal = SignalOp::create(builder, global.getLoc(),
                                   RefType::get(global.getType()),
                                   global.getSymNameAttr(), init);
    values[{info->root.getOperation(), info}] = signal;
    for (auto module : info->modules)
      if (module != info->root)
        newInputs[module].push_back(info);
  }
  for (auto &[module, infos] : newInputs) {
    SmallVector<std::pair<unsigned, hw::PortInfo>> inserts;
    auto *body = module.getBodyBlock();
    for (auto *info : infos) {
      hw::PortInfo port;
      port.name = info->op.getSymNameAttr();
      port.type = RefType::get(info->op.getType());
      port.dir = hw::ModulePort::Direction::Input;
      inserts.push_back({module.getNumInputPorts(), port});
      values[{module.getOperation(), info}] =
          body->addArgument(port.type, info->op.getLoc());
    }
    module.modifyPorts(inserts, {}, {}, {});
  }

  // Pass the globals to every instance of a module that received them.
  for (auto &[module, infos] : newInputs) {
    auto *node = graph.lookup(module);
    for (auto *record : getInstantiations(node)) {
      auto inst = record->getInstance<hw::InstanceOp>();
      if (!inst) {
        record->getInstance()->emitError(
            "cannot pass a global signal through this instance");
        return signalPassFailure();
      }
      auto parent = record->getParent()->getModule().getOperation();
      SmallVector<Value> operands(inst.getOperands());
      for (auto *info : infos)
        operands.push_back(values.lookup({parent, info}));
      OpBuilder builder(inst);
      auto newInst = hw::InstanceOp::create(
          builder, inst.getLoc(), module, inst.getInstanceNameAttr(), operands,
          inst.getParameters(), inst.getInnerSymAttr());
      for (auto attr : inst->getDiscardableAttrs())
        newInst->setAttr(attr.getName(), attr.getValue());
      inst.replaceAllUsesWith(newInst.getResults());
      record->getParent()->addInstance(newInst, node);
      record->erase();
      inst.erase();
    }
  }

  // Replace the uses with the module's signal or input and drop the globals.
  for (auto *info : lowered) {
    if (!values.count({info->root.getOperation(), info}))
      continue;
    for (auto use : info->uses) {
      auto module = use->getParentOfType<hw::HWModuleOp>();
      use.replaceAllUsesWith(values.lookup({module.getOperation(), info}));
      use.erase();
    }
    info->op.erase();
  }
  markAnalysesPreserved<hw::InstanceGraph>();
}
