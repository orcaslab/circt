//===- MarkMemoryWrites.cpp -----------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Gives every model that writes a memory a state `mem$written` (i1) that each
// executed memory write sets. The model never clears it: its driver does, and
// so learns whether an evaluation wrote a memory without comparing the
// memory's contents (e.g. to tell an evaluation that changed nothing).
//
//===----------------------------------------------------------------------===//

#include "circt/Dialect/Arc/ArcOps.h"
#include "circt/Dialect/Arc/ArcPasses.h"
#include "circt/Dialect/HW/HWOps.h"
#include "mlir/Pass/Pass.h"

namespace circt {
namespace arc {
#define GEN_PASS_DEF_MARKMEMORYWRITES
#include "circt/Dialect/Arc/ArcPasses.h.inc"
} // namespace arc
} // namespace circt

using namespace mlir;
using namespace circt;
using namespace arc;

namespace {
struct MarkMemoryWritesPass
    : public arc::impl::MarkMemoryWritesBase<MarkMemoryWritesPass> {
  void runOnOperation() override;
};
} // namespace

void MarkMemoryWritesPass::runOnOperation() {
  for (auto model : getOperation().getOps<ModelOp>()) {
    SmallVector<MemoryWriteOp> writes;
    model.walk([&](MemoryWriteOp op) { writes.push_back(op); });
    if (writes.empty())
      continue;
    Block &body = model.getBody().front();
    // The state after the model's other allocations, so that adding it moves
    // none of them.
    OpBuilder builder(model.getContext());
    builder.setInsertionPointToStart(&body);
    for (auto &op : body)
      if (isa<AllocStateOp, AllocMemoryOp, RootInputOp, RootOutputOp>(op))
        builder.setInsertionPointAfter(&op);
    auto flag = AllocStateOp::create(
        builder, model.getLoc(), StateType::get(builder.getI1Type()),
        body.getArgument(0));
    flag->setAttr("name", builder.getStringAttr("mem$written"));
    for (auto write : writes) {
      builder.setInsertionPoint(write);
      auto one = hw::ConstantOp::create(builder, write.getLoc(),
                                        builder.getI1Type(), 1);
      StateWriteOp::create(builder, write.getLoc(), flag, one);
    }
  }
}
